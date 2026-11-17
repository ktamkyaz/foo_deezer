#include "foodeez.h"

#include <Windows.h>
#include <Shlwapi.h>

namespace foodeez {

std::u8string narrow_to_utf8(const char* text) {
    return text ? reinterpret_cast<const char8_t*>(text) : std::u8string{};
}

pfc::string8 make_track_path(int64_t id) {
    pfc::string_formatter out;
    out << "deezer://track/" << pfc::format_int(id);
    return out;
}

pfc::string8 make_cover_path(int64_t album_id) {
    pfc::string_formatter out;
    out << "deezer-cover://" << pfc::format_int(album_id);
    return out;
}

std::string wide_from_utf8(std::u8string_view text) {
    if (text.empty()) return {};
    const char* begin = reinterpret_cast<const char*>(text.data());
    const int count = MultiByteToWideChar(CP_UTF8, 0, begin, static_cast<int>(text.size()), nullptr, 0);
    std::string out;
    if (count <= 0) return out;
    out.resize(count);
    MultiByteToWideChar(CP_UTF8, 0, begin, static_cast<int>(text.size()), out.data(), count);
    return out;
}

std::u8string utf8_from_wide(std::wstring_view text) {
    if (text.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::u8string out;
    if (count <= 0) return out;
    out.resize(count);
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), reinterpret_cast<char*>(out.data()), count, nullptr, nullptr);
    return out;
}


} // namespace foodeez
