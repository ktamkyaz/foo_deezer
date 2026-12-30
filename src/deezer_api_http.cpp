#include "deezer_api.h"
#include "storage.h"

#include <Windows.h>
#include <winhttp.h>

#include <utility>

#pragma comment(lib, "winhttp.lib")

namespace foodeez {

DeezerApi::Response DeezerApi::request(const wchar_t* host, const wchar_t* path, const wchar_t* verb,
                                       const std::u8string& body,
                                       const std::vector<std::pair<std::u8string, std::u8string>>& headers,
                                       abort_callback& aborter) {
    Response response;
    aborter.check();
    HINTERNET session = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) throw exception_io_data("Cannot initialize Deezer HTTPS connection");
    auto close_session = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(session, WinHttpCloseHandle);
    HINTERNET connection = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!connection) throw exception_io_data("Cannot connect to Deezer");
    auto close_connection = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(connection, WinHttpCloseHandle);
    HINTERNET handle = WinHttpOpenRequest(connection, verb, path, nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!handle) throw exception_io_data("Cannot create Deezer HTTPS request");
    auto close_handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>(handle, WinHttpCloseHandle);
    WinHttpSetTimeouts(handle, 8000, 8000, 8000, 8000);
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    std::u8string request_headers;
    for (const auto& [name, value] : headers) {
        if (name.find_first_of(u8"\r\n") != std::u8string::npos || value.find_first_of(u8"\r\n") != std::u8string::npos)
            throw exception_io_data("Invalid Deezer request header");
        request_headers += name + u8": " + value + u8"\r\n";
    }
    std::wstring headers_w = wide_from_utf8(request_headers);

    const char* body_data = body.empty() ? nullptr : reinterpret_cast<const char*>(body.data());
    const DWORD body_size = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(handle,
                            headers_w.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers_w.c_str(),
                            headers_w.empty() ? 0 : -1,
                            const_cast<char*>(body_data), body_size, body_size, 0)) {
        aborter.check();
        throw exception_io_data("Deezer HTTPS request failed");
    }
    aborter.check();
    if (!WinHttpReceiveResponse(handle, nullptr)) {
        aborter.check();
        throw exception_io_data("Deezer did not respond");
    }

    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
        throw exception_io_data("Invalid Deezer HTTP response");
    response.status = status;
    for (DWORD index = 0; response.cookies.size() < 32;) {
        DWORD header_size = 0;
        if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_SET_COOKIE, WINHTTP_HEADER_NAME_BY_INDEX,
                                nullptr, &header_size, &index) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        std::wstring value(header_size / sizeof(wchar_t), L'\0');
        if (!WinHttpQueryHeaders(handle, WINHTTP_QUERY_SET_COOKIE, WINHTTP_HEADER_NAME_BY_INDEX,
                                 value.data(), &header_size, &index)) break;
        value.resize(header_size / sizeof(wchar_t));
        while (!value.empty() && (value.back() == L'\0' || value.back() == L'\r' || value.back() == L'\n')) value.pop_back();
        const auto pair_end = value.find(L';');
        const auto equals = value.find(L'=');
        if (equals != std::wstring::npos && equals > 0 && equals < pair_end) {
            const auto name = utf8_from_wide(std::wstring_view(value).substr(0, equals));
            const auto cookie = utf8_from_wide(std::wstring_view(value).substr(equals + 1, pair_end - equals - 1));
            if (name.size() <= 128 && cookie.size() <= 4096) response.cookies.emplace_back(name, cookie);
        }
    }
    if (status < 200 || status >= 300) {
        std::string host_name = utf8_from_wide(host).empty() ? std::string("Deezer") : bytes(utf8_from_wide(host));
        throw exception_io_data((host_name + " HTTP error " + std::to_string(status)).c_str());
    }

    std::u8string out;
    while (true) {
        aborter.check();
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(handle, &available)) {
            aborter.check(); throw exception_io_data("Deezer response was interrupted");
        }
        if (available == 0) break;
        if (out.size() + available > 32 * 1024 * 1024) throw exception_io_data("Deezer response exceeds the size limit");
        std::vector<uint8_t> buffer(available);
        DWORD read = 0;
        if (!WinHttpReadData(handle, buffer.data(), available, &read)) {
            aborter.check(); throw exception_io_data("Cannot read Deezer response");
        }
        if (read == 0) throw exception_io_data("Deezer response ended unexpectedly");
        out.insert(out.end(), buffer.begin(), buffer.begin() + read);
    }
    response.body = std::move(out);
    return response;
}

std::u8string DeezerApi::public_get(const std::u8string& path) {
    std::u8string path2 = u8"/" + path;
    std::wstring request_path = wide_from_utf8(path2);
    return request(L"api.deezer.com", request_path.c_str(), L"GET", {}, {}, aborter_).body;
}

json DeezerApi::parse_public(const std::u8string& body) {
    if (body.empty()) throw exception_io_data("Deezer returned an empty response");
    auto parsed = json::parse(body, nullptr, false);
    if (parsed.is_discarded()) throw exception_io_data("Deezer returned invalid JSON");
    if (parsed.is_object() && parsed.contains("error") && !parsed.at("error").empty()) {
        // Report identifiers only: error messages can echo request data or tokens.
        std::string detail;
        const auto& error = parsed.at("error");
        if (error.is_object()) {
            for (const auto& item : error.items()) {
                const auto& key = item.key();
                if (key.empty() || key.size() > 64 ||
                    key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos) continue;
                if (!detail.empty()) detail += ", ";
                detail += key;
                if (detail.size() >= 192) break;
            }
            if (error.contains("code") && error.at("code").is_number_integer())
                detail += (detail.empty() ? "code " : ", code ") + error.at("code").dump();
        }
        throw exception_io_data(("Deezer API error" + (detail.empty() ? std::string{} : ": " + detail)).c_str());
    }
    return parsed;
}

json DeezerApi::gateway(const std::u8string& method, const json& payload) {
    std::lock_guard lock(session_mutex_);
    if (arl_.empty()) throw exception_io_data("Deezer account is not configured");
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (method != u8"deezer.getUserData") ensure_session();
        try {
            auto parsed = gateway_request(method, payload);
            if (!parsed.contains("results")) throw exception_io_data("Invalid Deezer gateway response");
            auto results = parsed.at("results");
            if (method == u8"deezer.getUserData") {
                check_form_ = json_text(results, "checkForm");
                if (check_form_.empty()) check_form_ = json_text(results, "checkform");
                if (!results.contains("USER") || json_int(results.at("USER"), "USER_ID") <= 0 || check_form_.empty()) {
                    check_form_.clear();
                    throw exception_io_data("Deezer session expired or ARL is invalid");
                }
                user_data_ = results;
            }
            return results;
        } catch (const exception_io_data& e) {
            const std::string_view error = e.what();
            const bool retryable = error.find("VALID_TOKEN_REQUIRED") != std::string_view::npos ||
                error.find("NEED_USER_AUTH_REQUIRED") != std::string_view::npos ||
                error.find("GATEWAY_ERROR") != std::string_view::npos;
            if (attempt || method == u8"deezer.getUserData" || !retryable) throw;
            check_form_.clear();
            user_data_ = json{};
        }
    }
    throw exception_io_data("Deezer gateway retry did not complete");
}

json DeezerApi::gateway_request(const std::u8string& method, const json& payload) {
    // Match Deezer Desktop's legacy API: ARL is both the arl cookie and the sid query value.
    std::u8string path = u8"/ajax/gw-light.php?method=" + method + u8"&input=3&api_version=1.0&cid=" +
        utf8_from_int64(static_cast<int64_t>(GetTickCount64() % 1000000000ull));
    if (method == u8"deezer.getUserData") {
        path += u8"&api_token=";
    } else {
        path += u8"&api_token=" + url_encode(check_form_);
    }
    if (!arl_.empty()) path += u8"&arl=true&sid=" + url_encode(arl_);

    json request_body = payload.is_object() ? payload : json::object();
    std::u8string body = narrow_to_utf8(request_body.dump().c_str());
    std::vector<std::pair<std::u8string, std::u8string>> headers;
    headers.emplace_back(u8"Content-Type", u8"application/json");
    headers.emplace_back(u8"Accept", u8"application/json, text/plain, */*");
    headers.emplace_back(u8"Origin", u8"https://www.deezer.com");
    headers.emplace_back(u8"Referer", u8"https://www.deezer.com/");
    cookies_[u8"arl"] = arl_;
    cookies_[u8"comeback"] = u8"1";
    std::u8string cookie_header;
    for (const auto& [name, value] : cookies_) {
        if (!cookie_header.empty()) cookie_header += u8"; ";
        cookie_header += name + u8"=" + value;
    }
    headers.emplace_back(u8"Cookie", cookie_header);

    std::wstring request_path = wide_from_utf8(path);
    auto response = request(L"www.deezer.com", request_path.c_str(), L"POST", body, headers, aborter_);
    for (const auto& [name, value] : response.cookies) cookies_[name] = value;
    try { return parse_public(response.body); }
    catch (const exception_io_data& e) {
        throw exception_io_data((std::string(e.what()) + " (" + bytes(method) + ")").c_str());
    }
}

void DeezerApi::ensure_session() {
    std::lock_guard lock(session_mutex_);
    if (arl_.empty()) throw exception_io_data("Deezer account is not configured");
    if (!check_form_.empty()) return;
    gateway(u8"deezer.getUserData");
}

json DeezerApi::post_json(const wchar_t* host, const wchar_t* path, const json& payload) {
    std::lock_guard lock(session_mutex_);
    std::vector<std::pair<std::u8string, std::u8string>> headers = {
        {u8"Content-Type", u8"application/json"},
        {u8"Accept", u8"application/json, text/plain, */*"},
        {u8"Origin", u8"https://www.deezer.com"},
        {u8"Referer", u8"https://www.deezer.com/"},
    };
    if (!arl_.empty()) {
        cookies_[u8"arl"] = arl_;
        cookies_[u8"comeback"] = u8"1";
        std::u8string cookie_header;
        for (const auto& [name, value] : cookies_) {
            if (!cookie_header.empty()) cookie_header += u8"; ";
            cookie_header += name + u8"=" + value;
        }
        headers.emplace_back(u8"Cookie", cookie_header);
    }
    auto response = request(host, path, L"POST", narrow_to_utf8(payload.dump().c_str()), headers, aborter_);
    for (const auto& [name, value] : response.cookies) cookies_[name] = value;
    return parse_public(response.body);
}

std::vector<uint8_t> DeezerApi::fetch_cover(int64_t album_id, const std::u8string& url) {
    (void)album_id;
    if (url.empty()) return {};
    const auto key = bytes(url);
    auto cached = Cache::get().image(key);
    if (!cached.empty()) return cached;
    URL_COMPONENTSW parts{};
    parts.dwStructSize = sizeof(parts);
    std::wstring url_w = wide_from_utf8(url);
    parts.dwHostNameLength = 1;
    parts.dwUrlPathLength = 1;
    parts.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(url_w.c_str(), static_cast<DWORD>(url_w.size()), 0, &parts)) return {};
    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    if (parts.nScheme != INTERNET_SCHEME_HTTPS || parts.nPort != INTERNET_DEFAULT_HTTPS_PORT)
        throw exception_io_data("Artwork URL must use HTTPS");
    std::wstring path(parts.lpszUrlPath ? parts.lpszUrlPath : L"/", parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    const auto response = request(host.c_str(), path.c_str(), L"GET", {},
        {{u8"Accept", u8"image/jpeg, image/png, image/webp"}}, aborter_);
    const std::u8string_view image = response.body;
    const bool jpeg = image.size() >= 3 && image[0] == 0xff && image[1] == 0xd8 && image[2] == 0xff;
    const bool png = image.size() >= 8 && std::memcmp(image.data(), "\x89PNG\r\n\x1a\n", 8) == 0;
    const bool webp = image.size() >= 20 && image.starts_with(u8"RIFF") &&
        image.substr(8).starts_with(u8"WEBPVP8") && std::u8string_view(u8" LX").find(image[15]) != std::u8string_view::npos;
    if (!jpeg && !png && !webp) throw exception_io_data("Deezer did not return supported artwork");
    std::vector<uint8_t> data(image.begin(), image.end());
    Cache::get().put_image(key, data);
    return data;
}

Track DeezerApi::parse_track(const json& value, std::u8string view_key, int32_t position, int64_t added_at) {
    return parse_track_json(value, std::move(view_key), position, added_at);
}

} // namespace foodeez
