// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// What a certificate says about its holder, as a person reads it: names, the tax identifier, validity, uses,
// qualified-certificate statements and the Spanish public-sector profiles.
#pragma once
#include <cstdint>
#include <string>

#include "sign/x509.h"

namespace leyenda::x509 {

struct Summary {
    enum Key : uint8_t { OtherKey, Rsa, Ec };
    enum Profile : uint8_t { NoProfile, PublicEmployee, Seal, Website };
    enum QcType : uint8_t { QcESign = 1, QcESeal = 2, QcWeb = 4 };

    std::string subject, issuer;           // RFC 4514
    std::string commonName, issuerCommonName;
    std::string givenName, surnames;       // surnames: both, space separated, when given apart
    std::string taxId;                     // NIF/NIE of the holder ("" when not found), prefixes removed
    std::string organization, organizationId;
    std::string email;
    std::string serial;                    // hex, upper case
    int64_t notBefore = 0, notAfter = 0;
    bool hasKeyUsage = false;
    uint16_t keyUsage = 0;                 // KeyUsage bits
    bool isCa = false;
    Key key = OtherKey;
    int keyBits = 0;                       // RSA modulus or EC curve size
    bool qualified = false;                // QcCompliance
    bool qscd = false;                     // QcSSCD: the key is on a qualified signature creation device
    uint8_t qcTypes = 0;                   // QcType bits
    Profile profile = NoProfile;
    bool selfSigned = false;
};

Summary summarize(const Certificate& c);

// Whether a Spanish DNI/NIF (8 digits and a letter) or NIE (X, Y or Z, 7 digits and a letter) with its check
// letter right starts at s[i].
bool spanishIdAt(std::string_view s, size_t i);

// A tax identifier as people write them: the "IDCES-", "VATES-" and similar prefixes removed, upper case.
std::string bareTaxId(std::string_view s);

}  // namespace leyenda::x509
