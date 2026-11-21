## Playback boundary

Deezer's public API does not provide full-track streaming. The web/desktop player uses a private, token-bearing media-service flow. Current renderer code includes explicit media-provider errors:

```text
NO_URL_FOR_MEDIA_SERVICE
NO_LICENSE_TOKEN
NO_TRACK_TOKEN
NO_FORMAT_REQUESTED
INVALID_LICENSE_TOKEN
EXPIRED_LICENSE_TOKEN
```

Foodeez therefore isolates playback behind a native provider interface:

```cpp
struct PlaybackRequest {
    int64_t track_id;
    AudioQuality quality = AudioQuality::Flac;
};

struct PlaybackStream {
    pfc::string8 media_url;
    pfc::string8 license_token;
    pfc::string8 track_token;
    AudioFormat format;
};

class PlaybackProvider {
public:
    virtual PlaybackStream resolve(const PlaybackRequest&, abort_callback&) = 0;
};
```

The provider requests only the highest-quality native FLAC representation. It rejects MP3 and silent transcodes. Short-lived media URLs are passed directly to the native decoder and are not persisted.

## Native input

`deezer://track/<id>` is implemented as a native `input_entry`.

- `input_info_reader::get_info` supplies cached track metadata and technical info.
- `input_decoder` opens the authenticated media URL from `PlaybackProvider`.
- The decoder streams native FLAC with sample-accurate seeking.
- `album_art_extractor` supplies cached front cover and artist imagery.

## Flow and mixes

Flow refreshes into a dedicated `Deezer / Flow` playlist.

Each track mix has a dedicated playlist named:

```text
Deezer / Mix / <mix title>
```

Refreshes are guarded to avoid disrupting an actively playing playlist. Generated playlists remain until refreshed or removed.

## Storage

The component profile contains:

- Track metadata cache
- Collection cache
- Playlist mappings
- Artwork cache
- DPAPI-protected session/profile data

SQLite is embedded for scalable track and collection storage.

## Threading

- UI lists run on the foobar2000 main thread.
- Network and database refreshes use worker threads.
- Selection holders are updated only on the main thread.
- Playback decoder operations use foobar2000's own worker callbacks.

## Implementation phases

1. Session client and metadata/cache layer.
2. Native input, metadata, and album-art services.
3. Library and Search panels.
4. Flow/Mix playlists.
5. Authenticated playback-provider verification.
6. Full FLAC decoder integration and integration tests.

## Risk

Full-track streaming is not exposed by Deezer's public API. The private media-service path may change or be blocked without notice. It is kept behind `PlaybackProvider` so UI, metadata, and native foobar2000 integration do not depend on protocol details.

# Foodeez — native foobar2000 Deezer component

Foodeez provides a **Deezer Library** panel and a **Deezer Search** panel. It keeps Deezer content separate from foobar2000's local Media Library and Album List.

## Library separation

- Album List continues to show only the native Media Library.
- Foodeez does not register `deezer://` content into the global Media Library.
- Deezer panels have their own navigation and track lists.
- Deezer tracks use stable `deezer://track/<id>` paths and native `metadb_handle` objects.
- Deezer selection uses `ui_selection_manager` with `contextmenu_item::caller_media_library_viewer`, so native Library Viewer Selection consumers can see it without exposing it to Album List.

## Native panels

### Deezer Library

Native Win32/ATL tree plus list view. Top-level entries:

- Favorite Tracks
- Playlists
- Favorite Albums
- Followed Artists
- Flow
- Mixes

Each view exposes normal playback, selection, drag/drop, and context menus.

### Deezer Search

Native edit control, button, and result list. Searches tracks through Deezer's public search API and exposes standard playback and playlist actions.

Neither panel uses a WebView, JavaScript bridge, or embedded browser.

## Data model

Each Deezer track has a stable path:

```text
deezer://track/<track_id>
```

Stored metadata includes:

- Track title
- Artist and artist ID
- Album and album ID
- Album artist
- Duration, disc number, and track number
- Release date
- ISRC where available
- Cover URL / cached cover
- ReplayGain where supplied
- Technical quality: FLAC, sample rate, bit depth, channels, file size

Artwork is cached in the component profile. Audio is not cached.

## Metadata sources

Public metadata endpoints:

```text
/user/me
/user/me/tracks
/user/me/playlists
/user/me/albums
/user/me/artists
/playlist/<id>/tracks
/album/<id>/tracks
/artist/<id>/top
/search/track?q=<query>
/track/<id>
```

Private gateway session endpoint, matching Deezer Desktop 8.0.10's bundled legacy API:

```text
https://www.deezer.com/ajax/gw-light.php
  ?method=<method>
  &input=3
  &api_version=1.0
  &api_token=<checkForm>
```

`deezer.getUserData` bootstraps the session and returns `checkForm`. The client
retains server-issued cookies in memory for the lifetime of the selected profile;
playlist calls require both the ARL and this session state. Cookies and ARL values
are never persisted in metadata or logs.
A token/session error or transient `GATEWAY_ERROR` refreshes `checkForm` once before
retrying the original request; persistent errors retain the original diagnostic.
Authenticated playlist tracks use `deezer.pagePlaylist` with `playlist_id`, `nb`,
`start`, `tab`, `header`, and `lang`. Account playlists use `deezer.pageProfile`
with `USER_ID` and `tab=playlists`; results are read from `TAB.playlists.data`.
Favorite albums and followed artists use the same profile endpoint with the
`albums` and `artists` tabs. Flow uses `radio.getUserRadio`; the native panels
populate standard Win32 list rows directly after each background fetch.

## Authentication

The component stores named accounts' ARL sessions in DPAPI-protected storage. It does not place credentials in playlists, metadata, or logs.

Profile switching:

1. Add a named account with its own ARL.
2. Load the selected account's session.
3. Call `deezer.getUserData`.
4. Cache `checkForm` for subsequent gateway calls.

Panels use foobar2000's core dark mode hooks and their UI element callback
to track color changes. Account preferences use automatic host theme updates
and advertise dark mode support. Common controls are themed by the host.
