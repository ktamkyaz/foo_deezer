# Changelog

## 0.3.0

- Open Discography using the artist's paged release list and load album details on demand.
- Prefer the album release date for DATE and YEAR and preserve it when playback refreshes song metadata.
- Read FLAC STREAMINFO for the active playlist in the background. Show sample rate, bit depth and average bitrate using the exact sample count before playback. Cached catalog estimates are replaced as the scan progresses.
- Enable five-second gapless preloading by default. Reuse an in-progress preload, cancel stale predictions and retry a failed preload once after three seconds.
- The foobar2000 field `$info(deezer_available_format)` shows the advertised FLAC format separately from measured properties.
- Prefer Hi-Res FLAC when Deezer offers it and fall back to standard FLAC automatically. Playback properties come from the native FLAC decoder. [#1](https://github.com/ktamkyaz/foo_deezer/issues/1)
- Follow foobar2000's theme for the Deezer Library and Search controls, including tree scrollbars.
- Open the primary artist or album from a Deezer track's context menu in Deezer Search.
- Show available artist credits, composers, release year, genres, label and other tags from existing Deezer responses and cached album details.
