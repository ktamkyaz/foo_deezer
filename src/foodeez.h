#pragma once

#include <SDK/foobar2000.h>
#include <SDK/playlist.h>
#include <SDK/ui.h>
#include <SDK/ui_element.h>
#include <SDK/album_art.h>
#include <SDK/input.h>
#include <SDK/initquit.h>
#include <SDK/menu.h>
#include <helpers/foobar2000+atl.h>
#include <helpers/BumpableElem.h>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace foodeez {

using json = nlohmann::json;

constexpr const char* kComponentName = "Foodeez";
constexpr const char* kTrackScheme = "deezer-track";
constexpr const char* kCoverScheme = "deezer-cover";

struct Track {
    int64_t id = 0;
    int64_t album_id = 0;
    int64_t artist_id = 0;
    std::u8string title;
    std::u8string artist;
    std::u8string album;
    std::u8string album_artist;
    std::u8string cover_url;
    std::u8string release_date;
    std::u8string isrc;
    int64_t duration_ms = 0;
    int32_t track_no = 0;
    int64_t disc_number = 1;
    int32_t bitrate = 1411;
    int32_t sample_rate = 44100;
    int32_t bits_per_sample = 16;
    int64_t file_size = 0;
    int64_t added_at = 0;
    std::u8string view_key;
    int32_t position = 0;
    pfc::string8 path;
    double gain = -7.0;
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
std::string wide_from_utf8(std::u8string_view text);
std::u8string utf8_from_wide(std::wstring_view text);

} // namespace foodeez
