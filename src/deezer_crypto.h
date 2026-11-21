#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace foodeez::crypto {

// Deezer's BF_CBC_STRIPE media encryption: the stream is a sequence of 2048
// byte blocks, and every third block (index 0, 3, 6, ...) is Blowfish CBC
// encrypted while it is a complete block. The final short block is cleartext.
constexpr size_t kStripeBlockSize = 2048;
constexpr uint64_t kStripePeriod = 3;

// Blowfish key bytes for the given Deezer track id.
std::array<uint8_t, 16> deezer_blowfish_key(int64_t track_id);

// MD5 digest as 32 lowercase hex characters (RFC 1321).
std::string md5_hex(std::string_view data);

// In-place Blowfish block cipher. Blocks are big-endian 8-byte values.
class Blowfish {
public:
    static constexpr size_t kBlockSize = 8;

    // Key sizes from 4 to 56 bytes are supported by the cipher.
    Blowfish(const uint8_t* key, size_t size);
    void encrypt_block(const uint8_t in[8], uint8_t out[8]) const;
    void decrypt_block(const uint8_t in[8], uint8_t out[8]) const;

private:
    uint32_t round(uint32_t value) const;
    uint32_t p_[18];
    uint32_t s_[4][256];
};

// Decrypts one 2048-byte stripe unit of a BF_CBC_STRIPE stream in place.
// Units outside the stripe, and the final short unit, are left untouched.
void stripe_decrypt_unit(const std::array<uint8_t, 16>& key, uint64_t unit_index, uint8_t* data, size_t size);

} // namespace foodeez::crypto