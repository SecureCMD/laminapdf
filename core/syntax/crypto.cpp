// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/crypto.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#if defined(LEYENDA_AES_ARM)
#include <arm_neon.h>
#elif defined(LEYENDA_AES_X86)
#include <immintrin.h>
#endif

namespace leyenda::crypto {
namespace {

inline uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint64_t ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

}  // namespace

// ---------------------------------------------------------------- MD5 (RFC 1321)
void md5(const uint8_t* data, size_t len, uint8_t out[16]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                              14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    std::vector<uint8_t> m(data, data + len);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    uint64_t bits = uint64_t(len) * 8;
    for (int i = 0; i < 8; ++i) m.push_back(uint8_t(bits >> (8 * i)));
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(m[off + 4 * i]) | uint32_t(m[off + 4 * i + 1]) << 8 | uint32_t(m[off + 4 * i + 2]) << 16 | uint32_t(m[off + 4 * i + 3]) << 24;
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
            else { f = c ^ (b | ~d); g = (7 * i) % 16; }
            uint32_t t = d;
            d = c; c = b;
            b = b + rol(a + f + K[i] + w[g], R[i]);
            a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 4; ++k) out[4 * i + k] = uint8_t(h[i] >> (8 * k));
}

// ---------------------------------------------------------------- SHA-2 (FIPS 180-4)
namespace {

const uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

void sha256Block(uint32_t h[8], const uint8_t* blk) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(blk[4 * i]) << 24 | uint32_t(blk[4 * i + 1]) << 16 | uint32_t(blk[4 * i + 2]) << 8 | uint32_t(blk[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

const uint32_t kSha256I[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

}  // namespace

void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    uint32_t h[8];
    memcpy(h, kSha256I, sizeof h);
    std::vector<uint8_t> m(data, data + len);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    uint64_t bits = uint64_t(len) * 8;
    for (int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (8 * i)));
    for (size_t off = 0; off < m.size(); off += 64) sha256Block(h, m.data() + off);
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < 4; ++k) out[4 * i + k] = uint8_t(h[i] >> (24 - 8 * k));
}

namespace {

const uint64_t kSha512K[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull,
    0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull,
    0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull, 0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull, 0x983e5152ee66dfabull,
    0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull,
    0x53380d139d95b3dfull, 0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull, 0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull,
    0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull,
    0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull,
    0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull,
    0x113f9804bef90daeull, 0x1b710b35131c471bull, 0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};

void sha512Block(uint64_t h[8], const uint8_t* blk) {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = 0;
        for (int k = 0; k < 8; ++k) w[i] = w[i] << 8 | blk[8 * i + k];
    }
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; ++i) {
        uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = hh + S1 + ch + kSha512K[i] + w[i];
        uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        uint64_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

const uint64_t kSha512I[8] = {0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
                              0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull};
const uint64_t kSha384I[8] = {0xcbbb9d5dc1059ed8ull, 0x629a292a367cd507ull, 0x9159015a3070dd17ull, 0x152fecd8f70e5939ull,
                              0x67332667ffc00b31ull, 0x8eb44a8768581511ull, 0xdb0c2e0d64f98fa7ull, 0x47b5481dbefa4fa4ull};

void sha512core(const uint8_t* data, size_t len, const uint64_t init[8], uint8_t* out, int outBytes) {
    uint64_t h[8];
    memcpy(h, init, sizeof h);
    std::vector<uint8_t> m(data, data + len);
    m.push_back(0x80);
    while (m.size() % 128 != 112) m.push_back(0);
    for (int i = 0; i < 8; ++i) m.push_back(0);  // high 64 bits of the length
    uint64_t bits = uint64_t(len) * 8;
    for (int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (8 * i)));
    for (size_t off = 0; off < m.size(); off += 128) sha512Block(h, m.data() + off);
    for (int i = 0; i < outBytes; ++i) out[i] = uint8_t(h[i / 8] >> (56 - 8 * (i % 8)));
}

}  // namespace

void sha512(const uint8_t* data, size_t len, uint8_t out[64]) { sha512core(data, len, kSha512I, out, 64); }

void sha384(const uint8_t* data, size_t len, uint8_t out[48]) { sha512core(data, len, kSha384I, out, 48); }

// ---------------------------------------------------------------- SHA-1 (FIPS 180-4)
namespace {

void sha1Block(uint32_t h[5], const uint8_t* blk) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(blk[4 * i]) << 24 | uint32_t(blk[4 * i + 1]) << 16 | uint32_t(blk[4 * i + 2]) << 8 | uint32_t(blk[4 * i + 3]);
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
        else { f = b ^ c ^ d; k = 0xca62c1d6; }
        const uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

const uint32_t kSha1I[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};

}  // namespace

void sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    Hash h(Hash::Sha1);
    h.update(data, len);
    h.finish(out);
}

// ---------------------------------------------------------------- hashes fed in pieces
Hash::Hash(Algorithm a) : algo_(a) {
    switch (a) {
        case Sha1: memcpy(s32_, kSha1I, sizeof kSha1I); break;
        case Sha256: memcpy(s32_, kSha256I, sizeof kSha256I); break;
        case Sha384: memcpy(s64_, kSha384I, sizeof kSha384I); break;
        case Sha512: memcpy(s64_, kSha512I, sizeof kSha512I); break;
    }
}

size_t Hash::size(Algorithm a) {
    switch (a) {
        case Sha1: return 20;
        case Sha256: return 32;
        case Sha384: return 48;
        case Sha512: return 64;
    }
    return 0;
}

void Hash::block(const uint8_t* b) {
    switch (algo_) {
        case Sha1: sha1Block(s32_, b); break;
        case Sha256: sha256Block(s32_, b); break;
        default: sha512Block(s64_, b); break;
    }
}

void Hash::update(const uint8_t* data, size_t len) {
    if (len == 0) return;
    const size_t bs = blockSize();
    total_ += len;
    if (fill_) {
        const size_t n = std::min(len, bs - fill_);
        memcpy(buf_ + fill_, data, n);
        fill_ += n;
        data += n;
        len -= n;
        if (fill_ < bs) return;
        block(buf_);
        fill_ = 0;
    }
    for (; len >= bs; data += bs, len -= bs) block(data);
    memcpy(buf_, data, len);
    fill_ = len;
}

void Hash::finish(uint8_t* out) {
    const size_t bs = blockSize(), lenBytes = bs == 64 ? 8 : 16;
    const uint64_t bits = total_ * 8;
    uint8_t pad[128 + 16] = {0x80};
    size_t n = (fill_ < bs - lenBytes ? bs - lenBytes : 2 * bs - lenBytes) - fill_;
    for (int i = 0; i < 8; ++i) pad[n + lenBytes - 1 - i] = uint8_t(bits >> (8 * i));
    // the high bits of a 128-bit length (SHA-384/512) are the top bits of the byte count
    if (lenBytes == 16) pad[n + 7] = uint8_t(total_ >> 61);
    const uint64_t keep = total_;
    update(pad, n + lenBytes);
    total_ = keep;
    const size_t outBytes = size(algo_);
    if (bs == 64)
        for (size_t i = 0; i < outBytes; ++i) out[i] = uint8_t(s32_[i / 4] >> (24 - 8 * (i % 4)));
    else
        for (size_t i = 0; i < outBytes; ++i) out[i] = uint8_t(s64_[i / 8] >> (56 - 8 * (i % 8)));
}

// ---------------------------------------------------------------- RC4
void rc4(const uint8_t* key, size_t keyLen, uint8_t* buf, size_t len) {
    if (keyLen == 0) return;
    uint8_t S[256];
    for (int i = 0; i < 256; ++i) S[i] = uint8_t(i);
    for (int i = 0, j = 0; i < 256; ++i) {
        j = (j + S[i] + key[size_t(i) % keyLen]) & 255;
        std::swap(S[i], S[j]);
    }
    int i = 0, j = 0;
    for (size_t k = 0; k < len; ++k) {
        i = (i + 1) & 255;
        j = (j + S[i]) & 255;
        std::swap(S[i], S[j]);
        buf[k] ^= S[(S[i] + S[j]) & 255];
    }
}

// ---------------------------------------------------------------- AES (FIPS 197), byte-oriented
namespace {
struct AesTables {
    uint8_t sbox[256], inv[256];
    AesTables() {
        // S-box from the multiplicative inverse in GF(2^8) followed by the affine transform.
        uint8_t p = 1, q = 1;
        do {
            p = uint8_t(p ^ (p << 1) ^ (p & 0x80 ? 0x1b : 0));      // p *= 3
            q ^= uint8_t(q << 1); q ^= uint8_t(q << 2); q ^= uint8_t(q << 4);  // q /= 3
            if (q & 0x80) q ^= 0x09;
            uint8_t x = uint8_t(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4));
            sbox[p] = uint8_t(x ^ 0x63);
        } while (p != 1);
        sbox[0] = 0x63;
        for (int i = 0; i < 256; ++i) inv[sbox[i]] = uint8_t(i);
    }
};
const AesTables& T() {
    static const AesTables t;
    return t;
}
inline uint8_t xt(uint8_t x) { return uint8_t((x << 1) ^ (x & 0x80 ? 0x1b : 0)); }
inline uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xt(a);
        b >>= 1;
    }
    return r;
}
}  // namespace

namespace {
bool detectAes() {
#if defined(LEYENDA_AES_ARM)
    return cpu::features().armAes;
#elif defined(LEYENDA_AES_X86)
    return cpu::features().aes;
#else
    return false;
#endif
}
std::atomic<bool>& aesHwFlag() {
    static std::atomic<bool> f{detectAes()};
    return f;
}

// The hardware builds: round keys as bytes (ek, from the first round on), and the keys of the equivalent
// inverse cipher (dk: the last round key, the inner ones through InvMixColumns, the first). Both instruction
// sets take the same tables. Each runs only on CPUs that report the instructions (see detectAes).
#if defined(LEYENDA_AES_ARM)
#if defined(__clang__)
#define LEYENDA_AES_TARGET __attribute__((target("aes")))
#else
#define LEYENDA_AES_TARGET __attribute__((target("+aes")))
#endif
LEYENDA_AES_TARGET void hwInverseKeys(const uint8_t (*ek)[16], uint8_t (*dk)[16], int nr) {
    vst1q_u8(dk[0], vld1q_u8(ek[nr]));
    for (int i = 1; i < nr; ++i) vst1q_u8(dk[i], vaesimcq_u8(vld1q_u8(ek[nr - i])));
    vst1q_u8(dk[nr], vld1q_u8(ek[0]));
}
LEYENDA_AES_TARGET inline uint8x16_t hwEnc(uint8x16_t s, const uint8_t (*k)[16], int nr) {
    for (int r = 0; r < nr - 1; ++r) s = vaesmcq_u8(vaeseq_u8(s, vld1q_u8(k[r])));
    return veorq_u8(vaeseq_u8(s, vld1q_u8(k[nr - 1])), vld1q_u8(k[nr]));
}
LEYENDA_AES_TARGET inline uint8x16_t hwDec(uint8x16_t s, const uint8_t (*k)[16], int nr) {
    for (int r = 0; r < nr - 1; ++r) s = vaesimcq_u8(vaesdq_u8(s, vld1q_u8(k[r])));
    return veorq_u8(vaesdq_u8(s, vld1q_u8(k[nr - 1])), vld1q_u8(k[nr]));
}
LEYENDA_AES_TARGET void hwEncBlock(const uint8_t (*k)[16], int nr, const uint8_t* in, uint8_t* out) {
    vst1q_u8(out, hwEnc(vld1q_u8(in), k, nr));
}
LEYENDA_AES_TARGET void hwDecBlock(const uint8_t (*k)[16], int nr, const uint8_t* in, uint8_t* out) {
    vst1q_u8(out, hwDec(vld1q_u8(in), k, nr));
}
// CBC decryption, four independent blocks at a time.
LEYENDA_AES_TARGET void hwCbcDecrypt(const uint8_t (*k)[16], int nr, const uint8_t* iv, const uint8_t* in, size_t len,
                                    uint8_t* out) {
    uint8x16_t prev = vld1q_u8(iv);
    size_t o = 0;
    for (; o + 64 <= len; o += 64) {
        uint8x16_t c0 = vld1q_u8(in + o), c1 = vld1q_u8(in + o + 16), c2 = vld1q_u8(in + o + 32), c3 = vld1q_u8(in + o + 48);
        uint8x16_t s0 = c0, s1 = c1, s2 = c2, s3 = c3;
        for (int r = 0; r < nr - 1; ++r) {
            const uint8x16_t kr = vld1q_u8(k[r]);
            s0 = vaesimcq_u8(vaesdq_u8(s0, kr)); s1 = vaesimcq_u8(vaesdq_u8(s1, kr));
            s2 = vaesimcq_u8(vaesdq_u8(s2, kr)); s3 = vaesimcq_u8(vaesdq_u8(s3, kr));
        }
        const uint8x16_t kl = vld1q_u8(k[nr - 1]), kf = vld1q_u8(k[nr]);
        vst1q_u8(out + o, veorq_u8(veorq_u8(vaesdq_u8(s0, kl), kf), prev));
        vst1q_u8(out + o + 16, veorq_u8(veorq_u8(vaesdq_u8(s1, kl), kf), c0));
        vst1q_u8(out + o + 32, veorq_u8(veorq_u8(vaesdq_u8(s2, kl), kf), c1));
        vst1q_u8(out + o + 48, veorq_u8(veorq_u8(vaesdq_u8(s3, kl), kf), c2));
        prev = c3;
    }
    for (; o + 16 <= len; o += 16) {
        uint8x16_t c = vld1q_u8(in + o);
        vst1q_u8(out + o, veorq_u8(hwDec(c, k, nr), prev));
        prev = c;
    }
}
#elif defined(LEYENDA_AES_X86)
#if defined(__clang__) || defined(__GNUC__)
#define LEYENDA_AES_TARGET __attribute__((target("aes,sse2")))
#else
#define LEYENDA_AES_TARGET  // MSVC takes the intrinsics in any function
#endif
LEYENDA_AES_TARGET inline __m128i ld(const uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
LEYENDA_AES_TARGET inline void st(uint8_t* p, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v); }
LEYENDA_AES_TARGET void hwInverseKeys(const uint8_t (*ek)[16], uint8_t (*dk)[16], int nr) {
    st(dk[0], ld(ek[nr]));
    for (int i = 1; i < nr; ++i) st(dk[i], _mm_aesimc_si128(ld(ek[nr - i])));
    st(dk[nr], ld(ek[0]));
}
LEYENDA_AES_TARGET inline __m128i hwEnc(__m128i s, const uint8_t (*k)[16], int nr) {
    s = _mm_xor_si128(s, ld(k[0]));
    for (int r = 1; r < nr; ++r) s = _mm_aesenc_si128(s, ld(k[r]));
    return _mm_aesenclast_si128(s, ld(k[nr]));
}
LEYENDA_AES_TARGET inline __m128i hwDec(__m128i s, const uint8_t (*k)[16], int nr) {
    s = _mm_xor_si128(s, ld(k[0]));
    for (int r = 1; r < nr; ++r) s = _mm_aesdec_si128(s, ld(k[r]));
    return _mm_aesdeclast_si128(s, ld(k[nr]));
}
LEYENDA_AES_TARGET void hwEncBlock(const uint8_t (*k)[16], int nr, const uint8_t* in, uint8_t* out) {
    st(out, hwEnc(ld(in), k, nr));
}
LEYENDA_AES_TARGET void hwDecBlock(const uint8_t (*k)[16], int nr, const uint8_t* in, uint8_t* out) {
    st(out, hwDec(ld(in), k, nr));
}
// CBC decryption, four independent blocks at a time.
LEYENDA_AES_TARGET void hwCbcDecrypt(const uint8_t (*k)[16], int nr, const uint8_t* iv, const uint8_t* in, size_t len,
                                    uint8_t* out) {
    __m128i prev = ld(iv);
    size_t o = 0;
    for (; o + 64 <= len; o += 64) {
        const __m128i c0 = ld(in + o), c1 = ld(in + o + 16), c2 = ld(in + o + 32), c3 = ld(in + o + 48);
        const __m128i k0 = ld(k[0]);
        __m128i s0 = _mm_xor_si128(c0, k0), s1 = _mm_xor_si128(c1, k0), s2 = _mm_xor_si128(c2, k0),
                s3 = _mm_xor_si128(c3, k0);
        for (int r = 1; r < nr; ++r) {
            const __m128i kr = ld(k[r]);
            s0 = _mm_aesdec_si128(s0, kr); s1 = _mm_aesdec_si128(s1, kr);
            s2 = _mm_aesdec_si128(s2, kr); s3 = _mm_aesdec_si128(s3, kr);
        }
        const __m128i kl = ld(k[nr]);
        st(out + o, _mm_xor_si128(_mm_aesdeclast_si128(s0, kl), prev));
        st(out + o + 16, _mm_xor_si128(_mm_aesdeclast_si128(s1, kl), c0));
        st(out + o + 32, _mm_xor_si128(_mm_aesdeclast_si128(s2, kl), c1));
        st(out + o + 48, _mm_xor_si128(_mm_aesdeclast_si128(s3, kl), c2));
        prev = c3;
    }
    for (; o + 16 <= len; o += 16) {
        const __m128i c = ld(in + o);
        st(out + o, _mm_xor_si128(hwDec(c, k, nr), prev));
        prev = c;
    }
}
#endif
}  // namespace

bool aesHardwareAvailable() { return detectAes(); }
void setAesHardware(bool enabled) { aesHwFlag() = enabled && detectAes(); }

Aes::Aes(const uint8_t* key, int keyBytes) {
    const AesTables& t = T();
    const int nk = keyBytes / 4;
    rounds_ = nk + 6;
    const int total = 4 * (rounds_ + 1);
    for (int i = 0; i < nk; ++i)
        rk_[i] = uint32_t(key[4 * i]) << 24 | uint32_t(key[4 * i + 1]) << 16 | uint32_t(key[4 * i + 2]) << 8 | key[4 * i + 3];
    uint8_t rcon = 1;
    for (int i = nk; i < total; ++i) {
        uint32_t x = rk_[i - 1];
        auto sub = [&](uint32_t v) {
            return uint32_t(t.sbox[v >> 24]) << 24 | uint32_t(t.sbox[(v >> 16) & 255]) << 16 | uint32_t(t.sbox[(v >> 8) & 255]) << 8 | t.sbox[v & 255];
        };
        if (i % nk == 0) {
            x = sub(rol(x, 8)) ^ (uint32_t(rcon) << 24);
            rcon = xt(rcon);
        } else if (nk > 6 && i % nk == 4) {
            x = sub(x);
        }
        rk_[i] = rk_[i - nk] ^ x;
    }
    hw_ = aesHwFlag().load(std::memory_order_relaxed);
#if defined(LEYENDA_AES_HW)
    if (hw_) {
        for (int r = 0; r <= rounds_; ++r)
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k) ek_[r][4 * c + k] = uint8_t(rk_[4 * r + c] >> (24 - 8 * k));
        hwInverseKeys(ek_, dk_, rounds_);
    }
#endif
}

void Aes::encryptBlock(const uint8_t in[16], uint8_t out[16]) const {
#if defined(LEYENDA_AES_HW)
    if (hw_) {
        hwEncBlock(ek_, rounds_, in, out);
        return;
    }
#endif
    const AesTables& t = T();
    uint8_t s[16];
    auto addKey = [&](int r) {
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k) s[4 * c + k] ^= uint8_t(rk_[4 * r + c] >> (24 - 8 * k));
    };
    memcpy(s, in, 16);
    addKey(0);
    for (int r = 1; r <= rounds_; ++r) {
        uint8_t u[16];
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k) u[4 * c + k] = t.sbox[s[4 * ((c + k) % 4) + k]];  // SubBytes + ShiftRows
        if (r != rounds_)
            for (int c = 0; c < 4; ++c) {  // MixColumns
                uint8_t a0 = u[4 * c], a1 = u[4 * c + 1], a2 = u[4 * c + 2], a3 = u[4 * c + 3];
                u[4 * c] = uint8_t(xt(a0) ^ xt(a1) ^ a1 ^ a2 ^ a3);
                u[4 * c + 1] = uint8_t(a0 ^ xt(a1) ^ xt(a2) ^ a2 ^ a3);
                u[4 * c + 2] = uint8_t(a0 ^ a1 ^ xt(a2) ^ xt(a3) ^ a3);
                u[4 * c + 3] = uint8_t(xt(a0) ^ a0 ^ a1 ^ a2 ^ xt(a3));
            }
        memcpy(s, u, 16);
        addKey(r);
    }
    memcpy(out, s, 16);
}

void Aes::decryptBlock(const uint8_t in[16], uint8_t out[16]) const {
#if defined(LEYENDA_AES_HW)
    if (hw_) {
        hwDecBlock(dk_, rounds_, in, out);
        return;
    }
#endif
    const AesTables& t = T();
    uint8_t s[16];
    auto addKey = [&](int r) {
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k) s[4 * c + k] ^= uint8_t(rk_[4 * r + c] >> (24 - 8 * k));
    };
    memcpy(s, in, 16);
    addKey(rounds_);
    for (int r = rounds_ - 1; r >= 0; --r) {
        uint8_t u[16];
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k) u[4 * ((c + k) % 4) + k] = t.inv[s[4 * c + k]];  // InvShiftRows + InvSubBytes
        memcpy(s, u, 16);
        addKey(r);
        if (r != 0)
            for (int c = 0; c < 4; ++c) {  // InvMixColumns
                uint8_t a0 = s[4 * c], a1 = s[4 * c + 1], a2 = s[4 * c + 2], a3 = s[4 * c + 3];
                s[4 * c] = uint8_t(mul(a0, 14) ^ mul(a1, 11) ^ mul(a2, 13) ^ mul(a3, 9));
                s[4 * c + 1] = uint8_t(mul(a0, 9) ^ mul(a1, 14) ^ mul(a2, 11) ^ mul(a3, 13));
                s[4 * c + 2] = uint8_t(mul(a0, 13) ^ mul(a1, 9) ^ mul(a2, 14) ^ mul(a3, 11));
                s[4 * c + 3] = uint8_t(mul(a0, 11) ^ mul(a1, 13) ^ mul(a2, 9) ^ mul(a3, 14));
            }
    }
    memcpy(out, s, 16);
}

void aesCbcEncrypt(const Aes& aes, const uint8_t iv[16], const uint8_t* in, size_t len, uint8_t* out) {
    uint8_t prev[16];
    memcpy(prev, iv, 16);
    for (size_t o = 0; o + 16 <= len; o += 16) {
        uint8_t b[16];
        for (int i = 0; i < 16; ++i) b[i] = in[o + size_t(i)] ^ prev[i];
        aes.encryptBlock(b, out + o);
        memcpy(prev, out + o, 16);
    }
}

void aesCbcDecrypt(const Aes& aes, const uint8_t iv[16], const uint8_t* in, size_t len, uint8_t* out) {
#if defined(LEYENDA_AES_HW)
    if (aes.hw_) {
        hwCbcDecrypt(aes.dk_, aes.rounds_, iv, in, len, out);
        return;
    }
#endif
    uint8_t prev[16], cur[16];
    memcpy(prev, iv, 16);
    for (size_t o = 0; o + 16 <= len; o += 16) {
        memcpy(cur, in + o, 16);
        aes.decryptBlock(cur, out + o);
        for (int i = 0; i < 16; ++i) out[o + size_t(i)] ^= prev[i];
        memcpy(prev, cur, 16);
    }
}

}  // namespace leyenda::crypto
