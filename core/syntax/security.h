// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Standard security handler (ISO 32000-2 7.6.4), revisions 2 to 6: RC4, AES-128 and AES-256.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "syntax/crypto.h"

namespace leyenda {

class StandardSecurity {
public:
    enum Method : uint8_t { None, RC4, AESV2, AESV3 };

    // Values read from the encryption dictionary and the trailer, with strings already decoded.
    struct Params {
        int v = 0, r = 2, lengthBits = 40;
        Method stm = RC4, str = RC4;  // stream and string methods (V >= 4: from the crypt filters)
        Method eff = RC4;             // embedded file streams (V >= 4: /EFF, else as streams)
        bool encryptMetadata = true;
        int32_t p = 0;
        std::vector<uint8_t> o, u, oe, ue, id0;
    };

    // Authenticates 'password' as the user or the owner password; the empty password is tried as well.
    // Returns null if neither works.
    static std::unique_ptr<StandardSecurity> open(const Params& params, const std::string& password);

    void decrypt(Method m, uint32_t num, uint32_t gen, const uint8_t* in, size_t len, std::vector<uint8_t>& out) const;
    // The inverse, for writing objects: AES with a random initialisation vector and PKCS#5 padding.
    void encrypt(Method m, uint32_t num, uint32_t gen, const uint8_t* in, size_t len, std::vector<uint8_t>& out) const;
    // Opened with the owner password: the permissions (/P) do not restrict it.
    bool owner() const { return owner_; }
    int32_t permissions() const { return p_; }
    Method streamMethod() const { return stm_; }
    Method stringMethod() const { return str_; }
    bool encryptMetadata() const { return encryptMetadata_; }
    const std::vector<uint8_t>& fileKey() const { return key_; }

private:
    std::vector<uint8_t> objectKey(uint32_t num, uint32_t gen, bool aes) const;
    Method stm_ = RC4, str_ = RC4;
    bool encryptMetadata_ = true;
    bool owner_ = false;
    int32_t p_ = -1;
    std::vector<uint8_t> key_;
    std::unique_ptr<crypto::Aes> aesFile_;  // AES-256: one key for every object, expanded once
};

}  // namespace leyenda
