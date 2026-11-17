#pragma once

#include "foodeez.h"

#include <map>
#include <optional>

namespace foodeez {

class DeezerApi {
public:
    static DeezerApi& get();

    void set_arl(std::u8string arl);
    bool has_arl() const;
    json get_user();
    std::vector<json> get_child_accounts();

    TrackList favorite_tracks(int32_t limit = 100, int32_t offset = 0);
    TrackList playlist_tracks(int64_t playlist_id, int32_t limit = 100, int32_t offset = 0);
    TrackList album_tracks(int64_t album_id);
    TrackList artist_top_tracks(int64_t artist_id, int32_t limit = 50);
    TrackList search_tracks(const std::u8string& query, int32_t limit = 50, int32_t offset = 0);
    std::vector<json> favorite_playlists(int32_t limit = 100);
    std::vector<json> favorite_albums(int32_t limit = 100);
    std::vector<json> followed_artists(int32_t limit = 100);
    TrackList flow(int32_t limit = 50);
    TrackList mix(int64_t mix_id, int32_t limit = 100);
    std::vector<uint8_t> download_image(const std::u8string& url);

    Track parse_track(const json& value, std::u8string view_key = {}, int32_t position = 0, int64_t added_at = 0);

private:
    struct Response {
        unsigned long status = 0;
        std::u8string body;
        std::u8string content_type;
    };

    Response request(const wchar_t* host, const wchar_t* path, const wchar_t* verb,
                     const std::u8string& body,
                     const std::vector<std::pair<std::u8string, std::u8string>>& headers,
                     abort_callback& aborter);
    std::u8string public_get(const std::u8string& path);
    json parse_public(const std::u8string& body);
    json gateway(const std::u8string& method, const json& payload = json::object());
    void ensure_session();

    std::u8string arl_;
    std::u8string check_form_;
    std::mutex session_mutex_;
};

} // namespace foodeez
