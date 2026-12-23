// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Cryptographic primitives for the PDF standard security handler. Decryption only needs AES-CBC
// decryption; AES encryption is used by the revision 6 password hash. Small portable implementations; AES
// uses the CPU's AES instructions (ARMv8 AES, x86 AES-NI) when it has them, chosen at run time.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "cpu/cpu.h"

#if defined(LEYENDA_CPU_ARM64) && (defined(__clang__) || defined(__GNUC__))
#define LEYENDA_AES_ARM 1
#elif defined(LEYENDA_CPU_X86)
#define LEYENDA_AES_X86 1
#endif
#if defined(LEYENDA_AES_ARM) || defined(LEYENDA_AES_X86)
#define LEYENDA_AES_HW 1
#endif

namespace leyenda::crypto {

void md5(const uint8_t* data, size_t len, uint8_t out[16]);
void sha256(const uint8_t* data, size_t len, uint8_t out[32]);
void sha384(const uint8_t* data, size_t len, uint8_t out[48]);
void sha512(const uint8_t* data, size_t len, uint8_t out[64]);

// RC4 over 'buf' in place (encryption and decryption are the same).
void rc4(const uint8_t* key, size_t keyLen, uint8_t* buf, size_t len);

class Aes {
public:
    Aes(const uint8_t* key, int keyBytes);  // 16, 24 or 32
    void encryptBlock(const uint8_t in[16], uint8_t out[16]) const;
    void decryptBlock(const uint8_t in[16], uint8_t out[16]) const;

    bool hardware() const { return hw_; }

private:
    friend void aesCbcDecrypt(const Aes&, const uint8_t*, const uint8_t*, size_t, uint8_t*);
    uint32_t rk_[60];
    int rounds_;
    bool hw_ = false;
#if defined(LEYENDA_AES_HW)
    alignas(16) uint8_t ek_[15][16];  // hardware path: round keys as bytes, and the inverse-cipher keys
    alignas(16) uint8_t dk_[15][16];
#endif
};

// Whether Aes uses the CPU's AES instructions (exposed for tests: both paths must agree).
bool aesHardwareAvailable();
void setAesHardware(bool enabled);

// AES-CBC; 'len' a multiple of 16 (trailing partial block ignored).
void aesCbcEncrypt(const Aes& aes, const uint8_t iv[16], const uint8_t* in, size_t len, uint8_t* out);
void aesCbcDecrypt(const Aes& aes, const uint8_t iv[16], const uint8_t* in, size_t len, uint8_t* out);

}  // namespace leyenda::crypto
