#include "foodeez.h"

#include <Windows.h>
#include <Shlwapi.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

namespace foodeez {

std::u8string narrow_to_utf8(const char* text) {
    return text ? reinterpret_cast<const char8_t*>(text) : std::u8string{};
}

pfc::string8 make_track_path(int64_t id) {
    pfc::string_formatter out;
    out << "deezer://track/" << pfc::format_int(id);
    return out;
}

pfc::string8 make_cover_path(int64_t album_id) {
    pfc::string_formatter out;
    out << "deezer-cover://" << pfc::format_int(album_id);
    return out;
}

std::wstring wide_from_utf8(std::u8string_view text) {
    if (text.empty()) return {};
    const char* begin = reinterpret_cast<const char*>(text.data());
    const int count = MultiByteToWideChar(CP_UTF8, 0, begin, static_cast<int>(text.size()), nullptr, 0);
    std::wstring out;
    if (count <= 0) return out;
    out.resize(count);
    MultiByteToWideChar(CP_UTF8, 0, begin, static_cast<int>(text.size()), out.data(), count);
    return out;
}

std::u8string utf8_from_wide(std::wstring_view text) {
    if (text.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::u8string out;
    if (count <= 0) return out;
    out.resize(count);
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), reinterpret_cast<char*>(out.data()), count, nullptr, nullptr);
    return out;
}


std::u8string utf8_from_int64(int64_t value) {
    return utf8_from_wide(std::to_wstring(value));
}

std::u8string utf8_from_int32(int32_t value) {
    return utf8_from_wide(std::to_wstring(value));
}

std::u8string url_encode(std::u8string_view value) {
    std::u8string out;
    const char* hex = "0123456789ABCDEF";
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char8_t>(c));
        } else {
            out.push_back(u8'%');
            out.push_back(static_cast<char8_t>(hex[c >> 4]));
            out.push_back(static_cast<char8_t>(hex[c & 15]));
        }
    }
    return out;
}

std::u8string json_text(const json& value, std::string_view name) {
    if (!value.contains(name) || !value.at(name).is_string()) return {};
    const auto& text = value.at(name).get_ref<const std::string&>();
    return {reinterpret_cast<const char8_t*>(text.data()), text.size()};
}

int64_t json_int(const json& value, std::string_view name, int64_t fallback) {
    if (!value.contains(name)) return fallback;
    const auto& item = value.at(name);
    if (item.is_number_unsigned()) {
        auto number = item.get<uint64_t>();
        return number <= INT64_MAX ? static_cast<int64_t>(number) : fallback;
    }
    if (item.is_number_integer()) return item.get<int64_t>();
    if (item.is_string()) {
        const auto& text = item.get_ref<const std::string&>();
        int64_t number = 0;
        auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
        if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()) return number;
    }
    return fallback;
}

std::u8string cover_url(const json& album) {
    for (const char* key : {"cover_xl", "cover_big", "cover_medium", "cover", "cover_small"}) {
        auto url = json_text(album, key);
        if (url.starts_with(u8"https://")) return url;
    }
    return {};
}

static int64_t track_added_at(const json& value) {
    return json_int(value, "DATE_ADD", json_int(value, "time_add", json_int(value, "TIME_ADD")));
}

namespace {
struct Names {
    std::vector<std::u8string> values;
    void add(std::u8string name) {
        if (!name.empty() && std::find(values.begin(), values.end(), name) == values.end())
            values.push_back(std::move(name));
    }
    void read(const json& value, const char* key, bool artists_only = false, bool include_guests = true) {
        auto it = value.find(key);
        if (it == value.end()) return;
        if (it->is_string()) { add(json_text(value, key)); return; }
        if (it->is_object()) {
            auto name = json_text(*it, "name");
            add(name.empty() ? json_text(*it, "ART_NAME") : name);
            return;
        }
        if (!it->is_array()) return;
        for (const auto& entry : *it) {
            if (entry.is_string()) { add(narrow_to_utf8(entry.get_ref<const std::string&>().c_str())); continue; }
            auto role = json_text(entry, "role");
            if (artists_only && !role.empty() && role != u8"Main" &&
                !(include_guests && (role == u8"Featured" || role == u8"Featuring"))) continue;
            auto name = json_text(entry, "name");
            add(name.empty() ? json_text(entry, "ART_NAME") : name);
        }
    }
    std::u8string joined() const {
        std::u8string result;
        for (const auto& name : values) {
            if (!result.empty()) result += u8", ";
            result += name;
        }
        return result;
    }
};

std::u8string release_date(const json& value) {
    for (auto key : {"release_date", "PHYSICAL_RELEASE_DATE", "DIGITAL_RELEASE_DATE", "RELEASE_DATE", "ALB_RELEASE_DATE", "YEAR"}) {
        auto date = json_text(value, key);
        if (date.empty() && json_int(value, key) > 0) date = utf8_from_int64(json_int(value, key));
        if ((date.size() == 4 || (date.size() > 4 && date[4] == u8'-')) &&
            !date.starts_with(u8"0000") && date.find_first_not_of(u8"0123456789") >= 4)
            return date.substr(4, 3) == u8"-00" ? date.substr(0, 4) : date;
    }
    return {};
}

void add_tag(Track& track, const char* key, const std::u8string& value) {
    if (!value.empty()) track.credits.try_emplace(key, bytes(value));
}
}

void apply_album_metadata(Track& track, const json& album) {
    if (track.album.empty()) track.album = json_text(album, "title");
    if (track.cover_url.empty()) track.cover_url = cover_url(album);
    if (track.release_date.empty()) track.release_date = release_date(album);
    Names names;
    names.read(album, "artist");
    names.read(album, "contributors", true, false);
    if (!names.values.empty()) track.album_artist = names.joined();
    add_tag(track, "LABEL", json_text(album, "label"));
    add_tag(track, "BARCODE", json_text(album, "upc"));
    add_tag(track, "RELEASETYPE", json_text(album, "record_type"));
    auto total = json_int(album, "nb_tracks");
    if (total > 0) add_tag(track, "TOTALTRACKS", utf8_from_int64(total));
    if (album.contains("genres")) {
        Names genres;
        genres.read(album.at("genres"), "data");
        add_tag(track, "GENRE", genres.joined());
    }
}

Track parse_track_json(const json& value, std::u8string view_key, int32_t position, int64_t added_at) {
    Track out;
    out.id = json_int(value, "id");
    if (!out.id) out.id = json_int(value, "SNG_ID");
    out.title = json_text(value, "title");
    if (out.title.empty()) {
        out.title = json_text(value, "SNG_TITLE");
        auto version = json_text(value, "VERSION");
        if (!version.empty()) out.title += u8" " + version;
    }
    if (value.contains("artist")) {
        out.artist_id = json_int(value.at("artist"), "id");
        out.artist = json_text(value.at("artist"), "name");
        out.artist_picture = json_text(value.at("artist"), "picture_big");
    }
    if (value.contains("album")) {
        const auto& album = value.at("album");
        out.album_id = json_int(album, "id");
        apply_album_metadata(out, album);
    }
    if (out.artist.empty()) out.artist = json_text(value, "ART_NAME");
    if (!out.artist_id) out.artist_id = json_int(value, "ART_ID");
    if (!out.album_id) out.album_id = json_int(value, "ALB_ID");
    if (out.album.empty()) out.album = json_text(value, "ALB_TITLE");
    if (out.album_artist.empty()) {
        Names album_artists;
        album_artists.read(value, "ALB_ARTIST");
        album_artists.read(value, "ALB_ART_NAME");
        album_artists.read(value, "ALB_ARTISTS", true, false);
        album_artists.read(value, "album_artist");
        out.album_artist = album_artists.joined();
    }
    if (out.cover_url.empty()) {
        auto picture = json_text(value, "ALB_PICTURE");
        if (!picture.empty()) out.cover_url = u8"https://e-cdns-images.dzcdn.net/images/cover/" + picture + u8"/1000x1000-000000-80-0-0.jpg";
    }
    if (out.release_date.empty()) out.release_date = release_date(value);
    Names artists;
    artists.add(out.artist);
    artists.read(value, "ARTISTS", true);
    artists.read(value, "contributors", true);
    const auto roles = value.find("SNG_CONTRIBUTORS");
    if (roles != value.end()) {
        artists.read(*roles, "main_artist");
        artists.read(*roles, "featured_artist");
    }
    if (out.artist.empty() && !artists.values.empty()) out.artist = artists.values.front();
    if (artists.values.size() > 1) out.artists = artists.joined();
    for (auto [role, tag] : {std::pair{"composer", "COMPOSER"}, {"author", "LYRICIST"},
            {"producer", "PRODUCER"}, {"remixer", "REMIXED BY"}, {"arranger", "ARRANGER"}}) {
        Names names;
        names.read(value, role);
        names.read(value, tag);
        if (roles != value.end()) {
            names.read(*roles, role);
            if (std::string_view(role) == "author") names.read(*roles, "lyricist");
        }
        if (value.contains("contributors") && value.at("contributors").is_array())
            for (const auto& entry : value.at("contributors"))
                if (_stricmp(bytes(json_text(entry, "role")).c_str(), role) == 0) names.add(json_text(entry, "name"));
        add_tag(out, tag, names.joined());
    }
    add_tag(out, "LABEL", json_text(value, "LABEL_NAME"));
    add_tag(out, "COPYRIGHT", json_text(value, "COPYRIGHT"));
    if (auto bpm = value.find("bpm"); bpm != value.end() && bpm->is_number() && bpm->get<double>() > 0)
        out.credits["BPM"] = bpm->dump();
    out.isrc = json_text(value, "isrc");
    if (out.isrc.empty()) out.isrc = json_text(value, "ISRC");
    const auto duration = json_int(value, "duration", json_int(value, "DURATION"));
    out.duration_ms = duration > 0 && duration <= INT64_MAX / 1000 ? duration * 1000 : 0;
    out.track_no = static_cast<int32_t>(json_int(value, "track_position", json_int(value, "TRACK_NUMBER")));
    out.disc_number = json_int(value, "disk_number", json_int(value, "DISK_NUMBER"));
    if (value.contains("gain") && value.at("gain").is_number()) out.gain = value.at("gain").get<double>();
    out.added_at = added_at > 0 ? added_at : track_added_at(value);
    if (out.id) out.path = make_track_path(out.id);
    out.view_key = std::move(view_key);
    out.position = position;
    return out;
}

const json* track_rows(const json& value) {
    for (const auto* key : {"results", "SONGS", "tracks", "data"}) {
        if (value.contains(key)) if (auto rows = track_rows(value.at(key))) return rows;
    }
    return value.is_array() ? &value : nullptr;
}

TrackList tracks_from_payload(const json& value) {
    TrackList result;
    int32_t position = 0;
    auto append = [&](const json& item) {
        const json& raw = item.contains("track") ? item.at("track") : item;
        Track track = parse_track_json(raw, {}, position++, track_added_at(item));
        if (track.id) result.push_back(std::move(track));
    };
    if (auto rows = track_rows(value)) for (const auto& item : *rows) append(item);
    return result;
}

std::string bytes(std::u8string_view text) {
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

int64_t track_id_from_path(const char* path) {
    if (!path) return 0;
    std::string_view text(path), prefix(kTrackScheme);
    if (!text.starts_with(prefix)) return 0;
    text.remove_prefix(prefix.size());
    int64_t id = 0;
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), id);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && id > 0 ? id : 0;
}

void track_to_info(const Track& track, file_info& info, const file_info* decoded) {
    info.reset();
    auto meta = [&](const char* key, const std::u8string& value) {
        if (!value.empty()) info.meta_set(key, bytes(value).c_str());
    };
    meta("TITLE", track.title); meta("ARTIST", track.display_artist()); meta("ALBUM", track.album);
    // Keep the fallback out of the cache so later album credits can replace it.
    meta("ALBUM ARTIST", track.album_artist.empty() ? track.artist : track.album_artist);
    meta("DATE", track.release_date); meta("ISRC", track.isrc);
    if (track.release_date.size() >= 4) meta("YEAR", track.release_date.substr(0, 4));
    for (const auto& [key, value] : track.credits) info.meta_set(key.c_str(), value.c_str());
    info.meta_set("DEEZER_TRACK_ID", std::to_string(track.id).c_str());
    if (track.album_id) info.meta_set("DEEZER_ALBUM_ID", std::to_string(track.album_id).c_str());
    if (track.artist_id) info.meta_set("DEEZER_ARTIST_ID", std::to_string(track.artist_id).c_str());
    if (track.track_no > 0) info.meta_set("TRACKNUMBER", std::to_string(track.track_no).c_str());
    if (track.disc_number > 0) info.meta_set("DISCNUMBER", std::to_string(track.disc_number).c_str());
    info.set_length(track.duration_ms / 1000.0);
    // Public metadata does not establish the delivered audio format.
    if (track.sample_rate > 0) info.info_set_int("samplerate", track.sample_rate);
    if (track.bits_per_sample > 0) info.info_set_int("bitspersample", track.bits_per_sample);
    if (track.bitrate > 0) info.info_set_bitrate(track.bitrate);
    if (decoded) {
        if (decoded->get_length() > 0) info.set_length(decoded->get_length());
        for (t_size i = 0; i < decoded->info_get_count(); ++i)
            info.info_set(decoded->info_enum_name(i), decoded->info_enum_value(i));
    }
    if (track.gain != replaygain_info::gain_invalid && std::isfinite(track.gain)) {
        replaygain_info rg; rg.m_track_gain = static_cast<float>(track.gain); info.set_replaygain(rg);
    }
}

void to_json(json& value, const Track& t) {
    value = {{"id", t.id}, {"album_id", t.album_id}, {"artist_id", t.artist_id},
        {"title", bytes(t.title)}, {"artist", bytes(t.artist)}, {"album", bytes(t.album)},
        {"artists", bytes(t.artists)}, {"credits", t.credits},
        {"album_artist", bytes(t.album_artist)}, {"cover_url", bytes(t.cover_url)},
        {"artist_picture", bytes(t.artist_picture)}, {"release_date", bytes(t.release_date)},
        {"isrc", bytes(t.isrc)}, {"duration_ms", t.duration_ms}, {"track_no", t.track_no},
        {"disc_number", t.disc_number}, {"bitrate", t.bitrate}, {"sample_rate", t.sample_rate},
        {"bits_per_sample", t.bits_per_sample}, {"file_size", t.file_size}, {"gain", t.gain},
        {"added_at", t.added_at}};
}

void from_json(const json& value, Track& t) {
    t = {};
    t.id = json_int(value, "id"); t.album_id = json_int(value, "album_id"); t.artist_id = json_int(value, "artist_id");
    t.title = json_text(value, "title"); t.artist = json_text(value, "artist"); t.album = json_text(value, "album");
    t.artists = json_text(value, "artists");
    if (value.contains("credits")) value.at("credits").get_to(t.credits);
    t.album_artist = json_text(value, "album_artist"); t.cover_url = json_text(value, "cover_url");
    t.artist_picture = json_text(value, "artist_picture"); t.release_date = json_text(value, "release_date");
    t.isrc = json_text(value, "isrc"); t.duration_ms = json_int(value, "duration_ms");
    t.track_no = static_cast<int32_t>(json_int(value, "track_no")); t.disc_number = json_int(value, "disc_number");
    t.bitrate = static_cast<int32_t>(json_int(value, "bitrate")); t.sample_rate = static_cast<int32_t>(json_int(value, "sample_rate"));
    t.bits_per_sample = static_cast<int32_t>(json_int(value, "bits_per_sample")); t.file_size = json_int(value, "file_size");
    t.added_at = json_int(value, "added_at"); t.gain = value.value("gain", static_cast<double>(replaygain_info::gain_invalid));
    if (t.id > 0) t.path = make_track_path(t.id);
}

} // namespace foodeez
