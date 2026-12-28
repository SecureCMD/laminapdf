// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;

namespace LeyendaPdf;

/// <summary>Key usages (RFC 5280).</summary>
[Flags]
public enum KeyUsage
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>Digital signature.</summary>
    DigitalSignature = 1,
    /// <summary>Non-repudiation (content commitment).</summary>
    NonRepudiation = 2,
    /// <summary>Key encipherment.</summary>
    KeyEncipherment = 4,
    /// <summary>Data encipherment.</summary>
    DataEncipherment = 8,
    /// <summary>Key agreement.</summary>
    KeyAgreement = 16,
    /// <summary>Certificate signing.</summary>
    KeyCertSign = 32,
    /// <summary>CRL signing.</summary>
    CrlSign = 64,
    /// <summary>Encipher only.</summary>
    EncipherOnly = 128,
    /// <summary>Decipher only.</summary>
    DecipherOnly = 256,
}

/// <summary>Qualified certificate types (EU).</summary>
[Flags]
public enum QualifiedTypes
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>Electronic signatures.</summary>
    ESign = 1,
    /// <summary>Electronic seals.</summary>
    ESeal = 2,
    /// <summary>Website authentication.</summary>
    Web = 4,
}

/// <summary>A certificate profile.</summary>
public enum CertificateProfile
{
    /// <summary>None recognised.</summary>
    None = 0,
    /// <summary>Spanish public sector: a public employee.</summary>
    PublicEmployee,
    /// <summary>An electronic seal (Spanish public sector, or qualified type eSeal).</summary>
    Seal,
    /// <summary>A website or electronic office.</summary>
    Website,
}

/// <summary>What a certificate says about its holder, as a person reads it. Strings are "" when absent.</summary>
public sealed record CertificateInfo
{
    /// <summary>RFC 4514: "CN=..., O=..., C=...".</summary>
    public string Subject { get; init; } = "";
    /// <summary>The issuer, RFC 4514.</summary>
    public string Issuer { get; init; } = "";
    /// <summary>The subject's common name.</summary>
    public string CommonName { get; init; } = "";
    /// <summary>The issuer's common name.</summary>
    public string IssuerCommonName { get; init; } = "";
    /// <summary>The holder's given name.</summary>
    public string GivenName { get; init; } = "";
    /// <summary>The holder's surnames.</summary>
    public string Surnames { get; init; } = "";
    /// <summary>The holder's tax or personal number (a Spanish NIF/NIE, for example), without its "IDCES-" style prefix.</summary>
    public string TaxId { get; init; } = "";
    /// <summary>The organisation.</summary>
    public string Organization { get; init; } = "";
    /// <summary>The organisation's identifier, without its "VATES-" style prefix.</summary>
    public string OrganizationId { get; init; } = "";
    /// <summary>E-mail address.</summary>
    public string Email { get; init; } = "";
    /// <summary>Serial number, hexadecimal.</summary>
    public string Serial { get; init; } = "";
    /// <summary>Start of validity.</summary>
    public DateTimeOffset NotBefore { get; init; }
    /// <summary>End of validity.</summary>
    public DateTimeOffset NotAfter { get; init; }
    /// <summary>Key usages; null when the certificate does not say.</summary>
    public LeyendaPdf.KeyUsage? KeyUsage { get; init; }
    /// <summary>A certification authority.</summary>
    public bool IsCa { get; init; }
    /// <summary>Issued by its own subject.</summary>
    public bool SelfSigned { get; init; }
    /// <summary>The key type; null for other keys.</summary>
    public SignatureKeyType? KeyType { get; init; }
    /// <summary>RSA modulus or EC curve size; 0 when not known.</summary>
    public int KeyBits { get; init; }
    /// <summary>A qualified certificate (EU).</summary>
    public bool Qualified { get; init; }
    /// <summary>Its key is on a qualified signature creation device.</summary>
    public bool Qscd { get; init; }
    /// <summary>Qualified certificate types.</summary>
    public LeyendaPdf.QualifiedTypes QualifiedTypes { get; init; }
    /// <summary>The profile recognised.</summary>
    public CertificateProfile Profile { get; init; }

    /// <summary>Reads a certificate, DER or PEM.</summary>
    public static unsafe CertificateInfo Read(ReadOnlySpan<byte> certificate)
    {
        IntPtr c;
        fixed (byte* p = certificate)
            LeyendaException.Check(Native.lp_certificate_open(p, (nuint)certificate.Length, out c));
        try
        {
            CertificateInfoNative i = default;
            Native.lp_certificate_info_init(ref i);
            LeyendaException.Check(Native.lp_certificate_get_info(c, ref i));
            return new CertificateInfo
            {
                Subject = Native.Utf8(i.subject),
                Issuer = Native.Utf8(i.issuer),
                CommonName = Native.Utf8(i.common_name),
                IssuerCommonName = Native.Utf8(i.issuer_common_name),
                GivenName = Native.Utf8(i.given_name),
                Surnames = Native.Utf8(i.surnames),
                TaxId = Native.Utf8(i.tax_id),
                Organization = Native.Utf8(i.organization),
                OrganizationId = Native.Utf8(i.organization_id),
                Email = Native.Utf8(i.email),
                Serial = Native.Utf8(i.serial),
                NotBefore = DateTimeOffset.FromUnixTimeSeconds(i.not_before),
                NotAfter = DateTimeOffset.FromUnixTimeSeconds(i.not_after),
                KeyUsage = i.has_key_usage != 0 ? (LeyendaPdf.KeyUsage)i.key_usage : null,
                IsCa = i.is_ca != 0,
                SelfSigned = i.self_signed != 0,
                KeyType = i.key_type < 0 ? null : (SignatureKeyType)i.key_type,
                KeyBits = i.key_bits,
                Qualified = i.qualified != 0,
                Qscd = i.qscd != 0,
                QualifiedTypes = (LeyendaPdf.QualifiedTypes)i.qc_types,
                Profile = (CertificateProfile)i.profile,
            };
        }
        finally
        {
            Native.lp_certificate_close(c);
        }
    }
}
