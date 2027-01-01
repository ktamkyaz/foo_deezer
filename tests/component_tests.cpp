#include "foodeez.h"
#include "storage.h"
#include "deezer_api.h"
#include "playback.h"
#include "deezer_crypto.h"
#include "deezer_stream.h"
#include "native_services.h"
#include "gapless.h"
#include "playlist_audio.h"
#include <thread>
#include <CommCtrl.h>
#include <SDK/contextmenu.h>
#include <SDK/component.h>
#include <SDK/file.h>
#include <wincrypt.h>
#include <fstream>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace {
int assertions = 0;
class OfflineHost : public foobar2000_api {
public:
    service_class_ref service_enum_find_class(const GUID&) override { return nullptr; }
    bool service_enum_create(service_ptr_t<service_base>&, service_class_ref, t_size) override { return false; }
    t_size service_enum_get_count(service_class_ref) override { return 0; }
    HWND get_main_window() override { return nullptr; }
    bool assert_main_thread() override { return true; }
    bool is_main_thread() override { return true; }
    bool is_shutting_down() override { return false; }
    const char* get_profile_path() override { return ""; }
    bool is_initializing() override { return false; }
    bool is_portable_mode_enabled() override { return true; }
    bool is_quiet_mode_enabled() override { return true; }
};
void require(bool condition, const char* message) {
    ++assertions;
    if (!condition) throw std::runtime_error(message);
}
template<typename F> void rejects(F&& callback, const char* message) {
    bool rejected = false;
    try { callback(); } catch (const std::exception&) { rejected = true; }
    require(rejected, message);
}

class FixtureApi : public foodeez::DeezerApi {
public:
    explicit FixtureApi(abort_callback& aborter = fb2k::noAbort) : DeezerApi(aborter) {}
    std::deque<foodeez::json> responses;
    std::vector<std::wstring> paths;
    std::vector<foodeez::json> bodies;
protected:
    Response request(const wchar_t*, const wchar_t* path, const wchar_t*,
        const std::u8string& body, const std::vector<std::pair<std::u8string, std::u8string>>&,
        abort_callback& aborter) override {
        aborter.check();
        paths.push_back(path);
        bodies.push_back(body.empty() ? foodeez::json{} : foodeez::json::parse(body));
        require(!responses.empty(), "Unexpected API request");
        auto payload = responses.front(); responses.pop_front();
        return {200, foodeez::narrow_to_utf8(payload.dump().c_str()), {}};
    }
};

foodeez::json session() {
    return {{"error", foodeez::json::array()}, {"results", {
        {"checkForm", "fixture-checkform"}, {"USER", {{"USER_ID", "123"}, {"LOVEDTRACKS_ID", "456"},
        {"OPTIONS", {{"license_token", "fixture-license"}}}}}}}};
}

// Minimal in-memory file for exercising the decrypting reader offline.
class MemoryFile : public file_v2 {
public:
    explicit MemoryFile(std::vector<uint8_t> data) : data_(std::move(data)) {}
    t_size read(void* p_buffer, t_size p_bytes, abort_callback& p_abort) override {
        p_abort.check();
        if (position_ >= t_filesize(data_.size())) return 0;
        const t_size chunk = t_size(std::min<t_filesize>(p_bytes, t_filesize(data_.size()) - position_));
        std::memcpy(p_buffer, data_.data() + position_, chunk);
        position_ += chunk;
        return chunk;
    }
    void write(const void*, t_size, abort_callback&) override { throw exception_io_denied(); }
    t_filesize get_size(abort_callback& p_abort) override { p_abort.check(); return t_filesize(data_.size()); }
    t_filesize get_position(abort_callback&) override { return position_; }
    void resize(t_filesize, abort_callback&) override { throw exception_io_denied(); }
    void seek(t_filesize p_position, abort_callback& p_abort) override {
        p_abort.check();
        if (p_position > t_filesize(data_.size())) throw exception_io_seek_out_of_range();
        position_ = p_position;
    }
    bool can_seek() override { return true; }
    bool get_content_type(pfc::string_base&) override { return false; }
    void reopen(abort_callback& p_abort) override { p_abort.check(); position_ = 0; }
    bool is_remote() override { return false; }
    t_filestats2 get_stats2(uint32_t, abort_callback& p_abort) override {
        p_abort.check();
        t_filestats2 stats;
        stats.m_size = t_filesize(data_.size());
        stats.set_readonly(true);
        stats.set_file();
        return stats;
    }

private:
    std::vector<uint8_t> data_;
    t_filesize position_ = 0;
};

// Encrypts a plaintext stream with the BF_CBC_STRIPE rule (the server-side
// behavior the component must reverse): every third 2048-byte unit is
// Blowfish CBC encrypted with the 00-07 IV, short final units stay clear.
std::vector<uint8_t> stripe_encrypt(const std::array<uint8_t, 16>& key, const std::vector<uint8_t>& plain) {
    namespace crypto = foodeez::crypto;
    std::vector<uint8_t> out(plain);
    const crypto::Blowfish blowfish(key.data(), key.size());
    for (uint64_t unit = 0; unit * crypto::kStripeBlockSize < out.size(); ++unit) {
        const size_t offset = size_t(unit * crypto::kStripeBlockSize);
        const size_t size = std::min(crypto::kStripeBlockSize, out.size() - offset);
        if (unit % crypto::kStripePeriod != 0 || size != crypto::kStripeBlockSize) continue;
        std::array<uint8_t, 8> iv{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
        for (size_t block = 0; block + 8 <= size; block += 8) {
            uint8_t input[8];
            for (int i = 0; i < 8; ++i) input[i] = static_cast<uint8_t>(out[offset + block + i] ^ iv[i]);
            blowfish.encrypt_block(input, out.data() + offset + block);
            std::memcpy(iv.data(), out.data() + offset + block, sizeof(iv));
        }
    }
    return out;
}

std::vector<uint8_t> deterministic_bytes(size_t size, uint64_t seed) {
    std::vector<uint8_t> data(size);
    for (auto& byte : data) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        byte = static_cast<uint8_t>(seed >> 33);
    }
    return data;
}

void crypto_tests() {
    using namespace foodeez;
    // MD5 digests computed with an external reference implementation.
    require(crypto::md5_hex("") == "d41d8cd98f00b204e9800998ecf8427e", "MD5 empty digest failed");
    require(crypto::md5_hex("12") == "c20ad4d76fe97759aa27a0c99bff6710", "MD5 short digest failed");
    require(crypto::md5_hex("47862648") == "5cf205ed27a78544c5a2eaa60afbd567", "MD5 track id digest failed");
    require(crypto::md5_hex(std::string(120, 'x')) == "fb98667f98096de92620b64f46e1c5b5",
        "MD5 multi-block digest failed");

    // Published Blowfish ECB vectors.
    const uint8_t zero_key[8]{};
    const uint8_t zero_block[8]{};
    const uint8_t ff_key[8]{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const crypto::Blowfish zero_cipher(zero_key, sizeof(zero_key));
    const crypto::Blowfish ones_cipher(ff_key, sizeof(ff_key));
    uint8_t block[8];
    zero_cipher.encrypt_block(zero_block, block);
    require(std::memcmp(block, "\x4e\xf9\x97\x45\x61\x98\xdd\x78", 8) == 0, "Blowfish zero vector failed");
    ones_cipher.encrypt_block(ff_key, block);
    require(std::memcmp(block, "\x51\x86\x6f\xd5\xb8\x5e\xcb\x8a", 8) == 0, "Blowfish ones vector failed");
    uint8_t restored[8];
    ones_cipher.decrypt_block(block, restored);
    require(std::memcmp(restored, ff_key, 8) == 0, "Blowfish ECB decrypt failed");

    // ECB round trips with the 16-byte key shape Deezer uses.
    const auto round_key = crypto::deezer_blowfish_key(47862648);
    const crypto::Blowfish round_cipher(round_key.data(), round_key.size());
    uint64_t seed = 0x0123456789abcdefull;
    for (int i = 0; i < 8; ++i) {
        uint8_t plain[8], encrypted[8];
        for (auto& byte : plain) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            byte = static_cast<uint8_t>(seed >> 33);
        }
        round_cipher.encrypt_block(plain, encrypted);
        round_cipher.decrypt_block(encrypted, restored);
        require(std::memcmp(restored, plain, 8) == 0, "Blowfish ECB round trip failed");
    }

    // Deezer's stream key derivation (golden vectors from an external implementation).
    require(crypto::deezer_blowfish_key(12) ==
            std::array<uint8_t, 16>{0x65, 0x67, 0x67, 0x3a, 0x30, 0x3c, 0x70, 0x6d,
                0x3f, 0x7e, 0x75, 0x39, 0x38, 0x6e, 0x65, 0x38}, "Deezer key derivation vector failed");
    require(crypto::deezer_blowfish_key(47862648) ==
            std::array<uint8_t, 16>{0x31, 0x62, 0x62, 0x6c, 0x60, 0x6c, 0x73, 0x31,
                0x32, 0x2c, 0x71, 0x33, 0x65, 0x6e, 0x63, 0x32}, "Second Deezer key derivation vector failed");

    // Stripe rule: non-stripe units and short final units stay cleartext.
    std::array<uint8_t, 8> probe{1, 2, 3, 4, 5, 6, 7, 8};
    const auto probe_copy = probe;
    crypto::stripe_decrypt_unit(round_key, 1, probe.data(), probe.size());
    require(probe == probe_copy, "Non-stripe unit was decrypted");
    crypto::stripe_decrypt_unit(round_key, 3, probe.data(), 4);
    require(probe == probe_copy, "Short final unit was decrypted");

    // End-to-end: a stripe encrypted stream read back through the decrypting reader.
    auto plaintext = deterministic_bytes(3 * 6144 + 1000, 0x9e3779b97f4a7c15ull);
    auto ciphertext = stripe_encrypt(round_key, plaintext);
    require(!std::equal(plaintext.begin(), plaintext.begin() + 2048, ciphertext.begin()),
        "Stripe encryption did not change the first unit");
    require(std::equal(plaintext.begin() + 2048, plaintext.begin() + 4096, ciphertext.begin() + 2048),
        "Stripe encryption touched a cleartext unit");
    require(std::equal(plaintext.begin() + 18432, plaintext.end(), ciphertext.begin() + 6144 * 3),
        "Stripe encryption touched the final short unit");
    file::ptr wrapped = new service_impl_t<DeezerStripeFile>(
        new service_impl_t<MemoryFile>(ciphertext), round_key);
    std::vector<uint8_t> decoded(plaintext.size());
    require(wrapped->read(decoded.data(), decoded.size(), fb2k::noAbort) == decoded.size(),
        "Decrypting reader did not return the full stream");
    require(decoded == plaintext, "Sequential stripe decryption failed");
    require(wrapped->get_size(fb2k::noAbort) == t_filesize(plaintext.size()), "Decrypted stream size changed");
    for (const t_filesize offset : {t_filesize(0), t_filesize(1), t_filesize(2047), t_filesize(2048),
             t_filesize(6143), t_filesize(6145), t_filesize(12287), t_filesize(13000),
             t_filesize(plaintext.size() - 1)}) {
        wrapped->seek(offset, fb2k::noAbort);
        uint8_t window[97]{};
        const t_size got = wrapped->read(window, sizeof(window), fb2k::noAbort);
        const auto expected = t_size(std::min<t_filesize>(sizeof(window), t_filesize(plaintext.size()) - offset));
        require(got == expected && std::memcmp(window, plaintext.data() + offset, got) == 0,
            "Decrypting reader seek failed");
    }
    wrapped->reopen(fb2k::noAbort);
    std::vector<uint8_t> again(64);
    require(wrapped->read(again.data(), again.size(), fb2k::noAbort) == again.size() &&
        std::equal(again.begin(), again.end(), plaintext.begin()), "Decrypting reader reopen failed");
}

void parser_tests() {
    using namespace foodeez;
    auto public_track = parse_track_json({
        {"id", 123}, {"title", "Song (Live)"}, {"title_short", "Song"}, {"duration", 125},
        {"artist", {{"id", 9}, {"name", "Artist"}}},
        {"album", {{"id", 5}, {"title", "Album"}, {"cover_big", "https://example.test/cover.jpg"}}},
        {"isrc", "TEST00000001"}, {"track_position", 3}, {"disk_number", 2}});
    require(public_track.title == u8"Song (Live)", "Track version was truncated");
    require(public_track.duration_ms == 125000 && public_track.id == 123, "Public metadata parsing failed");
    require(public_track.sample_rate == 0 && public_track.bitrate == 0, "Unknown audio quality was fabricated");
    auto gateway_track = parse_track_json({{"SNG_ID", "789"}, {"SNG_TITLE", "Title"}, {"VERSION", "(Live)"},
        {"ART_ID", "9"}, {"ART_NAME", "Artist"}, {"ALB_ID", "5"}, {"ALB_TITLE", "Album"},
        {"DURATION", "123"}, {"TRACK_NUMBER", "2"}, {"ALB_PICTURE", "picturehash"}});
    require(gateway_track.id == 789 && gateway_track.duration_ms == 123000, "Gateway string IDs or duration not parsed");
    require(gateway_track.title == u8"Title (Live)" && gateway_track.track_no == 2, "Gateway metadata parsing failed");
    require(gateway_track.cover_url.find(u8"picturehash") != std::u8string::npos, "Gateway artwork URL was lost");
    require(cover_url({{"cover_xl", ""}, {"cover", "https://example.test/fallback.jpg"}}) ==
        u8"https://example.test/fallback.jpg", "Empty preferred artwork hid a usable fallback URL");
    auto tracks = tracks_from_payload({{"results", {{"SONGS", {{"data", json::array({
        {{"SNG_ID", "789"}, {"SNG_TITLE", "Title"}}, {{"DATE_ADD", "20"}, {"track", {{"id", 123}, {"title", "Song"}}}}, {{"title", "Missing ID"}}
    })}}}}}});
    require(tracks.size() == 2, "Nested gateway payload or missing-ID filtering failed");
    require(tracks[1].added_at == 20, "Wrapped track lost its membership timestamp");
    require(track_id_from_path("deezer://track/123") == 123, "Valid track path was rejected");
    for (auto path : {"deezer://track/-1", "deezer://track/0", "deezer://track/1/extra", "deezer://track/123?secret",
        "deezer://track/99999999999999999999", "file://123"})
        require(track_id_from_path(path) == 0, "Malformed track path was accepted");
    require(url_encode(u8"A B&\u041c") == u8"A%20B%26%D0%9C", "UTF-8 URL encoding failed");
    require(json_int({{"id", "9223372036854775808"}}, "id", -1) == -1, "Integer overflow was accepted");
    auto restored = json(public_track).get<Track>();
    require(restored.id == public_track.id && restored.isrc == public_track.isrc &&
        restored.title == public_track.title && restored.path == public_track.path, "Metadata JSON round trip failed");
    file_info_impl info;
    track_to_info(public_track, info);
    require(std::string(info.meta_get("TITLE", 0)) == "Song (Live)", "Native title metadata failed");
    require(info.info_get("samplerate") == nullptr && info.info_get("encoding") == nullptr, "Native info fabricates quality");
    require(info.get_length() == 125.0, "Native duration metadata failed");
}

void credit_tests() {
    using namespace foodeez;
    auto gateway = parse_track_json(json::parse(R"({
        "SNG_ID":"555","ART_ID":"9","ART_NAME":"Lead","ALB_ID":"33","ALB_ARTIST":"Album Band",
        "ARTISTS":[{"ART_NAME":"Lead"},{"ART_NAME":"Guest"}],
        "SNG_CONTRIBUTORS":{"composer":["A","B","A"],"author":["Writer"],"featured_artist":["Guest","Other"]},
        "PHYSICAL_RELEASE_DATE":"0000-00-00","DIGITAL_RELEASE_DATE":"2024-06-02","DISK_NUMBER":"2"
    })"));
    file_info_impl info;
    track_to_info(json(gateway).get<Track>(), info);
    auto tag = [&](const char* key) { return narrow_to_utf8(info.meta_get(key, 0)); };
    require(tag("ARTIST") == u8"Lead, Guest, Other" && tag("ALBUM ARTIST") == u8"Album Band" &&
        gateway.artist == u8"Lead" && gateway.artist_id == 9, "Artist credits changed the primary artist");
    require(tag("COMPOSER") == u8"A, B" && tag("LYRICIST") == u8"Writer", "Missing or duplicate credits");
    require(tag("YEAR") == u8"2024" && tag("DATE") == u8"2024-06-02", "Incorrect year or release date");
    auto edition = parse_track_json({{"ALB_RELEASE_DATE", "2020-02-29"}, {"PHYSICAL_RELEASE_DATE", "2017-01-01"}});
    require(edition.has_album_date && edition.release_date == u8"2020-02-29", "Song date won over album date");
    require(album_release_date({{"release_date", "2021-02-29"}, {"YEAR", 2022}}) == u8"2022" &&
        album_release_date({{"release_date", "2019-00-00"}}) == u8"2019", "Invalid album date handling");
    auto sparse = gateway;
    sparse.album_artist.clear();
    track_to_info(sparse, info);
    require(tag("ALBUM ARTIST") == u8"Lead" && tag("ARTIST") == u8"Lead, Guest, Other" &&
        sparse.album_artist.empty(), "Album artist fallback included guests or changed cached metadata");
    apply_album_metadata(sparse, json::parse(R"({"artist":{"name":"Various Artists"},
        "contributors":[{"name":"Guest","role":"Featured"}]})"));
    track_to_info(sparse, info);
    require(tag("ALBUM ARTIST") == u8"Various Artists", "Compilation credit did not replace the artist fallback");
    auto nested = parse_track_json({{"album_artist", {{"name", "Album Group"}}}});
    require(nested.album_artist == u8"Album Group", "Nested album artist was dropped");
    auto catalog = parse_track_json(json::parse(R"({
        "id":556,"artist":{"name":"Lead","id":9},
        "contributors":[{"name":"Guest","role":"Featured"},{"name":"Writer","role":"Composer"}],
        "album":{"artist":{"name":"Group"},"release_date":"2022-01-03","nb_tracks":11,
            "label":"Example","genres":{"data":[{"name":"Electronic"},{"name":"Dance"}]}}
    })"));
    require(catalog.display_artist() == u8"Lead, Guest" && catalog.credits.at("COMPOSER") == "Writer" &&
        catalog.album_artist == u8"Group", "Catalog roles were mixed together");
    require(catalog.credits.at("GENRE") == "Electronic, Dance" && catalog.credits.at("TOTALTRACKS") == "11" &&
        catalog.credits.at("LABEL") == "Example", "Missing album details");
    auto& db = Cache::get();
    db.put_json("album/33", {{"label", "Cached Label"}});
    db.put_tracks({gateway});
    db.put_tracks({parse_track_json({{"id", 555}, {"artist", {{"id", 9}, {"name", "Lead"}}}})});
    auto cached = db.track(555);
    require(cached && cached->credits.at("COMPOSER") == "A, B" && cached->credits.at("LABEL") == "Cached Label" &&
        cached->display_artist() == gateway.display_artist() && cached->disc_number == 2, "Sparse rows erased credits");
    auto old = json{{"id", 555}, {"artist", "Legacy"}}.get<Track>();
    require(old.display_artist() == u8"Legacy" && old.credits.empty(), "Legacy metadata cache is incompatible");
}

void storage_tests(const std::filesystem::path& directory) {
    using namespace foodeez;
    std::filesystem::create_directories(directory);
    const auto path = directory / L"cache.sqlite";
    auto t = parse_track_json({{"id", 123}, {"title", "Rich track"}, {"isrc", "TEST00000001"},
        {"album", {{"id", 5}, {"title", "Album"}, {"cover_big", "https://example.test/art.jpg"}}}});
    {
        Cache db(path);
        auto song = parse_track_json({{"SNG_ID", 921}, {"ALB_ID", 90}, {"PHYSICAL_RELEASE_DATE", "2007-04-04"}});
        auto albumTrack = parse_track_json({{"id", 921}, {"release_date", "2008-05-05"},
            {"album", {{"id", 90}, {"release_date", "2015-11-12"}}}});
        db.put_tracks({albumTrack});
        db.put_tracks({song});
        file_info_impl tags, decoded;
        decoded.meta_set("DATE", "1998");
        track_to_info(db.track(921).value(), tags, &decoded);
        require(narrow_to_utf8(tags.meta_get("DATE", 0)) == u8"2015-11-12" &&
            narrow_to_utf8(tags.meta_get("YEAR", 0)) == u8"2015", "Playback replaced the album release date");
        song.album_id = 91;
        db.put_tracks({song});
        require(db.track(921)->release_date == u8"2007-04-04", "Date leaked across album editions");
        db.put_json("album/91", {{"release_date", "2023-08-03"}});
        db.put_tracks({song});
        require(db.track(921)->release_date == u8"2023-08-03", "Cached album did not correct song date");
        db.put_view("profile-a", "favorites", {t, t});
        require(db.view("profile-a", "favorites")->size() == 2, "Playlist duplicates were lost");
        require(!db.view("profile-b", "favorites"), "Profile collection cache leaked across accounts");
        auto reduced = parse_track_json({{"id", 123}, {"title", "Refreshed"}});
        db.put_tracks({reduced});
        auto cached = db.track(123);
        require(cached && cached->album_id == 5 && cached->isrc == u8"TEST00000001", "Sparse refresh overwrote richer metadata");
        db.put_image("https://example.test/art.jpg", {1, 2, 3, 4});
        require(db.image("https://example.test/art.jpg") == std::vector<uint8_t>({1,2,3,4}), "Artwork cache round trip failed");
        db.put_view("profile-a", "empty", {});
        require(db.view("profile-a", "empty").has_value() && db.view("profile-a", "empty")->empty(), "Empty cached collection lost");
    }
    {
        Cache reopened(path);
        require(reopened.track(921)->has_album_date && reopened.track(921)->release_date == u8"2023-08-03",
            "Album date source did not persist");
        require(reopened.track(123).has_value(), "Track cache did not persist");
        require(reopened.view("profile-a", "favorites")->size() == 2, "Collection cache did not persist");
    }
    auto& sessions = Sessions::get();
    const std::u8string token(192, u8'a');
    const auto key = new_profile_key();
    const auto legacy = json{{"selected", key}, {"profiles", json::array({
        {{"key", "old-account"}, {"arl", std::string(192, 'b')}}, {{"key", key}, {"arl", bytes(token)}}})}}.dump();
    DATA_BLOB input{static_cast<DWORD>(legacy.size()), reinterpret_cast<BYTE*>(const_cast<char*>(legacy.data()))}, output{};
    require(CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output) != FALSE,
        "Could not create a synthetic legacy session fixture");
    {
        std::unique_ptr<void, decltype(&LocalFree)> encrypted_fixture(output.pbData, LocalFree);
        std::ofstream fixture(directory / L"sessions.dpapi", std::ios::binary);
        fixture.write(reinterpret_cast<const char*>(output.pbData), output.cbData);
        require(!!fixture, "Could not write a synthetic legacy session fixture");
    }
    sessions.initialize(directory);
    require(sessions.selected().arl == token && sessions.selected().key == key, "Migration did not retain the selected ARL");
    std::ifstream stream(directory / L"sessions.dpapi", std::ios::binary);
    std::string encrypted((std::istreambuf_iterator<char>(stream)), {});
    stream.close();
    require(encrypted.find(bytes(token)) == std::string::npos, "ARL persisted in plaintext");
    DATA_BLOB saved{static_cast<DWORD>(encrypted.size()), reinterpret_cast<BYTE*>(encrypted.data())};
    require(CryptUnprotectData(&saved, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output) != FALSE,
        "Migrated storage was not DPAPI-protected");
    {
        std::unique_ptr<void, decltype(&LocalFree)> decrypted_fixture(output.pbData, LocalFree);
        const auto stored = json::parse(output.pbData, output.pbData + output.cbData);
        require(stored.size() == 2 && stored.at("arl") == bytes(token) && !stored.contains("profiles"),
            "Migration retained more than one account");
    }
    sessions.initialize(directory);
    require(sessions.selected().arl == token && sessions.selected().key == key, "DPAPI session round trip failed");
    rejects([&] { sessions.save(u8"secret\r\nCookie: injected"); }, "Invalid ARL was accepted");
    require(sessions.selected().arl == token, "Rejected save changed the active session");
    sessions.save(std::u8string(192, u8'b'));
    require(sessions.selected().key != key, "Replacing the ARL reused account-scoped data");
    sessions.save({});
    require(sessions.selected().arl.empty() && sessions.selected().key.empty(), "Session removal failed");
}

void tree_view_tests() {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_TREEVIEW_CLASSES};
    require(InitCommonControlsEx(&controls) != FALSE, "Tree-view initialization failed");
    HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 500, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    require(parent != nullptr, "Tree-view test parent creation failed");
    HWND tree = CreateWindowExW(WS_EX_CLIENTEDGE, WC_TREEVIEWW, L"", WS_CHILD | WS_VISIBLE | TVS_HASLINES | TVS_HASBUTTONS | WS_TABSTOP,
        0, 0, 500, 400, parent, reinterpret_cast<HMENU>(207), GetModuleHandleW(nullptr), nullptr);
    require(tree != nullptr, "Tree-view test control creation failed");
    auto insert = [&](HTREEITEM parent, std::wstring title) {
        TVINSERTSTRUCTW item{};
        item.hParent = parent; item.hInsertAfter = TVI_LAST;
        item.item.mask = TVIF_TEXT; item.item.pszText = title.data();
        return TreeView_InsertItem(tree, &item);
    };
    const auto group = insert(TVI_ROOT, L"Album");
    require(group != nullptr, "Tree-view group insertion failed");
    const auto track = insert(group, L"Track");
    require(track && TreeView_GetParent(tree, track) == group, "Tree-view track insertion failed");
    TreeView_SelectItem(tree, track);
    require(TreeView_GetSelection(tree) == track, "Tree-view track selection failed");
    DestroyWindow(parent);
}

class TestPanelCallback : public ui_element_instance_callback {
public:
    bool dark = false, activated = false;
    void on_min_max_info_change() override {}
    void on_alt_pressed(bool) override {}
    bool query_color(const GUID& id, t_ui_color& color) override {
        if (id == ui_color_text) color = dark ? RGB(245,245,245) : RGB(10,10,10);
        else if (id == ui_color_background) color = dark ? RGB(35,34,36) : RGB(255,255,255);
        else if (id == ui_color_darkmode) color = dark ? 0 : RGB(255,255,255);
        else return false;
        return true;
    }
    bool request_activation(ui_element_instance::ptr) override { activated = true; return true; }
    bool is_edit_mode_enabled() override { return false; }
    void request_replace(ui_element_instance::ptr) override {}
    t_ui_font query_font_ex(const GUID&) override { return (HFONT)GetStockObject(DEFAULT_GUI_FONT); }
};

void panel_tests(ui_element::ptr element) {
    using namespace foodeez;
    HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 500, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    require(parent != nullptr, "Could not create panel test window");
    service_ptr_t<TestPanelCallback> cb = new service_impl_t<TestPanelCallback>();
    auto panel = element->instantiate(parent, element->get_default_configuration(), cb);
    HWND tree = FindWindowExW(panel->get_wnd(), nullptr, WC_TREEVIEWW, nullptr);
    require(tree && !(GetWindowLongPtrW(tree, GWL_STYLE) & TVS_HASLINES), "Panel tree has legacy connector lines");
    for (bool dark : {false, true, false}) {
        cb->dark = dark;
        panel->notify(ui_element_notify_colors_changed, 0, nullptr, 0);
        require(TreeView_GetBkColor(tree) == cb->query_std_color(ui_color_background) &&
            TreeView_GetTextColor(tree) == cb->query_std_color(ui_color_text), "Tree ignored host color change");
    }
    if (element->get_guid() == guid_search) {
        Track track; track.artist = u8"Primary"; track.artist_id = 123; track.artists = u8"Primary, Guest";
        open_in_search(track, SearchTarget::Artist);
        auto root = TreeView_GetRoot(tree);
        require(cb->activated && root && TreeView_GetChild(tree, root) && TreeView_GetCount(tree) == 3,
            "Artist command did not activate Search with discography and top tracks");
        auto config = panel->get_configuration();
        require(std::string_view(static_cast<const char*>(config->get_data()), config->get_data_size()) == "Primary",
            "Artist command used the full credits instead of the primary artist");
    }
    DestroyWindow(parent);
}

void api_tests() {
    using namespace foodeez;
    FixtureApi api;
    api.set_arl(std::u8string(192, u8'a'));
    api.responses = {session(), {{"error", json::array()}, {"results", {{"data", json::array({{{"SNG_ID", "12"}, {"SNG_TITLE", "Song"}}})}}}}};
    auto favorites = api.favorite_tracks(100, 100);
    require(api.paths.size() == 2 && api.paths[0].find(L"deezer.getUserData") != std::wstring::npos,
        "Session was not bootstrapped before a gateway request");
    require(api.paths[1].find(L"method=deezer.pagePlaylist") != std::wstring::npos &&
        api.bodies[1].at("playlist_id") == 456 && api.bodies[1].at("start") == 100 &&
        api.bodies[1].at("nb") == 100, "Favorites page model/pagination is wrong");
    require(favorites.size() == 1 && favorites[0].id == 12, "Gateway results were not unwrapped");
    auto page = [](json rows) { return json{{"results", {{"SONGS", {{"data", std::move(rows)}}}}}}; };
    FixtureApi all;
    all.set_arl(u8"fixture");
    all.responses = {session(), page(json::array({{{"SNG_ID", "12"}, {"DATE_ADD", 10}},
        {{"SNG_ID", "13"}, {"DATE_ADD", "20"}}, {{"SNG_ID", "0"}}})), page(json::array({{{"SNG_ID", "14"}, {"DATE_ADD", 30}},
        {{"SNG_ID", "15"}}})), page(json::array())};
    const auto sorted = all.all_favorite_tracks();
    require(sorted.size() == 4 && sorted[0].id == 14 && sorted[1].id == 13 && sorted[2].id == 12 && sorted[3].id == 15,
        "Favorites were not fully fetched and sorted by most recently added");
    require(all.bodies[2].at("start") == 3 && all.bodies[3].at("start") == 5, "Favorites paging did not advance by the raw row count");
    FixtureApi catalog;
    for (const auto type : {DeezerApi::SearchType::Artist, DeezerApi::SearchType::Playlist, DeezerApi::SearchType::Album}) {
        catalog.responses.push_back({{"data", json::array({{{"id", 15}}})}});
        require(catalog.search_catalog(type, u8"A & B", 25, 3).size() == 1, "Catalog search lost results");
    }
    catalog.responses.push_back({{"data", json::array()}});
    catalog.artist_releases(15, 25, 3);
    require(catalog.paths[0] == L"/search/artist?q=A%20%26%20B&limit=25&index=3" &&
        catalog.paths[1].starts_with(L"/search/playlist?") && catalog.paths[2].starts_with(L"/search/album?") &&
        catalog.paths[3] == L"/artist/15/albums?limit=25&index=3", "Search and discography endpoints were incorrect");
    FixtureApi mutations;
    mutations.set_arl(u8"fixture");
    mutations.responses = {session(), {{"results", true}}, {{"results", true}}, {{"results", false}},
        {{"results", true}}, {{"results", false}}};
    mutations.save_favorites({12, 14});
    mutations.add_playlist_tracks(789, {15});
    require(mutations.paths[1].find(L"method=playlist.addSongs") != std::wstring::npos &&
        mutations.bodies[1].at("playlist_id") == "456" && mutations.bodies[1].at("offset") == -1 &&
        mutations.bodies[1].at("songs") == json::array({json::array({12, 0}), json::array({14, 0})}) &&
        mutations.bodies[2].at("playlist_id") == "789", "Deezer write payload was incorrect");
    rejects([&] { mutations.add_playlist_tracks(789, {16}); }, "Rejected Deezer write was reported as successful");
    mutations.remove_favorites({12, 14});
    require(mutations.paths[4].find(L"method=playlist.deleteSongs") != std::wstring::npos &&
        mutations.bodies[4].at("playlist_id") == "456" && !mutations.bodies[4].contains("offset") &&
        mutations.bodies[4].at("songs") == json::array({json::array({12, 0}), json::array({14, 0})}),
        "Favorites removal request was incorrect");
    rejects([&] { mutations.remove_favorites({12}); }, "Rejected favorites removal was reported as successful");
    using LibraryItem = DeezerApi::LibraryItem;
    struct LibraryAction { LibraryItem type; bool saved; const wchar_t* method; const char* field; };
    const LibraryAction library_actions[] = {
        {LibraryItem::Artist, true, L"artist.addFavorite", "ART_ID"},
        {LibraryItem::Artist, false, L"artist.deleteFavorite", "ART_ID"},
        {LibraryItem::Album, true, L"album.addFavorite", "ALB_ID"},
        {LibraryItem::Album, false, L"album.deleteFavorite", "ALB_ID"},
        {LibraryItem::Playlist, true, L"playlist.addFavorite", "PARENT_PLAYLIST_ID"},
        {LibraryItem::Playlist, false, L"playlist.deleteFavorite", "PLAYLIST_ID"},
    };
    for (const auto& action : library_actions) {
        mutations.responses.push_back({{"results", true}});
        mutations.set_library_item(action.type, 42, action.saved);
        require(mutations.paths.back().find(std::wstring(L"method=") + action.method + L"&") != std::wstring::npos &&
            mutations.bodies.back() == json{{action.field, "42"}}, "Library write request was incorrect");
    }
    mutations.responses.push_back({{"results", false}});
    rejects([&] { mutations.set_library_item(LibraryItem::Album, 42, true); }, "Rejected library write was reported as successful");
    const auto mutation_count = mutations.paths.size();
    rejects([&] { mutations.set_library_item(LibraryItem::Playlist, 0, false); }, "Invalid library ID was accepted");
    require(mutations.paths.size() == mutation_count, "Invalid library ID made a gateway request");
    FixtureApi radio;
    radio.set_arl(u8"fixture");
    radio.responses = {session(), {{"results", {{"data", json::array({{{"SNG_ID", "42"}}})}}}},
        {{"results", {{"data", {{"0", {{"SNG_ID", "43"}}}}}}}}, {{"results", json::object()}}};
    const auto mix = radio.mix(42, 40);
    const auto refill = radio.mix(42, 50, false);
    require(mix.size() == 1 && mix[0].id == 42 && refill.size() == 1 && refill[0].id == 43,
        "Mix responses did not produce playable track IDs");
    require(radio.paths[1].find(L"method=song.getSearchTrackMix&") != std::wstring::npos &&
        radio.bodies[1] == json{{"sng_id", "42"}, {"nb", 40}, {"start_with_input_track", "true"}} &&
        radio.bodies[2].at("start_with_input_track") == "false", "Mix seed/refill requests were incorrect");
    radio.report_listen(42, 0, 1700000000, false, false);
    require(radio.paths.size() == 3, "A track without listening time was reported");
    radio.report_listen(42, 15, 1700000000, true, true);
    const auto& listen = radio.bodies.back().at("params");
    require(radio.paths.back().find(L"method=log.listen&") != std::wstring::npos &&
        listen.at("media") == json{{"id", "42"}, {"type", "song"}, {"format", "FLAC"}} &&
        listen.at("lt") == 15 && listen.at("ts_listen") == 1700000000 && listen.at("type") == 1 &&
        listen.at("stat").at("next") == true, "Listening report payload was incorrect");
    api.set_arl(std::u8string(192, u8'b')); api.responses = {session()};
    api.get_user();
    require(api.paths.back().find(L"deezer.getUserData") != std::wstring::npos, "Profile switch reused another account session");
    FixtureApi invalid; invalid.set_arl(std::u8string(192, u8'a'));
    invalid.responses = {{{"error", json::array()}, {"results", {{"checkForm", "x"}, {"USER", {{"USER_ID", 0}}}}}}};
    rejects([&] { invalid.get_user(); }, "Logged-out session was accepted");
    FixtureApi errors; errors.set_arl(std::u8string(192, u8'a'));
    errors.responses = {{{"error", {{"VALID_TOKEN_REQUIRED", "expired"}}}, {"results", json::object()}}};
    rejects([&] { errors.get_user(); }, "Gateway error was accepted as empty results");
    FixtureApi model; model.set_arl(std::u8string(192, u8'a'));
    model.responses = {session(), {{"error", {{"MODEL_VALIDATION_ERROR", "sensitive response data"}}},
        {"results", json::object()}}};
    std::string diagnostic;
    try { model.gateway(u8"model.test"); }
    catch (const exception_io_data& e) { diagnostic = e.what(); }
    require(diagnostic.find("MODEL_VALIDATION_ERROR") != std::string::npos &&
        diagnostic.find("model.test") != std::string::npos &&
        diagnostic.find("sensitive response data") == std::string::npos, "Gateway error diagnostic lost context or exposed response data");
    FixtureApi playlist;
    playlist.responses = {{{"data", json::array()}}};
    require(playlist.playlist_tracks(789, 20, 40).empty() &&
        playlist.paths[0].find(L"/playlist/789/tracks") != std::wstring::npos &&
        playlist.paths[0].find(L"limit=20") != std::wstring::npos && playlist.paths[0].find(L"index=40") != std::wstring::npos,
        "Selected playlist public endpoint/pagination is wrong");
    FixtureApi renewed; renewed.set_arl(std::u8string(192, u8'a'));
    renewed.responses = {session(),
        {{"error", {{"VALID_TOKEN_REQUIRED", "expired"}}}, {"results", json::object()}}, session(),
        {{"error", json::array()}, {"results", {{"data", json::array({{{"SNG_ID", "12"}, {"SNG_TITLE", "Song"}}})}}}}};
    auto renewed_result = renewed.gateway(u8"test.method");
    require(renewed_result.contains("data") && renewed.paths.size() == 4 &&
        renewed.paths[3].find(L"api_token=fixture-checkform") != std::wstring::npos,
        "Expired playlist token was not refreshed and retried");
    FixtureApi playlists; playlists.set_arl(std::u8string(192, u8'a'));
    playlists.responses = {session(), {{"error", json::array()}, {"results", {{"TAB", {{"playlists",
        {{"data", json::array({{{"PLAYLIST_ID", "99"}, {"TITLE", "Mixes"}}})}}}}}}}}};
    auto playlist_page = playlists.favorite_playlists();
    require(playlist_page.size() == 1 && json_int(playlist_page[0], "PLAYLIST_ID") == 99 &&
        playlists.paths.size() == 2 && playlists.paths[1].find(L"method=deezer.pageProfile") != std::wstring::npos &&
        playlists.bodies[1].at("tab") == "playlists", "Profile playlist collection request failed");
    FixtureApi collections; collections.set_arl(std::u8string(192, u8'a'));
    collections.responses = {session(),
        {{"error", json::array()}, {"results", {{"TAB", {{"albums", {{"data", json::array({{{"ALB_ID", "5"}, {"ALB_TITLE", "Album"}}})}}}}}}}},
        {{"error", json::array()}, {"results", {{"TAB", {{"artists", {{"data", json::array({{{"ART_ID", "9"}, {"ART_NAME", "Artist"}}})}}}}}}}},
        {{"error", json::array()}, {"results", {{"data", json::array({{{"SNG_ID", "12"}, {"SNG_TITLE", "Flow track"}}})}}}}};
    auto albums = collections.favorite_albums();
    auto artists = collections.followed_artists();
    auto flow = collections.flow(10);
    require(albums.size() == 1 && json_int(albums[0], "ALB_ID") == 5 &&
        collections.paths[1].find(L"method=deezer.pageProfile") != std::wstring::npos && collections.bodies[1].at("tab") == "albums",
        "Favorite albums pageProfile migration failed");
    require(artists.size() == 1 && json_int(artists[0], "ART_ID") == 9 && collections.bodies[2].at("tab") == "artists",
        "Followed artists pageProfile migration failed");
    require(flow.size() == 1 && flow[0].id == 12 && collections.paths[3].find(L"method=radio.getUserRadio") != std::wstring::npos,
        "Flow radio method or track parsing failed");
    require(result_matches_profile(true, {}, {}) && result_matches_profile(true, {"account"}, {}) &&
        !result_matches_profile(false, {"other"}, {"account"}) && result_matches_profile(false, {"account"}, {"account"}),
        "Search results were coupled to the selected account");
    abort_callback_impl cancelled; cancelled.set();
    FixtureApi aborted(cancelled); aborted.set_arl(std::u8string(192, u8'a')); aborted.responses = {session()};
    rejects([&] { aborted.get_user(); }, "Cancelled request was executed");
    require(aborted.paths.empty(), "Cancellation did not prevent transport");
    FixtureApi search;
    search.responses = {{{"data", json::array({{{"id", 8}, {"title", "Search result"}}})}}};
    auto search_page = search.search_tracks(u8"A & B", 100, 200);
    require(search_page.size() == 1 && search.paths[0].find(L"index=200") != std::wstring::npos &&
        search.paths[0].find(L"A%20%26%20B") != std::wstring::npos, "Public search URL pagination/escaping failed");

    FixtureApi playback; playback.set_arl(std::u8string(192, u8'a'));
    playback.responses = {session(), {{"error", json::array()}, {"results", {{"TRACK_TOKEN", "fixture-track-token"}}}},
        json::parse(R"({"data":[{"media":[{"type":"FULL","format":"MP3_128","cipher":{"type":"NONE"},"sources":[{"url":"https://example.test/preview"}]}]}]})")};
    rejects([&] { PlaybackProvider::get().resolve({12}, playback, fb2k::noAbort); }, "MP3 fallback was accepted");
    const auto& formats = playback.bodies.back().at("media")[0].at("formats");
    require(formats.at(0).at("format") == "FLAC_24" && formats.at(1).at("format") == "FLAC",
        "Provider did not prefer Hi-Res with standard FLAC as fallback");
    FixtureApi encrypted; encrypted.set_arl(std::u8string(192, u8'a'));
    encrypted.responses = {session(), {{"error", json::array()}, {"results", {{"TRACK_TOKEN", "fixture-track-token"},
        {"SNG_ID", "12"}, {"SNG_CONTRIBUTORS", {{"composer", json::array({"Songwriter"})}}}}}},
        json::parse(R"({"data":[{"media":[{"type":"FULL","format":"FLAC","cipher":{"type":"BF_CBC_STRIPE"},"sources":[{"url":"https://example.test/encrypted"}]}]}]})")};
    const auto encrypted_stream = PlaybackProvider::get().resolve({12}, encrypted, fb2k::noAbort);
    require(encrypted_stream.format == StreamFormat::Flac && encrypted_stream.encrypted &&
        std::string(encrypted_stream.media_url) == "https://example.test/encrypted",
        "Encrypted FLAC stream was not marked for decryption");
    auto details = Cache::get().track(12);
    require(details && details->credits.at("COMPOSER") == "Songwriter" && encrypted.paths.size() == 3 &&
        json(*details).dump().find("fixture-track-token") == std::string::npos, "Playback enrichment added a request or stored a token");
    FixtureApi flac; flac.set_arl(std::u8string(192, u8'a'));
    flac.responses = {session(), {{"error", json::array()}, {"results", {{"TRACK_TOKEN", "fixture-track-token"}}}},
        json::parse(R"({"data":[{"media":[{"type":"FULL","format":"FLAC","cipher":{"type":"NONE"},"sources":[{"url":"https://example.test/full.flac"}]}]}]})")};
    require(std::string(PlaybackProvider::get().resolve({12}, flac, fb2k::noAbort).media_url) == "https://example.test/full.flac",
        "Full FLAC provider response was rejected");

    auto resolve = [](json media) {
        FixtureApi api; api.set_arl(std::u8string(192, u8'a'));
        api.responses = {session(), {{"results", {{"TRACK_TOKEN", "fixture-track-token"}}}},
            {{"data", json::array({{{"media", media}}})}}};
        return PlaybackProvider::get().resolve({12}, api, fb2k::noAbort);
    };
    const json standard = {{"type", "FULL"}, {"format", "FLAC"}, {"cipher", {{"type", "NONE"}}},
        {"sources", json::array({{{"url", "https://example.test/standard"}}})}};
    const json high = {{"media_type", "FULL"}, {"format", "FLAC_24"}, {"cipher", {{"type", "BF_CBC_STRIPE"}}},
        {"sources", json::array({{{"url", "https://example.test/high"}}})}};
    for (const auto& media : {json::array({standard, high}), json::array({high, standard}), json::array({high})}) {
        const auto selected = resolve(media);
        require(selected.format == StreamFormat::Flac24 && selected.encrypted && selected.track_id == 12 &&
            std::string(selected.media_url) == "https://example.test/high", "Usable Hi-Res stream was not preferred");
    }
    auto preview = high, missing = high, insecure = high, unknown = high;
    preview["media_type"] = "PREVIEW";
    missing.erase("sources");
    insecure["sources"][0]["url"] = "http://example.test/insecure";
    unknown["cipher"]["type"] = "UNKNOWN";
    for (const auto& invalid : {preview, missing, insecure, unknown}) {
        const auto selected = resolve(json::array({invalid, standard}));
        require(selected.format == StreamFormat::Flac && !selected.encrypted &&
            std::string(selected.media_url) == "https://example.test/standard", "Invalid Hi-Res prevented FLAC fallback");
        rejects([&] { resolve(json::array({invalid})); }, "Invalid Hi-Res was accepted");
    }
}

void gapless_tests() {
    using namespace foodeez;
    using namespace std::chrono_literals;
    GaplessBuffer buffer;
    const auto now = GaplessBuffer::Clock::now();
    auto first = buffer.begin(12, "one", now);
    require(first && !buffer.begin(12, "one", now), "Duplicate preload started");
    buffer.fail(first, now);
    require(!buffer.begin(12, "one", now + 2s), "Preload retried too early");
    auto retry = buffer.begin(12, "one", now + 3s);
    require(retry && first->job.aborter.is_aborting(), "Failed preload was not replaced");
    buffer.fail(retry, now + 3s);
    require(!buffer.begin(12, "one", now + 60s), "Preload retry limit ignored");
    auto next = buffer.begin(13, "one");
    require(next && retry->job.aborter.is_aborting(), "Queue change left stale preload active");
    auto changed = buffer.begin(13, "two");
    require(changed && next->job.aborter.is_aborting(), "Profile change did not invalidate the buffer");
    input_decoder::ptr decoder;
    GaplessBuffer::Chunks chunks;
    require(!buffer.take(13, "one", decoder, chunks, fb2k::noAbort) && !changed->requested,
        "Playback claimed another profile's preload");
    abort_callback_impl cancelled;
    cancelled.set();
    rejects([&] { buffer.take(13, "two", decoder, chunks, cancelled); }, "Preload wait ignored abort");
    require(!changed->requested, "Playback cancellation kept the buffer claimed");
    require(!buffer.take(13, "two", decoder, chunks, fb2k::noAbort, 0) && changed->job.aborter.is_aborting() &&
        !buffer.begin(13, "two"), "Timeout did not cancel the stalled preload or started another one");
    buffer.cancel();
    auto pending = buffer.begin(13, "two");
    std::jthread replace([&] {
        const auto limit = GaplessBuffer::Clock::now() + 1s;
        while (!pending->requested && GaplessBuffer::Clock::now() < limit) std::this_thread::sleep_for(1ms);
        buffer.cancel();
    });
    require(!buffer.take(13, "two", decoder, chunks, fb2k::noAbort) && pending->job.aborter.is_aborting(),
        "Cancelled preload blocked the playback thread");
    replace.join();
    auto replacement = buffer.begin(14, "two");
    buffer.fail(pending, now);
    require(!buffer.begin(14, "two", now + 10s), "Stale failure affected the new preload");
    buffer.publish(replacement, {}, {});
    require(!buffer.take(14, "two", decoder, chunks, fb2k::noAbort, 0), "Empty decoder was accepted");
}

void streaminfo_tests() {
    using namespace foodeez;
    for (auto [rate, depth] : {std::pair{44100,16}, {88200,24}, {96000,24}}) {
        FlacMetadata header{'f','L','a','C',0x80,0,0,34};
        const uint64_t samples = uint64_t(rate) * 217 + rate * 798 / 1000;
        uint64_t packed = (uint64_t(rate) << 44) | (uint64_t{1} << 41) | (uint64_t(depth - 1) << 36) | samples;
        for (int i = 25; i >= 18; --i, packed >>= 8) header[i] = uint8_t(packed);
        auto track = parse_track_json({{"id", 1}, {"DURATION", "217"}, {"FILESIZE_FLAC", "27360840"}});
        require(track.average_bitrate() == 1009 && apply_streaminfo(track, header, 27360840), "Missing STREAMINFO");
        require(track.duration_ms == 217798 && track.bitrate == 1005 && track.sample_rate == rate &&
            track.bits_per_sample == depth && !needs_quality_lookup(track, 1800000000), "Imprecise STREAMINFO values");
        file_info_impl info;
        track_to_info(track, info);
        require(info.info_get_bitrate() == 1005 && info.info_get_int("samplerate") == rate &&
            info.info_get_int("bitspersample") == depth && !info.info_get("deezer_estimated_bitrate"),
            "Playlist properties did not use STREAMINFO");
        auto invalid = header; invalid[7] = 33;
        require(!apply_streaminfo(track, invalid, 27360840), "Invalid block length accepted");
        invalid = header; invalid[21] &= 0xf0;
        std::fill(invalid.begin() + 22, invalid.begin() + 26, 0);
        require(!apply_streaminfo(track, invalid, 27360840), "Unknown sample count treated as precise timing");
        track.duration_ms = 30000;
        require(!apply_streaminfo(track, header, 27360840) && track.duration_ms == 30000,
            "Unrelated metadata overwrote track properties");
    }
}

void playlist_audio_tests(const std::filesystem::path& directory) {
    using namespace foodeez;
    constexpr int64_t now = 1800000000;
    FixtureApi playlist;
    playlist.set_arl(std::u8string(192, u8'a'));
    playlist.responses.push_back(session());
    std::vector<int64_t> ids;
    visit_playlist_rows(57, 48, [&](size_t index) { ids.push_back(index + 1); });
    require(ids.size() == 57 && ids.front() == 49 && ids.back() == 48, "Scan did not wrap to the start");
    std::vector<bool> filled(57);
    fetch_audio_batches(ids, [&](const auto& batch) {
        auto data = json::array();
        for (auto id : batch) data.push_back({{"SNG_ID", id}, {"DURATION", 200}, {"FILESIZE_FLAC", 25000000}});
        playlist.responses.push_back({{"results", {{"data", data}}}});
        for (const auto& row : playlist.catalog_audio(batch, now)) {
            file_info_impl hint;
            apply_audio_properties(row, hint);
            filled.at(row.id - 1) = hint.info_get_bitrate() == 1000;
        }
    });
    require(playlist.paths.size() == 4 && playlist.bodies.back().at("sng_ids").size() == 7 &&
        std::all_of(filled.begin(), filled.end(), [](bool value) { return value; }),
        "Bitrate was not populated for every playlist batch");
    FixtureApi api;
    api.set_arl(std::u8string(192, u8'a'));
    require(api.catalog_audio({}, now).empty() && api.paths.empty(), "Empty batch requested a session");
    const auto playlist_track = parse_track_json({{"SNG_ID", 100}, {"FILESIZE_FLAC_24", "97991191"}, {"DURATION", "247"}});
    require(playlist_track.average_bitrate() == 3174, "Incorrect Hi-Res bitrate rounding");
    const auto legacy = json{{"id", 100}, {"sample_rate", 44100}, {"bits_per_sample", 16},
        {"quality_checked_at", now}, {"available_format", "FLAC"}}.get<Track>();
    require(needs_quality_lookup(legacy, now + 1), "Existing format-only cache blocked the bitrate scan");
    require(!parse_track_json({{"FILESIZE_FLAC", "12345"}, {"DURATION", 0}}).average_bitrate(),
        "Zero duration produced a bitrate");
    require(needs_quality_lookup(playlist_track, now), "File size blocked STREAMINFO prefetch");
    api.responses = {session(), json::parse(R"({"results":{"data":[
        {"SNG_ID":"103","SAMPLE_RATE":"96000","BIT_DEPTH":24,"DURATION":100,"FILESIZE_FLAC_24":25000000},
        {"SNG_ID":"102","FILESIZE_FLAC":"66608763","FILESIZE_FLAC_24":"0","DURATION":"206"},
        {"SNG_ID":"101","FILESIZE_FLAC":"31719753","FILESIZE_FLAC_24":"96679162","DURATION":"270","TRACK_TOKEN":"private"},
        {"SNG_ID":"101","SAMPLE_RATE":1},{"SNG_ID":"999"}
    ]}})")};
    auto rows = api.catalog_audio({101,102,101,103}, now);
    require(api.paths.size() == 2 && api.paths.back().find(L"song.getListData") != std::wstring::npos &&
        api.bodies.back().at("sng_ids") == json::array({101,102,103}), "Catalog batch did not deduplicate IDs");
    require(rows.size() == 3 && rows[0].id == 103 && rows[0].sample_rate == 96000 && rows[0].bits_per_sample == 24,
        "Catalog properties were assigned by position or an unrelated ID was retained");
    require(rows[1].available_format == "FLAC" && rows[2].available_format == "FLAC_24" &&
        !rows[1].sample_rate && !rows[1].bits_per_sample && !rows[2].sample_rate && !rows[2].bits_per_sample,
        "File sizes were interpreted as exact decoder properties");
    require(!needs_quality_lookup(rows[2], now + 60) && needs_quality_lookup(rows[2], now + 7 * 86400) &&
        needs_quality_lookup(rows[0], now + 7 * 86400), "Estimated bitrate prevented a fresh metadata scan");
    file_info_impl info;
    info.meta_set("TITLE", "Existing");
    apply_audio_properties(rows[2], info);
    require(rows[1].average_bitrate() == 2587 && info.info_get_bitrate() == 2865 &&
        info.info_get_int("deezer_estimated_bitrate") && !rows[2].should_update_bitrate(info),
        "Bitrate hint did not follow the preferred edition");
    require(narrow_to_utf8(info.info_get("deezer_available_format")) == u8"FLAC_24" &&
        !info.info_get("samplerate") && !info.info_get("bitspersample") && narrow_to_utf8(info.meta_get("TITLE", 0)) == u8"Existing",
        "Availability hint changed known tags or fabricated properties");
    const auto path = directory / L"audio-cache.sqlite";
    {
        Cache db(path);
        db.put_tracks(rows);
        auto track = *db.track(101);
        require(!needs_quality_lookup(track, now + 1) && json(track).dump().find("private") == std::string::npos,
            "Catalog hint lost timestamp or retained token");
        require(!read_decoder_properties(track, info), "An incomplete decoder result was cached");
        info.info_set_int("samplerate", 88200);
        info.info_set_int("bitspersample", 24);
        info.info_remove("deezer_estimated_bitrate");
        info.info_set_bitrate(2861);
        require(read_decoder_properties(track, info) && !read_decoder_properties(track, info), "Repeated decoder update");
        require(!rows[2].should_update_bitrate(info), "Catalog estimate would replace decoder bitrate");
        db.put_tracks({track});
        db.put_tracks({parse_track_json({{"id", 101}, {"sample_rate", 44100}, {"bits_per_sample", 16}, {"FILESIZE_FLAC", 31719753}})});
    }
    Cache reopened(path);
    auto decoded = reopened.track(101);
    require(decoded && decoded->average_bitrate() == 2861 && decoded->file_size == 96679162 &&
        decoded->sample_rate == 88200 && decoded->bits_per_sample == 24 && decoded->quality_decoded &&
        decoded->available_format == "FLAC_24" && !needs_quality_lookup(*decoded, now + 30 * 86400),
        "Stale catalog response overwrote confirmed properties or cache did not persist");
}

void playback_info_tests() {
    using namespace foodeez;
    Track cached;
    cached.id = 42;
    cached.sample_rate = 44100;
    cached.bits_per_sample = 16;
    for (auto [rate, depth] : {std::pair{96000, 24}, {88200, 24}, {44100, 16}}) {
        file_info_impl decoded, info;
        decoded.info_set("codec", "FLAC");
        decoded.info_set_int("samplerate", rate);
        decoded.info_set_int("bitspersample", depth);
        decoded.set_length(2.5);
        track_to_info(cached, info, &decoded);
        require(info.info_get_int("samplerate") == rate && info.info_get_int("bitspersample") == depth &&
            info.get_length() == 2.5, "Decoder properties did not override cached track metadata");
    }
}

void artwork_download_tests() {
    using namespace std::literals;
    class ArtworkApi : public foodeez::DeezerApi {
    public:
        std::u8string body;
    protected:
        Response request(const wchar_t*, const wchar_t*, const wchar_t*, const std::u8string&,
            const std::vector<std::pair<std::u8string, std::u8string>>&, abort_callback&) override {
            return {200, std::exchange(body, {}), {}};
        }
    } api;
    constexpr auto url = u8"https://example.test/webp-served-as-jpg.jpg";
    api.body = u8"RIFF\x0c\0\0\0WAVEfmt \0\0\0\0"sv;
    rejects([&] { api.download_image(url); }, "Non-image RIFF response was accepted as artwork");

    const auto download_and_reopen = [&](const char8_t* image_url, std::string_view payload, const char* message) {
        api.body.assign(reinterpret_cast<const char8_t*>(payload.data()), payload.size());
        const std::vector<uint8_t> expected(payload.begin(), payload.end());
        require(api.download_image(image_url) == expected, message);
        require(api.download_image(image_url) == expected, "Downloaded artwork was not cached");
    };
    download_and_reopen(url, "RIFF\x1a\0\0\0WEBPVP8L\x0d\0\0\0\x2f\0\0\0\x10\x07\x10\x11\x11\x88\x88\xfe\x07\0"sv,
        "WebP from a JPEG artwork URL was rejected or modified");
    download_and_reopen(u8"https://example.test/artwork.jpg", "\xff\xd8\xff\xd9"sv, "JPEG artwork was rejected or modified");
    download_and_reopen(u8"https://example.test/artwork.png", "\x89PNG\r\n\x1a\n"sv, "PNG artwork was rejected or modified");
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        static OfflineHost host;
        g_foobar2000_api = &host;
        require(argc >= 2 && argc <= 4, "Pass an isolated test data directory and optional live-test flags");
        foodeez::Cache::initialize(argv[1]);
        crypto_tests(); parser_tests(); storage_tests(argv[1]); tree_view_tests(); api_tests();
        credit_tests(); playback_info_tests(); playlist_audio_tests(argv[1]); gapless_tests(); streaminfo_tests();
        const bool compare_headers = argc == 3 && std::wstring_view(argv[2]) == L"--compare-streaminfo";
        if (compare_headers || (argc == 3 && std::wstring_view(argv[2]) == L"--live-streaminfo")) {
            using namespace foodeez;
            DeezerApi api;
            const auto credential = std::getenv("FOODEEZ_TEST_ARL");
            require(credential && *credential, "No test session");
            api.set_arl(narrow_to_utf8(credential));
            std::map<int64_t, std::string> tokens;
            std::vector<int64_t> ids{372270931,536420982,59509421};
            std::map<int64_t, Track> expected;
            if (compare_headers) {
                for (auto& id : ids) {
                    Track row;
                    require(bool(std::cin >> id >> row.sample_rate >> row.bits_per_sample >> row.bitrate) && id > 0,
                        "Expected three track IDs and decoder properties on stdin");
                    expected.emplace(id, row);
                }
            }
            auto tracks = api.catalog_audio(ids, 0, &tokens);
            auto streams = catalog_streams(api, tokens);
            require(tracks.size() == 3 && streams.size() == 3, "Missing catalog metadata");
            for (auto& track : tracks) {
                fb2k::noAbort.sleep(0.5);
                require(fetch_streaminfo(track, streams.at(track.id), fb2k::noAbort), "Invalid FLAC metadata");
                if (compare_headers) {
                    const auto& row = expected.at(track.id);
                    require(row.sample_rate == track.sample_rate && row.bits_per_sample == track.bits_per_sample &&
                        row.bitrate == track.bitrate, "Header and decoder properties differ");
                }
                std::cout << "STREAMINFO: " << track.sample_rate << " Hz " << track.bits_per_sample
                    << " bit " << track.bitrate << " kbps " << track.duration_ms << " ms\n";
            }
        }
        artwork_download_tests();
        int panels = 0, input = 0, art = 0, filesystems = 0, preferences = 0;
        constexpr auto path = "deezer://track/42";
        constexpr auto local_path = "file://C:\\Music\\track.flac";
        constexpr auto malformed_path = "deezer://track/42.flac";
        album_art_extractor::ptr artwork_extractor;
        bool artwork_fallback_declined_empty_group = false;
        for (auto factory = service_factory_base::__internal__list; factory; factory = factory->__internal__next) {
            auto guid = factory->get_class_guid();
            if (guid == ui_element::class_guid) {
                ++panels;
                service_ptr instance;
                factory->instance_create(instance);
                ui_element::ptr element;
                require(element &= instance, "Missing panel service");
                panel_tests(element);
            }
            if (guid == contextmenu_item::class_guid) {
                service_ptr instance;
                factory->instance_create(instance);
                contextmenu_item::ptr menu;
                require((menu &= instance) && menu->get_num_items() == 5, "Missing Deezer commands");
                pfc::string8 artist, album;
                menu->get_item_name(3, artist); menu->get_item_name(4, album);
                require(artist == "Open artist in Deezer Search" && album == "Open album in Deezer Search" &&
                    menu->get_item_guid(3) != menu->get_item_guid(4), "Incorrect Search commands");
            }
            if (guid == album_art_fallback::class_guid) {
                service_ptr_t<service_base> instance;
                factory->instance_create(instance);
                album_art_fallback::ptr fallback;
                require(fallback &= instance, "Artwork fallback does not expose its service interface");
                try {
                    fallback->open(metadb_handle_list{}, pfc::list_single(album_art_ids::cover_front), fb2k::noAbort);
                } catch (const exception_album_art_not_found&) { artwork_fallback_declined_empty_group = true; }
            }
            if (guid == input_entry::class_guid) {
                ++input;
                service_ptr_t<service_base> instance;
                factory->instance_create(instance);
                input_entry::ptr entry;
                require(entry &= instance, "Deezer input does not expose its service interface");
                require(entry->is_our_path(path, "") && !entry->is_our_path(local_path, "flac") &&
                    !entry->is_our_path(malformed_path, "flac"), "Deezer input claimed a non-Deezer path or rejected a Deezer track");
            }
            if (guid == filesystem::class_guid) {
                ++filesystems;
                service_ptr_t<service_base> instance;
                factory->instance_create(instance);
                filesystem::ptr fs;
                require(fs &= instance, "Deezer filesystem does not expose its service interface");
                require(fs->is_our_path(path) && !fs->is_our_path(local_path) && !fs->is_our_path(malformed_path),
                    "Deezer filesystem claimed a non-Deezer path or rejected a Deezer track");
            }
            if (guid == album_art_extractor::class_guid) {
                ++art;
                using namespace foodeez;
                constexpr auto url = "https://example.test/fixture-art.jpg";
                Cache::get().put_tracks({parse_track_json({{"id", 42}, {"album", {{"cover", url}}}})});
                const std::vector<uint8_t> image{0xff, 0xd8, 0xff, 0xd9};
                Cache::get().put_image(url, image);
                service_ptr_t<service_base> instance;
                factory->instance_create(instance);
                require(artwork_extractor &= instance, "Artwork extractor does not expose its service interface");
                require(artwork_extractor->is_our_path(path, ""), "Artwork extractor did not claim a Deezer track");
                require(!artwork_extractor->is_our_path(local_path, "flac") && !artwork_extractor->is_our_path(malformed_path, "flac"),
                    "Deezer artwork extractor claimed a non-Deezer path");
                album_art_extractor_instance_v2::ptr artwork;
                require(artwork &= artwork_extractor->open(nullptr, path, fb2k::noAbort), "Artwork extractor does not expose image paths");
                const auto data = artwork->query(album_art_ids::cover_front, fb2k::noAbort);
                require(data->get_size() == image.size() && std::memcmp(data->get_ptr(), image.data(), image.size()) == 0,
                    "Cover did not round trip through the Deezer extractor");
                const auto paths = artwork->query_paths(album_art_ids::cover_front, fb2k::noAbort);
                require(paths->get_count() == 1 && std::string_view(paths->get_path(0)) == url, "Cover path was not reported");
            }
            if (guid == preferences_page::class_guid) ++preferences;
        }
        require(panels == 2 && input == 1 && art == 1 && filesystems == 1 && preferences == 1, "Native services were not registered");
        require(artwork_fallback_declined_empty_group, "Artwork fallback did not decline an empty track group");
        if (argc == 3 && std::wstring_view(argv[2]) == L"--live-search" ||
            argc == 4 && std::wstring_view(argv[2]) == L"--live-search") {
            foodeez::DeezerApi api;
            auto tracks = api.search_tracks(u8"Daft Punk", 2, 0);
            require(!tracks.empty() && tracks.front().id > 0 && !tracks.front().title.empty(),
                "Live public search returned no usable metadata");
            std::cout << "PASS: live public Deezer search returned " << tracks.size() << " tracks\n";
            const auto artwork = artwork_extractor->open(nullptr, tracks.front().path, fb2k::noAbort);
            const auto cover = artwork->query(album_art_ids::cover_front, fb2k::noAbort);
            require(cover->get_size() > 4, "Live Deezer extractor returned no cover image");
            std::cout << "PASS: Deezer artwork extractor downloaded a live cover\n";
            using SearchType = foodeez::DeezerApi::SearchType;
            auto artists = api.search_catalog(SearchType::Artist, u8"Daft Punk", 2, 0);
            require(!artists.empty() && foodeez::json_int(artists.front(), "id") > 0, "Live artist search returned no usable artists");
            const auto artist = foodeez::json_int(artists.front(), "id");
            require(!api.artist_top_tracks(artist, 2).empty() && !api.artist_releases(artist, 2, 0).empty(),
                "Live artist did not return tracks and releases");
            require(!api.search_catalog(SearchType::Album, u8"Daft Punk", 2, 0).empty() &&
                !api.search_catalog(SearchType::Playlist, u8"Daft Punk", 2, 0).empty(), "Live album or playlist search returned no results");
        }
        const bool liveAccount = argc == 3 && std::wstring_view(argv[2]) == L"--live-account" ||
            argc == 4 && std::wstring_view(argv[3]) == L"--live-account";
        if (liveAccount) {
            const char* credential = std::getenv("FOODEEZ_TEST_ARL");
            require(credential && *credential, "Authenticated test fixture was not supplied");
            foodeez::DeezerApi api;
            api.set_arl(foodeez::narrow_to_utf8(credential));
            auto user = api.get_user();
            require(foodeez::json_int(user, "USER_ID") > 0, "Live session returned no user");
            auto favoriteTracks = api.favorite_tracks(10, 0);
            require(!favoriteTracks.empty(), "Live favorite tracks returned no usable tracks");
            require(std::any_of(favoriteTracks.begin(), favoriteTracks.end(), [](const auto& track) { return track.added_at > 0; }),
                "Live favorites returned no usable membership timestamps");
            auto playlists = api.favorite_playlists(10, 0);
            require(!playlists.empty(), "Live playlist collection returned no playlists");
            auto playlist_id = foodeez::json_int(playlists.front(), "PLAYLIST_ID",
                foodeez::json_int(playlists.front(), "id"));
            require(playlist_id > 0, "Live playlist returned no usable identifier");
            auto tracks = api.playlist_tracks(playlist_id, 10, 0);
            require(!tracks.empty() && tracks.front().id > 0, "Live playlist returned no usable tracks");
            auto albums = api.favorite_albums(10, 0);
            require(!albums.empty(), "Live favorite albums returned no albums");
            auto artists = api.followed_artists(10, 0);
            require(!artists.empty(), "Live followed artists returned no artists");
            auto flow = api.flow(10);
            require(!flow.empty() && flow.front().id > 0, "Live Flow returned no usable tracks");
            std::cout << "PASS: live account returned " << playlists.size() << " playlists, " << albums.size() <<
                " albums, " << artists.size() << " artists, " << tracks.size() << " playlist tracks, and " <<
                flow.size() << " Flow tracks\n";
        }
        const bool livePlayback = argc == 3 && std::wstring_view(argv[2]) == L"--live-playback";
        if (livePlayback) {
            const char* credential = std::getenv("FOODEEZ_TEST_ARL");
            require(credential && *credential, "Authenticated playback fixture was not supplied");
            constexpr int64_t trackId = 350010351;
            foodeez::DeezerApi api;
            api.set_arl(foodeez::narrow_to_utf8(credential));
            const auto stream = foodeez::PlaybackProvider::get().resolve({trackId}, api, fb2k::noAbort);
            // Use the component's media reader; only the host decoder is unavailable here.
            auto media = foodeez::open_deezer_flac(stream, fb2k::noAbort);
            unsigned char marker[4]{};
            media->read_object(marker, sizeof(marker), fb2k::noAbort);
            require(std::memcmp(marker, "fLaC", sizeof(marker)) == 0,
                "Live playback stream did not decode to a FLAC signature");
            media->seek(4, fb2k::noAbort);
            unsigned char header[4]{};
            media->read_object(header, sizeof(header), fb2k::noAbort);
            require((header[0] & 0x7f) == 0 && (header[1] << 16 | header[2] << 8 | header[3]) == 34,
                "Live playback stream has no FLAC STREAMINFO block");
            unsigned char streaminfo[34]{};
            media->read_object(streaminfo, sizeof(streaminfo), fb2k::noAbort);
            auto bits = [&streaminfo](unsigned at, unsigned count) {
                uint64_t value = 0;
                for (unsigned bit = at; bit < at + count; ++bit)
                    value = (value << 1) | ((streaminfo[bit / 8] >> (7 - bit % 8)) & 1);
                return value;
            };
            const unsigned rate = unsigned(bits(80, 20));
            const unsigned channels = unsigned(bits(100, 3)) + 1;
            const unsigned depth = unsigned(bits(103, 5)) + 1;
            const uint64_t samples = bits(108, 36);
            require(rate >= 8000 && rate <= 192000 && channels >= 1 && channels <= 8 && depth >= 4 && depth <= 32 &&
                    samples > 0, "Live playback FLAC STREAMINFO is not a decodable audio stream");
            const auto media_size = media->get_size(fb2k::noAbort);
            require(media_size != filesize_invalid && media_size > 2 * 1024 * 1024, "Live playback returned no usable length");
            std::vector<uint8_t> prefix(300 * 1024);
            media->reopen(fb2k::noAbort);
            media->read_object(prefix.data(), prefix.size(), fb2k::noAbort);
            std::array<uint8_t, 4096> crossing{};
            constexpr t_filesize boundary = 256 * 1024 - 104;
            media->seek(media_size - 31, fb2k::noAbort);
            require(media->read(crossing.data(), crossing.size(), fb2k::noAbort) == 31 &&
                media->read(crossing.data(), 1, fb2k::noAbort) == 0, "Live playback did not seek or stop at EOF");
            media->seek(boundary, fb2k::noAbort);
            media->read_object(crossing.data(), crossing.size(), fb2k::noAbort);
            require(std::equal(crossing.begin(), crossing.end(), prefix.begin() + boundary),
                "Live playback changed bytes across a chunk boundary after seeking");
            std::cout << "PASS: track 350010351 resolved and decrypted to FLAC (" <<
                (stream.encrypted ? "encrypted/decrypted" : "clear") << ", " << rate << " Hz, " <<
                channels << " ch, " << depth << " bit, " << samples << " samples)\n";
        }
        std::cout << "PASS: " << assertions << " assertions (metadata, gateway/session, cancellation, DPAPI, SQLite, provider, registrations)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n"; return 1;
    }
}
