#include "deezer_stream.h"

#include "deezer_crypto.h"
#include "playback.h"

#include <winhttp.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <cwchar>

namespace foodeez {
namespace {

using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
constexpr t_filesize max_media_size = 256u * 1024 * 1024;
constexpr t_filesize window_size = 256u * 1024;

class MediaFile : public file_v2 {
public:
    MediaFile(const char* url, abort_callback& aborter, bool metadata_only = false) {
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
        if (parts.dwUrlPathLength) path_.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
        if (parts.dwExtraInfoLength) path_.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);

        session_.reset(WinHttpOpen(L"Foodeez", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session_) throw exception_io_data("Cannot initialize Deezer media connection");
        connection_.reset(WinHttpConnect(session_.get(), host.c_str(), parts.nPort, 0));
        if (!connection_) throw exception_io_data("Cannot connect to Deezer media host");
        load_window(0, aborter, metadata_only);
    }
    t_size read(void* buffer, t_size bytes, abort_callback& aborter) override {
        aborter.check();
        auto* out = static_cast<uint8_t*>(buffer);
        size_t done = 0;
        while (done < bytes && (size_ == filesize_invalid || position_ < size_)) {
            if (sequential_) {
                if (position_ >= first_.size()) read_sequential(aborter);
                if (position_ >= first_.size()) break;
            } else if (position_ >= first_.size() &&
                (position_ < window_start_ || position_ - window_start_ >= window_.size())) {
                load_window(position_ / window_size * window_size, aborter);
            }
            const bool first = position_ < first_.size();
            const auto& data = first ? first_ : window_;
            const auto offset = static_cast<size_t>(position_ - (first ? 0 : window_start_));
            const auto count = std::min(bytes - done, data.size() - offset);
            std::memcpy(out + done, data.data() + offset, count);
            position_ += count;
            done += count;
        }
        return done;
    }
    void write(const void*, t_size, abort_callback&) override { throw exception_io_denied(); }
    void resize(t_filesize, abort_callback&) override { throw exception_io_denied(); }
    t_filesize get_size(abort_callback& aborter) override { aborter.check(); return size_; }
    t_filesize get_position(abort_callback& aborter) override { aborter.check(); return position_; }
    void seek(t_filesize position, abort_callback& aborter) override {
        aborter.check();
        if ((size_ != filesize_invalid && position > size_) || position > max_media_size)
            throw exception_io_seek_out_of_range();
        while (sequential_ && position > first_.size() && sequential_request_) read_sequential(aborter);
        if (sequential_ && position > first_.size()) throw exception_io_seek_out_of_range();
        position_ = position;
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
    static DWORD receive(HINTERNET request, uint8_t* out, DWORD size, abort_callback& aborter) {
        aborter.check();
        DWORD got = 0;
        if (!WinHttpReadData(request, out, size, &got)) {
            aborter.check();
            throw exception_io_data("Cannot read Deezer media response");
        }
        aborter.check();
        return got;
    }
    void read_sequential(abort_callback& aborter) {
        if (!sequential_request_) return;
        std::array<uint8_t, 64 * 1024> buffer;
        auto read = receive(sequential_request_.get(), buffer.data(), static_cast<DWORD>(buffer.size()), aborter);
        if (!read) {
            if (size_ != filesize_invalid && first_.size() != size_) throw exception_io_data("Truncated Deezer media response");
            size_ = first_.size();
            sequential_request_.reset();
            return;
        }
        const auto limit = size_ == filesize_invalid ? max_media_size : size_;
        if (first_.size() + read > limit) throw exception_io_data("Deezer media exceeds its size limit");
        first_.insert(first_.end(), buffer.data(), buffer.data() + read);
    }
    void load_window(t_filesize start, abort_callback& aborter, bool metadata_only = false) {
        aborter.check();
        const auto length = metadata_only ? FlacMetadata{}.size() : start == 0 ? window_size : 4 * window_size;
        const auto end = std::min(start + length, size_) - 1;
        const auto range = L"Range: bytes=" + std::to_wstring(start) + L"-" + std::to_wstring(end);
        Handle request(WinHttpOpenRequest(connection_.get(), L"GET", path_.c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
        if (!request) throw exception_io_data("Cannot create Deezer media request");
        if (metadata_only) {
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy)))
                throw exception_io_data("Cannot restrict metadata request");
        }
        WinHttpSetTimeouts(request.get(), 8000, 8000, 8000, 8000);
        if (!WinHttpSendRequest(request.get(), range.c_str(), static_cast<DWORD>(range.size()),
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr)) {
            aborter.check();
            throw exception_io_data("Deezer media request failed");
        }
        aborter.check();
        DWORD status = 0, bytes = sizeof(status);
        if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &bytes, WINHTTP_NO_HEADER_INDEX))
            throw exception_io_data("Invalid Deezer media HTTP response");
        if (!metadata_only && status == 200 && start == 0 && size_ == filesize_invalid) {
            DWORD length = 0; bytes = sizeof(length);
            if (WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &length, &bytes, WINHTTP_NO_HEADER_INDEX)) {
                if (length > max_media_size) throw exception_io_data("Deezer media exceeds its size limit");
                size_ = length;
            }
            sequential_ = true;
            sequential_request_ = std::move(request);
            return;
        }
        if (metadata_only && (status == 401 || status == 403 || status == 429))
            throw MetadataAccessError("Deezer metadata access denied or rate limited");
        if (status != 206)
            throw exception_io_data(("Deezer media host returned HTTP " + std::to_string(status)).c_str());
        wchar_t header[128]{};
        bytes = sizeof(header);
        unsigned long long from = 0, to = 0, total = 0;
        wchar_t trailing = 0;
        if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX,
            header, &bytes, WINHTTP_NO_HEADER_INDEX) ||
            std::swscanf(header, L"bytes %llu-%llu/%llu%c", &from, &to, &total, &trailing) != 3 ||
            total == 0 || total > max_media_size || (metadata_only && total < 42) ||
            (size_ != filesize_invalid && total != size_) ||
            from != start || from >= total || to != std::min<t_filesize>(end, total - 1))
            throw exception_io_data("Invalid Deezer media Content-Range");
        std::vector<uint8_t> data(static_cast<size_t>(to - from + 1));
        for (size_t offset = 0; offset < data.size();) {
            auto got = receive(request.get(), data.data() + offset, static_cast<DWORD>(data.size() - offset), aborter);
            if (!got) throw exception_io_data("Truncated Deezer media range");
            offset += got;
        }
        size_ = total;
        if (!start) first_ = std::move(data);
        else { window_ = std::move(data); window_start_ = start; }
    }

    Handle session_{nullptr, WinHttpCloseHandle}, connection_{nullptr, WinHttpCloseHandle},
        sequential_request_{nullptr, WinHttpCloseHandle};
    std::wstring path_ = L"/";
    std::vector<uint8_t> first_, window_;
    t_filesize position_ = 0, window_start_ = 0, size_ = filesize_invalid;
    bool sequential_ = false;
};

} // namespace

bool apply_streaminfo(Track& track, const FlacMetadata& header, uint64_t file_size) {
    // FLAC marker, first block type STREAMINFO and its mandatory 34-byte length.
    if (std::memcmp(header.data(), "fLaC", 4) || (header[4] & 127) != 0 ||
        header[5] || header[6] || header[7] != 34 || file_size <= 42 || file_size > max_media_size) return false;
    uint64_t packed = 0;
    for (size_t i = 18; i < 26; ++i) packed = (packed << 8) | header[i];
    const auto rate = static_cast<int32_t>(packed >> 44);
    const auto depth = static_cast<int32_t>((packed >> 36) & 31) + 1;
    const auto samples = packed & ((uint64_t{1} << 36) - 1);
    if (rate < 8000 || rate > 768000 || depth < 4 || !samples) return false;
    const double seconds = static_cast<double>(samples) / rate;
    if (seconds < 0.1 || (track.duration_ms && std::abs(seconds - track.duration_ms / 1000.0) > 2.0)) return false;
    const auto bitrate = audio_math::bitrate_kbps(file_size, seconds);
    if (!bitrate || bitrate > INT32_MAX) return false;
    track.sample_rate = rate;
    track.bits_per_sample = depth;
    track.duration_ms = static_cast<int64_t>(std::llround(seconds * 1000));
    track.file_size = static_cast<int64_t>(file_size);
    track.bitrate = static_cast<int32_t>(bitrate);
    return true;
}

bool fetch_streaminfo(Track& track, const PlaybackStream& stream, abort_callback& aborter) {
    if (stream.track_id <= 0 || stream.track_id != track.id) return false;
    file::ptr source = new service_impl_t<MediaFile>(stream.media_url.c_str(), aborter, true);
    const auto size = source->get_size(aborter);
    FlacMetadata header{};
    source->read_object(header.data(), header.size(), aborter);
    if (stream.encrypted) {
        // Use the existing playback transform on scratch storage. Only metadata was requested.
        std::array<uint8_t, crypto::kStripeBlockSize> scratch{};
        std::copy(header.begin(), header.end(), scratch.begin());
        crypto::stripe_decrypt_unit(crypto::deezer_blowfish_key(track.id), 0, scratch.data(), scratch.size());
        std::copy_n(scratch.begin(), header.size(), header.begin());
    }
    return apply_streaminfo(track, header, size);
}

file::ptr open_deezer_flac(const PlaybackStream& stream, abort_callback& aborter) {
    file::ptr media = new service_impl_t<MediaFile>(stream.media_url, aborter);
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
