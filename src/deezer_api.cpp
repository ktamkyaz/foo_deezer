#include "deezer_api.h"
#include "storage.h"

namespace foodeez {

DeezerApi& DeezerApi::get() {
    static DeezerApi api;
    return api;
}

void DeezerApi::set_arl(std::u8string value) {
    std::lock_guard lock(session_mutex_);
    arl_ = std::move(value);
    check_form_.clear();
    cookies_.clear();
    user_data_ = {};
}

bool DeezerApi::has_arl() const { std::lock_guard lock(session_mutex_); return !arl_.empty(); }

json DeezerApi::get_user() {
    auto data = user_data();
    return data.at("USER");
}

json DeezerApi::user_data() {
    std::lock_guard lock(session_mutex_);
    ensure_session();
    return user_data_;
}

TrackList DeezerApi::favorite_tracks(int32_t limit, int32_t offset) {
    auto user = get_user();
    auto id = json_int(user, "LOVEDTRACKS_ID");
    if (id <= 0) throw exception_io_data("Deezer did not return a Favorites playlist for this profile");
    return playlist_tracks(id, limit, offset);
}

TrackList DeezerApi::playlist_tracks(int64_t playlist_id, int32_t limit, int32_t offset) {
    if (has_arl()) return tracks_from_payload(gateway(u8"deezer.pagePlaylist",
        {{"playlist_id", playlist_id}, {"nb", limit}, {"start", offset}, {"tab", 0}, {"header", true}, {"lang", "en"}}));
    std::u8string path = u8"playlist/" + utf8_from_int64(playlist_id) + u8"/tracks?limit=" + utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset);
    return tracks_from_payload(parse_public(public_get(path)));
}

TrackList DeezerApi::album_tracks(int64_t album_id, int32_t limit, int32_t offset) {
    const auto key = "album/" + std::to_string(album_id);
    auto metadata = offset ? Cache::get().get_json(key) : std::optional<json>{};
    if (!metadata) {
        metadata = parse_public(public_get(u8"album/" + utf8_from_int64(album_id)));
        Cache::get().put_json(key, *metadata);
    }
    std::u8string path = u8"album/" + utf8_from_int64(album_id) + u8"/tracks?limit=" + utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset);
    auto payload = parse_public(public_get(path));
    if (payload.contains("data") && payload.at("data").is_array()) {
        json album = *metadata;
        album.erase("tracks");
        for (auto& track : payload.at("data")) track["album"] = album;
    }
    return tracks_from_payload(payload);
}

TrackList DeezerApi::artist_top_tracks(int64_t artist_id, int32_t limit) {
    std::u8string path = u8"artist/" + utf8_from_int64(artist_id) + u8"/top?limit=" + utf8_from_int32(limit);
    return tracks_from_payload(parse_public(public_get(path)));
}

TrackList DeezerApi::search_tracks(const std::u8string& query, int32_t limit, int32_t offset) {
    std::u8string path = u8"search/track?q=" + url_encode(query) + u8"&limit=" + utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset);
    return tracks_from_payload(parse_public(public_get(path)));
}

std::vector<json> DeezerApi::favorite_playlists(int32_t limit, int32_t offset) {
    auto user = get_user();
    auto payload = gateway(u8"deezer.pageProfile", {{"USER_ID", json_int(user, "USER_ID")},
        {"tab", "playlists"}, {"nb", limit}, {"start", offset}});
    if (!payload.contains("TAB") || !payload.at("TAB").contains("playlists")) return {};
    const auto& playlists = payload.at("TAB").at("playlists");
    if (playlists.contains("data") && playlists.at("data").is_array()) return playlists.at("data").get<std::vector<json>>();
    return {};
}

std::vector<json> DeezerApi::favorite_albums(int32_t limit, int32_t offset) {
    auto user = get_user();
    auto payload = gateway(u8"deezer.pageProfile", {{"USER_ID", json_int(user, "USER_ID")},
        {"tab", "albums"}, {"nb", limit}, {"start", offset}});
    if (!payload.contains("TAB") || !payload.at("TAB").contains("albums")) return {};
    const auto& albums = payload.at("TAB").at("albums");
    if (albums.contains("data") && albums.at("data").is_array()) return albums.at("data").get<std::vector<json>>();
    return {};
}

std::vector<json> DeezerApi::followed_artists(int32_t limit, int32_t offset) {
    auto user = get_user();
    auto payload = gateway(u8"deezer.pageProfile", {{"USER_ID", json_int(user, "USER_ID")},
        {"tab", "artists"}, {"nb", limit}, {"start", offset}});
    if (!payload.contains("TAB") || !payload.at("TAB").contains("artists")) return {};
    const auto& artists = payload.at("TAB").at("artists");
    if (artists.contains("data") && artists.at("data").is_array()) return artists.at("data").get<std::vector<json>>();
    return {};
}

TrackList DeezerApi::flow(int32_t limit) {
    auto user = get_user();
    auto payload = gateway(u8"radio.getUserRadio", json{{"user_id", json_int(user, "USER_ID")}, {"nb", limit}});
    return tracks_from_payload(payload);
}

TrackList DeezerApi::mix(int64_t mix_id, int32_t limit) {
    return tracks_from_payload(gateway(u8"song.getMix", {{"sng_id", mix_id}, {"nb", limit}, {"start_with_input_track", true}}));
}

Track DeezerApi::track(int64_t id) {
    std::u8string path = u8"track/" + utf8_from_int64(id);
    return parse_track(parse_public(public_get(path)));
}

std::vector<uint8_t> DeezerApi::download_image(const std::u8string& url) {
    return fetch_cover(0, url);
}

} // namespace foodeez
