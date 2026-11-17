#include "deezer_api.h"

#include <Windows.h>
#include <winhttp.h>

#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <chrono>

#pragma comment(lib, "winhttp.lib")

namespace foodeez {
namespace {

std::u8string url_encode(std::u8string_view value) {
    std::u8string out;
    const char* hex = "0123456789ABCDEF";
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char8_t>(c));
        } else {
            char buf[4] = {};
            snprintf(buf, sizeof(buf), "%%%02X", c);
            out += reinterpret_cast<const char8_t*>(buf);
        }
    }
    return out;
}

std::u8string json_text(const json& value, std::string_view name) {
    if (!value.contains(name) || !value.at(name).is_string()) return {};
    const auto& text = value.at(name).get_ref<const std::string&>();
    return {reinterpret_cast<const char8_t*>(text.data()), text.size()};
}

int64_t json_int(const json& value, std::string_view name, int64_t fallback = 0) {
    if (!value.contains(name)) return fallback;
    const auto& item = value.at(name);
    if (item.is_number_integer()) return item.get<int64_t>();
    if (item.is_number_float()) return static_cast<int64_t>(item.get<double>());
    return fallback;
}

std::u8string cover_url(const json& album) {
    for (const char* key : {"cover_xl", "cover_big", "cover_medium"}) {
        if (album.contains(key) && album.at(key).is_string()) {
            const auto& value = album.at(key).get_ref<const std::string&>();
            return {reinterpret_cast<const char8_t*>(value.data()), value.size()};
        }
    }
    return {};
}

TrackList tracks_from_payload(const json& value) {
    TrackList result;
    int32_t position = 0;
    auto append = [&](const json& item) {
        const json& raw = item.contains("track") ? item.at("track") : item;
        Track track = DeezerApi::get().parse_track(raw, {}, position++, 0);
        if (track.id) result.push_back(std::move(track));
    };
    if (value.contains("data") && value.at("data").is_array()) {
        for (const auto& item : value.at("data")) append(item);
    } else if (value.is_array()) {
        for (const auto& item : value) append(item);
    }
    return result;
}

Response DeezerApi::request(const wchar_t* host, const wchar_t* path, const wchar_t* verb,
                            const std::u8string& body,
                            const std::vector<std::pair<std::u8string, std::u8string>>& headers,
                            abort_callback& aborter) {
    Response response;
    HINTERNET session = WinHttpOpen(L"foodeez/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return response;
    auto close_session = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(session, WinHttpCloseHandle);
    HINTERNET connection = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!connection) return response;
    auto close_connection = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(connection, WinHttpCloseHandle);
    HINTERNET handle = WinHttpOpenRequest(connection, verb, path, nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!handle) return response;
    auto close_handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(handle, WinHttpCloseHandle);

    pfc::string8 request_headers;
    for (const auto& [name, value] : headers) {
        request_headers << pfc::string8(reinterpret_cast<const char*>(name.data()), name.size()) << ": "
                        << pfc::string8(reinterpret_cast<const char*>(value.data()), value.size()) << "\r\n";
    }

    const char* body_data = body.empty() ? nullptr : reinterpret_cast<const char*>(body.data());
    const DWORD body_size = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(handle, request_headers.is_empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : request_headers,
                            request_headers.is_empty() ? 0 : -1, const_cast<char*>(body_data), body_size,
                            body_size, nullptr)) return response;
    if (!WinHttpReceiveResponse(handle, nullptr)) return response;

    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    response.status = status;

    std::u8string out;
    while (true) {
        aborter.check();
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(handle, &available) || available == 0) break;
        std::vector<uint8_t> buffer(available);
        DWORD read = 0;
        if (!WinHttpReadData(handle, buffer.data(), available, &read) || read == 0) break;
        out.insert(out.end(), buffer.begin(), buffer.begin() + read);
    }
    response.body = std::move(out);
    return response;
}

std::u8string DeezerApi::public_get(const std::u8string& path) {
    std::u8string host = u8"api.deezer.com";
    fb2k::pseudo_abort_t aborter;
    return request(L"api.deezer.com",
                   reinterpret_cast<const wchar_t*>(std::u8string(u8"/" + path).c_str()), L"GET", {}, {}, aborter).body;
}

Response DeezerApi::request(const wchar_t* host, const wchar_t* path, const wchar_t* verb,
                            const std::u8string& body,
                            const std::vector<std::pair<std::u8string, std::u8string>>& headers,
                            abort_callback& aborter) {
    Response response;
    HINTERNET session = WinHttpOpen(L"foodeez/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return response;

    auto close_session = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(session, WinHttpCloseHandle);
    HINTERNET connection = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!connection) return response;

    auto close_connection = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(connection, WinHttpCloseHandle);
    HINTERNET handle = WinHttpOpenRequest(connection, verb, path, nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!handle) return response;

    auto close_handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(handle, WinHttpCloseHandle);
    pfc::string8 request_headers;
    for (const auto& [name, value] : headers) {
        request_headers << pfc::string8(reinterpret_cast<const char*>(name.data()), name.size());
        request_headers << ": ";
        request_headers << pfc::string8(reinterpret_cast<const char*>(value.data()), value.size());
        request_headers << "\r\n";
    }

    const char* body_data = body.empty() ? nullptr : reinterpret_cast<const char*>(body.data());
    const DWORD body_size = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(handle, request_headers.is_empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : request_headers,
                            request_headers.is_empty() ? 0 : -1, const_cast<char*>(body_data), body_size,
                            body_size, nullptr)) {
        return response;
    }
    if (!WinHttpReceiveResponse(handle, nullptr)) return response;

    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    response.status = status;
    response.content_type = get_string(json::parse(R"({"type":"unknown"})"), "type"); // safe placeholder
    // Content type is not needed for current collection flows.
    std::u8string out;
    while (true) {
        aborter.check();
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(handle, &available) || available == 0) break;
        std::vector<uint8_t> buffer(available);
        DWORD read = 0;
        if (!WinHttpReadData(handle, buffer.data(), available, &read) || read == 0) break;
        out.insert(out.end(), buffer.begin(), buffer.begin() + read);
    }
    response.body = std::move(out);
    return response;
}

std::u8string DeezerApi::public_get(const std::u8string& path) {
    fb2k::pseudo_abort_t aborter;
    pfc::string8 host_utf8 = "api.deezer.com";
    pfc::string8 path_utf8 = path.c_str();
    std::wstring host = utf8_from_wide(std::wstring(reinterpret_cast<const wchar_t*>(host_utf8.toString())));
    std::wstring request_path = utf8_from_wide(std::wstring(reinterpret_cast<const wchar_t*>(path_utf8.toString())));
    return request(host.c_str(), request_path.c_str(), L"GET", {}, {}, aborter).body;
}

json DeezerApi::parse_public(const std::u8string& body) {
    if (body.empty()) return json::object();
    try {
        auto parsed = json::parse(body);
        if (parsed.contains("error") && parsed.at("error").is_object() && !parsed.at("error").empty()) {
            throw exception_io_data("Deezer API error");
        }
        return parsed;
    } catch (const std::exception&) {
        throw exception_io_data("Invalid Deezer API response");
    }
}

Track DeezerApi::parse_track(const json& value, std::u8string view_key, int32_t position, int64_t added_at) {
    Track out;
    out.id = json_int(value, "id");
    out.title = json_text(value, "title_short");
    if (out.title.empty()) out.title = json_text(value, "title");
    if (value.contains("artist")) {
        out.artist_id = json_int(value.at("artist"), "id");
        out.artist = json_text(value.at("artist"), "name");
    }
    if (value.contains("album")) {
        const auto& album = value.at("album");
        out.album_id = json_int(album, "id");
        out.album = json_text(album, "title");
        out.cover_url = cover_url(album);
        out.release_date = json_text(album, "release_date");
    }
    out.duration_ms = json_int(value, "duration") * 1000;
    out.track_no = static_cast<int32_t>(json_int(value, "track_position"));
    out.disc_number = json_int(value, "disk_number", 1);
    out.gain = -7.0;
    if (out.id) out.path = make_track_path(out.id);
    out.view_key = std::move(view_key);
    out.position = position;
    out.added_at = added_at;
    return out;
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
}

bool DeezerApi::has_arl() const { return !arl_.empty(); }

std::u8string DeezerApi::public_get(const std::u8string& path) {
    std::u8string path2 = u8"/" + path;
    fb2k::pseudo_abort_t aborter;
    return request(L"api.deezer.com", reinterpret_cast<const wchar_t*>(path.c_str()), L"GET", {}, {}, aborter).body;
}

json DeezerApi::parse_public(const std::u8string& body) {
    if (body.empty()) return json::object();
    auto parsed = json::parse(body);
    if (parsed.is_object() && parsed.contains("error") && parsed.at("error").is_object() && !parsed.at("error").empty()) {
        throw exception_io_data("Deezer API error");
    }
    return parsed;
}

json DeezerApi::gateway(const std::u8string& method, const json& payload) {
    if (arl_.empty()) throw exception_io_data("Deezer account is not configured");
    std::u8string host = u8"www.deezer.com";
    pfc::string_formatter path;
    path << "/ajax/gw-light.php?method=" << pfc::string8(reinterpret_cast<const char*>(method.data()), method.size())
         << "&input=3&api_version=1.0";
    if (method == u8"deezer.getUserData") path << "&api_token=";
    else path << "&api_token=" << pfc::url_encode(check_form_.c_str());
    path << "&cid=" << pfc::format_int(GetTickCount() % 1000000000)
         << "&arl=true&sid=" << pfc::string8(reinterpret_cast<const char*>(arl_.data()), arl_.size());

    json request_body = payload.is_object() ? payload : json::object();
    std::u8string body = json::dump(request, -1, false, json::error_handler_t::replace).c_str();
    std::vector<std::pair<std::u8string, std::u8string>> headers;
    headers.emplace_back(u8"Content-Type", u8"application/json");
    headers.emplace_back(u8"Cookie", u8"arl=" + arl_);
    auto response = request(L"www.deezer.com", path, L"POST", body, headers, fb2k::pseudo_abort);
    auto parsed = parse_public(response.body);
    if (method == u8"deezer.getUserData") {
        check_form_ = json_text(parsed, "checkForm");
    }
    return parsed;
}

json DeezerApi::get_user() {
    return parse_public(public_get(u8"user/me"));
}

std::vector<json> DeezerApi::get_child_accounts() {
    auto payload = gateway(u8"deezer.getChildAccounts");
    if (payload.contains("data")) return payload.at("data").get<std::vector<json>>();
    return {};
}

TrackList DeezerApi::favorite_tracks(int32_t limit, int32_t offset) {
    auto payload = parse_public(public_get(u8"user/me/tracks?limit=" + std::to_string(limit) + "&offset=" + std::to_string(offset)));
    return tracks_from_payload(payload);
}

TrackList DeezerApi::playlist_tracks(int64_t playlist_id, int32_t limit, int32_t offset) {
    auto payload = parse_public(public_get(u8"playlist/" + std::to_string(playlist_id) + "/tracks?limit=" + std::to_string(limit) + "&offset=" + std::to_string(offset)));
    return tracks_from_payload(payload);
}

TrackList DeezerApi::album_tracks(int64_t album_id, int32_t limit) {
    auto payload = parse_public(public_get(u8"album/" + std::to_string(album_id) + "/tracks?limit=" + std::to_string(limit)));
    return tracks_from_payload(payload);
}

TrackList DeezerApi::artist_top_tracks(int64_t artist_id, int32_t limit) {
    auto payload = parse_public(public_get(u8"artist/" + std::to_string(artist_id) + "/top?limit=" + std::to_string(limit)));
    return tracks_from_payload(payload);
}

TrackList DeezerApi::search_tracks(const std::u8string& query, int32_t limit, int32_t offset) {
    auto payload = parse_public(public_get(u8"search/track?q=" + url_encode(query) + "&limit=" + std::to_string(limit) + "&offset=" + std::to_string(offset)));
    return tracks_from_payload(payload);
}

std::vector<json> DeezerApi::favorite_playlists(int32_t limit) {
    auto payload = parse_public(public_get(u8"user/me/playlists?limit=" + std::to_string(limit)));
    if (payload.contains("data")) return payload.at("data").get<std::vector<json>>();
    return {};
}

std::vector<json> DeezerApi::favorite_albums(int32_t limit) {
    auto payload = parse_public(public_get(u8"user/me/albums?limit=" + std::to_string(limit)));
    if (payload.contains("data")) return payload.at("data").get<std::vector<json>>();
    return {};
}

std::vector<json> DeezerApi::followed_artists(int32_t limit) {
    auto payload = parse_public(public_get(u8"user/me/artists?limit=" + std::to_string(limit)));
    if (payload.contains("data")) return payload.at("data").get<std::vector<json>>();
    return {};
}

TrackList DeezerApi::flow(int32_t limit) {
    auto payload = gateway(u8"radio.getUserFlow", json{{"nb", limit}});
    return tracks_from_payload(payload);
}

TrackList DeezerApi::mix(int64_t mix_id, int32_t limit) {
    auto payload = parse_public(public_get(u8"radio/objects/smarttracklist/" + std::to_string(mix_id) + "/tracks?limit=" + std::to_string(limit)));
    return tracks_from_payload(payload);
}

Track DeezerApi::track(int64_t id) {
    auto payload = parse_public(public_get(u8"track/" + std::to_string(id)));
    return parse_track(payload);
}

std::vector<uint8_t> DeezerApi::fetch_cover(int64_t album_id, const std::u8string& url) {
    (void)album_id;
    if (url.empty()) return {};
    fb2k::pseudo_abort_t aborter;
    auto response = request(L"cdn-images.dzcdn.net", L"/images", L"GET", {}, {}, aborter);
    return {response.body.begin(), response.body.end()};
}

} // namespace foodeez
