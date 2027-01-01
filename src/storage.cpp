#include "storage.h"
#include <Windows.h>
#include <wincrypt.h>
#include <fstream>
#include <iterator>

namespace foodeez {
namespace {
std::unique_ptr<Cache> cache;
std::filesystem::path cache_path;
std::mutex cache_mutex;

class Statement {
public:
    Statement(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &value, nullptr) != SQLITE_OK)
            throw exception_io_data("Cannot prepare metadata cache query");
    }
    ~Statement() { sqlite3_finalize(value); }
    void text(int index, const std::string& text) {
        if (sqlite3_bind_text(value, index, text.c_str(), static_cast<int>(text.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            throw exception_io_data("Cannot bind metadata cache query");
    }
    void done() {
        if (sqlite3_step(value) != SQLITE_DONE) throw exception_io_data("Cannot update metadata cache");
    }
    json document(int column) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(value, column));
        return json::parse(text, text + sqlite3_column_bytes(value, column));
    }
    sqlite3_stmt* value = nullptr;
};

std::vector<uint8_t> protect(const std::string& text) {
    DATA_BLOB in{static_cast<DWORD>(text.size()), reinterpret_cast<BYTE*>(const_cast<char*>(text.data()))}, out{};
    if (!CryptProtectData(&in, L"Foodeez profiles", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        throw exception_io_data("Windows could not protect the Deezer session");
    std::unique_ptr<void, decltype(&LocalFree)> release(out.pbData, LocalFree);
    return {out.pbData, out.pbData + out.cbData};
}
}

Sessions& Sessions::get() { static Sessions instance; return instance; }

void Sessions::initialize(const std::filesystem::path& directory) {
    std::lock_guard lock(mutex_);
    std::filesystem::create_directories(directory);
    path_ = directory / L"sessions.dpapi";
    session_ = {};
    if (!std::filesystem::exists(path_)) return;
    if (std::filesystem::file_size(path_) > 1024 * 1024) throw exception_io_data("Invalid session storage size");
    std::ifstream stream(path_, std::ios::binary);
    if (!stream) throw exception_io_data("Cannot read saved Deezer sessions");
    std::vector<uint8_t> encrypted((std::istreambuf_iterator<char>(stream)), {});
    stream.close();
    DATA_BLOB in{static_cast<DWORD>(encrypted.size()), encrypted.data()}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        throw exception_io_data("Saved Deezer sessions cannot be decrypted for this Windows user");
    std::unique_ptr<void, decltype(&LocalFree)> release(out.pbData, LocalFree);
    struct Wipe { DATA_BLOB& data; ~Wipe() { SecureZeroMemory(data.pbData, data.cbData); } } wipe{out};
    auto document = json::parse(out.pbData, out.pbData + out.cbData);
    if (document.contains("arl")) {
        session_ = {document.value("key", ""), {}, json_text(document, "arl")};
    } else if (document.contains("profiles")) {
        const auto selected = document.value("selected", "");
        for (const auto& item : document.at("profiles")) {
            if (item.value("key", "") == selected) {
                session_ = {selected, {}, json_text(item, "arl")};
                break;
            }
        }
    }
    // Rewrite legacy storage so only the selected credential remains on disk.
    if (document.contains("profiles")) persist(session_);
    ++revision_;
}

Profile Sessions::selected() const {
    std::lock_guard lock(mutex_);
    return session_;
}
uint64_t Sessions::revision() const { std::lock_guard lock(mutex_); return revision_; }

void Sessions::save(std::u8string arl) {
    std::lock_guard lock(mutex_);
    if (!arl.empty() && (arl.size() < 16 || arl.size() > 1024 ||
        arl.find_first_not_of(u8"0123456789abcdefABCDEF") != std::u8string::npos))
        throw exception_io_data("ARL must contain the hexadecimal session value");
    Profile next{arl.empty() ? "" : arl == session_.arl ? session_.key : new_profile_key(), {}, std::move(arl)};
    persist(next);
    session_ = std::move(next); ++revision_;
}

void Sessions::persist(const Profile& profile) {
    json document{{"key", profile.key}, {"arl", bytes(profile.arl)}};
    auto data = protect(document.dump());
    auto temporary = path_; temporary += L".tmp";
    HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw exception_io_data("Cannot save Deezer sessions");
    DWORD written = 0;
    bool ok = WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
        written == data.size() && FlushFileBuffers(handle);
    CloseHandle(handle);
    if (!ok || !MoveFileExW(temporary.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        throw exception_io_data("Cannot commit Deezer sessions");
    }
}

std::string new_profile_key() {
    GUID id{};
    if (FAILED(CoCreateGuid(&id))) throw exception_io_data("Cannot create profile identifier");
    wchar_t text[40]{};
    StringFromGUID2(id, text, 40);
    return bytes(utf8_from_wide(text));
}

Cache::Cache(const std::filesystem::path& path) {
    if (sqlite3_open16(path.c_str(), &db_) != SQLITE_OK) {
        sqlite3_close(db_); db_ = nullptr;
        throw exception_io_data("Cannot open Foodeez metadata cache");
    }
    try {
        sqlite3_busy_timeout(db_, 5000);
        exec("PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;");
        exec("CREATE TABLE IF NOT EXISTS tracks(id INTEGER PRIMARY KEY, payload TEXT NOT NULL);"
             "CREATE TABLE IF NOT EXISTS documents(key TEXT PRIMARY KEY, payload TEXT NOT NULL);"
             "CREATE TABLE IF NOT EXISTS images(url TEXT PRIMARY KEY, data BLOB NOT NULL);");
    } catch (...) { sqlite3_close(db_); db_ = nullptr; throw; }
}
Cache::~Cache() { sqlite3_close(db_); }
void Cache::initialize(const std::filesystem::path& directory) {
    std::lock_guard lock(cache_mutex);
    std::filesystem::create_directories(directory);
    cache_path = directory / L"metadata.sqlite";
}
Cache& Cache::get() {
    std::lock_guard lock(cache_mutex);
    if (cache_path.empty()) throw exception_io_data("Foodeez storage is unavailable");
    if (!cache) cache = std::make_unique<Cache>(cache_path);
    return *cache;
}
void Cache::shutdown() { std::lock_guard lock(cache_mutex); cache.reset(); }
void Cache::exec(const char* sql) {
    if (sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) != SQLITE_OK) throw exception_io_data("Metadata cache operation failed");
}
std::optional<Track> Cache::track(int64_t id) {
    std::lock_guard lock(mutex_);
    Statement query(db_, "SELECT payload FROM tracks WHERE id=?");
    sqlite3_bind_int64(query.value, 1, id);
    int rc = sqlite3_step(query.value);
    if (rc == SQLITE_DONE) return {};
    if (rc != SQLITE_ROW) throw exception_io_data("Cannot read track cache");
    auto payload = query.document(0);
    auto item = payload.get<Track>();
    // Older cache entries did not distinguish an album date from a song date.
    if (item.album_id > 0 && !payload.contains("has_album_date")) {
        if (auto album = get_json("album/" + std::to_string(item.album_id))) apply_album_metadata(item, *album);
    }
    return item;
}
void Cache::put_tracks_locked(const TrackList& tracks) {
    Statement insert(db_, "INSERT INTO tracks(id,payload) VALUES(?,?) ON CONFLICT(id) DO UPDATE SET payload=excluded.payload");
    std::map<int64_t, std::optional<json>> albums;
    for (auto item : tracks) {
        if (item.id <= 0) continue;
        if (auto old = track(item.id)) {
            if (item.title.empty()) item.title = old->title;
            if (item.artist.empty()) item.artist = old->artist;
            if (!item.artist_id) item.artist_id = old->artist_id;
            if (item.artists.empty() && item.artist_id == old->artist_id) item.artists = old->artists;
            item.credits.insert(old->credits.begin(), old->credits.end());
            if (!item.disc_number) item.disc_number = old->disc_number;
            if (!item.added_at) item.added_at = old->added_at;
            if (item.album.empty()) item.album = old->album;
            if (!item.album_id) item.album_id = old->album_id;
            if (item.album_artist.empty()) item.album_artist = old->album_artist;
            // A song refresh during playback must not replace the displayed release.
            if (!item.has_album_date && item.album_id == old->album_id && !old->release_date.empty()) {
                item.release_date = old->release_date;
                item.has_album_date = old->has_album_date;
            }
            if (item.isrc.empty()) item.isrc = old->isrc;
            if (item.cover_url.empty()) item.cover_url = old->cover_url;
            if (item.artist_picture.empty()) item.artist_picture = old->artist_picture;
            if (!item.track_no) item.track_no = old->track_no;
            if (!item.duration_ms) item.duration_ms = old->duration_ms;
            // Sparse playlist rows can omit the Hi-Res edition. Keep the matching size and format together.
            if (!item.file_size || (!item.quality_checked_at && old->available_format == "FLAC_24" && old->file_size &&
                item.available_format != "FLAC_24")) {
                item.file_size = old->file_size;
                item.available_format = old->available_format;
            }
            if (old->quality_decoded && !item.quality_decoded) {
                item.sample_rate = old->sample_rate;
                item.bits_per_sample = old->bits_per_sample;
                if (old->bitrate) item.bitrate = old->bitrate;
                item.quality_decoded = true;
            }
            if (old->bitrate && !item.bitrate) {
                if (old->duration_ms) item.duration_ms = old->duration_ms;
                if (old->sample_rate) item.sample_rate = old->sample_rate;
                if (old->bits_per_sample) item.bits_per_sample = old->bits_per_sample;
            }
            if (!item.sample_rate) item.sample_rate = old->sample_rate;
            if (!item.bits_per_sample) item.bits_per_sample = old->bits_per_sample;
            if (item.available_format.empty()) item.available_format = old->available_format;
            if (!item.quality_checked_at) item.quality_checked_at = old->quality_checked_at;
            if (!item.bitrate) item.bitrate = old->bitrate;
            if (item.gain == replaygain_info::gain_invalid) item.gain = old->gain;
        }
        if (item.album_id > 0 && (item.album_artist.empty() || !item.has_album_date || !item.credits.contains("GENRE"))) {
            auto [album, inserted] = albums.try_emplace(item.album_id);
            if (inserted) album->second = get_json("album/" + std::to_string(item.album_id));
            if (album->second) apply_album_metadata(item, *album->second);
        }
        sqlite3_reset(insert.value); sqlite3_clear_bindings(insert.value);
        sqlite3_bind_int64(insert.value, 1, item.id);
        insert.text(2, json(item).dump()); insert.done();
    }
}
void Cache::put_tracks(const TrackList& tracks) {
    std::lock_guard lock(mutex_);
    exec("BEGIN IMMEDIATE");
    try { put_tracks_locked(tracks); exec("COMMIT"); }
    catch (...) { sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); throw; }
}
void Cache::put_view(const std::string& scope, const std::string& key, const TrackList& tracks) {
    std::lock_guard lock(mutex_);
    exec("BEGIN IMMEDIATE");
    try {
        put_tracks_locked(tracks);
        json ids = json::array();
        for (const auto& t : tracks) ids.push_back(t.id);
        put_json("view/" + scope + "/" + key, ids);
        exec("COMMIT");
    } catch (...) { sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); throw; }
}
std::optional<TrackList> Cache::view(const std::string& scope, const std::string& key) {
    std::lock_guard lock(mutex_);
    auto ids = get_json("view/" + scope + "/" + key);
    if (!ids) return {};
    TrackList tracks;
    for (const auto& id : *ids) if (auto t = track(id.get<int64_t>())) tracks.push_back(std::move(*t));
    return tracks;
}
void Cache::put_json(const std::string& key, const json& value) {
    std::lock_guard lock(mutex_);
    Statement insert(db_, "INSERT INTO documents(key,payload) VALUES(?,?) ON CONFLICT(key) DO UPDATE SET payload=excluded.payload");
    insert.text(1, key); insert.text(2, value.dump()); insert.done();
}
std::optional<json> Cache::get_json(const std::string& key) {
    std::lock_guard lock(mutex_);
    Statement query(db_, "SELECT payload FROM documents WHERE key=?");
    query.text(1, key);
    int rc = sqlite3_step(query.value);
    if (rc == SQLITE_DONE) return {};
    if (rc != SQLITE_ROW) throw exception_io_data("Cannot read collection cache");
    return query.document(0);
}
void Cache::put_image(const std::string& url, const std::vector<uint8_t>& data) {
    if (data.empty() || data.size() > 16 * 1024 * 1024) return;
    std::lock_guard lock(mutex_);
    Statement insert(db_, "INSERT INTO images(url,data) VALUES(?,?) ON CONFLICT(url) DO UPDATE SET data=excluded.data");
    insert.text(1, url);
    if (sqlite3_bind_blob(insert.value, 2, data.data(), static_cast<int>(data.size()), SQLITE_TRANSIENT) != SQLITE_OK)
        throw exception_io_data("Cannot cache artwork");
    insert.done();
}
std::vector<uint8_t> Cache::image(const std::string& url) {
    std::lock_guard lock(mutex_);
    Statement query(db_, "SELECT data FROM images WHERE url=?"); query.text(1, url);
    int rc = sqlite3_step(query.value);
    if (rc == SQLITE_DONE) return {};
    if (rc != SQLITE_ROW) throw exception_io_data("Cannot read artwork cache");
    const auto* begin = static_cast<const uint8_t*>(sqlite3_column_blob(query.value, 0));
    int size = sqlite3_column_bytes(query.value, 0);
    return size > 0 ? std::vector<uint8_t>(begin, begin + size) : std::vector<uint8_t>{};
}

} // namespace foodeez
