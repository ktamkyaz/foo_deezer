#pragma once

#include "foodeez.h"

#include <map>
#include <optional>

namespace foodeez {

class DeezerApi {
public:
    explicit DeezerApi(abort_callback& aborter = fb2k::noAbort) : aborter_(aborter) {}
    virtual ~DeezerApi() = default;
    static DeezerApi& get();

    void set_arl(std::u8string arl);
    bool has_arl() const;
    json get_user();

    TrackList favorite_tracks(int32_t limit = 100, int32_t offset = 0);
    TrackList all_favorite_tracks();
    TrackList playlist_tracks(int64_t playlist_id, int32_t limit = 100, int32_t offset = 0);
    TrackList album_tracks(int64_t album_id, int32_t limit = 100, int32_t offset = 0);
    json album_details(int64_t album_id);
    TrackList artist_top_tracks(int64_t artist_id, int32_t limit = 50);
    TrackList search_tracks(const std::u8string& query, int32_t limit = 50, int32_t offset = 0);
    enum class SearchType { Track, Artist, Playlist, Album };
    std::vector<json> search_catalog(SearchType type, const std::u8string& query, int32_t limit, int32_t offset);
    std::vector<json> artist_releases(int64_t artist_id, int32_t limit, int32_t offset);
    void add_playlist_tracks(int64_t id, const std::vector<int64_t>& tracks);
    void save_favorites(const std::vector<int64_t>& tracks);
    void remove_favorites(const std::vector<int64_t>& tracks);
    enum class LibraryItem { Artist, Album, Playlist };
    void set_library_item(LibraryItem type, int64_t id, bool saved);
    std::vector<json> favorite_playlists(int32_t limit = 100, int32_t offset = 0);
    std::vector<json> favorite_albums(int32_t limit = 100, int32_t offset = 0);
    std::vector<json> followed_artists(int32_t limit = 100, int32_t offset = 0);
    TrackList flow(int32_t limit = 50);
    TrackList mix(int64_t mix_id, int32_t limit = 100, bool include_seed = true);
    void report_listen(int64_t track_id, int64_t seconds, int64_t started, bool in_mix, bool skipped);
    Track track(int64_t id);
    TrackList catalog_audio(const std::vector<int64_t>& ids, int64_t checked_at,
        std::map<int64_t, std::string>* tokens = nullptr);
    std::vector<uint8_t> download_image(const std::u8string& url);
    std::vector<uint8_t> fetch_cover(int64_t album_id, const std::u8string& url);

    Track parse_track(const json& value, std::u8string view_key = {}, int32_t position = 0, int64_t added_at = 0);
    json user_data();
    json gateway(const std::u8string& method, const json& payload = json::object());
    json post_json(const wchar_t* host, const wchar_t* path, const json& payload);

protected:
    struct Response {
        unsigned long status = 0;
        std::u8string body;
        std::u8string content_type;
        std::vector<std::pair<std::u8string, std::u8string>> cookies;
    };

    virtual Response request(const wchar_t* host, const wchar_t* path, const wchar_t* verb,
                     const std::u8string& body,
                     const std::vector<std::pair<std::u8string, std::u8string>>& headers,
                     abort_callback& aborter);
private:
    void update_playlist_tracks(int64_t id, const std::vector<int64_t>& tracks, bool remove);
    std::u8string public_get(const std::u8string& path);
    json parse_public(const std::u8string& body);
    json gateway_request(const std::u8string& method, const json& payload);
    void ensure_session();

    std::u8string arl_;
    std::u8string check_form_;
    std::map<std::u8string, std::u8string> cookies_;
    json user_data_;
    mutable std::recursive_mutex session_mutex_;
    abort_callback& aborter_;
};

} // namespace foodeez
