#pragma once
#include "foodeez.h"

namespace foodeez {
struct NativeTracks {
    metadb_handle_list handles;
    metadb_hint_list::ptr hints;
};
NativeTracks prepare_tracks(const TrackList& tracks, abort_callback& aborter);
void send_to_playlist(const char* name, metadb_handle_list_cref handles, bool replace, bool play, bool activate = true);
} // namespace foodeez
