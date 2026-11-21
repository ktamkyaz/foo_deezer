# ai slop readme
# foo_deezer

Native foobar2000 component for Deezer. Keeps Deezer Library and Search separate from foobar2000's local Media Library and Album List.

See [DESIGN.md](DESIGN.md) for the component architecture, API/session model, metadata cache, native selection strategy, and playback-provider boundary.

## Build prerequisites

- Visual Studio 2022 Build Tools
- Windows SDK 10.0.26100.0
- foobar2000 SDK 2026-10-01 in `.cache/sdk`
- nlohmann/json in `.deps/nlohmann`
- SQLite amalgamation in `.deps/sqlite3`

The SDK and dependency caches are ignored and can be recreated.
Extract the complete SDK archive, including `foobar2000/shared/shared-x64.lib`.
The component imports foobar2000's `shared.dll` through this library; it does
not compile the shared DLL's sources or require ATL for the current build.

## Build

From PowerShell in the repository:

```powershell
.\build.ps1
```

Use `.\build.ps1 -Rebuild` for a clean rebuild. The script locates MSBuild
through Visual Studio Installer and builds Release/x64.

Outputs:

- `out/x64/Release/foo_deezer.dll`
- `out/foo_deezer.fb2k-component` (contains `x64/foo_deezer.dll`)

Install the package through foobar2000's Preferences > Components > Install.
The package targets 64-bit Windows foobar2000.

## Component goals

- Separate **Deezer Library** and **Deezer Search** native panels.
- No WebView.
- Native FLAC playback only.
- Preserve track, album, artist, artwork, and technical metadata.
- Native Library Viewer Selection behavior without adding Deezer tracks to Album List.
- Dedicated playlists for Flow and track mixes.
- Multiple named account sessions.
- Native dark mode for panels and preferences.

## Status

Version 0.2.1 registers two Default UI elements, an account preferences page,
a `deezer://track/<id>` input/filesystem, and a native artwork extractor.

- **Deezer Library:** Favorite Tracks, Playlists, Favorite Albums, Followed
  Artists and Flow. Collections are paginated; track views
  expose Load More where supported.
- **Deezer Search:** public track, artist, playlist, and album search without an account.
- **Selection:** native Library Viewer Selection, standard context menus,
  drag/drop, clipboard copying, playlist insertion, and double-click playback.
  Deezer tracks are never registered in the local Media Library.
- **Storage:** embedded SQLite caches track metadata, profile-scoped
  collections, mix definitions, and artwork in `<profile>/foodeez/metadata.sqlite`.
  Account credentials are stored separately in `sessions.dpapi` and protected
  with Windows DPAPI for the current Windows user.
- **Flow and Track Mix:** use `Deezer Flow` and `Track Mix (Track Name)` playlist
  tabs. Both append recommendations while playing with five or fewer tracks left.
  Playlist updates respect foobar2000 playlist locks.

Open Preferences > Tools > Deezer, enter the single ARL, and apply.
Test Session validates it. An existing multi-account configuration migrates
to its previously selected ARL.
**Send listening data to Deezer for recommendations** is off by default. When
enabled, Foodeez reports Deezer track IDs and listening time when tracks end or
are stopped or skipped. Local files and prefetched tracks aren't reported.

Add **Deezer Library** or **Deezer Search** through Default UI layout editing,
or use foobar2000's generated Library popup commands.

Search supports tracks, artists, playlists, and albums. Artists have
Discography and Top Tracks branches. Right-click a
Deezer track and use **Deezer > Save to favorites**, **Add to playlist**, or
**Track Mix**. Track Mix is available for a single selected track.
The favorites command becomes **Remove from favorites** when every selected
track is already a favorite.
Right-click an artist, album, or playlist in the Deezer tree for **Deezer >
Add to library** or **Remove from library**. Removing a playlist unfollows it;
it does not delete the playlist. Albums also expose the standard foobar2000
track context menu and place their save actions under **Deezer Library**.
For a favorites indicator, open **Preferences > Display > Default User
Interface > Playlist View**, add a centered custom column named **Deezer**
with the pattern `[%deezer_favorite%]`, then right-click the playlist header
and enable **Columns > Deezer**. The Default UI renders a text heart, not SVG.

Network refreshes and SQLite operations run in host-managed background tasks.
Closing a panel or starting a replacement request cancels its old task.
Network failures fall back to cached results and leave an error in the panel.

## Playback boundary

The provider requests entitled full-track FLAC from Deezer's media service
and accepts only HTTPS, `FULL`, `FLAC` responses with either `NONE` or
`BF_CBC_STRIPE` encryption. The component streams the track in seekable HTTPS
byte ranges and progressively buffers servers that ignore range requests. It
decrypts encrypted blocks on read and verifies
the FLAC header before handing the file to foobar2000's native decoder. It does
not fall back to MP3 previews, transcode audio, or persist audio or media tokens.

Enable **Deezer: Gapless mode (buffer 5 seconds of the next track)** under
**Preferences > Advanced > Playback**. It decodes the first five seconds of
the queued next track or the next playlist item in Default order and hands
them to the player with the decoder already positioned for the rest.
Actual gapless output depends on the host, network, and tracks.

Private collection/Flow endpoints may change independently of this component.
Public metadata does not establish sample rate, bit depth, or bitrate; these
fields remain unset until actual decoded audio supplies them.

## Verification

```powershell
.\test.ps1
.\test.ps1 -LiveSearch
.\test.ps1 -LivePlayback
```

Tests exercise metadata parsing, gateway/session bootstrap, cancellation,
profile isolation, DPAPI round trips, SQLite persistence, artwork caching,
service registration, and playback response filtering. They use an offline
host stub and transport fixtures. `-LiveSearch` additionally makes a public
Deezer search request. `-LivePlayback` uses the local `.arl` fixture and
verifies the decrypted FLAC header and metadata through the component's media
reader. Running tests requires the 64-bit host's `shared.dll` from a foobar2000
installation in Program Files.

Interactive host UI and native FLAC decoder verification are separate from
these tests.
