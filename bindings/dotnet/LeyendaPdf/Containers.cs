// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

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
/// A PDF inside opens with <see cref="PdfDocument.Open(LeyendaContext, ReadOnlySpan{byte}, string?, CancelToken?, ProgressHandler?, StrictSpec, CompatSpec)"/>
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
    /// <summary>The container's bytes (its ZIP file).</summary>
    public byte[] Data { get; }

    private SignatureContainer(ContainerKind kind, string mimeType, IReadOnlyList<ContainerObject> objects,
                               IReadOnlyList<ContainerSignature> signatures, IReadOnlyList<ContainerManifest> manifests,
                               int? mainObject, string problems, byte[] data)
    {
        Data = data;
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
            return Read(a, data.ToArray());
        }
        finally
        {
            Native.lp_asic_close(a);
        }
    }

    private static unsafe SignatureContainer Read(IntPtr a, byte[] data)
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
                                      manifests, info.main_object < 0 ? null : info.main_object, Native.Utf8(info.problems) ?? "",
                                      data);
    }

    // A container handle the engine returned, read and closed.
    internal static unsafe SignatureContainer Take(IntPtr a)
    {
        try
        {
            long n = Native.lp_asic_data(a, null, 0);
            var bytes = new byte[Math.Max(n, 0)];
            fixed (byte* b = bytes) Native.lp_asic_data(a, b, (nuint)bytes.Length);
            return Read(a, bytes);
        }
        finally
        {
            Native.lp_asic_close(a);
        }
    }

    // This container open for the duration of the call.
    internal unsafe T WithHandle<T>(LeyendaContext context, Func<IntPtr, T> body)
    {
        ArgumentNullException.ThrowIfNull(context);
        ObjectDisposedException.ThrowIf(context.Handle.IsClosed, context);
        IntPtr a;
        fixed (byte* p = Data)
            LeyendaException.Check(Native.lp_asic_open_memory(context.Handle, p, (nuint)Data.Length, null, out a));
        try
        {
            return body(a);
        }
        finally
        {
            Native.lp_asic_close(a);
        }
    }

    private static byte[]? Z(string? s) => s is null ? null : Encoding.UTF8.GetBytes(s + "\0");

    /// <summary>A new container of <paramref name="files"/>, in order: ASiC-S takes exactly one. <paramref name="date"/>
    /// dates the entries (null: 1980-01-01).</summary>
    /// <exception cref="LeyendaException">A name that is not a relative file path, is reserved or repeats
    /// (<see cref="Status.Argument"/>).</exception>
    public static unsafe SignatureContainer Create(LeyendaContext context, ContainerKind kind,
                                                   IReadOnlyList<(string Name, byte[] Data)> files, DateTimeOffset? date = null)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentNullException.ThrowIfNull(files);
        ObjectDisposedException.ThrowIf(context.Handle.IsClosed, context);
        int count = files.Count;
        var handles = new List<GCHandle>(2 * count);
        var list = new AsicFileNative[Math.Max(count, 1)];
        try
        {
            for (int i = 0; i < count; ++i)
            {
                byte[] name = Z(files[i].Name ?? throw new ArgumentNullException(nameof(files)))!;
                byte[] data = files[i].Data ?? throw new ArgumentNullException(nameof(files));
                var hn = GCHandle.Alloc(name, GCHandleType.Pinned);
                handles.Add(hn);
                var hd = GCHandle.Alloc(data, GCHandleType.Pinned);
                handles.Add(hd);
                Native.lp_asic_file_init(ref list[i]);
                list[i].name = (byte*)hn.AddrOfPinnedObject();
                list[i].data = (void*)hd.AddrOfPinnedObject();
                list[i].length = (nuint)data.Length;
            }
            long time = date is DateTimeOffset d ? Math.Max(d.ToUnixTimeSeconds(), 0) : 0;
            IntPtr a;
            fixed (AsicFileNative* pf = list)
                LeyendaException.Check(Native.lp_asic_create(context.Handle, (int)kind, pf, count, time, out a));
            return Take(a);
        }
        finally
        {
            foreach (var h in handles) h.Free();
        }
    }

    /// <summary>Prepares a signature: ASiC-E, a new manifest of the objects signed and a signature over it beside any
    /// already there; ASiC-S, the one signature over its data object.</summary>
    /// <exception cref="LeyendaException">Options out of range, objects the container lacks, or an ASiC-S container
    /// that cannot take the signature (<see cref="Status.Argument"/>).</exception>
    public unsafe ContainerSigningSession PrepareSignature(LeyendaContext context, ContainerSigningOptions options)
    {
        ArgumentNullException.ThrowIfNull(options);
        return WithHandle(context, a =>
        {
            AsicSignOptionsNative n = default;
            Native.lp_asic_sign_options_init(ref n);
            n.digest = (int)options.Digest;
            n.key_type = (int)options.KeyType;
            n.policy = (int)options.Policy;
            n.commitment = (int)(options.Commitment ?? 0);
            n.time = options.OmitSigningTime ? -1 : options.Time is DateTimeOffset t ? Math.Max(t.ToUnixTimeSeconds(), 1) : 0;
            var handles = new List<GCHandle>();
            int chainCount = options.Chain.Count, objectCount = options.Objects?.Count ?? 0;
            var chain = new IntPtr[Math.Max(chainCount, 1)];
            var sizes = new nuint[Math.Max(chainCount, 1)];
            var objects = new IntPtr[Math.Max(objectCount, 1)];
            try
            {
                IntPtr Pin(byte[] b)
                {
                    var h = GCHandle.Alloc(b, GCHandleType.Pinned);
                    handles.Add(h);
                    return h.AddrOfPinnedObject();
                }
                for (int i = 0; i < chainCount; ++i)
                {
                    byte[] c = options.Chain[i] ?? throw new ArgumentNullException(nameof(options));
                    chain[i] = Pin(c);
                    sizes[i] = (nuint)c.Length;
                }
                for (int i = 0; i < objectCount; ++i)
                    objects[i] = Pin(Z(options.Objects![i] ?? throw new ArgumentNullException(nameof(options)))!);
                byte[]? root = Z(options.Rootfile), country = Z(options.Country), locality = Z(options.Locality),
                        tsa = Z(options.TsaPolicy);
                fixed (byte* cert = options.Certificate, pr = root, pc = country, pl = locality, pt = tsa)
                fixed (IntPtr* pch = chain, pob = objects)
                fixed (nuint* psz = sizes)
                {
                    n.certificate = cert;
                    n.certificate_size = (nuint)options.Certificate.Length;
                    n.chain = chainCount > 0 ? (void**)pch : null;
                    n.chain_sizes = chainCount > 0 ? psz : null;
                    n.chain_count = chainCount;
                    n.objects = options.Objects is null ? null : (byte**)pob;
                    n.object_count = objectCount;
                    n.rootfile = pr;
                    n.country = pc;
                    n.locality = pl;
                    n.tsa_policy = pt;
                    LeyendaException.Check(Native.lp_asic_sign_prepare(a, ref n, out AsicSignSessionHandle h));
                    return new ContainerSigningSession(h);
                }
            }
            finally
            {
                foreach (var h in handles) h.Free();
            }
        });
    }

    /// <summary>Prepares an archive time-stamp (B-LTA), whose token is the reply to the session's
    /// <see cref="ContainerSigningSession.TimestampRequest"/>: ASiC-E, a new archive manifest over every file;
    /// ASiC-S, an archive-time-stamp-v3 attribute of the signature.</summary>
    /// <exception cref="LeyendaException">No signatures (<see cref="Status.Argument"/>).</exception>
    public unsafe ContainerSigningSession PrepareTimestamp(LeyendaContext context, SignatureDigest digest = SignatureDigest.Sha256,
                                                           string? policy = null)
    {
        byte[]? p = Z(policy);
        return WithHandle(context, a =>
        {
            AsicTimestampOptionsNative n = default;
            Native.lp_asic_timestamp_options_init(ref n);
            n.digest = (int)digest;
            fixed (byte* pp = p)
            {
                n.policy = pp;
                LeyendaException.Check(Native.lp_asic_timestamp_prepare(a, ref n, out AsicSignSessionHandle h));
                return new ContainerSigningSession(h);
            }
        });
    }

    /// <summary>What the CAdES signatures' certificates need (B-LT); then <see cref="ApplyValidationData"/>.</summary>
    public ValidationData GetValidationData(LeyendaContext context) => WithHandle(context, a =>
    {
        LeyendaException.Check(Native.lp_asic_validation_begin(a, out ValidationHandle v));
        return new ValidationData(v);
    });

    /// <summary>A new container where signature <paramref name="signature"/> (null: each CAdES signature no archive
    /// manifest covers) holds every certificate, OCSP response and CRL <paramref name="validation"/> knows.</summary>
    /// <exception cref="LeyendaException">Nothing would change, or not such a signature (<see cref="Status.Argument"/>).</exception>
    public SignatureContainer ApplyValidationData(LeyendaContext context, ValidationData validation, int? signature = null)
    {
        ArgumentNullException.ThrowIfNull(validation);
        return WithHandle(context, a =>
        {
            LeyendaException.Check(Native.lp_asic_validation_apply(validation.Handle, a, signature ?? -1, out IntPtr r));
            return Take(r);
        });
    }
}

/// <summary>Commitment types (ETSI EN 319 122-1).</summary>
public enum CommitmentType
{
    /// <summary>Proof of origin.</summary>
    ProofOfOrigin = 1,
    /// <summary>Proof of receipt.</summary>
    ProofOfReceipt,
    /// <summary>Proof of delivery.</summary>
    ProofOfDelivery,
    /// <summary>Proof of sender.</summary>
    ProofOfSender,
    /// <summary>Proof of approval.</summary>
    ProofOfApproval,
    /// <summary>Proof of creation.</summary>
    ProofOfCreation,
}

/// <summary>What a container signature is made with (CAdES baseline B-B).</summary>
public sealed class ContainerSigningOptions(byte[] certificate, SignatureKeyType keyType)
{
    /// <summary>The signer's certificate, DER.</summary>
    public byte[] Certificate { get; } = certificate ?? throw new ArgumentNullException(nameof(certificate));
    /// <summary>The signer's key type.</summary>
    public SignatureKeyType KeyType { get; } = keyType;
    /// <summary>Further certificates to embed (the issuers), DER.</summary>
    public IReadOnlyList<byte[]> Chain { get; init; } = [];
    /// <summary>For the signature and the manifest's digests.</summary>
    public SignatureDigest Digest { get; init; } = SignatureDigest.Sha256;
    /// <summary>ASiC-E: the names of the data objects to sign; null: all of them.</summary>
    public IReadOnlyList<string>? Objects { get; init; }
    /// <summary>The object marked as the root file; null: the main object when it is signed.</summary>
    public string? Rootfile { get; init; }
    /// <summary>The signing-time attribute; null: now.</summary>
    public DateTimeOffset? Time { get; init; }
    /// <summary>Leaves the signing-time attribute out.</summary>
    public bool OmitSigningTime { get; init; }
    /// <summary>The signature policy.</summary>
    public SignaturePolicy Policy { get; init; }
    /// <summary>The commitment type; null: none.</summary>
    public CommitmentType? Commitment { get; init; }
    /// <summary>The signer's location: a country code (ISO 3166).</summary>
    public string? Country { get; init; }
    /// <summary>The signer's location: a locality.</summary>
    public string? Locality { get; init; }
    /// <summary>The time-stamp policy OID to ask for in <see cref="ContainerSigningSession.TimestampRequest"/>.</summary>
    public string? TsaPolicy { get; init; }
}

/// <summary>A signature or archive time-stamp being added to a container: the bytes to be signed, then the signature
/// value (and a time-stamp) and the signed container. It can be stored (<see cref="Stored"/>) and resumed
/// (<see cref="Load"/>) as long as the container stays the same.</summary>
public sealed class ContainerSigningSession : IDisposable
{
    internal readonly AsicSignSessionHandle Handle;

    internal ContainerSigningSession(AsicSignSessionHandle handle) => Handle = handle;

    /// <summary>A session stored before.</summary>
    /// <exception cref="LeyendaException">Not a session (<see cref="Status.Format"/>).</exception>
    public static unsafe ContainerSigningSession Load(ReadOnlySpan<byte> stored)
    {
        fixed (byte* p = stored)
        {
            LeyendaException.Check(Native.lp_asic_sign_session_load(p, (nuint)stored.Length, out AsicSignSessionHandle h));
            return new ContainerSigningSession(h);
        }
    }

    private unsafe byte[]? Data(int what)
    {
        long n = Native.lp_asic_sign_session_data(Handle, what, null, 0);
        if (n < 0) return null;
        var b = new byte[n];
        fixed (byte* p = b) Native.lp_asic_sign_session_data(Handle, what, p, (nuint)b.Length);
        return b;
    }

    /// <summary>The DER signed attributes: the message to sign as it is; null for an archive time-stamp.</summary>
    public byte[]? SignedAttributes => Data(0);
    /// <summary>Their digest, for keys that sign a digest.</summary>
    public byte[]? Digest => Data(1);
    /// <summary>The digest in a DigestInfo, for raw RSA PKCS#1 v1.5 keys; null for other keys.</summary>
    public byte[]? DigestInfo => Data(2);
    /// <summary>The session, to store and resume.</summary>
    public byte[] Stored => Data(3) ?? [];
    /// <summary>The signature file: the CMS once the value is set, or the archive time-stamp's token.</summary>
    public byte[]? Signature => Data(4);
    /// <summary>An RFC 3161 request: over the signature value once set (B-T), or over the archive manifest.</summary>
    public byte[]? TimestampRequest => Data(5);
    /// <summary>The manifest signed or time-stamped; null for ASiC-S.</summary>
    public byte[]? Manifest => Data(6);

    /// <summary>The signature value of the signed attributes.</summary>
    /// <param name="value">The signature value.</param>
    /// <param name="rawEcdsa">An ECDSA signature given as r and s, as key stores return it, not in DER.</param>
    public unsafe void SetSignature(ReadOnlySpan<byte> value, bool rawEcdsa = false)
    {
        fixed (byte* p = value)
            LeyendaException.Check(Native.lp_asic_sign_session_set_signature(Handle, p, (nuint)value.Length, rawEcdsa ? 1u : 0u));
    }

    /// <summary>The authority's reply (or the token alone) to <see cref="TimestampRequest"/>; its signature is not
    /// checked here.</summary>
    public unsafe void SetTimestamp(ReadOnlySpan<byte> reply)
    {
        fixed (byte* p = reply)
            LeyendaException.Check(Native.lp_asic_sign_session_set_timestamp(Handle, p, (nuint)reply.Length));
    }

    /// <summary>The signed container, from <paramref name="container"/> the one prepared: its entries as they are and the
    /// new ones after them.</summary>
    /// <exception cref="LeyendaException">Nothing set yet, or not the container prepared (<see cref="Status.Argument"/>).</exception>
    public SignatureContainer Write(LeyendaContext context, SignatureContainer container)
    {
        ArgumentNullException.ThrowIfNull(container);
        return container.WithHandle(context, a =>
        {
            LeyendaException.Check(Native.lp_asic_sign_session_write(Handle, a, out IntPtr r));
            return SignatureContainer.Take(r);
        });
    }

    /// <summary>Releases the session.</summary>
    public void Dispose() => Handle.Dispose();
}
