#include "deezer_api.h"
#include "storage.h"
#include <set>

namespace foodeez {
namespace {
json playlist_page(DeezerApi& api, int64_t id, int32_t limit, int32_t offset) {
    return api.gateway(u8"deezer.pagePlaylist", {{"playlist_id", id}, {"nb", limit}, {"start", offset},
        {"tab", 0}, {"header", true}, {"lang", "en"}});
}
} // namespace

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

TrackList DeezerApi::all_favorite_tracks() {
    const auto id = json_int(get_user(), "LOVEDTRACKS_ID");
    if (id <= 0) throw exception_io_data("Deezer did not return a Favorites playlist for this profile");
    TrackList tracks;
    std::set<int64_t> seen;
    json previous_unusable_rows;
    constexpr int32_t page_size = 100;
    for (int32_t offset = 0;;) {
        aborter_.check();
        const auto payload = playlist_page(*this, id, page_size, offset);
        const auto* rows = track_rows(payload);
        if (!rows) throw exception_io_data("Invalid Deezer favorites page");
        if (rows->empty()) break;
        auto page = tracks_from_payload(*rows);
        const auto before = tracks.size();
        for (auto& track : page) if (seen.insert(track.id).second) tracks.push_back(std::move(track));
        if ((!page.empty() && tracks.size() == before) || (page.empty() && *rows == previous_unusable_rows) ||
            rows->size() > static_cast<size_t>(INT32_MAX - offset))
            throw exception_io_data("Deezer favorites pagination did not advance");
        previous_unusable_rows = page.empty() ? *rows : json{};
        offset += static_cast<int32_t>(rows->size());
    }
    std::stable_sort(tracks.begin(), tracks.end(), [](const Track& a, const Track& b) {
        return a.added_at > b.added_at;
    });
    return tracks;
}

TrackList DeezerApi::playlist_tracks(int64_t playlist_id, int32_t limit, int32_t offset) {
    if (has_arl()) return tracks_from_payload(playlist_page(*this, playlist_id, limit, offset));
    std::u8string path = u8"playlist/" + utf8_from_int64(playlist_id) + u8"/tracks?limit=" + utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset);
    return tracks_from_payload(parse_public(public_get(path)));
}

TrackList DeezerApi::album_tracks(int64_t album_id, int32_t limit, int32_t offset) {
    auto metadata = album_details(album_id);
    std::u8string path = u8"album/" + utf8_from_int64(album_id) + u8"/tracks?limit=" + utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset);
    auto payload = parse_public(public_get(path));
    if (payload.contains("data") && payload.at("data").is_array())
        for (auto& track : payload.at("data")) track["album"] = metadata;
    return tracks_from_payload(payload);
}

json DeezerApi::album_details(int64_t album_id) {
    const auto key = "album/" + std::to_string(album_id);
    if (auto metadata = Cache::get().get_json(key)) { metadata->erase("tracks"); return *metadata; }
    auto metadata = parse_public(public_get(u8"album/" + utf8_from_int64(album_id)));
    metadata.erase("tracks");
    Cache::get().put_json(key, metadata);
    return metadata;
}

TrackList DeezerApi::artist_top_tracks(int64_t artist_id, int32_t limit) {
    std::u8string path = u8"artist/" + utf8_from_int64(artist_id) + u8"/top?limit=" + utf8_from_int32(limit);
    return tracks_from_payload(parse_public(public_get(path)));
}

TrackList DeezerApi::search_tracks(const std::u8string& query, int32_t limit, int32_t offset) {
    return tracks_from_payload(search_catalog(SearchType::Track, query, limit, offset));
}

std::vector<json> DeezerApi::search_catalog(SearchType type, const std::u8string& query, int32_t limit, int32_t offset) {
    const auto* resource = type == SearchType::Artist ? u8"artist" : type == SearchType::Playlist ? u8"playlist" :
        type == SearchType::Album ? u8"album" : u8"track";
    const auto path = std::u8string(u8"search/") + resource + u8"?q=" + url_encode(query) +
        u8"&limit=" + utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset);
    const auto payload = parse_public(public_get(path));
    const auto* rows = track_rows(payload);
    if (!rows) throw exception_io_data("Invalid Deezer search response");
    return rows->get<std::vector<json>>();
}

std::vector<json> DeezerApi::artist_releases(int64_t id, int32_t limit, int32_t offset) {
    const auto payload = parse_public(public_get(u8"artist/" + utf8_from_int64(id) + u8"/albums?limit=" +
        utf8_from_int32(limit) + u8"&index=" + utf8_from_int32(offset)));
    const auto* rows = track_rows(payload);
    if (!rows) throw exception_io_data("Invalid Deezer artist releases response");
    return rows->get<std::vector<json>>();
}

void DeezerApi::add_playlist_tracks(int64_t id, const std::vector<int64_t>& tracks) {
    update_playlist_tracks(id, tracks, false);
}

void DeezerApi::update_playlist_tracks(int64_t id, const std::vector<int64_t>& tracks, bool remove) {
    if (id <= 0 || tracks.empty()) throw exception_io_data("No Deezer playlist or tracks selected");
    auto songs = json::array();
    for (const auto track : tracks) {
        if (track <= 0) throw exception_io_data("Invalid Deezer track ID");
        songs.push_back(json::array({track, 0}));
    }
    json payload{{"playlist_id", std::to_string(id)}, {"songs", songs}};
    if (!remove) {
        payload["offset"] = -1;
        payload["ctxt"] = {{"id", nullptr}, {"t", nullptr}};
    }
    const auto result = gateway(remove ? u8"playlist.deleteSongs" : u8"playlist.addSongs", payload);
    if (result.is_null() || result == false) throw exception_io_data("Deezer did not confirm the playlist update");
}

void DeezerApi::save_favorites(const std::vector<int64_t>& tracks) {
    add_playlist_tracks(json_int(get_user(), "LOVEDTRACKS_ID"), tracks);
}

void DeezerApi::remove_favorites(const std::vector<int64_t>& tracks) {
    update_playlist_tracks(json_int(get_user(), "LOVEDTRACKS_ID"), tracks, true);
}

void DeezerApi::set_library_item(LibraryItem type, int64_t id, bool saved) {
    if (id <= 0) throw exception_io_data("Invalid Deezer library item ID");
    const char8_t* method;
    const char* field;
    switch (type) {
    case LibraryItem::Artist:
        method = saved ? u8"artist.addFavorite" : u8"artist.deleteFavorite";
        field = "ART_ID";
        break;
    case LibraryItem::Album:
        method = saved ? u8"album.addFavorite" : u8"album.deleteFavorite";
        field = "ALB_ID";
        break;
    case LibraryItem::Playlist:
        method = saved ? u8"playlist.addFavorite" : u8"playlist.deleteFavorite";
        field = saved ? "PARENT_PLAYLIST_ID" : "PLAYLIST_ID";
        break;
    default: throw exception_io_data("Unsupported Deezer library item");
    }
    if (gateway(method, {{field, std::to_string(id)}}) == false)
        throw exception_io_data("Deezer rejected the library update");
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

TrackList DeezerApi::mix(int64_t mix_id, int32_t limit, bool include_seed) {
    const auto results = gateway(u8"song.getSearchTrackMix", {{"sng_id", std::to_string(mix_id)},
        {"nb", limit}, {"start_with_input_track", include_seed ? "true" : "false"}});
    if (results.contains("data") && results.at("data").is_object()) {
        auto rows = json::array();
        for (const auto& track : results.at("data")) rows.push_back(track);
        return tracks_from_payload(rows);
    }
    return tracks_from_payload(results);
}

void DeezerApi::report_listen(int64_t track_id, int64_t seconds, int64_t started, bool in_mix, bool skipped) {
    if (track_id <= 0 || seconds <= 0 || started <= 0) return;
    gateway(u8"log.listen", {{"params", {
        {"media", {{"id", std::to_string(track_id)}, {"type", "song"}, {"format", "FLAC"}}},
        {"type", in_mix ? 1 : 0}, {"stat", {{"seek", 0}, {"pause", 0}, {"sync", 0}, {"next", skipped}}},
        {"lt", seconds}, {"timestamp", started}, {"ts_listen", started}, {"stream_id", new_profile_key()},
        {"dev", {{"v", "Foodeez"}, {"t", 0}}}, {"ls", json::array()}, {"payload", json::object()}, {"is_shuffle", false}
    }}});
}

TrackList DeezerApi::catalog_audio(const std::vector<int64_t>& ids, int64_t checked_at,
    std::map<int64_t, std::string>* tokens) {
    if (tokens) tokens->clear();
    std::set<int64_t> requested(ids.begin(), ids.end());
    if (requested.empty()) return {};
    const auto payload = gateway(u8"song.getListData", {{"sng_ids", requested}});
    const auto rows = track_rows(payload);
    if (!rows) throw exception_io_data("Invalid Deezer track metadata response");
    TrackList result;
    for (const auto& entry : *rows) {
        const auto& row = entry.contains("track") ? entry.at("track") : entry;
        auto track = parse_track_json(row);
        if (!requested.erase(track.id)) continue;
        if (tokens) {
            const auto token = json_text(row, "TRACK_TOKEN");
            if (!token.empty()) tokens->emplace(track.id, bytes(token));
        }
        track.quality_checked_at = checked_at;
        result.push_back(std::move(track));
    }
    return result;
}

Track DeezerApi::track(int64_t id) {
    std::u8string path = u8"track/" + utf8_from_int64(id);
    return parse_track(parse_public(public_get(path)));
}

std::vector<uint8_t> DeezerApi::download_image(const std::u8string& url) {
    return fetch_cover(0, url);
}

} // namespace foodeez
