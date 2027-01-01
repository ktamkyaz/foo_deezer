#pragma once

#include "foodeez.h"

#include "deezer_crypto.h"

#include <array>
#include <cstdint>

namespace foodeez {

struct PlaybackStream;
using FlacMetadata = std::array<uint8_t, 32>;
class MetadataAccessError : public exception_io_data {
public:
    using exception_io_data::exception_io_data;
};
bool apply_streaminfo(Track& track, const FlacMetadata& header, uint64_t file_size);
bool fetch_streaminfo(Track& track, const PlaybackStream& stream, abort_callback& aborter);
file::ptr open_deezer_flac(const PlaybackStream& stream, abort_callback& aborter);

// Read-only, seekable view of a Deezer BF_CBC_STRIPE media stream. Reads from
// the wrapped HTTPS file are transparently decrypted: every third 2048-byte
// block of the stream is Blowfish CBC encrypted and the final short block is
// cleartext. Because the stripe cipher preserves length and resets per block,
// plaintext offsets map one to one onto the wrapped file's offsets.
class DeezerStripeFile : public file_v2 {
public:
    DeezerStripeFile(file::ptr file, std::array<uint8_t, 16> key);

    t_size read(void* p_buffer, t_size p_bytes, abort_callback& p_abort) override;
    void write(const void* p_buffer, t_size p_bytes, abort_callback& p_abort) override;
    t_filesize get_size(abort_callback& p_abort) override;
    t_filesize get_position(abort_callback& p_abort) override;
    void resize(t_filesize p_size, abort_callback& p_abort) override;
    void seek(t_filesize p_position, abort_callback& p_abort) override;
    bool can_seek() override;
    bool get_content_type(pfc::string_base& p_out) override;
    void reopen(abort_callback& p_abort) override;
    bool is_remote() override;
    void on_idle(abort_callback& p_abort) override;
    t_filestats2 get_stats2(uint32_t s2flags, abort_callback& p_abort) override;

private:
    void load_unit(uint64_t unit_index, abort_callback& p_abort);

    file::ptr file_;
    std::array<uint8_t, crypto::kStripeBlockSize> unit_{};
    t_filesize position_ = 0;
    t_size unit_size_ = 0;
    uint64_t unit_index_ = 0;
    bool unit_valid_ = false;
    std::array<uint8_t, 16> key_{};
};

} // namespace foodeez
