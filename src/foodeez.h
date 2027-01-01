#pragma once

#include <SDK/foobar2000.h>
#include <SDK/playlist.h>
#include <SDK/ui.h>
#include <SDK/ui_element.h>
#include <SDK/album_art.h>
#include <SDK/input.h>
#include <SDK/initquit.h>
#include <SDK/menu.h>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace foodeez {

using json = nlohmann::json;

constexpr const char* kComponentName = "Foodeez";
constexpr const char* kTrackScheme = "deezer://track/";
constexpr const char* kCoverScheme = "deezer-cover";

struct Track {
    int64_t id = 0;
    int64_t album_id = 0;
    int64_t artist_id = 0;
    std::u8string title;
    std::u8string artist;
    std::u8string artists;
    std::map<std::string, std::string> credits;
    const std::u8string& display_artist() const { return artists.empty() ? artist : artists; }
    std::u8string album;
    std::u8string album_artist;
    std::u8string cover_url;
    std::u8string artist_picture;
    std::u8string release_date;
    std::u8string isrc;
    int64_t duration_ms = 0;
    int32_t track_no = 0;
    int64_t disc_number = 0;
    int32_t bitrate = 0;
    int32_t average_bitrate() const;
    bool should_update_bitrate(const file_info& info) const;
    int32_t sample_rate = 0;
    int32_t bits_per_sample = 0;
    std::string available_format;
    int64_t quality_checked_at = 0;
    bool quality_decoded = false;
    bool has_album_date = false;
    int64_t file_size = 0;
    int64_t added_at = 0;
    std::u8string view_key;
    int32_t position = 0;
    pfc::string8 path;
    double gain = replaygain_info::gain_invalid;
};

using TrackList = std::vector<Track>;

struct CollectionNode {
    std::u8string key;
    std::u8string title;
    int64_t ref_id = 0;
};

pfc::string8 make_track_path(int64_t id);
pfc::string8 make_cover_path(int64_t album_id);
std::u8string narrow_to_utf8(const char* text);
std::wstring wide_from_utf8(std::u8string_view text);
std::u8string utf8_from_wide(std::wstring_view text);
std::u8string utf8_from_int64(int64_t value);
std::u8string utf8_from_int32(int32_t value);
std::u8string url_encode(std::u8string_view value);
std::u8string json_text(const json& value, std::string_view name);
int64_t json_int(const json& value, std::string_view name, int64_t fallback = 0);
std::u8string cover_url(const json& album);
void apply_album_metadata(Track& track, const json& album);
std::u8string album_release_date(const json& album);
Track parse_track_json(const json& value, std::u8string view_key = {}, int32_t position = 0, int64_t added_at = 0);
const json* track_rows(const json& payload);
TrackList tracks_from_payload(const json& value);
std::string bytes(std::u8string_view text);
int64_t track_id_from_path(const char* path);
void track_to_info(const Track& track, file_info& info, const file_info* decoded = nullptr);
void apply_audio_properties(const Track& track, file_info& info);
bool read_decoder_properties(Track& track, const file_info& info);
bool needs_quality_lookup(const Track& track, int64_t now);
void to_json(json& value, const Track& track);
void from_json(const json& value, Track& track);

inline constexpr GUID guid_preferences = {0x41fc2221, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
inline constexpr GUID guid_input = {0x41fc2222, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
inline constexpr GUID guid_library = {0x41fc2223, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
inline constexpr GUID guid_search = {0x41fc2224, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};

} // namespace foodeez
