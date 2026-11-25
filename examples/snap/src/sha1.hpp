// A streaming SHA-1, so that files of any size can be hashed in constant
// memory. (xitdb::sha1 takes its whole input at once, which suits the keys
// of a hash map but not the contents of a file.)
#ifndef SNAP_SHA1_HPP
#define SNAP_SHA1_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace snap {

using Digest = std::array<uint8_t, 20>;

class Sha1 {
public:
    void update(const char *data, size_t len) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(data);
        length_ += len;
        while (len > 0) {
            if (buffered_ == 0 && len >= sizeof buffer_) {
                block(bytes);
                bytes += sizeof buffer_;
                len -= sizeof buffer_;
                continue;
            }
            const size_t n = std::min(len, sizeof buffer_ - buffered_);
            std::memcpy(buffer_ + buffered_, bytes, n);
            buffered_ += n;
            bytes += n;
            len -= n;
            if (buffered_ == sizeof buffer_) {
                block(buffer_);
                buffered_ = 0;
            }
        }
    }

    /// Call once, after the last update.
    Digest finish() {
        // padding: a 1 bit, zeros up to 8 bytes short of a full block, then
        // the length of the message in bits
        const uint64_t bits = length_ * 8;
        const char one = '\x80';
        update(&one, 1);
        const char zero = 0;
        while (buffered_ != sizeof buffer_ - 8) update(&zero, 1);
        char length[8];
        for (int i = 0; i < 8; i++) length[i] = static_cast<char>(bits >> (56 - 8 * i));
        update(length, sizeof length);

        Digest digest;
        for (size_t i = 0; i < digest.size(); i++) digest[i] = static_cast<uint8_t>(state_[i / 4] >> (24 - 8 * (i % 4)));
        return digest;
    }

private:
    static uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

    void block(const uint8_t *p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = uint32_t{p[4 * i]} << 24 | uint32_t{p[4 * i + 1]} << 16 | uint32_t{p[4 * i + 2]} << 8 | uint32_t{p[4 * i + 3]};
        }
        for (int i = 16; i < 80; i++) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3], e = state_[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const uint32_t next = rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl(b, 30);
            b = a;
            a = next;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
    }

    uint32_t state_[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint8_t buffer_[64];
    size_t buffered_ = 0;
    uint64_t length_ = 0;
};

inline std::string hex(const Digest &digest) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const uint8_t byte : digest) {
        out += digits[byte >> 4];
        out += digits[byte & 15];
    }
    return out;
}

} // namespace snap

#endif // SNAP_SHA1_HPP
