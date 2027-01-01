#pragma once
#include "deezer_api.h"

namespace foodeez {
enum class AudioQuality { Flac };
enum class StreamFormat { Flac, Flac24 };
struct PlaybackRequest { int64_t track_id = 0; AudioQuality quality = AudioQuality::Flac; };

// Resolved media location. `encrypted` marks BF_CBC_STRIPE media; those
// streams are Blowfish CBC stripe encrypted and are decrypted in the native
// input before the samples reach foobar2000's FLAC decoder.
struct PlaybackStream {
    pfc::string8 media_url;
    int64_t track_id = 0;
    bool encrypted = false;
    StreamFormat format = StreamFormat::Flac;
};

std::map<int64_t, PlaybackStream> catalog_streams(DeezerApi& api, const std::map<int64_t, std::string>& tokens);

class PlaybackProvider {
public:
    virtual ~PlaybackProvider() = default;
    virtual PlaybackStream resolve(const PlaybackRequest& request, DeezerApi& api, abort_callback& aborter) = 0;
    static PlaybackProvider& get();
};
} // namespace foodeez
