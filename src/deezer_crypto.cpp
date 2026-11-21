#include "deezer_crypto.h"

#include "blowfish_tables.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <windows.h>
#include <wincrypt.h>

namespace foodeez::crypto {
namespace {

const char kHexDigits[] = "0123456789abcdef";

} // namespace

std::string md5_hex(std::string_view data) {
    HCRYPTPROV provider = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
        throw std::runtime_error("Could not acquire MD5 provider");
    HCRYPTHASH hash = 0;
    if (!CryptCreateHash(provider, CALG_MD5, 0, 0, &hash)) {
        CryptReleaseContext(provider, 0);
        throw std::runtime_error("Could not create MD5 hash");
    }
    bool ok = true;
    size_t offset = 0;
    while (offset < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - offset, MAXDWORD));
        if (!CryptHashData(hash, reinterpret_cast<const BYTE*>(data.data() + offset), chunk, 0)) {
            ok = false;
            break;
        }
        offset += chunk;
    }
    BYTE digest[16]{};
    DWORD digest_size = sizeof(digest);
    if (ok) ok = CryptGetHashParam(hash, HP_HASHVAL, digest, &digest_size, 0) && digest_size == sizeof(digest);
    CryptDestroyHash(hash);
    CryptReleaseContext(provider, 0);
    if (!ok) throw std::runtime_error("Could not calculate MD5 hash");
    std::string hex;
    hex.reserve(32);
    for (const uint8_t value : digest) {
        hex.push_back(kHexDigits[value >> 4]);
        hex.push_back(kHexDigits[value & 15]);
    }
    return hex;
}

Blowfish::Blowfish(const uint8_t* key, size_t size) {
    std::copy(std::begin(kBlowfishP), std::end(kBlowfishP), p_);
    std::memcpy(s_, kBlowfishS, sizeof(s_));
    if (!key || size < 4) return;
    size_t key_offset = 0;
    for (uint32_t& entry : p_) {
        uint32_t word = 0;
        for (int i = 0; i < 4; ++i) {
            word = (word << 8) | key[key_offset];
            key_offset = (key_offset + 1) % size;
        }
        entry ^= word;
    }
    uint32_t left = 0;
    uint32_t right = 0;
    for (int i = 0; i < 18; i += 2) {
        const uint8_t in[8] = {static_cast<uint8_t>(left >> 24), static_cast<uint8_t>(left >> 16),
            static_cast<uint8_t>(left >> 8), static_cast<uint8_t>(left), static_cast<uint8_t>(right >> 24),
            static_cast<uint8_t>(right >> 16), static_cast<uint8_t>(right >> 8), static_cast<uint8_t>(right)};
        uint8_t out[8];
        encrypt_block(in, out);
        p_[i] = (static_cast<uint32_t>(out[0]) << 24) | (static_cast<uint32_t>(out[1]) << 16) |
            (static_cast<uint32_t>(out[2]) << 8) | static_cast<uint32_t>(out[3]);
        p_[i + 1] = (static_cast<uint32_t>(out[4]) << 24) | (static_cast<uint32_t>(out[5]) << 16) |
            (static_cast<uint32_t>(out[6]) << 8) | static_cast<uint32_t>(out[7]);
        left = p_[i];
        right = p_[i + 1];
    }
    for (int box = 0; box < 4; ++box) {
        for (int i = 0; i < 256; i += 2) {
            const uint8_t in[8] = {static_cast<uint8_t>(left >> 24), static_cast<uint8_t>(left >> 16),
                static_cast<uint8_t>(left >> 8), static_cast<uint8_t>(left), static_cast<uint8_t>(right >> 24),
                static_cast<uint8_t>(right >> 16), static_cast<uint8_t>(right >> 8),
                static_cast<uint8_t>(right)};
            uint8_t out[8];
            encrypt_block(in, out);
            s_[box][i] = (static_cast<uint32_t>(out[0]) << 24) | (static_cast<uint32_t>(out[1]) << 16) |
                (static_cast<uint32_t>(out[2]) << 8) | static_cast<uint32_t>(out[3]);
            s_[box][i + 1] = (static_cast<uint32_t>(out[4]) << 24) | (static_cast<uint32_t>(out[5]) << 16) |
                (static_cast<uint32_t>(out[6]) << 8) | static_cast<uint32_t>(out[7]);
            left = s_[box][i];
            right = s_[box][i + 1];
        }
    }
}

namespace {

uint32_t load_be32(const uint8_t* in) {
    return (static_cast<uint32_t>(in[0]) << 24) | (static_cast<uint32_t>(in[1]) << 16) |
        (static_cast<uint32_t>(in[2]) << 8) | static_cast<uint32_t>(in[3]);
}

void store_be32(uint8_t* out, uint32_t value) {
    out[0] = static_cast<uint8_t>(value >> 24);
    out[1] = static_cast<uint8_t>(value >> 16);
    out[2] = static_cast<uint8_t>(value >> 8);
    out[3] = static_cast<uint8_t>(value);
}

} // namespace

uint32_t Blowfish::round(uint32_t value) const {
    return ((s_[0][(value >> 24) & 0xff] + s_[1][(value >> 16) & 0xff]) ^ s_[2][(value >> 8) & 0xff]) +
        s_[3][value & 0xff];
}

void Blowfish::encrypt_block(const uint8_t in[8], uint8_t out[8]) const {
    uint32_t left = load_be32(in);
    uint32_t right = load_be32(in + 4);
    for (int i = 0; i < 16; ++i) {
        left ^= p_[i];
        right ^= round(left);
        std::swap(left, right);
    }
    std::swap(left, right); // undo the final swap
    right ^= p_[16];
    left ^= p_[17];
    store_be32(out, left);
    store_be32(out + 4, right);
}

void Blowfish::decrypt_block(const uint8_t in[8], uint8_t out[8]) const {
    uint32_t left = load_be32(in);
    uint32_t right = load_be32(in + 4);
    for (int i = 17; i >= 2; --i) {
        left ^= p_[i];
        right ^= round(left);
        std::swap(left, right);
    }
    std::swap(left, right);
    right ^= p_[1];
    left ^= p_[0];
    store_be32(out, left);
    store_be32(out + 4, right);
}

void stripe_decrypt_unit(const std::array<uint8_t, 16>& key, uint64_t unit_index, uint8_t* data, size_t size) {
    if (unit_index % kStripePeriod != 0 || size != kStripeBlockSize) return;
    const Blowfish blowfish(key.data(), key.size());
    std::array<uint8_t, 8> iv{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    for (size_t offset = 0; offset + 8 <= size; offset += 8) {
        uint8_t cipher[8];
        std::memcpy(cipher, data + offset, sizeof(cipher));
        uint8_t plain[8];
        blowfish.decrypt_block(cipher, plain);
        for (int byte = 0; byte < 8; ++byte) data[offset + byte] = static_cast<uint8_t>(plain[byte] ^ iv[byte]);
        std::memcpy(iv.data(), cipher, sizeof(iv));
    }
}

std::array<uint8_t, 16> deezer_blowfish_key(int64_t track_id) {
    // md5(decimal track id), then XOR the digest's two halves with Deezer's secret.
    constexpr char kSecret[] = "g4el58wc0zvf9na1";
    const std::string hex = md5_hex(std::to_string(track_id));
    std::array<uint8_t, 16> key{};
    for (size_t i = 0; i < key.size(); ++i)
        key[i] = static_cast<uint8_t>(hex[i] ^ hex[i + 16] ^ kSecret[i]);
    return key;
}

} // namespace foodeez::crypto
