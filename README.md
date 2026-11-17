# foodeez

Native foobar2000 component for Deezer. Keeps Deezer Library and Search separate from foobar2000's local Media Library and Album List.

See [DESIGN.md](DESIGN.md) for the component architecture, API/session model, metadata cache, native selection strategy, and playback-provider boundary.

## Build prerequisites

- Visual Studio 2022 Build Tools
- Windows SDK 10.0.26100.0
- foobar2000 SDK 2026-10-01 in `.cache/sdk`
- nlohmann/json in `.deps/nlohmann`
- SQLite amalgamation in `.deps/sqlite3`

The SDK and dependency caches are ignored and can be recreated.

## Component goals

- Separate **Deezer Library** and **Deezer Search** native panels.
- No WebView.
- Native FLAC playback only.
- Preserve track, album, artist, artwork, and technical metadata.
- Native Library Viewer Selection behavior without adding Deezer tracks to Album List.
- Dedicated playlists for Flow and track mixes.
- Deezer Family profile-aware sessions.

## Status

Architecture and protocol findings are documented. The first native implementation exposes collection browsing, search, metadata, artwork, and selection. Full-track FLAC playback is isolated behind a provider boundary until the authenticated media-service exchange is validated.
