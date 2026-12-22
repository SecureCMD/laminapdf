// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/security.h"

#include <algorithm>
#include <cstring>
#include <random>

#include "syntax/crypto.h"

namespace leyenda {

namespace {

constexpr uint8_t kPad[32] = {0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E,
                              0x56, 0xFF, 0xFA, 0x01, 0x08, 0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68,
                              0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A};

using Bytes = std::vector<uint8_t>;

// Algorithm 2.B (revision 6) or plain SHA-256 (revision 5): hash of the password, an 8-byte salt and,
// for owner checks, the 48-byte /U string.
Bytes hashR56(int r, const Bytes& pw, const uint8_t* salt, const uint8_t* udata, size_t ulen) {
    Bytes in(pw);
    in.insert(in.end(), salt, salt + 8);
    if (ulen) in.insert(in.end(), udata, udata + ulen);
    uint8_t K[64];
    crypto::sha256(in.data(), in.size(), K);
    size_t klen = 32;
    if (r == 5) return Bytes(K, K + 32);
    Bytes k1, e;
    for (int round = 0;; ++round) {
        k1.clear();
        for (int i = 0; i < 64; ++i) {
            k1.insert(k1.end(), pw.begin(), pw.end());
            k1.insert(k1.end(), K, K + klen);
            if (ulen) k1.insert(k1.end(), udata, udata + ulen);
        }
        e.resize(k1.size());
        crypto::Aes aes(K, 16);
        crypto::aesCbcEncrypt(aes, K + 16, k1.data(), k1.size(), e.data());
        int sum = 0;
        for (int i = 0; i < 16; ++i) sum += e[size_t(i)];
        switch (sum % 3) {
            case 0: crypto::sha256(e.data(), e.size(), K); klen = 32; break;
            case 1: crypto::sha384(e.data(), e.size(), K); klen = 48; break;
            default: crypto::sha512(e.data(), e.size(), K); klen = 64; break;
        }
        if (round >= 63 && e.back() <= uint8_t(round - 31)) break;
        if (round > 2000) break;  // hostile input cannot loop forever
    }
    return Bytes(K, K + 32);
}

Bytes padded(const Bytes& p) {
    Bytes b(p.begin(), p.begin() + long(std::min<size_t>(p.size(), 32)));
    b.insert(b.end(), kPad, kPad + (32 - b.size()));
    return b;
}

bool openR56(const StandardSecurity::Params& prm, Bytes pw, Bytes& key, bool& owner) {
    if (pw.size() > 127) pw.resize(127);
    const Bytes &U = prm.u, &O = prm.o;
    if (U.size() < 48 || O.size() < 48) return false;
    auto unwrap = [&](const Bytes& ik, const Bytes& wrapped) {
        if (wrapped.size() < 32) return false;
        crypto::Aes aes(ik.data(), 32);
        const uint8_t iv[16] = {0};
        key.resize(32);
        crypto::aesCbcDecrypt(aes, iv, wrapped.data(), 32, key.data());
        return true;
    };
    for (const Bytes& p : {pw, Bytes()}) {
        if (hashR56(prm.r, p, &U[32], nullptr, 0) == Bytes(U.begin(), U.begin() + 32)) {
            if (unwrap(hashR56(prm.r, p, &U[40], nullptr, 0), prm.ue)) return true;
        } else if (hashR56(prm.r, p, &O[32], U.data(), 48) == Bytes(O.begin(), O.begin() + 32)) {
            if (unwrap(hashR56(prm.r, p, &O[40], U.data(), 48), prm.oe)) return owner = true;
        }
    }
    return false;
}

bool openR24(const StandardSecurity::Params& prm, const Bytes& pw, Bytes& key, bool& owner) {
    const int n = prm.v == 1 ? 5 : std::clamp(prm.lengthBits / 8, 5, 16);
    const Bytes &U = prm.u, &O = prm.o;
    auto keyFor = [&](const Bytes& upw) {  // Algorithm 2
        Bytes b = padded(upw);
        b.insert(b.end(), O.begin(), O.begin() + long(std::min<size_t>(O.size(), 32)));
        for (int i = 0; i < 4; ++i) b.push_back(uint8_t(uint32_t(prm.p) >> (8 * i)));
        b.insert(b.end(), prm.id0.begin(), prm.id0.end());
        if (prm.r >= 4 && !prm.encryptMetadata) b.insert(b.end(), {0xff, 0xff, 0xff, 0xff});
        uint8_t h[16];
        crypto::md5(b.data(), b.size(), h);
        if (prm.r >= 3)
            for (int i = 0; i < 50; ++i) crypto::md5(h, size_t(n), h);
        return Bytes(h, h + n);
    };
    auto userOk = [&](const Bytes& k) {  // Algorithms 4 and 5
        if (U.size() < 16) return false;
        if (prm.r == 2) {
            Bytes t(kPad, kPad + 32);
            crypto::rc4(k.data(), k.size(), t.data(), t.size());
            return std::equal(t.begin(), t.begin() + 16, U.begin());
        }
        Bytes b(kPad, kPad + 32);
        b.insert(b.end(), prm.id0.begin(), prm.id0.end());
        uint8_t h[16];
        crypto::md5(b.data(), b.size(), h);
        for (int i = 0; i < 20; ++i) {
            Bytes ki(k);
            for (auto& x : ki) x ^= uint8_t(i);
            crypto::rc4(ki.data(), ki.size(), h, 16);
        }
        return std::equal(h, h + 16, U.begin());
    };
    for (const Bytes& p : {pw, Bytes()}) {
        Bytes k = keyFor(p);
        if (userOk(k)) {
            key = k;
            return true;
        }
        // Owner password (Algorithm 7): recover the user password from /O.
        uint8_t h[16];
        Bytes op = padded(p);
        crypto::md5(op.data(), op.size(), h);
        if (prm.r >= 3)
            for (int i = 0; i < 50; ++i) crypto::md5(h, 16, h);
        Bytes ok0(h, h + n), up(O.begin(), O.begin() + long(std::min<size_t>(O.size(), 32)));
        if (prm.r == 2) {
            crypto::rc4(ok0.data(), ok0.size(), up.data(), up.size());
        } else {
            for (int i = 19; i >= 0; --i) {
                Bytes ki(ok0);
                for (auto& x : ki) x ^= uint8_t(i);
                crypto::rc4(ki.data(), ki.size(), up.data(), up.size());
            }
        }
        k = keyFor(up);
        if (userOk(k)) {
            key = k;
            return owner = true;
        }
    }
    return false;
}

}  // namespace

std::unique_ptr<StandardSecurity> StandardSecurity::open(const Params& prm, const std::string& password) {
    Bytes pw(password.begin(), password.end());
    Bytes key;
    bool owner = false;
    bool ok = prm.r >= 5 ? openR56(prm, pw, key, owner) : openR24(prm, pw, key, owner);
    if (!ok) return nullptr;
    auto s = std::make_unique<StandardSecurity>();
    s->owner_ = owner;
    s->p_ = prm.p;
    s->key_ = std::move(key);
    if (s->key_.size() == 32) s->aesFile_ = std::make_unique<crypto::Aes>(s->key_.data(), 32);
    s->encryptMetadata_ = prm.encryptMetadata;
    s->stm_ = prm.v >= 4 ? prm.stm : RC4;
    s->str_ = prm.v >= 4 ? prm.str : RC4;
    return s;
}

// Algorithm 1: per-object key for RC4 and AESV2.
std::vector<uint8_t> StandardSecurity::objectKey(uint32_t num, uint32_t gen, bool aes) const {
    Bytes b(key_);
    for (int i = 0; i < 3; ++i) b.push_back(uint8_t(num >> (8 * i)));
    for (int i = 0; i < 2; ++i) b.push_back(uint8_t(gen >> (8 * i)));
    if (aes) b.insert(b.end(), {0x73, 0x41, 0x6c, 0x54});  // "sAlT"
    uint8_t h[16];
    crypto::md5(b.data(), b.size(), h);
    return Bytes(h, h + std::min<size_t>(key_.size() + 5, 16));
}

void StandardSecurity::decrypt(Method m, uint32_t num, uint32_t gen, const uint8_t* in, size_t len,
                               std::vector<uint8_t>& out) const {
    if (m == None) {
        out.assign(in, in + len);
        return;
    }
    if (m == RC4) {
        out.assign(in, in + len);
        Bytes k = objectKey(num, gen, false);
        crypto::rc4(k.data(), k.size(), out.data(), out.size());
        return;
    }
    out.clear();
    if (len < 32) return;  // IV and at least one block
    size_t body = (len - 16) / 16 * 16;
    if (m == AESV3 && aesFile_) {
        out.resize(body);
        crypto::aesCbcDecrypt(*aesFile_, in, in + 16, body, out.data());
    } else {
        Bytes k = m == AESV3 ? key_ : objectKey(num, gen, true);
        if (k.size() != 16 && k.size() != 24 && k.size() != 32) return;
        crypto::Aes aes(k.data(), int(k.size()));
        out.resize(body);
        crypto::aesCbcDecrypt(aes, in, in + 16, body, out.data());
    }
    if (!out.empty()) {  // PKCS#5 padding
        uint8_t p = out.back();
        if (p >= 1 && p <= 16 && p <= out.size()) out.resize(out.size() - p);
    }
}

void StandardSecurity::encrypt(Method m, uint32_t num, uint32_t gen, const uint8_t* in, size_t len,
                               std::vector<uint8_t>& out) const {
    if (m == None || m == RC4) {
        decrypt(m, num, gen, in, len, out);  // the same operation
        return;
    }
    Bytes k = m == AESV3 ? key_ : objectKey(num, gen, true);
    if (k.size() != 16 && k.size() != 24 && k.size() != 32) {
        out.clear();
        return;
    }
    uint8_t iv[16];
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    for (size_t i = 0; i < 16; i += 8) {
        const uint64_t r = rng();
        std::memcpy(iv + i, &r, 8);
    }
    const size_t padded = (len / 16 + 1) * 16;
    Bytes buf(in, in + len);
    buf.resize(padded, uint8_t(padded - len));
    out.resize(16 + padded);
    std::memcpy(out.data(), iv, 16);
    crypto::Aes aes(k.data(), int(k.size()));
    crypto::aesCbcEncrypt(aes, iv, buf.data(), padded, out.data() + 16);
}

}  // namespace leyenda
