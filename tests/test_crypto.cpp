// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <string>
#include <vector>

#include "check.h"
#include "syntax/crypto.h"

using namespace leyenda;

namespace {
std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}
std::vector<uint8_t> unhex(const std::string& s) {
    std::vector<uint8_t> v;
    for (size_t i = 0; i + 1 < s.size(); i += 2) v.push_back(uint8_t(std::stoi(s.substr(i, 2), nullptr, 16)));
    return v;
}
const uint8_t* u8(const char* s) { return reinterpret_cast<const uint8_t*>(s); }
}  // namespace

TEST_CASE("crypto: MD5 (RFC 1321)") {
    uint8_t h[16];
    crypto::md5(u8(""), 0, h);
    CHECK(hex(h, 16) == "d41d8cd98f00b204e9800998ecf8427e");
    crypto::md5(u8("abc"), 3, h);
    CHECK(hex(h, 16) == "900150983cd24fb0d6963f7d28e17f72");
    const char* longMsg = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
    crypto::md5(u8(longMsg), 80, h);
    CHECK(hex(h, 16) == "57edf4a22be3c955ac49da2e2107b67a");
}

TEST_CASE("crypto: SHA-2 (FIPS 180-4)") {
    uint8_t h[64];
    crypto::sha256(u8("abc"), 3, h);
    CHECK(hex(h, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char* two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    crypto::sha256(u8(two), 56, h);
    CHECK(hex(h, 32) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    crypto::sha384(u8("abc"), 3, h);
    CHECK(hex(h, 48) ==
          "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
    crypto::sha512(u8("abc"), 3, h);
    CHECK(hex(h, 64) ==
          "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd"
          "454d4423643ce80e2a9ac94fa54ca49f");
}

TEST_CASE("crypto: SHA-1 (FIPS 180-4)") {
    uint8_t h[20];
    crypto::sha1(u8(""), 0, h);
    CHECK(hex(h, 20) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    crypto::sha1(u8("abc"), 3, h);
    CHECK(hex(h, 20) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    const char* two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    crypto::sha1(u8(two), 56, h);
    CHECK(hex(h, 20) == "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

TEST_CASE("crypto: hashes fed in pieces match the whole") {
    std::vector<uint8_t> data(1000);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 7 + (i >> 3));
    const crypto::Hash::Algorithm algos[] = {crypto::Hash::Sha1, crypto::Hash::Sha256, crypto::Hash::Sha384,
                                             crypto::Hash::Sha512};
    // every length around the block and padding boundaries, fed in uneven pieces
    for (size_t len : {size_t(0), size_t(1), size_t(55), size_t(56), size_t(63), size_t(64), size_t(65), size_t(111),
                       size_t(112), size_t(119), size_t(127), size_t(128), size_t(129), size_t(239), size_t(1000)}) {
        for (auto a : algos) {
            uint8_t whole[64], parts[64];
            switch (a) {
                case crypto::Hash::Sha1: crypto::sha1(data.data(), len, whole); break;
                case crypto::Hash::Sha256: crypto::sha256(data.data(), len, whole); break;
                case crypto::Hash::Sha384: crypto::sha384(data.data(), len, whole); break;
                case crypto::Hash::Sha512: crypto::sha512(data.data(), len, whole); break;
            }
            crypto::Hash h(a);
            for (size_t at = 0, step = 1; at < len; at += step, step = step * 3 % 97 + 1)
                h.update(data.data() + at, std::min(step, len - at));
            h.finish(parts);
            const size_t n = crypto::Hash::size(a);
            CHECK_MSG(hex(whole, n) == hex(parts, n), "length " + std::to_string(len) + " algorithm " + std::to_string(int(a)));
        }
    }
    uint8_t h[64];
    crypto::Hash s512(crypto::Hash::Sha512);
    s512.update(u8("abc"), 3);
    s512.finish(h);
    CHECK(hex(h, 64) == "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
}

TEST_CASE("crypto: RC4") {
    std::vector<uint8_t> b(u8("Plaintext"), u8("Plaintext") + 9);
    crypto::rc4(u8("Key"), 3, b.data(), b.size());
    CHECK(hex(b.data(), b.size()) == "bbf316e8d940af0ad3");
    crypto::rc4(u8("Key"), 3, b.data(), b.size());
    CHECK(std::string(b.begin(), b.end()) == "Plaintext");
}

TEST_CASE("crypto: AES (FIPS 197 appendix C) and CBC") {
    auto pt = unhex("00112233445566778899aabbccddeeff");
    struct Vec {
        const char* key;
        const char* ct;
    } vecs[] = {
        {"000102030405060708090a0b0c0d0e0f", "69c4e0d86a7b0430d8cdb78070b4c55a"},
        {"000102030405060708090a0b0c0d0e0f1011121314151617", "dda97ca4864cdfe06eaf70a0ec0d7191"},
        {"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", "8ea2b7ca516745bfeafc49904b496089"},
    };
    for (auto& v : vecs) {
        auto k = unhex(v.key);
        crypto::Aes aes(k.data(), int(k.size()));
        uint8_t ct[16], back[16];
        aes.encryptBlock(pt.data(), ct);
        CHECK(hex(ct, 16) == v.ct);
        aes.decryptBlock(ct, back);
        CHECK(hex(back, 16) == hex(pt.data(), 16));
    }
    // CBC round trip over several blocks.
    auto k = unhex("2b7e151628aed2a6abf7158809cf4f3c");
    auto iv = unhex("000102030405060708090a0b0c0d0e0f");
    crypto::Aes aes(k.data(), 16);
    auto msg = unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    std::vector<uint8_t> ct(msg.size()), back(msg.size());
    crypto::aesCbcEncrypt(aes, iv.data(), msg.data(), msg.size(), ct.data());
    CHECK(hex(ct.data(), ct.size()) == "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2");
    crypto::aesCbcDecrypt(aes, iv.data(), ct.data(), ct.size(), back.data());
    CHECK(back == msg);
}

TEST_CASE("crypto: AES hardware and portable paths agree") {
    // Keys of every size, CBC over lengths that exercise the 4-block and the single-block loops, in place too.
    std::vector<uint8_t> data(16 * 13);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 37 + 11);
    const uint8_t iv[16] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    for (int kb : {16, 24, 32}) {
        std::vector<uint8_t> key(static_cast<size_t>(kb));
        for (int i = 0; i < kb; ++i) key[size_t(i)] = uint8_t(i * 7 + kb);
        std::vector<uint8_t> enc[2], dec[2], inplace[2];
        for (int hw = 0; hw < 2; ++hw) {
            crypto::setAesHardware(hw == 1);
            crypto::Aes aes(key.data(), kb);
            enc[hw].resize(data.size());
            crypto::aesCbcEncrypt(aes, iv, data.data(), data.size(), enc[hw].data());
            dec[hw].resize(data.size());
            crypto::aesCbcDecrypt(aes, iv, enc[hw].data(), enc[hw].size(), dec[hw].data());
            inplace[hw] = enc[hw];
            crypto::aesCbcDecrypt(aes, iv, inplace[hw].data(), inplace[hw].size(), inplace[hw].data());
        }
        CHECK(enc[0] == enc[1]);
        CHECK(dec[0] == data && dec[1] == data);
        CHECK(inplace[0] == data && inplace[1] == data);
    }
    crypto::setAesHardware(true);
}
