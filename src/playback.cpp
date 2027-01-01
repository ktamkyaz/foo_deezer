#include "playback.h"
#include "storage.h"

namespace foodeez {
namespace {
std::string playback_license(DeezerApi& api) {
    auto user = api.user_data();
    if (!user.contains("USER") || !user.at("USER").contains("OPTIONS"))
        throw exception_io_data("Deezer did not return account playback rights");
    auto license = json_text(user.at("USER").at("OPTIONS"), "license_token");
    if (license.empty()) throw exception_io_data("This Deezer profile has no playback license");
    return bytes(license);
}

json request_formats(DeezerApi& api, const std::string& license, const std::vector<std::string>& tokens) {
    // media.deezer.com returns HTTP 403 unless the web player's format list is requested.
    // Accounts on this plan return Blowfish stripe encrypted FLAC; the native input
    // decrypts it, so both ciphers are accepted as long as the format is FLAC.
    json formats = json::array({
        {{"cipher", "BF_CBC_STRIPE"}, {"format", "FLAC_24"}},
        {{"cipher", "BF_CBC_STRIPE"}, {"format", "FLAC"}},
        {{"cipher", "BF_CBC_STRIPE"}, {"format", "MP3_320"}},
        {{"cipher", "BF_CBC_STRIPE"}, {"format", "MP3_128"}},
        {{"cipher", "BF_CBC_STRIPE"}, {"format", "MP3_64"}},
        {{"cipher", "BF_CBC_STRIPE"}, {"format", "AAC_64"}},
    });
    json payload{{"license_token", license},
        {"media", json::array({{{"type", "FULL"}, {"formats", formats}}})},
        {"track_tokens", tokens}};
    return api.post_json(L"media.deezer.com", L"/v1/get_url", payload);
}

PlaybackStream select_stream(int64_t id, const json& item) {
    PlaybackStream fallback;
    if (!item.contains("media") || !item.at("media").is_array()) return fallback;
    for (const auto& media : item.at("media")) {
        // Responses name the field "media_type"; accept "type" for older variants.
        auto type = json_text(media, "media_type");
        if (type.empty()) type = json_text(media, "type");
        const auto format = json_text(media, "format");
        if (type != u8"FULL" || (format != u8"FLAC_24" && format != u8"FLAC")) continue;
        if (format == u8"FLAC" && fallback.track_id) continue;
        const auto cipher = media.contains("cipher") ? json_text(media.at("cipher"), "type") : std::u8string{};
        if (cipher != u8"NONE" && cipher != u8"BF_CBC_STRIPE") continue;
        if (!media.contains("sources") || !media.at("sources").is_array()) continue;
        for (const auto& source : media.at("sources")) {
            auto url = json_text(source, "url");
            if (url.starts_with(u8"https://")) {
                PlaybackStream stream;
                stream.media_url = pfc::string8(bytes(url).c_str());
                stream.track_id = id;
                stream.encrypted = cipher == u8"BF_CBC_STRIPE";
                if (format == u8"FLAC_24") {
                    stream.format = StreamFormat::Flac24;
                    return stream;
                }
                // Keep the first usable FLAC while checking for a higher quality source.
                fallback = std::move(stream);
                break;
            }
        }
    }
    return fallback;
}

class DeezerPlayback final : public PlaybackProvider {
public:
    PlaybackStream resolve(const PlaybackRequest& request, DeezerApi& api, abort_callback& aborter) override {
        aborter.check();
        if (request.track_id <= 0 || request.quality != AudioQuality::Flac)
            throw exception_io_data("Foodeez only supports full-track native FLAC");
        const auto license = playback_license(api);
        auto song = api.gateway(u8"song.getData", {{"sng_id", request.track_id}});
        auto token = json_text(song, "TRACK_TOKEN");
        if (token.empty()) throw exception_io_data("Deezer did not return a track token");
        // song.getData can contain credits omitted from search and playlist rows.
        // Persist only parsed track fields, never the gateway response or token.
        try {
            auto details = parse_track_json(song);
            if (details.id == request.track_id) Cache::get().put_tracks({details});
        } catch (const std::exception&) {
            // Metadata caching is optional for playback.
        }
        const auto result = request_formats(api, license, {bytes(token)});
        if (result.contains("data") && result.at("data").is_array()) {
            for (const auto& item : result.at("data")) {
                auto selected = select_stream(request.track_id, item);
                if (selected.track_id) return selected;
            }
        }
        throw exception_io_data("Deezer did not provide a full-track FLAC stream. MP3 previews and other formats are not supported.");
    }
};
}

std::map<int64_t, PlaybackStream> catalog_streams(DeezerApi& api, const std::map<int64_t, std::string>& tokens) {
    std::map<int64_t, PlaybackStream> streams;
    if (tokens.empty()) return streams;
    std::vector<std::string> ordered;
    for (const auto& entry : tokens) ordered.push_back(entry.second);
    const auto response = request_formats(api, playback_license(api), ordered);
    const auto data = response.find("data");
    if (data == response.end() || !data->is_array() || data->size() != tokens.size())
        throw exception_io_data("Unexpected Deezer format response count");
    size_t i = 0;
    for (const auto& [id, token] : tokens) {
        const auto& row = data->at(i++);
        if (row.contains("track_token") && bytes(json_text(row, "track_token")) != token) continue;
        auto selected = select_stream(id, row);
        if (selected.track_id) streams.emplace(id, std::move(selected));
    }
    return streams;
}

PlaybackProvider& PlaybackProvider::get() { static DeezerPlayback instance; return instance; }
} // namespace foodeez
