#pragma once
#include "foodeez.h"

namespace foodeez {
inline constexpr char deezer_flow_playlist[] = "Deezer Flow";
struct NativeTracks {
    metadb_handle_list handles;
    metadb_hint_list::ptr hints;
};
NativeTracks prepare_tracks(const TrackList& tracks, abort_callback& aborter);
void sync_deezer_favorites();
void refresh_playlist_audio();
void publish_deezer_favorites(const std::string& profile, const TrackList& tracks);
void open_track_mix(int64_t seed, std::u8string title);
enum class SearchTarget { Artist, Album };
void open_in_search(const Track& track, SearchTarget target);
bool listening_reports_enabled();
void set_listening_reports_enabled(bool enabled);
void send_to_playlist(const char* name, metadb_handle_list_cref handles, bool replace, bool play, bool activate = true);
} // namespace foodeez
