#include "deezer_stream.h"

#include "deezer_crypto.h"
#include "playback.h"

#include <winhttp.h>
#include <algorithm>
#include <cstring>
#include <memory>

namespace foodeez {
namespace {

// Buffer the track in memory so the FLAC decoder can seek without CDN round trips.
std::vector<uint8_t> download_media(const char* url, abort_callback& aborter) {
    aborter.check();
    const auto wide_url = wide_from_utf8(narrow_to_utf8(url));
    URL_COMPONENTSW parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0, &parts) ||
        parts.nScheme != INTERNET_SCHEME_HTTPS || parts.nPort != INTERNET_DEFAULT_HTTPS_PORT ||
        !parts.dwHostNameLength)
        throw exception_io_data("Invalid Deezer HTTPS media URL");
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path = parts.dwUrlPathLength ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : L"/";
    if (parts.dwExtraInfoLength) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);

    using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
    Handle session(WinHttpOpen(L"Foodeez", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0), WinHttpCloseHandle);
    if (!session) throw exception_io_data("Cannot initialize Deezer media connection");
    Handle connection(WinHttpConnect(session.get(), host.c_str(), parts.nPort, 0), WinHttpCloseHandle);
    if (!connection) throw exception_io_data("Cannot connect to Deezer media host");
    Handle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
    if (!request) throw exception_io_data("Cannot create Deezer media request");
    WinHttpSetTimeouts(request.get(), 8000, 8000, 8000, 8000);
    if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        aborter.check();
        throw exception_io_data("Deezer media request failed");
    }
    aborter.check();
    if (!WinHttpReceiveResponse(request.get(), nullptr)) {
        aborter.check();
        throw exception_io_data("Deezer media host did not respond");
    }
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
        throw exception_io_data("Invalid Deezer media HTTP response");
    if (status != 200)
        throw exception_io_data(("Deezer media host returned HTTP " + std::to_string(status)).c_str());

    constexpr size_t max_size = 256u * 1024 * 1024;
    std::vector<uint8_t> data;
    std::array<uint8_t, 64 * 1024> buffer;
    for (;;) {
        aborter.check();
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            aborter.check();
            throw exception_io_data("Cannot read Deezer media response");
        }
        if (!read) break;
        if (read > max_size - data.size()) throw exception_io_data("Deezer media exceeds the size limit");
        data.insert(data.end(), buffer.data(), buffer.data() + read);
    }
    aborter.check();
    return data;
}

class MediaFile : public file_v2 {
public:
    explicit MediaFile(std::vector<uint8_t> data) : data_(std::move(data)) {}
    t_size read(void* buffer, t_size bytes, abort_callback& aborter) override {
        aborter.check();
        const auto count = std::min(bytes, data_.size() - position_);
        if (count) std::memcpy(buffer, data_.data() + position_, count);
        position_ += count;
        return count;
    }
    void write(const void*, t_size, abort_callback&) override { throw exception_io_denied(); }
    void resize(t_filesize, abort_callback&) override { throw exception_io_denied(); }
    t_filesize get_size(abort_callback& aborter) override { aborter.check(); return data_.size(); }
    t_filesize get_position(abort_callback& aborter) override { aborter.check(); return position_; }
    void seek(t_filesize position, abort_callback& aborter) override {
        aborter.check();
        if (position > data_.size()) throw exception_io_seek_out_of_range();
        position_ = static_cast<size_t>(position);
    }
    bool can_seek() override { return true; }
    bool get_content_type(pfc::string_base& out) override { out = "audio/flac"; return true; }
    void reopen(abort_callback& aborter) override { seek(0, aborter); }
    bool is_remote() override { return true; }
    t_filestats2 get_stats2(uint32_t, abort_callback& aborter) override {
        t_filestats2 stats;
        stats.m_size = get_size(aborter);
        stats.set_readonly(true);
        stats.set_remote();
        stats.set_file();
        return stats;
    }

private:
    std::vector<uint8_t> data_;
    size_t position_ = 0;
};

} // namespace

file::ptr open_deezer_flac(const PlaybackStream& stream, abort_callback& aborter) {
    file::ptr media = new service_impl_t<MediaFile>(download_media(stream.media_url, aborter));
    if (stream.encrypted) {
        media = new service_impl_t<DeezerStripeFile>(std::move(media), crypto::deezer_blowfish_key(stream.track_id));
    }
    unsigned char marker[4]{};
    media->read_object(marker, sizeof(marker), aborter);
    if (std::memcmp(marker, "fLaC", sizeof(marker)) != 0)
        throw exception_io_data("Deezer media is not native FLAC");
    media->reopen(aborter);
    return media;
}

DeezerStripeFile::DeezerStripeFile(file::ptr file, std::array<uint8_t, 16> key)
    : file_(std::move(file)), key_(std::move(key)) {}

void DeezerStripeFile::load_unit(uint64_t unit_index, abort_callback& p_abort) {
    constexpr t_filesize kUnitSize = t_filesize(crypto::kStripeBlockSize);
    const t_filesize target = t_filesize(unit_index) * kUnitSize;
    if (file_->get_position(p_abort) != target) file_->seek(target, p_abort);
    unit_size_ = 0;
    while (unit_size_ < crypto::kStripeBlockSize) {
        const t_size got = file_->read(unit_.data() + unit_size_, crypto::kStripeBlockSize - unit_size_, p_abort);
        if (got == 0) break;
        unit_size_ += got;
    }
    crypto::stripe_decrypt_unit(key_, unit_index, unit_.data(), unit_size_);
    unit_index_ = unit_index;
    unit_valid_ = true;
}

t_size DeezerStripeFile::read(void* p_buffer, t_size p_bytes, abort_callback& p_abort) {
    p_abort.check();
    if (p_bytes <= 0) return 0;
    t_size done = 0;
    auto* out = static_cast<uint8_t*>(p_buffer);
    while (done < p_bytes) {
        const uint64_t unit_index = uint64_t(position_ / t_filesize(crypto::kStripeBlockSize));
        const t_size offset = t_size(position_ % crypto::kStripeBlockSize);
        if (!unit_valid_ || unit_index_ != unit_index) {
            load_unit(unit_index, p_abort);
            if (unit_size_ == 0) break; // end of stream
        }
        if (offset >= unit_size_) break; // seeked past the final short block
        const t_size chunk = pfc::min_t<t_size>(p_bytes - done, unit_size_ - offset);
        std::memcpy(out + done, unit_.data() + offset, chunk);
        position_ += t_filesize(chunk);
        done += chunk;
        if (t_filesize(offset) + t_filesize(chunk) >= t_filesize(unit_size_)) unit_valid_ = false;
    }
    return done;
}

void DeezerStripeFile::write(const void*, t_size, abort_callback&) { throw exception_io_denied(); }

t_filesize DeezerStripeFile::get_size(abort_callback& p_abort) {
    p_abort.check();
    return file_->get_size(p_abort);
}

t_filesize DeezerStripeFile::get_position(abort_callback& p_abort) {
    p_abort.check();
    return position_;
}

void DeezerStripeFile::resize(t_filesize, abort_callback&) { throw exception_io_denied(); }

void DeezerStripeFile::seek(t_filesize p_position, abort_callback& p_abort) {
    const t_filesize size = get_size(p_abort);
    if (size != filesize_invalid && p_position > size) throw exception_io_seek_out_of_range();
    position_ = p_position;
    unit_valid_ = false;
}

bool DeezerStripeFile::can_seek() { return file_->can_seek(); }

bool DeezerStripeFile::get_content_type(pfc::string_base& p_out) { return file_->get_content_type(p_out); }

void DeezerStripeFile::reopen(abort_callback& p_abort) {
    p_abort.check();
    file_->reopen(p_abort);
    position_ = 0;
    unit_valid_ = false;
}

bool DeezerStripeFile::is_remote() { return file_->is_remote(); }

void DeezerStripeFile::on_idle(abort_callback& p_abort) { file_->on_idle(p_abort); }

t_filestats2 DeezerStripeFile::get_stats2(uint32_t s2flags, abort_callback& p_abort) {
    return file_->get_stats2_(s2flags, p_abort);
}

} // namespace foodeez
