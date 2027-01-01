// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Text;

namespace LeyendaPdf;

/// <summary>The digest a signature is made with.</summary>
public enum SignatureDigest
{
    /// <summary>SHA-256.</summary>
    Sha256 = 0,
    /// <summary>SHA-384.</summary>
    Sha384 = 1,
    /// <summary>SHA-512.</summary>
    Sha512 = 2,
}

/// <summary>The signer's key type.</summary>
public enum SignatureKeyType
{
    /// <summary>RSA PKCS#1 v1.5.</summary>
    Rsa = 0,
    /// <summary>RSASSA-PSS, MGF1 and salt with the signature's digest.</summary>
    RsaPss = 1,
    /// <summary>ECDSA.</summary>
    Ecdsa = 2,
}

/// <summary>What a certification signature allows afterwards.</summary>
public enum Certification
{
    /// <summary>No changes.</summary>
    NoChanges = 1,
    /// <summary>Form filling and signing.</summary>
    FormFilling = 2,
    /// <summary>Form filling, signing and annotations.</summary>
    Annotations = 3,
}

/// <summary>What to know before signing: certification, and whether earlier signatures still hold. Indices are those
/// of <see cref="PdfDocument.Signatures"/>; null when none. Digests and signature values are checked against the signer's
/// certificate; whether that certificate is trusted, in force or revoked is not.</summary>
/// <param name="Certified">The certification signature's level; null when the document is not certified.</param>
/// <param name="MaySign">A further signature is allowed (not certified with no changes allowed).</param>
/// <param name="MayCertify">A certification signature is allowed (nothing signed yet).</param>
/// <param name="SignedCount">Signatures with a value.</param>
/// <param name="DigestMismatches">Signatures whose signed bytes no longer have the digest they signed.</param>
/// <param name="FirstDigestMismatch">The first of them.</param>
/// <param name="Unchecked">Signatures whose digest could not be checked.</param>
/// <param name="NotAllowed">Signatures followed by changes they do not allow; with page content changed, a possible shadow attack.</param>
/// <param name="FirstNotAllowed">The first of them.</param>
/// <param name="ContentChanged">Signatures followed by changes to page contents.</param>
/// <param name="FirstContentChanged">The first of them.</param>
/// <param name="Uncovered">Signatures whose byte range does not end where a revision ends.</param>
/// <param name="FirstUncovered">The first of them.</param>
public sealed record SigningCheck(Certification? Certified, bool MaySign, bool MayCertify, int SignedCount, int DigestMismatches,
                                  int? FirstDigestMismatch, int Unchecked, int NotAllowed, int? FirstNotAllowed,
                                  int ContentChanged, int? FirstContentChanged, int Uncovered, int? FirstUncovered)
{
    /// <summary>Signatures whose value does not verify with the signer's certificate.</summary>
    public int ValueFailures { get; init; }
    /// <summary>The first of them.</summary>
    public int? FirstValueFailure { get; init; }
    /// <summary>Signatures whose value could not be checked (no certificate, an algorithm not handled).</summary>
    public int ValuesUnchecked { get; init; }
}

/// <summary>A signature policy.</summary>
public enum SignaturePolicy
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>The Spanish government's AGE policy v1.9 (OID 2.16.724.1.3.1.1.2.1.9).</summary>
    Age1_9 = 1,
}

/// <summary>What a signature is made with and where it goes.</summary>
/// <param name="certificate">The signer's certificate, DER.</param>
/// <param name="keyType">The signer's key type.</param>
public sealed class SigningOptions(byte[] certificate, SignatureKeyType keyType)
{
    /// <summary>The signer's certificate, DER.</summary>
    public byte[] Certificate { get; } = certificate ?? throw new ArgumentNullException(nameof(certificate));
    /// <summary>The signer's key type.</summary>
    public SignatureKeyType KeyType { get; } = keyType;
    /// <summary>Further certificates to embed (the issuers), DER.</summary>
    public IReadOnlyList<byte[]> Chain { get; init; } = [];
    /// <summary>The digest.</summary>
    public SignatureDigest Digest { get; init; } = SignatureDigest.Sha256;
    /// <summary>An unsigned signature field's full name; when no field has it, a new field of that name. Null: a new
    /// field named "Signature1" (or the next number free).</summary>
    public string? Field { get; init; }
    /// <summary>A new field's widget: its page.</summary>
    public int Page { get; init; }
    /// <summary>And its rectangle in page space; null: invisible.</summary>
    public (float X0, float Y0, float X1, float Y1)? Rect { get; init; }
    /// <summary>The reason for signing.</summary>
    public string? Reason { get; init; }
    /// <summary>Where it was signed.</summary>
    public string? Location { get; init; }
    /// <summary>How to reach the signer.</summary>
    public string? ContactInfo { get; init; }
    /// <summary>The signing time; null: now.</summary>
    public DateTimeOffset? Time { get; init; }
    /// <summary>Bytes kept for the signature; 0: enough for it and a time-stamp.</summary>
    public long Reserve { get; init; }
    /// <summary>A certification signature (only as the document's first); null: an approval signature.</summary>
    public Certification? Certify { get; init; }
    /// <summary>The signature policy; with one, the reason is left out of the signature.</summary>
    public SignaturePolicy Policy { get; init; }
    /// <summary>What a visible signature shows (a new field with a rectangle, or an existing field's widgets).</summary>
    public SignatureAppearance Appearance { get; init; } = new();
    /// <summary>A new field's widgets on these pages (one field), instead of <see cref="Page"/>; null: that page.</summary>
    public IReadOnlyList<int>? Pages { get; init; }
    /// <summary>A new field's widgets on every page.</summary>
    public bool AllPages { get; init; }
    /// <summary>A new field's widget on a blank page like the last, appended.</summary>
    public bool NewPage { get; init; }
    /// <summary>The time-stamp policy OID to ask for in <see cref="SigningSession.TimestampRequest"/>.</summary>
    public string? TsaPolicy { get; init; }
}

/// <summary>What a visible signature shows.</summary>
public sealed class SignatureAppearance
{
    /// <summary>A template: $$SUBJECTCN$$, $$ISSUERCN$$, $$CERTSERIAL$$, $$GIVENNAME$$, $$SURNAME$$, $$ORGANIZATION$$,
    /// $$TAXID$$, $$REASON$$, $$LOCATION$$, $$CONTACT$$, $$SIGNDATE=pattern$$ (yyyy MM dd HH hh mm ss a XXX Z, 'text');
    /// "\n" breaks lines. Null: the subject's name and the date; "": no text.</summary>
    public string? Text { get; init; }
    /// <summary>Points; 0: the largest up to 12 that fits.</summary>
    public float FontSize { get; init; }
    /// <summary>The text colour.</summary>
    public RgbColor TextColor { get; init; } = new(0, 0, 0);
    /// <summary>A TrueType font for the text, embedded as a subset; null: the context's Liberation Sans, else
    /// Helvetica.</summary>
    public byte[]? Font { get; init; }
    /// <summary>Drawn under the text, fitted and centred.</summary>
    public StampImage? Image { get; init; }
    /// <summary>0, 90, 180 or 270 degrees clockwise.</summary>
    public int Rotation { get; init; }
    /// <summary>For dates shown.</summary>
    public TimeSpan UtcOffset { get; init; }
    /// <summary>Spanish DNI/NIE numbers in the text shown as ***4567**.</summary>
    public bool MaskTaxIds { get; init; }
}

/// <summary>
/// A signature in progress (PAdES baseline B-B): the document prepared with room for it and the bytes to be signed,
/// signed wherever the key is. It can be stored (<see cref="Stored"/>) and resumed (<see cref="Load"/>) in another
/// process, as long as the file stays the same. Not to be used from two threads at once.
/// </summary>
public sealed class SigningSession : IDisposable
{
    internal readonly SignSessionHandle Handle;

    internal SigningSession(SignSessionHandle handle) => Handle = handle;

    /// <summary>A session stored before.</summary>
    /// <exception cref="LeyendaException">Not a session (<see cref="Status.Format"/>).</exception>
    public static unsafe SigningSession Load(ReadOnlySpan<byte> stored)
    {
        fixed (byte* p = stored)
        {
            LeyendaException.Check(Native.lp_sign_session_load(p, (nuint)stored.Length, out SignSessionHandle h));
            return new SigningSession(h);
        }
    }

    private unsafe byte[]? Data(int what)
    {
        long n = Native.lp_sign_session_data(Handle, what, null, 0);
        if (n < 0) return null;
        var b = new byte[n];
        fixed (byte* p = b) Native.lp_sign_session_data(Handle, what, p, (nuint)b.Length);
        return b;
    }

    /// <summary>The DER signed attributes: the message to sign as it is.</summary>
    public byte[] SignedAttributes => Data(0) ?? [];
    /// <summary>Their digest, for keys that sign a digest.</summary>
    public byte[] Digest => Data(1) ?? [];
    /// <summary>The digest in a DigestInfo, for raw RSA PKCS#1 v1.5 keys; null for other keys.</summary>
    public byte[]? DigestInfo => Data(2);
    /// <summary>The session, to store and resume.</summary>
    public byte[] Stored => Data(3) ?? [];
    /// <summary>The CMS signature, once the signature value is set.</summary>
    public byte[]? Signature => Data(4);
    /// <summary>An RFC 3161 request (application/timestamp-query) for a time-stamping authority: over the signature
    /// value once set (PAdES B-T), or for a document time-stamp over the document; null before the signature value.</summary>
    public byte[]? TimestampRequest => Data(5);

    /// <summary>The authority's reply (or the token alone): the signature's time-stamp, or the document time-stamp.
    /// The token's own signature is not checked here.</summary>
    /// <exception cref="LeyendaException">Not a reply (<see cref="Status.Format"/>); refused, not answering the request,
    /// or not fitting the space kept (<see cref="Status.Argument"/>).</exception>
    public unsafe void SetTimestamp(ReadOnlySpan<byte> reply)
    {
        fixed (byte* p = reply)
            LeyendaException.Check(Native.lp_sign_session_set_timestamp(Handle, p, (nuint)reply.Length));
    }

    /// <summary>The signature value of the signed attributes.</summary>
    /// <param name="value">The signature value.</param>
    /// <param name="rawEcdsa">An ECDSA signature given as r and s, as key stores return it, not in DER.</param>
    /// <exception cref="LeyendaException">It does not fit the space kept, or is not r and s
    /// (<see cref="Status.Argument"/>).</exception>
    public unsafe void SetSignature(ReadOnlySpan<byte> value, bool rawEcdsa = false)
    {
        fixed (byte* p = value)
            LeyendaException.Check(Native.lp_sign_session_set_signature(Handle, p, (nuint)value.Length, rawEcdsa ? 1u : 0u));
    }

    /// <summary>
    /// Writes the signed file to <paramref name="path"/>, <paramref name="document"/> standing for the file prepared:
    /// appended in place when it is the document's file, otherwise the whole file. When <paramref name="document"/> is
    /// the one prepared and was not edited since, it then stands for the file written; otherwise open the file written
    /// to see the signature.
    /// </summary>
    /// <exception cref="LeyendaException">No signature value set, or the document is not the one prepared
    /// (<see cref="Status.Argument"/>); the file cannot be written (<see cref="Status.IO"/>).</exception>
    public void Write(PdfDocument document, string path)
    {
        ArgumentNullException.ThrowIfNull(document);
        ArgumentNullException.ThrowIfNull(path);
        LeyendaException.Check(Native.lp_sign_session_write(Handle, document.Handle, path));
    }

    /// <summary>Releases the session.</summary>
    public void Dispose() => Handle.Dispose();

    internal static unsafe SigningSession Prepare(DocumentHandle doc, SigningOptions o)
    {
        ArgumentNullException.ThrowIfNull(o);
        static byte[]? Z(string? s) => s is null ? null : Encoding.UTF8.GetBytes(s + "\0");
        byte[]? field = Z(o.Field), reason = Z(o.Reason), location = Z(o.Location), contact = Z(o.ContactInfo);
        SignOptionsNative n = default;
        Native.lp_sign_options_init(ref n);
        n.page = o.Page;
        if (o.Rect is { } r)
        {
            n.rect[0] = r.X0;
            n.rect[1] = r.Y0;
            n.rect[2] = r.X1;
            n.rect[3] = r.Y1;
        }
        if (o.Time is DateTimeOffset t) n.time = t.ToUnixTimeSeconds();
        n.digest = (int)o.Digest;
        n.key_type = (int)o.KeyType;
        n.reserve = (nuint)Math.Max(o.Reserve, 0);
        n.policy = (int)o.Policy;
        n.certify = (int)(o.Certify ?? 0);
        SignatureAppearance a = o.Appearance ?? new();
        byte[]? text = Z(a.Text), tsaPolicy = Z(o.TsaPolicy);
        n.font_size = a.FontSize;
        n.text_color[0] = a.TextColor.R;
        n.text_color[1] = a.TextColor.G;
        n.text_color[2] = a.TextColor.B;
        n.rotation = a.Rotation;
        n.utc_offset = (int)Math.Round(a.UtcOffset.TotalMinutes);
        n.mask_tax_ids = a.MaskTaxIds ? 1 : 0;
        n.new_page = o.NewPage ? 1 : 0;
        int[]? pages = o.Pages is null ? null : [.. o.Pages];
        n.page_count = o.AllPages ? -1 : pages?.Length ?? 0;
        byte[] image = a.Image switch
        {
            StampImage.Rgba x => x.Pixels.ToArray(),
            StampImage.Jpeg x => x.Bytes.ToArray(),
            _ => [],
        };
        ImageStampNative st = default;
        Native.lp_image_stamp_init(ref st);
        if (a.Image is StampImage.Rgba px)
        {
            if (px.Width < 1 || px.Height < 1 || px.Stride < 0 || (long)px.Stride * (px.Height - 1) + (long)px.Width * 4 > image.Length)
                throw new ArgumentException("the pixels are fewer than width, height and stride say", nameof(o));
            st.width = px.Width;
            st.height = px.Height;
            st.stride = (nuint)px.Stride;
        }
        int count = o.Chain.Count;
        var handles = new System.Runtime.InteropServices.GCHandle[count];
        void** chain = stackalloc void*[Math.Max(count, 1)];
        nuint* sizes = stackalloc nuint[Math.Max(count, 1)];
        try
        {
            for (int i = 0; i < count; ++i)
            {
                byte[] c = o.Chain[i];
                ArgumentNullException.ThrowIfNull(c);
                handles[i] = System.Runtime.InteropServices.GCHandle.Alloc(c, System.Runtime.InteropServices.GCHandleType.Pinned);
                chain[i] = (void*)handles[i].AddrOfPinnedObject();
                sizes[i] = (nuint)c.Length;
            }
            fixed (byte* cert = o.Certificate, pf = field, pr = reason, pl = location, pc = contact, pt = text,
                   pfont = a.Font, pimg = image)
            fixed (int* pp = pages)
            fixed (byte* ptp = tsaPolicy)
            {
                n.tsa_policy = ptp;
                n.text = pt;
                n.font = pfont;
                n.font_bytes = (nuint)(a.Font?.Length ?? 0);
                n.pages = pp;
                if (a.Image is StampImage.Rgba)
                {
                    st.rgba = pimg;
                    n.image = &st;
                }
                else if (a.Image is StampImage.Jpeg)
                {
                    st.jpeg = pimg;
                    st.jpeg_size = (nuint)image.Length;
                    n.image = &st;
                }
                n.certificate = cert;
                n.certificate_size = (nuint)o.Certificate.Length;
                n.chain = count > 0 ? chain : null;
                n.chain_sizes = count > 0 ? sizes : null;
                n.chain_count = count;
                n.field = pf;
                n.reason = pr;
                n.location = pl;
                n.contact_info = pc;
                LeyendaException.Check(Native.lp_document_sign_prepare(doc, ref n, out SignSessionHandle h));
                return new SigningSession(h);
            }
        }
        finally
        {
            foreach (var h in handles)
                if (h.IsAllocated) h.Free();
        }
    }
}

/// <summary>What a signature's certificates need before the store is complete.</summary>
public enum ValidationNeedKind
{
    /// <summary>An issuer not in the file.</summary>
    Issuer = 0,
    /// <summary>The certificate's revocation status, by OCSP or CRL.</summary>
    Revocation = 1,
}

/// <summary>Something a signature's certificates need.</summary>
/// <param name="Kind">What is needed.</param>
/// <param name="Certificate">Index into <see cref="ValidationData.Certificates"/>.</param>
/// <param name="Subject">Its subject's common name.</param>
/// <param name="OcspUrl">Revocation: its OCSP responder; null when none.</param>
/// <param name="CrlUrl">Revocation: its first CRL distribution point; null when none.</param>
/// <param name="IssuerUrl">Issuer: where the issuer's certificate can be fetched; null when unknown.</param>
public sealed record ValidationNeed(ValidationNeedKind Kind, int Certificate, string Subject, string? OcspUrl, string? CrlUrl,
                                    string? IssuerUrl);

/// <summary>
/// Validation data gathered for a document (PAdES B-LT): fetch what <see cref="Needs"/> lists (an issuer from its URL, an
/// OCSP response by POSTing <see cref="Request"/> to the responder, a CRL from its URL), give each answer to
/// <see cref="Add"/>, then <see cref="Apply"/> the store to the document and save it (an incremental update: the
/// signatures stay intact). Responses' own signatures are not checked here. Not to be used from two threads at once.
/// </summary>
public sealed class ValidationData : IDisposable
{
    private readonly ValidationHandle handle;

    internal ValidationData(ValidationHandle h) => handle = h;

    internal ValidationHandle Handle => handle;

    /// <summary>Certificates known: from the signatures, their time-stamps, the store already in the file and what was
    /// added.</summary>
    public unsafe IReadOnlyList<byte[]> Certificates
    {
        get
        {
            int n = Native.lp_validation_certificate_count(handle);
            var list = new List<byte[]>(n);
            for (int i = 0; i < n; ++i)
            {
                long len = Native.lp_validation_certificate(handle, i, null, 0);
                var b = new byte[Math.Max(len, 0)];
                fixed (byte* p = b) Native.lp_validation_certificate(handle, i, p, (nuint)b.Length);
                list.Add(b);
            }
            return list;
        }
    }

    /// <summary>What is still needed.</summary>
    public unsafe IReadOnlyList<ValidationNeed> Needs
    {
        get
        {
            int n = Native.lp_validation_need_count(handle);
            var list = new List<ValidationNeed>(n);
            for (int i = 0; i < n; ++i)
            {
                ValidationNeedNative x = default;
                Native.lp_validation_need_init(ref x);
                LeyendaException.Check(Native.lp_validation_get_need(handle, i, ref x));
                static string? Text(byte* p, bool orNull)
                {
                    string s = System.Runtime.InteropServices.Marshal.PtrToStringUTF8((IntPtr)p) ?? "";
                    return orNull && s.Length == 0 ? null : s;
                }
                list.Add(new ValidationNeed((ValidationNeedKind)x.kind, x.certificate, Text(x.subject, false)!,
                                            Text(x.ocsp_url, true), Text(x.crl_url, true), Text(x.issuer_url, true)));
            }
            return list;
        }
    }

    /// <summary>The OCSP request (application/ocsp-request) for the revocation need at <paramref name="index"/> in
    /// <see cref="Needs"/>; null when its issuer is not known.</summary>
    public unsafe byte[]? Request(int index)
    {
        long n = Native.lp_validation_request(handle, index, null, 0);
        if (n < 0) return null;
        var b = new byte[n];
        fixed (byte* p = b) Native.lp_validation_request(handle, index, p, (nuint)b.Length);
        return b;
    }

    /// <summary>An answer: a certificate (DER or PEM), an OCSP response or a CRL.</summary>
    /// <exception cref="LeyendaException">None of them (<see cref="Status.Format"/>); answering nothing needed
    /// (<see cref="Status.Argument"/>).</exception>
    public unsafe void Add(ReadOnlySpan<byte> answer)
    {
        fixed (byte* p = answer)
            LeyendaException.Check(Native.lp_validation_add(handle, p, (nuint)answer.Length));
    }

    /// <summary>Adds the store (/DSS) to <paramref name="document"/> as an edit, to be saved.</summary>
    /// <exception cref="LeyendaException">Nothing to add (<see cref="Status.Argument"/>).</exception>
    public void Apply(PdfDocument document)
    {
        ArgumentNullException.ThrowIfNull(document);
        LeyendaException.Check(Native.lp_validation_apply(handle, document.Handle));
    }

    /// <summary>Frees the native data.</summary>
    public void Dispose() => handle.Dispose();
}
