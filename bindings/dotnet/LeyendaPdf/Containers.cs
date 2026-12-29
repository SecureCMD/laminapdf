// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;

namespace LeyendaPdf;

/// <summary>The kind of a signature container.</summary>
public enum ContainerKind
{
    /// <summary>ASiC-S: one data object signed.</summary>
    Simple = 0,
    /// <summary>ASiC-E: manifests that list data objects, signed.</summary>
    Extended,
}

/// <summary>The format of a signature file of a container.</summary>
public enum ContainerSignatureFormat
{
    /// <summary>A CMS signature file (.p7s).</summary>
    Cades = 0,
    /// <summary>A time-stamp token file (.tst).</summary>
    Timestamp,
    /// <summary>An XML signature, listed but not checked.</summary>
    Xades,
    /// <summary>An evidence record (RFC 4998 or RFC 6283), listed but not checked.</summary>
    EvidenceRecord,
}

/// <summary>What a signature holds; each level needs the ones before it.</summary>
public enum ContainerSignatureLevel
{
    /// <summary>No signing-certificate attribute, or not CAdES.</summary>
    None = 0,
    /// <summary>Signed attributes with the signing certificate.</summary>
    BaselineB,
    /// <summary>A signature time-stamp.</summary>
    BaselineT,
    /// <summary>Revocation values.</summary>
    BaselineLT,
    /// <summary>An archive time-stamp: the attribute, or an archive manifest over the signature.</summary>
    BaselineLTA,
}

/// <summary>A file of a container outside META-INF.</summary>
/// <param name="Name">Its path in the container.</param>
/// <param name="MimeType">As a manifest gives it, else from the name's extension; "" when unknown.</param>
/// <param name="Data">Its bytes.</param>
/// <param name="SignatureCount">Signatures that cover it.</param>
public sealed record ContainerObject(string Name, string MimeType, byte[] Data, int SignatureCount);

/// <summary>A signature file of a container and its checks (not whether its certificate is trusted, in force or
/// revoked).</summary>
/// <param name="Name">Its file, e.g. "META-INF/signature.p7s".</param>
/// <param name="Format">CAdES, time-stamp token or XAdES.</param>
/// <param name="Manifest">The manifest it signs (ASiC-E); null when none.</param>
/// <param name="Covers">The data objects it covers, by index in <see cref="SignatureContainer.Objects"/>; none for a
/// counter-signature.</param>
/// <param name="Certificates">The certificates it embeds, DER, the signer's first (see <see cref="CertificateInfo"/>).</param>
/// <param name="Signer">The common name of the signer's certificate (the authority's for a token).</param>
/// <param name="SigningTime">The signing-time attribute, or a token's time; null when none.</param>
/// <param name="DigestAlgorithm">"SHA-256", "SHA-384"...; "" when not known.</param>
/// <param name="Level">What the signature holds.</param>
/// <param name="TimestampTime">The time of its signature time-stamp token; null without one.</param>
/// <param name="Timestamp">That token's imprint is the digest of the signature value, and its own signature verifies.</param>
/// <param name="Digest">The digest it signs (a token's imprint) is that of what it signs: the data object or its manifest.</param>
/// <param name="Value">Its value verifies with the public key of the signer's certificate.</param>
/// <param name="SigningCertificate">The signing-certificate attribute names that certificate.</param>
/// <param name="References">ASiC-E: each reference of its manifest has the digest of its file.</param>
/// <param name="Problems">Why checks failed or were not done; "" when none.</param>
public sealed record ContainerSignature(string Name, ContainerSignatureFormat Format, int? Manifest, IReadOnlyList<int> Covers,
                                        IReadOnlyList<byte[]> Certificates, string Signer, DateTimeOffset? SigningTime,
                                        string DigestAlgorithm, ContainerSignatureLevel Level, DateTimeOffset? TimestampTime,
                                        CheckResult Timestamp, CheckResult Digest, CheckResult Value,
                                        CheckResult SigningCertificate, CheckResult References, string Problems)
{
    /// <summary>A counter-signature: the signature whose value it signs (its <see cref="Digest"/> check is over that
    /// value); null otherwise.</summary>
    public int? CounterSignatureOf { get; init; }
}

/// <summary>A reference of a manifest to a file of the container.</summary>
/// <param name="Uri">As written.</param>
/// <param name="MimeType">"" when not given.</param>
/// <param name="DataObject">The data object it names; null for files in META-INF or missing ones.</param>
/// <param name="Found">The container has the file it names.</param>
/// <param name="Rootfile">Marked as the root file.</param>
/// <param name="Digest">The digest given is that of the file.</param>
public sealed record ContainerReference(string Uri, string MimeType, int? DataObject, bool Found, bool Rootfile, CheckResult Digest);

/// <summary>A manifest of an ASiC-E container.</summary>
/// <param name="Name">For example "META-INF/ASiCManifest.xml".</param>
/// <param name="IsArchive">An ASiCArchiveManifest.</param>
/// <param name="IsEvidenceRecord">An ASiCEvidenceRecordManifest: <paramref name="SignatureName"/> is an evidence record.</param>
/// <param name="SignatureName">The file its SigReference names.</param>
/// <param name="Signature">That file's signature; null when the container lacks it.</param>
/// <param name="References">Its references.</param>
/// <param name="ReferencesCheck">Each reference names a file of the container with the digest given.</param>
/// <param name="Problems">"" when none.</param>
public sealed record ContainerManifest(string Name, bool IsArchive, bool IsEvidenceRecord, string SignatureName, int? Signature,
                                       IReadOnlyList<ContainerReference> References, CheckResult ReferencesCheck, string Problems);

/// <summary>
/// An associated signature container (ETSI EN 319 162-1), read and checked: its data objects, manifests and signatures.
/// A PDF inside opens with <see cref="PdfDocument.Open(LeyendaContext, ReadOnlySpan{byte}, string?, CancelToken?, ProgressHandler?)"/>
/// on the data of <see cref="MainObject"/>.
/// </summary>
public sealed class SignatureContainer
{
    /// <summary>ASiC-S or ASiC-E.</summary>
    public ContainerKind Kind { get; }
    /// <summary>The mimetype entry; "" without one.</summary>
    public string MimeType { get; }
    /// <summary>The data objects.</summary>
    public IReadOnlyList<ContainerObject> Objects { get; }
    /// <summary>The signatures and time-stamp tokens, with their checks.</summary>
    public IReadOnlyList<ContainerSignature> Signatures { get; }
    /// <summary>The manifests (ASiC-E).</summary>
    public IReadOnlyList<ContainerManifest> Manifests { get; }
    /// <summary>The data object to show: the single object of ASiC-S, else the root file a manifest names, else the first
    /// PDF, else the only object; null when none.</summary>
    public int? MainObject { get; }
    /// <summary>What does not conform in the container itself; "" when nothing.</summary>
    public string Problems { get; }

    private SignatureContainer(ContainerKind kind, string mimeType, IReadOnlyList<ContainerObject> objects,
                               IReadOnlyList<ContainerSignature> signatures, IReadOnlyList<ContainerManifest> manifests,
                               int? mainObject, string problems)
    {
        Kind = kind;
        MimeType = mimeType;
        Objects = objects;
        Signatures = signatures;
        Manifests = manifests;
        MainObject = mainObject;
        Problems = problems;
    }

    /// <summary>Reads a container from bytes and checks its signatures. <paramref name="nameHint"/>, its file name, tells
    /// ASiC-S from ASiC-E by the extension when there is no mimetype entry.</summary>
    /// <exception cref="LeyendaException">Not a ZIP archive the limits accept, or not a container (<see cref="Status.Format"/>).</exception>
    public static unsafe SignatureContainer Open(LeyendaContext context, ReadOnlySpan<byte> data, string? nameHint = null)
    {
        ArgumentNullException.ThrowIfNull(context);
        ObjectDisposedException.ThrowIf(context.Handle.IsClosed, context);
        IntPtr a;
        fixed (byte* p = data)
            LeyendaException.Check(Native.lp_asic_open_memory(context.Handle, p, (nuint)data.Length, nameHint, out a));
        try
        {
            AsicInfoNative info = default;
            Native.lp_asic_info_init(ref info);
            LeyendaException.Check(Native.lp_asic_get_info(a, ref info));
            var objects = new List<ContainerObject>(Math.Max(0, info.object_count));
            for (int i = 0; i < info.object_count; ++i)
            {
                AsicObjectNative o = default;
                Native.lp_asic_object_init(ref o);
                LeyendaException.Check(Native.lp_asic_object_get(a, i, ref o));
                var bytes = new byte[checked((int)o.length)];
                fixed (byte* b = bytes) Native.lp_asic_object_data(a, i, b, (nuint)bytes.Length);
                objects.Add(new ContainerObject(Native.Utf8(o.name) ?? "", Native.Utf8(o.mime_type) ?? "", bytes, o.signature_count));
            }
            var signatures = new List<ContainerSignature>(Math.Max(0, info.signature_count));
            for (int i = 0; i < info.signature_count; ++i)
            {
                AsicSignatureNative s = default;
                Native.lp_asic_signature_init(ref s);
                LeyendaException.Check(Native.lp_asic_signature_get(a, i, ref s));
                var covers = new List<int>(Math.Max(0, s.cover_count));
                for (int k = 0; k < s.cover_count; ++k) covers.Add(Native.lp_asic_signature_covers(a, i, k));
                var certificates = new List<byte[]>(Math.Max(0, s.certificate_count));
                for (int k = 0; ; ++k)
                {
                    long n = Native.lp_asic_signature_certificate(a, i, k, null, 0);
                    if (n < 0) break;
                    var c = new byte[n];
                    fixed (byte* b = c) Native.lp_asic_signature_certificate(a, i, k, b, (nuint)c.Length);
                    certificates.Add(c);
                }
                signatures.Add(new ContainerSignature(
                    Native.Utf8(s.name) ?? "", (ContainerSignatureFormat)s.format, s.manifest < 0 ? null : s.manifest, covers,
                    certificates, Native.Utf8(s.signer) ?? "",
                    s.has_signing_time != 0 ? DateTimeOffset.FromUnixTimeSeconds(s.signing_time) : null,
                    Native.Utf8(s.digest_algorithm) ?? "", (ContainerSignatureLevel)s.level,
                    s.timestamped != 0 ? DateTimeOffset.FromUnixTimeSeconds(s.timestamp_time) : null,
                    (CheckResult)s.timestamp, (CheckResult)s.digest, (CheckResult)s.value, (CheckResult)s.signing_certificate,
                    (CheckResult)s.references, Native.Utf8(s.problems) ?? "")
                {
                    CounterSignatureOf = s.counter_signature_of < 0 ? null : s.counter_signature_of,
                });
            }
            var manifests = new List<ContainerManifest>(Math.Max(0, info.manifest_count));
            for (int i = 0; i < info.manifest_count; ++i)
            {
                AsicManifestNative m = default;
                Native.lp_asic_manifest_init(ref m);
                LeyendaException.Check(Native.lp_asic_manifest_get(a, i, ref m));
                var refs = new List<ContainerReference>(Math.Max(0, m.reference_count));
                for (int k = 0; k < m.reference_count; ++k)
                {
                    AsicReferenceNative r = default;
                    Native.lp_asic_reference_init(ref r);
                    LeyendaException.Check(Native.lp_asic_manifest_reference(a, i, k, ref r));
                    refs.Add(new ContainerReference(Native.Utf8(r.uri) ?? "", Native.Utf8(r.mime_type) ?? "",
                                                    r.@object < 0 ? null : r.@object, r.found != 0, r.rootfile != 0,
                                                    (CheckResult)r.digest));
                }
                manifests.Add(new ContainerManifest(Native.Utf8(m.name) ?? "", m.is_archive != 0, m.is_evidence_record != 0,
                                                    Native.Utf8(m.signature_name) ?? "",
                                                    m.signature < 0 ? null : m.signature, refs, (CheckResult)m.references,
                                                    Native.Utf8(m.problems) ?? ""));
            }
            return new SignatureContainer((ContainerKind)info.kind, Native.Utf8(info.mime_type) ?? "", objects, signatures,
                                          manifests, info.main_object < 0 ? null : info.main_object, Native.Utf8(info.problems) ?? "");
        }
        finally
        {
            Native.lp_asic_close(a);
        }
    }
}
