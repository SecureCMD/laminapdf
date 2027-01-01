// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace LeyendaPdf;

internal sealed class ContextHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_context_destroy(handle); return true; }
}

internal sealed class DocumentHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_document_close(handle); return true; }
}

internal sealed class PageHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_page_close(handle); return true; }
}

internal sealed class TextHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_text_close(handle); return true; }
}

internal sealed class CancelHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_cancel_destroy(handle); return true; }
}

internal sealed class LinksHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_links_close(handle); return true; }
}

internal sealed class AnnotsHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_annots_close(handle); return true; }
}

internal sealed class AttachmentsHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_attachments_close(handle); return true; }
}

internal sealed class DisplayProfileHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_display_profile_destroy(handle); return true; }
}

internal sealed class LoaderHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_loader_destroy(handle); return true; }
}

[StructLayout(LayoutKind.Sequential)]
internal struct ByteRangeNative
{
    public ulong offset, length;
}

internal sealed class ViewHandle() : SafeHandle(IntPtr.Zero, true)
{
    // The wake callback's target and the layers the view renders with, held for the native view's life.
    internal GCHandle Wake;
    internal SafeHandle? Layers;

    public override bool IsInvalid => handle == IntPtr.Zero;

    protected override bool ReleaseHandle()
    {
        Native.lp_view_destroy(handle);  // waits for the render threads
        if (Wake.IsAllocated) Wake.Free();
        Layers?.DangerousRelease();
        Layers = null;
        return true;
    }
}

internal sealed class LayersHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_layers_close(handle); return true; }
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ReaderNative
{
    public uint size;
    public ulong length;
    public delegate* unmanaged[Cdecl]<void*, ulong, void*, nuint, nuint> read;
    public delegate* unmanaged[Cdecl]<void*, void> close;
    public void* user;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RepairNative
{
    public int code;
    public uint count;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ContextOptions
{
    public uint size;
    public int threads;
    public IntPtr font_dir;
    public nuint cache_budget;
    public IntPtr disk_cache_dir;
    public ulong disk_cache_limit;
    public int system_fonts;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ViewerPrefsNative
{
    public uint size;
    public int right_to_left;
    public int page_layout;
    public int page_mode;
    public int display_title;
    public int fit_window;
    public int hide_toolbar, hide_menubar, hide_window_ui;
}

[StructLayout(LayoutKind.Sequential)]
internal struct DocumentInfoNative
{
    public uint size;
    public int page_count;
    public int pages_complete;
    public int encrypted;
    public int repaired;
    public int permissions;
    public double pdf_version;
}

[StructLayout(LayoutKind.Sequential)]
internal struct PageBoxNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public int rotate;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct LoadOptions
{
    public uint size;
    public int annotations;
    public IntPtr cancel;
    public int text;
    public int intent;
    public delegate* unmanaged[Cdecl]<void*, int, ulong, ulong, void> progress;
    public void* progress_user;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct OpenOptions
{
    public uint size;
    public byte* password;
    public IntPtr cancel;
    public delegate* unmanaged[Cdecl]<void*, int, ulong, ulong, void> progress;
    public void* progress_user;
    public uint strict;
    public uint compat;
    public nuint point_texture_bytes;
    public double point_work;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ImageStampNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public byte* rgba;
    public int width, height;
    public nuint stride;
    public void* jpeg;
    public nuint jpeg_size;
    public float opacity;
    public byte* name, contents, author;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct FileAnnotNative
{
    public uint size;
    public double x, y;
    public void* data;
    public nuint data_size;
    public byte* file_name, mime_type, description;
    public int icon;
    public float r, g, b;
    public byte* contents, author;
}

internal sealed class SignSessionHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_sign_session_close(handle); return true; }
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct SignOptionsNative
{
    public nuint size;
    public byte* field;
    public int page;
    public fixed float rect[4];
    public byte* reason, location, contact_info;
    public long time;
    public int digest;
    public int key_type;
    public void* certificate;
    public nuint certificate_size;
    public void** chain;
    public nuint* chain_sizes;
    public int chain_count;
    public nuint reserve;
    public int policy;
    public int certify;
    public byte* text;
    public float font_size;
    public fixed float text_color[3];
    public void* font;
    public nuint font_bytes;
    public ImageStampNative* image;
    public int rotation;
    public int utc_offset;
    public int mask_tax_ids;
    public int* pages;
    public int page_count;
    public int new_page;
    public byte* tsa_policy;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct TimestampOptionsNative
{
    public nuint size;
    public byte* field;
    public int digest;
    public nuint reserve;
    public byte* policy;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ValidationNeedNative
{
    public uint size;
    public int kind;
    public int certificate;
    public fixed byte subject[256];
    public fixed byte ocsp_url[512];
    public fixed byte crl_url[512];
    public fixed byte issuer_url[512];
}

internal sealed class ValidationHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_validation_close(handle); return true; }
}

[StructLayout(LayoutKind.Sequential)]
internal struct SignCheckNative
{
    public uint size;
    public int certified, may_sign, may_certify, signed_count, digest_mismatches, first_digest_mismatch, @unchecked,
        not_allowed, first_not_allowed, content_changed, first_content_changed, uncovered, first_uncovered,
        value_failures, first_value_failure, values_unchecked;
}

[StructLayout(LayoutKind.Sequential)]
internal struct XfdfReportNative
{
    public uint size;
    public int annots_added, annots_replaced, annots_skipped, fields_set, fields_skipped, same_document;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct OutlineEditNative
{
    public uint size;
    public byte* title;
    public int page;
    public double top;
    public int has_top, open, bold, italic;
    public float r, g, b;
}

[StructLayout(LayoutKind.Sequential)]
internal struct NewPage
{
    public uint size;
    public double width, height;
    public int template_kind;
    public double spacing;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct RenderParams
{
    public uint size;
    public fixed double matrix[6];
    public uint background;
    public int threads;
    public int thin_lines;
    public IntPtr cancel;
    public IntPtr layers;
    public uint look;
    public uint paper;
    public int text_darken;
    public int contrast;
    public int levels;
    public int dither;
    public int dither_x, dither_y;
    public int night_images;
    public int scan_bold;
    public IntPtr display;
    public int overprint;
    public int jpx_decode;
    public int glyphs;
    public ulong max_pixels;
}

[StructLayout(LayoutKind.Sequential)]
internal struct BitmapNative
{
    public IntPtr pixels;
    public int width, height;
    public nuint stride;
    public int format;
}

[StructLayout(LayoutKind.Sequential)]
internal struct OutlineItemNative
{
    public uint size;
    public IntPtr title;
    public int depth;
    public int parent;
    public int next;
    public int child_count;
    public int open;
    public int bold, italic;
    public float r, g, b;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ActionNative
{
    public uint size;
    public int kind;
    public int page;
    public int fit;
    public double left, top, right, bottom, zoom;
    public IntPtr uri;
    public IntPtr file;
    public IntPtr name;
    public int new_window;
}

[StructLayout(LayoutKind.Sequential)]
internal struct SearchOptionsNative
{
    public uint size;
    public int match_case;
    public int match_diacritics;
    public int whole_word;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChunkOptionsNative
{
    public uint size;
    public int mode;
    public int max_chars;
    public int markdown;
    public int headers_footers;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ChunkNative
{
    public uint size;
    public IntPtr text;
    public IntPtr headings;
    public int kind;
    public int level;
    public int first_page, first_char;
    public int last_page, end_char;
    public int continued;
}

[StructLayout(LayoutKind.Sequential)]
internal struct QuadNative
{
    public double x0, y0, x1, y1, x2, y2, x3, y3;
}

[StructLayout(LayoutKind.Sequential)]
internal struct TextCharNative
{
    public uint size;
    public uint code_point;
    public QuadNative quad;
    public double font_size;
    public int line;
    public int block;
    public uint flags;
    public int font;
    public int mcid;
}

[StructLayout(LayoutKind.Sequential)]
internal struct TextBlockNative
{
    public uint size;
    public int kind;
    public int level;
    public int first, count;
    public double x0, y0, x1, y1;
    public double font_size;
    public int bold, italic;
    public int table, row, col;
    public int element;
    public int rtl;
}

[StructLayout(LayoutKind.Sequential)]
internal struct PageViewportNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public IntPtr name;
    public int kind;
    public IntPtr ratio, units, length_units, area_units, crs;
}

[StructLayout(LayoutKind.Sequential)]
internal struct MeasurePointNative
{
    public uint size;
    public int viewport;
    public int kind;
    public double x, y;
    public double lat, lon;
}

[StructLayout(LayoutKind.Sequential)]
internal struct MeasureNative
{
    public uint size;
    public int viewport;
    public int kind;
    public double value;
    public IntPtr units;
}

[StructLayout(LayoutKind.Sequential)]
internal struct SnapNative
{
    public uint size;
    public int kind;
    public double x, y;
    public double distance;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ObjectInfoNative
{
    public uint size;
    public int kind;
    public int filled, stroked;
    public uint fill_color, stroke_color;
    public double line_width;
    public double x0, y0, x1, y1;
    public IntPtr layer;
    public IntPtr font;
    public int mcid;
}

[StructLayout(LayoutKind.Sequential)]
internal struct DiffOptionsNative
{
    public uint size;
    public double resolution;
    public int threshold;
    public int antialias;
    public double merge;
    public int min_pixels;
    public double max_shift;
    public IntPtr cancel;
}

[StructLayout(LayoutKind.Sequential)]
internal struct DiffInfoNative
{
    public uint size;
    public int width, height;
    public double resolution;
    public double x0, y1;
    public double dx, dy;
    public long pixels;
    public int regions;
}

[StructLayout(LayoutKind.Sequential)]
internal struct DiffRegionNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public int kind;
    public int pixels;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ContentBoxOptionsNative
{
    public uint size;
    public double resolution;
    public int threshold;
    public double min_size;
    public IntPtr cancel;
}

[StructLayout(LayoutKind.Sequential)]
internal struct EraserNative
{
    public uint size;
    public int mode;
    public double radius;
    public uint flags;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct RestyleNative
{
    public uint size;
    public uint what;
    public fixed float color[3];
    public float width;
    public float opacity;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct OcrWordNative
{
    public uint size;
    public byte* text;
    public fixed double quad[8];
    public float confidence;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct OcrProviderNative
{
    public uint size;
    public byte* name;
    public byte* version;
    public int deterministic;
    public delegate* unmanaged[Cdecl]<void*, BitmapNative*, byte*, IntPtr, IntPtr, Status> recognise;
    public void* user;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct OcrOptionsNative
{
    public uint size;
    public double resolution;
    public byte* languages;
    public int pages;
    public int clean;
    public float min_confidence;
    public IntPtr cancel;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct OcrInfoNative
{
    public uint size;
    public int present;
    public fixed byte provider[64];
    public fixed byte version[32];
    public fixed byte languages[32];
    public fixed byte date[32];
    public int deterministic;
    public int words;
}

[StructLayout(LayoutKind.Sequential)]
internal struct CleanScanOptionsNative
{
    public uint size;
    public double resolution;
    public IntPtr cancel;
}

[StructLayout(LayoutKind.Sequential)]
internal struct LinesOptionsNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public double resolution;
    public IntPtr cancel;
}

[StructLayout(LayoutKind.Sequential)]
internal struct HandwritingOptionsNative
{
    public uint size;
    public double resolution;
    public IntPtr cancel;
    public int all_pages;
}

[StructLayout(LayoutKind.Sequential)]
internal struct WritingRegionNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public int handwritten;
    public float confidence;
}

[StructLayout(LayoutKind.Sequential)]
internal struct LineNative
{
    public uint size;
    public QuadNative quad;
    public double x0, y0, x1, y1;
    public double bx0, by0, bx1, by1;
    public double x_height;
    public int first_word, words;
}

[StructLayout(LayoutKind.Sequential)]
internal struct LineWordNative
{
    public uint size;
    public QuadNative quad;
    public double x0, y0, x1, y1;
    public int line;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ScanCropOptionsNative
{
    public uint size;
    public double resolution;
    public double min_size;
    public double margin;
    public IntPtr cancel;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct PageImageNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public fixed double matrix[6];
    public int width, height;
    public int stencil;
    public int mcid;
}

[StructLayout(LayoutKind.Sequential)]
internal struct LinkNative
{
    public uint size;
    public double x0, y0, x1, y1;
    public int quad_count;
}

[StructLayout(LayoutKind.Sequential)]
internal struct LayerNative
{
    public uint size;
    public IntPtr name;
    public int visible;
    public int locked;
}

[StructLayout(LayoutKind.Sequential)]
internal struct LayerRowNative
{
    public uint size;
    public int layer;
    public IntPtr label;
    public int depth;
}

[StructLayout(LayoutKind.Sequential)]
internal struct AnnotNative
{
    public uint size;
    public IntPtr type;
    public double x0, y0, x1, y1;
    public IntPtr contents;
    public IntPtr author;
    public IntPtr subject;
    public IntPtr name;
    public IntPtr modified;
    public IntPtr created;
    public IntPtr state;
    public IntPtr state_model;
    public int in_reply_to;
    public int reply_is_group;
    public int popup;
    public int parent;
    public uint flags;
    public int has_color;
    public float r, g, b;
    public float opacity;
    public int quad_count;
    public int has_file;
    public IntPtr file_name;
    public long file_size;
}

[StructLayout(LayoutKind.Sequential)]
internal struct InkStyleNative
{
    public uint size;
    public float r, g, b;
    public float width;
    public float opacity;
    public int blend;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct InkStrokeNative
{
    public float* points;
    public float* widths;
    public int count;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct InkWordNative
{
    public uint size;
    public byte* text;
    public QuadNative quad;
}

[StructLayout(LayoutKind.Sequential)]
internal struct InkMatchNative
{
    public uint size;
    public int annot;
    public int first_word, word_count;
    public QuadNative quad;
}

[StructLayout(LayoutKind.Sequential)]
internal struct InkSnapOptionsNative
{
    public uint size;
    public int tool;
    public double width;
    public double max_angle;
    public int by_char;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct InkSnapNative
{
    public uint size;
    public int kind;
    public int first, count;
    public fixed double quads[16 * 8];
    public int quad_count;
    public double margin;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ShapeNative
{
    public uint size;
    public int kind;
    public fixed float points[64];
    public int point_count;
    public double x0, y0, x1, y1;
    public int level;
    public int arrow_start, arrow_end;
    public double error;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct MarkupNative
{
    public uint size;
    public int kind;
    public QuadNative* quads;
    public int quad_count;
    public float* points;
    public int point_count;
    public double x0, y0, x1, y1;
    public float r, g, b;
    public float opacity;
    public float width;
    public int has_fill;
    public float fill_r, fill_g, fill_b;
    public int line_start, line_end;
    public float font_size;
    public byte* text;
    public byte* contents;
    public byte* author;
    public int intent;
    public int align;
}

[StructLayout(LayoutKind.Sequential)]
internal struct AttachmentNative
{
    public uint size;
    public IntPtr name;
    public IntPtr description;
    public IntPtr mime;
    public IntPtr created;
    public IntPtr modified;
    public long file_size;
    public int locked;
}

[StructLayout(LayoutKind.Sequential)]
internal struct FontNative
{
    public uint size;
    public IntPtr name;
    public int subset;
    public int type;
    public int composite;
    public int embedded;
    public IntPtr substitute;
    public int substitute_available;
    public IntPtr encoding;
    public int page;
    public int substitute_installed;
}

[StructLayout(LayoutKind.Sequential)]
internal struct FormInfoNative
{
    public uint size;
    public int xfa;
    public int needs_rendering;
    public int has_calculations;
    public int has_scripts;
    public int field_count;
    public int has_document_scripts;
}

[StructLayout(LayoutKind.Sequential)]
internal struct FieldNative
{
    public uint size;
    public IntPtr name;
    public IntPtr label;
    public int type;
    public uint flags;
    public IntPtr value;
    public int value_count;
    public IntPtr default_value;
    public int option_count;
    public int widget_count;
    public int max_length;
    public int is_signed;
    public int has_calculation;
    public int has_scripts;
}

[StructLayout(LayoutKind.Sequential)]
internal struct FieldWidgetNative
{
    public uint size;
    public int page;
    public double x0, y0, x1, y1;
    public IntPtr on_state;
    public int on;
}

[StructLayout(LayoutKind.Sequential)]
internal struct SignatureNative
{
    public uint size;
    public int kind;
    public int source;
    public IntPtr field_name;
    public int is_signed;
    public IntPtr signer;
    public IntPtr time;
    public IntPtr reason;
    public IntPtr location;
    public IntPtr contact;
    public IntPtr filter;
    public IntPtr sub_filter;
    public int mdp_level;
    public int widget_count;
    public int revision;
    public int byte_range_ok;
    public int covers_revision;
    public uint changes;
    public int verdict;
    public int timestamped;
    public int digest;
    public int value;
    public int signing_certificate;
}

[StructLayout(LayoutKind.Sequential)]
internal struct SignatureWidgetNative
{
    public uint size;
    public int page;
    public double x0, y0, x1, y1;
    public int visible;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct AsicFileNative
{
    public nuint size;
    public byte* name;
    public void* data;
    public nuint length;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct AsicSignOptionsNative
{
    public nuint size;
    public byte** objects;
    public int object_count;
    public byte* rootfile;
    public long time;
    public int digest;
    public int key_type;
    public void* certificate;
    public nuint certificate_size;
    public void** chain;
    public nuint* chain_sizes;
    public int chain_count;
    public int policy;
    public int commitment;
    public byte* country;
    public byte* locality;
    public byte* tsa_policy;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct AsicTimestampOptionsNative
{
    public nuint size;
    public int digest;
    public byte* policy;
}

internal sealed class AsicSignSessionHandle() : SafeHandle(IntPtr.Zero, true)
{
    public override bool IsInvalid => handle == IntPtr.Zero;
    protected override bool ReleaseHandle() { Native.lp_asic_sign_session_close(handle); return true; }
}

[StructLayout(LayoutKind.Sequential)]
internal struct AsicInfoNative
{
    public uint size;
    public int kind;
    public IntPtr mime_type;
    public int object_count;
    public int signature_count;
    public int manifest_count;
    public int main_object;
    public IntPtr problems;
}

[StructLayout(LayoutKind.Sequential)]
internal struct AsicObjectNative
{
    public uint size;
    public IntPtr name;
    public ulong length;
    public IntPtr mime_type;
    public int signature_count;
}

[StructLayout(LayoutKind.Sequential)]
internal struct AsicSignatureNative
{
    public uint size;
    public IntPtr name;
    public int format;
    public int manifest;
    public int cover_count;
    public int certificate_count;
    public IntPtr signer;
    public int has_signing_time;
    public long signing_time;
    public IntPtr digest_algorithm;
    public int level;
    public int timestamped;
    public long timestamp_time;
    public int timestamp;
    public int digest;
    public int value;
    public int signing_certificate;
    public int references;
    public IntPtr problems;
    public int counter_signature_of;
}

[StructLayout(LayoutKind.Sequential)]
internal struct AsicManifestNative
{
    public uint size;
    public IntPtr name;
    public int is_archive;
    public IntPtr signature_name;
    public int signature;
    public int reference_count;
    public int references;
    public IntPtr problems;
    public int is_evidence_record;
}

[StructLayout(LayoutKind.Sequential)]
internal struct AsicReferenceNative
{
    public uint size;
    public IntPtr uri;
    public IntPtr mime_type;
    public int @object;
    public int found;
    public int rootfile;
    public int digest;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct CertificateInfoNative
{
    public uint size;
    public byte* subject, issuer, common_name, issuer_common_name, given_name, surnames, tax_id, organization,
        organization_id, email, serial;
    public long not_before, not_after;
    public int has_key_usage;
    public uint key_usage;
    public int is_ca, self_signed, key_type, key_bits, qualified, qscd;
    public uint qc_types;
    public int profile;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RevisionNative
{
    public uint size;
    public ulong length;  // aligned to 8 after size, as in C
    public int objects;
    public int freed;
}

[StructLayout(LayoutKind.Sequential)]
internal struct StructElementNative
{
    public uint size;
    public IntPtr type;
    public IntPtr role;
    public IntPtr title;
    public IntPtr alt;
    public IntPtr actual_text;
    public IntPtr expansion;
    public IntPtr id;
    public IntPtr lang;
    public int parent;
    public int depth;
    public int page;
    public int item_count;
    public int has_bbox;
    public double x0, y0, x1, y1;
}

[StructLayout(LayoutKind.Sequential)]
internal struct StructItemNative
{
    public uint size;
    public int kind;
    public int element;
    public int page;
    public int mcid;
    public int in_form;
    public uint @object;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ViewOptionsNative
{
    public uint size;
    public int threads;
    public int tile_size;
    public nuint memory_budget;
    public int preview_size;
    public int format;
    public int annotations;
    public int intent;
    public delegate* unmanaged[Cdecl]<void*, void> wake;
    public void* user;
    public int disk_cache;
    public int exact_scale;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ViewportNative
{
    public uint size;
    public double x, y, width, height;
    public double scale;
    public double vx, vy;
    public double target_x, target_y;
    public double target_scale;
    public uint flags;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ViewTileNative
{
    public ulong id;
    public int page, level, tx, ty;
    public double x, y, width, height;
    public int pixel_width, pixel_height;
    public nuint stride;
    public int format;
    public IntPtr pixels;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ViewDrawNative
{
    public ulong id;
    public double x, y, width, height;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct ViewStatsNative
{
    public uint size;
    public int queued, rendering;
    public int tiles, previews;
    public nuint bytes;
    public long rendered;
    public long cancelled;
    public double render_ms;
    public int level;
    public long from_disk;
    public fixed int queued_by_priority[4];
    public int held_back;
    public nuint budget;
    public nuint pixel_bytes;
    public double render_ms_p95, render_ms_max;
    public double preview_ms;
    public long page_loads;
    public double page_load_ms;
    public long screen_wanted, screen_present;
    public long disk_misses;
    public double disk_read_ms;
    public ulong disk_usage;
    public nuint disk_pending;
    public long updates;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ViewTileInfoNative
{
    public int page, level, tx, ty;
    public double x, y, width, height;
    public int state;
    public int priority;
    public int from_disk;
    public float ms;
}

internal static unsafe partial class Native
{
    private const string Lib = "leyendapdf";

    [LibraryImport(Lib)] internal static partial uint lp_version();
    [LibraryImport(Lib)] internal static partial IntPtr lp_version_string();
    [LibraryImport(Lib)] internal static partial IntPtr lp_error_message();

    [LibraryImport(Lib)] internal static partial void lp_context_options_init(ref ContextOptions options);
    [LibraryImport(Lib)] internal static partial Status lp_context_create(ref ContextOptions options, out ContextHandle ctx);
    [LibraryImport(Lib)] internal static partial void lp_context_destroy(IntPtr ctx);
    [LibraryImport(Lib)] internal static partial void lp_context_trim(ContextHandle ctx, nuint target);
    [LibraryImport(Lib)] internal static partial Status lp_context_clear_disk_cache(ContextHandle ctx);
    [LibraryImport(Lib)] internal static partial ulong lp_context_disk_cache_usage(ContextHandle ctx);

    [LibraryImport(Lib)] internal static partial void lp_open_options_init(ref OpenOptions options);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_open_file(ContextHandle ctx, string path, ref OpenOptions options,
                                                         out DocumentHandle doc);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_open_memory(ContextHandle ctx, void* data, nuint length, ref OpenOptions options,
        delegate* unmanaged[Cdecl]<void*, void> release, void* user, out DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial void lp_document_close(IntPtr doc);
    [LibraryImport(Lib)] internal static partial void lp_document_info_init(ref DocumentInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_get_info(DocumentHandle doc, ref DocumentInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_complete_pages(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial int lp_document_file_state(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial ulong lp_document_generation(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial ulong lp_document_page_generation(DocumentHandle doc, int page);
    [LibraryImport(Lib)] internal static partial int lp_document_is_dirty(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial Status lp_document_set_strict(DocumentHandle doc, uint bits);
    [LibraryImport(Lib)] internal static partial Status lp_document_set_point_limits(DocumentHandle doc, nuint textureBytes, double work);
    [LibraryImport(Lib)] internal static partial uint lp_document_strict(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial Status lp_document_set_compat(DocumentHandle doc, uint bits);
    [LibraryImport(Lib)] internal static partial uint lp_document_compat(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial Status lp_document_undo(DocumentHandle doc, out int page);
    [LibraryImport(Lib)] internal static partial Status lp_document_redo(DocumentHandle doc, out int page);
    [LibraryImport(Lib)] internal static partial int lp_document_undo_count(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial int lp_document_redo_count(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial void lp_viewer_prefs_init(ref ViewerPrefsNative prefs);
    [LibraryImport(Lib)] internal static partial Status lp_document_viewer_prefs(DocumentHandle doc, ref ViewerPrefsNative prefs);
    [LibraryImport(Lib)] internal static partial Status lp_document_fingerprint(DocumentHandle doc, byte* out65);
    [LibraryImport(Lib)] internal static partial Status lp_document_page_box(DocumentHandle doc, int index, ref PageBoxNative box);
    [LibraryImport(Lib)] internal static partial Status lp_document_thumbnail_size(DocumentHandle doc, int index, out int width, out int height);
    [LibraryImport(Lib)] internal static partial Status lp_document_thumbnail(DocumentHandle doc, int index, ref BitmapNative dst);
    [LibraryImport(Lib)] internal static partial nuint lp_document_page_label(DocumentHandle doc, int index, byte* buf, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial nuint lp_document_metadata(DocumentHandle doc, string key, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial nuint lp_document_xmp(DocumentHandle doc, byte* buf, nuint cap);

    [LibraryImport(Lib)] internal static partial Status lp_document_outline(DocumentHandle doc, out IntPtr outline);
    [LibraryImport(Lib)] internal static partial void lp_outline_close(IntPtr outline);
    [LibraryImport(Lib)] internal static partial int lp_outline_count(IntPtr outline);
    [LibraryImport(Lib)] internal static partial void lp_outline_item_init(ref OutlineItemNative item);
    [LibraryImport(Lib)] internal static partial Status lp_outline_get(IntPtr outline, int index, ref OutlineItemNative item);
    [LibraryImport(Lib)] internal static partial void lp_action_init(ref ActionNative action);
    [LibraryImport(Lib)] internal static partial Status lp_outline_action(IntPtr outline, int index, ref ActionNative action);

    [LibraryImport(Lib)] internal static partial Status lp_cancel_create(out CancelHandle cancel);
    [LibraryImport(Lib)] internal static partial void lp_cancel_fire(CancelHandle cancel);
    [LibraryImport(Lib)] internal static partial void lp_cancel_reset(CancelHandle cancel);
    [LibraryImport(Lib)] internal static partial void lp_cancel_destroy(IntPtr cancel);

    [LibraryImport(Lib)] internal static partial void lp_load_options_init(ref LoadOptions options);
    [LibraryImport(Lib)] internal static partial Status lp_page_load(DocumentHandle doc, int index, ref LoadOptions options, out PageHandle page);
    [LibraryImport(Lib)] internal static partial void lp_page_close(IntPtr page);
    [LibraryImport(Lib)] internal static partial ulong lp_page_generation(PageHandle page);
    [LibraryImport(Lib)] internal static partial Status lp_page_get_box(PageHandle page, ref PageBoxNative box);
    [LibraryImport(Lib)] internal static partial void lp_render_params_init(ref RenderParams p);
    [LibraryImport(Lib)] internal static partial void lp_fit_matrix(ref PageBoxNative box, int width, double zoom, double* matrix);
    [LibraryImport(Lib)] internal static partial int lp_fit_height(ref PageBoxNative box, int width);
    [LibraryImport(Lib)] internal static partial int lp_region_matrix(ref PageBoxNative box, double x0, double y0, double x1, double y1, int width, double* matrix);
    [LibraryImport(Lib)] internal static partial Status lp_page_render(PageHandle page, ref RenderParams p, ref BitmapNative dst);
    [LibraryImport(Lib)] internal static partial Status lp_page_text(PageHandle page, out TextHandle text);

    [LibraryImport(Lib)] internal static partial void lp_text_close(IntPtr text);
    [LibraryImport(Lib)] internal static partial int lp_text_count(TextHandle text);
    [LibraryImport(Lib)] internal static partial void lp_text_char_init(ref TextCharNative ch);
    [LibraryImport(Lib)] internal static partial Status lp_text_get_char(TextHandle text, int index, ref TextCharNative ch);
    [LibraryImport(Lib)] internal static partial int lp_text_block_count(TextHandle text);
    [LibraryImport(Lib)] internal static partial void lp_text_block_init(ref TextBlockNative block);
    [LibraryImport(Lib)] internal static partial Status lp_text_get_block(TextHandle text, int index, ref TextBlockNative block);
    [LibraryImport(Lib)] internal static partial nuint lp_text_utf8(TextHandle text, int index, int count, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial nuint lp_text_plain(TextHandle text, int index, int count, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial nuint lp_text_markdown(TextHandle text, uint flags, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial nuint lp_text_json(TextHandle text, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial void lp_search_options_init(ref SearchOptionsNative options);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int lp_text_find(TextHandle text, string query, ref SearchOptionsNative options, int start, out int index, out int count);
    [LibraryImport(Lib)]
    internal static partial nuint lp_text_snippet(TextHandle text, int index, int count, int context, byte* buf, nuint cap, out int offset, out int length);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_search_snippets(DocumentHandle doc, string query, ref SearchOptionsNative options,
        int first, int last, int context, delegate* unmanaged[Cdecl]<void*, int, int, int, byte*, int, int, int> found, void* user, IntPtr cancel);
    [LibraryImport(Lib)] internal static partial void lp_chunk_options_init(ref ChunkOptionsNative options);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_chunks(DocumentHandle doc, ref ChunkOptionsNative options, int first, int last,
        delegate* unmanaged[Cdecl]<void*, ChunkNative*, int> found, void* user, IntPtr cancel);

    [LibraryImport(Lib)] internal static partial nuint lp_tools_json(byte* buf, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_tool_call(DocumentHandle doc, string name, string? arguments, IntPtr cancel, out IntPtr result);
    [LibraryImport(Lib)] internal static partial void lp_tool_result_close(IntPtr result);
    [LibraryImport(Lib)] internal static partial IntPtr lp_tool_result_text(IntPtr result);
    [LibraryImport(Lib)] internal static partial int lp_tool_result_is_error(IntPtr result);
    [LibraryImport(Lib)] internal static partial void* lp_tool_result_image(IntPtr result, out nuint size, out IntPtr mime);

    [LibraryImport(Lib)] internal static partial void lp_reader_init(ref ReaderNative reader);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_open_reader(ContextHandle ctx, ref ReaderNative reader, ref OpenOptions options,
                                                           out DocumentHandle doc);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_open_fd(ContextHandle ctx, int fd, ref OpenOptions options, out DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial void lp_page_box_init(ref PageBoxNative box);
    [LibraryImport(Lib)] internal static partial int lp_document_repairs(DocumentHandle doc, RepairNative* repairs, int cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int lp_document_page_from_label(DocumentHandle doc, string label);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_find_dest(DocumentHandle doc, string name, ref ActionNative action);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_search(DocumentHandle doc, string query, ref SearchOptionsNative options,
        int first, int last, delegate* unmanaged[Cdecl]<void*, int, int, int, int> found, void* user, IntPtr cancel);

    [LibraryImport(Lib)] internal static partial uint lp_page_dropped(PageHandle page);
    [LibraryImport(Lib)] internal static partial uint lp_page_problems(PageHandle page);
    [LibraryImport(Lib)] internal static partial void lp_page_image_init(ref PageImageNative image);
    [LibraryImport(Lib)] internal static partial void lp_content_box_options_init(ref ContentBoxOptionsNative options);
    [LibraryImport(Lib)] internal static partial void lp_object_info_init(ref ObjectInfoNative info);
    [LibraryImport(Lib)] internal static partial void lp_snap_init(ref SnapNative snap);
    [LibraryImport(Lib)] internal static partial void lp_page_viewport_init(ref PageViewportNative v);
    [LibraryImport(Lib)] internal static partial int lp_page_viewport_count(PageHandle page);
    [LibraryImport(Lib)] internal static partial Status lp_page_viewport_get(PageHandle page, int index, ref PageViewportNative v);
    [LibraryImport(Lib)] internal static partial int lp_page_viewport_at(PageHandle page, double x, double y);
    [LibraryImport(Lib)] internal static partial void lp_measure_point_init(ref MeasurePointNative p);
    [LibraryImport(Lib)] internal static partial Status lp_page_measure_point(PageHandle page, double x, double y, ref MeasurePointNative p);
    [LibraryImport(Lib)] internal static partial Status lp_page_geo_to_point(PageHandle page, int viewport, double lat, double lon, out double x, out double y);
    [LibraryImport(Lib)] internal static partial void lp_measure_init(ref MeasureNative m);
    [LibraryImport(Lib)] internal static partial Status lp_page_measure_length(PageHandle page, double[] xy, int n, ref MeasureNative m);
    [LibraryImport(Lib)] internal static partial Status lp_page_measure_area(PageHandle page, double[] xy, int n, ref MeasureNative m);
    [LibraryImport(Lib)] internal static partial Status lp_page_snap(PageHandle page, double x, double y, double radius, uint kinds, ref SnapNative snap);
    [LibraryImport(Lib)] internal static partial Status lp_page_object_at(PageHandle page, double x, double y, double tolerance, ref ObjectInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_page_content_box(PageHandle page, ref ContentBoxOptionsNative options, double* box);
    [LibraryImport(Lib)] internal static partial void lp_scan_crop_options_init(ref ScanCropOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_page_scan_crop(PageHandle page, ref ScanCropOptionsNative options, double* box);
    [LibraryImport(Lib)] internal static partial Status lp_document_scan_crops(DocumentHandle doc, int first, int count, ref ScanCropOptionsNative options, double* boxes);
    [LibraryImport(Lib)] internal static partial void lp_diff_options_init(ref DiffOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_page_diff(PageHandle a, PageHandle b, ref DiffOptionsNative options, out IntPtr diff);
    [LibraryImport(Lib)] internal static partial void lp_diff_close(IntPtr diff);
    [LibraryImport(Lib)] internal static partial void lp_diff_info_init(ref DiffInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_diff_get_info(IntPtr diff, ref DiffInfoNative info);
    [LibraryImport(Lib)] internal static partial int lp_diff_count(IntPtr diff);
    [LibraryImport(Lib)] internal static partial void lp_diff_region_init(ref DiffRegionNative region);
    [LibraryImport(Lib)] internal static partial Status lp_diff_get(IntPtr diff, int index, ref DiffRegionNative region);
    [LibraryImport(Lib)] internal static partial Status lp_diff_mask(IntPtr diff, byte* mask, nuint stride);
    [LibraryImport(Lib)] internal static partial void lp_lines_options_init(ref LinesOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_page_lines(PageHandle page, ref LinesOptionsNative options, out IntPtr lines);
    [LibraryImport(Lib)] internal static partial Status lp_grey_lines(byte* grey, int width, int height, nuint stride, out IntPtr lines);
    [LibraryImport(Lib)] internal static partial void lp_lines_close(IntPtr lines);
    [LibraryImport(Lib)] internal static partial void lp_handwriting_options_init(ref HandwritingOptionsNative options);
    [LibraryImport(Lib)] internal static partial void lp_writing_region_init(ref WritingRegionNative region);
    [LibraryImport(Lib)] internal static partial Status lp_page_handwriting(PageHandle page, ref HandwritingOptionsNative options, out IntPtr regions);
    [LibraryImport(Lib)] internal static partial void lp_handwriting_close(IntPtr regions);
    [LibraryImport(Lib)] internal static partial int lp_handwriting_count(IntPtr regions);
    [LibraryImport(Lib)] internal static partial Status lp_handwriting_get(IntPtr regions, int index, ref WritingRegionNative region);
    [LibraryImport(Lib)] internal static partial int lp_lines_count(IntPtr lines);
    [LibraryImport(Lib)] internal static partial int lp_lines_word_count(IntPtr lines);
    [LibraryImport(Lib)] internal static partial void lp_line_init(ref LineNative line);
    [LibraryImport(Lib)] internal static partial void lp_line_word_init(ref LineWordNative word);
    [LibraryImport(Lib)] internal static partial Status lp_lines_get(IntPtr lines, int index, ref LineNative line);
    [LibraryImport(Lib)] internal static partial Status lp_lines_get_word(IntPtr lines, int index, ref LineWordNative word);
    [LibraryImport(Lib)] internal static partial Status lp_page_scan_skew(PageHandle page, out double radians);
    [LibraryImport(Lib)] internal static partial int lp_page_image_count(PageHandle page);
    [LibraryImport(Lib)] internal static partial Status lp_page_get_image(PageHandle page, int index, ref PageImageNative image);

    [LibraryImport(Lib)] internal static partial Status lp_page_links(PageHandle page, out LinksHandle links);
    [LibraryImport(Lib)] internal static partial void lp_links_close(IntPtr links);
    [LibraryImport(Lib)] internal static partial int lp_links_count(LinksHandle links);
    [LibraryImport(Lib)] internal static partial void lp_link_init(ref LinkNative link);
    [LibraryImport(Lib)] internal static partial Status lp_links_get(LinksHandle links, int index, ref LinkNative link);
    [LibraryImport(Lib)] internal static partial Status lp_links_action(LinksHandle links, int index, ref ActionNative action);
    [LibraryImport(Lib)] internal static partial int lp_links_quads(LinksHandle links, int index, QuadNative* quads, int cap);
    [LibraryImport(Lib)] internal static partial int lp_links_hit(LinksHandle links, double x, double y);

    [LibraryImport(Lib)] internal static partial Status lp_document_layers(DocumentHandle doc, out LayersHandle layers);
    [LibraryImport(Lib)] internal static partial void lp_layers_close(IntPtr layers);
    [LibraryImport(Lib)] internal static partial Status lp_loader_create(ContextHandle ctx, ulong length, out LoaderHandle loader);
    [LibraryImport(Lib)] internal static partial void lp_loader_destroy(IntPtr loader);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_loader_add(LoaderHandle loader, ulong offset, byte* data, nuint count);
    [LibraryImport(Lib)] internal static unsafe partial nuint lp_loader_needed(LoaderHandle loader, ByteRangeNative* ranges, nuint max);
    [LibraryImport(Lib)] internal static partial ulong lp_loader_received(LoaderHandle loader);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_loader_open(LoaderHandle loader, string? password, out DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial Status lp_document_page_ready(DocumentHandle doc, int index);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_display_profile_create(byte* icc, nuint size, out DisplayProfileHandle profile);
    [LibraryImport(Lib)] internal static partial void lp_display_profile_destroy(IntPtr profile);
    [LibraryImport(Lib)] internal static partial IntPtr lp_display_profile_name(DisplayProfileHandle profile);
    [LibraryImport(Lib)] internal static partial int lp_display_profile_is_srgb(DisplayProfileHandle profile);
    [LibraryImport(Lib)] internal static partial uint lp_display_color(DisplayProfileHandle profile, uint rgb);
    [LibraryImport(Lib)] internal static partial int lp_layers_count(LayersHandle layers);
    [LibraryImport(Lib)] internal static partial void lp_layer_init(ref LayerNative layer);
    [LibraryImport(Lib)] internal static partial Status lp_layers_get(LayersHandle layers, int index, ref LayerNative layer);
    [LibraryImport(Lib)] internal static partial Status lp_layers_set_visible(LayersHandle layers, int index, int visible);
    [LibraryImport(Lib)] internal static partial void lp_layer_row_init(ref LayerRowNative row);
    [LibraryImport(Lib)] internal static partial int lp_layers_row_count(LayersHandle layers);
    [LibraryImport(Lib)] internal static partial Status lp_layers_get_row(LayersHandle layers, int row, ref LayerRowNative r);
    [LibraryImport(Lib)] internal static partial int lp_layers_config_count(LayersHandle layers);
    [LibraryImport(Lib)] internal static partial IntPtr lp_layers_config_name(LayersHandle layers, int config);
    [LibraryImport(Lib)] internal static partial Status lp_layers_apply_config(LayersHandle layers, int config);
    [LibraryImport(Lib)] internal static partial Status lp_layers_apply_intent(LayersHandle layers, int intent);

    [LibraryImport(Lib)] internal static partial Status lp_page_annots(PageHandle page, out AnnotsHandle annots);
    [LibraryImport(Lib)] internal static partial void lp_annots_close(IntPtr annots);
    [LibraryImport(Lib)] internal static partial int lp_annots_count(AnnotsHandle annots);
    [LibraryImport(Lib)] internal static partial void lp_annot_init(ref AnnotNative annot);
    [LibraryImport(Lib)] internal static partial Status lp_annots_get(AnnotsHandle annots, int index, ref AnnotNative annot);
    [LibraryImport(Lib)] internal static partial int lp_annots_quads(AnnotsHandle annots, int index, QuadNative* quads, int cap);
    [LibraryImport(Lib)] internal static partial long lp_annots_file(AnnotsHandle annots, int index, byte* buf, nuint cap);
    [LibraryImport(Lib)]
    internal static partial int lp_annots_lasso(AnnotsHandle annots, double* polygon, int points, double fraction, int* output, int cap);
    [LibraryImport(Lib)] internal static partial int lp_text_lasso(TextHandle text, double* polygon, int points, int* runs, int cap);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_transform_annots(DocumentHandle doc, int page, byte** ids, int count, double* m);
    [LibraryImport(Lib)] internal static partial void lp_restyle_init(ref RestyleNative restyle);
    [LibraryImport(Lib)] internal static partial void lp_eraser_init(ref EraserNative eraser);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_erase(DocumentHandle doc, int page, float* path, int points, ref EraserNative eraser, out int changed);
    [LibraryImport(Lib)] internal static partial int lp_stroke_is_scribble(float* points, int count);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_restyle_annots(DocumentHandle doc, int page, byte** ids, int count, ref RestyleNative restyle);
    [LibraryImport(Lib)] internal static partial byte* lp_annots_layer(AnnotsHandle annots, int index);
    [LibraryImport(Lib)] internal static partial int lp_annots_markup_kind(AnnotsHandle annots, int index);

    internal const int AnnotIdMax = 64;  // LP_ANNOT_ID_MAX
    internal const uint SaveAppend = 1;  // LP_SAVE_APPEND
    internal const uint SaveDecrypt = 2;  // LP_SAVE_DECRYPT
    [LibraryImport(Lib)] internal static partial void lp_ink_style_init(ref InkStyleNative style);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_add_ink(DocumentHandle doc, int page, InkStrokeNative* strokes, int strokeCount,
        ref InkStyleNative style, byte* id, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_ink_style(DocumentHandle doc, int page, string id, ref InkStyleNative style);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_delete_annot(DocumentHandle doc, int page, string id);
    [LibraryImport(Lib)] internal static partial void lp_markup_init(ref MarkupNative markup, int kind);
    [LibraryImport(Lib)] internal static partial void lp_shape_init(ref ShapeNative shape);
    [LibraryImport(Lib)] internal static partial void lp_ink_snap_options_init(ref InkSnapOptionsNative options);
    [LibraryImport(Lib)] internal static partial void lp_ink_snap_init(ref InkSnapNative snap);
    [LibraryImport(Lib)]
    internal static partial Status lp_snap_ink_text(TextHandle text, float* points, int count, ref InkSnapOptionsNative options, ref InkSnapNative snap);
    [LibraryImport(Lib)]
    internal static partial Status lp_snap_ink_lines(IntPtr lines, float* points, int count, ref InkSnapOptionsNative options, ref InkSnapNative snap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_snap_ink(DocumentHandle doc, int page, string inkId, ref InkSnapNative snap, byte* id, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_unsnap_ink(DocumentHandle doc, int page, string id, byte* inkId, nuint cap);
    [LibraryImport(Lib)] internal static partial int lp_annots_snapped(AnnotsHandle annots, int index);
    [LibraryImport(Lib)] internal static partial void lp_ink_word_init(ref InkWordNative word);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_ink_text(DocumentHandle doc, int page, string id, InkWordNative* words, int count);
    [LibraryImport(Lib)] internal static partial int lp_annots_ink_words(AnnotsHandle annots, int index, InkWordNative* words, int cap);
    [LibraryImport(Lib)] internal static partial void lp_ink_match_init(ref InkMatchNative match);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int lp_annots_find(AnnotsHandle annots, string query, ref SearchOptionsNative options, InkMatchNative* matches, int cap);
    [LibraryImport(Lib)]
    internal static partial Status lp_fit_shape(InkStrokeNative* strokes, int count, double tolerance, ref ShapeNative shape);
    [LibraryImport(Lib)] internal static partial Status lp_shape_markup(ShapeNative* shape, ref MarkupNative markup);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_add_markup(DocumentHandle doc, int page, ref MarkupNative markup, byte* id, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_markup(DocumentHandle doc, int page, string id, ref MarkupNative markup);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_annot_contents(DocumentHandle doc, int page, string id, string? contents);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_save(DocumentHandle doc, string path);
    [LibraryImport(Lib)] internal static partial Status lp_document_save_fd(DocumentHandle doc, int fd, uint flags);
    [LibraryImport(Lib)] internal static partial void lp_sign_options_init(ref SignOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_document_sign_prepare(DocumentHandle doc, ref SignOptionsNative options, out SignSessionHandle session);
    [LibraryImport(Lib)] internal static unsafe partial long lp_sign_session_data(SignSessionHandle session, int what, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_sign_session_load(byte* data, nuint size, out SignSessionHandle session);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_sign_session_set_signature(SignSessionHandle session, byte* signature, nuint size, uint flags);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_sign_session_write(SignSessionHandle session, DocumentHandle doc, string path);
    [LibraryImport(Lib)] internal static partial void lp_sign_session_close(IntPtr session);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_sign_session_set_timestamp(SignSessionHandle session, byte* reply, nuint size);
    [LibraryImport(Lib)] internal static partial void lp_timestamp_options_init(ref TimestampOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_document_timestamp_prepare(DocumentHandle doc, ref TimestampOptionsNative options, out SignSessionHandle session);
    [LibraryImport(Lib)] internal static partial void lp_validation_need_init(ref ValidationNeedNative need);
    [LibraryImport(Lib)] internal static partial Status lp_document_validation_begin(DocumentHandle doc, out ValidationHandle v);
    [LibraryImport(Lib)] internal static partial int lp_validation_certificate_count(ValidationHandle v);
    [LibraryImport(Lib)] internal static unsafe partial long lp_validation_certificate(ValidationHandle v, int index, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial int lp_validation_need_count(ValidationHandle v);
    [LibraryImport(Lib)] internal static partial Status lp_validation_get_need(ValidationHandle v, int index, ref ValidationNeedNative need);
    [LibraryImport(Lib)] internal static unsafe partial long lp_validation_request(ValidationHandle v, int index, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_validation_add(ValidationHandle v, byte* data, nuint size);
    [LibraryImport(Lib)] internal static partial Status lp_validation_apply(ValidationHandle v, DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial void lp_validation_close(IntPtr v);
    [LibraryImport(Lib)] internal static partial void lp_sign_check_init(ref SignCheckNative check);
    [LibraryImport(Lib)] internal static partial Status lp_document_sign_check(DocumentHandle doc, ref SignCheckNative check);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_save_copy(DocumentHandle doc, string path, uint flags);
    [LibraryImport(Lib)] internal static partial void lp_clean_scan_options_init(ref CleanScanOptionsNative options);
    [LibraryImport(Lib)] internal static partial void lp_ocr_word_init(ref OcrWordNative word);
    [LibraryImport(Lib)] internal static partial Status lp_ocr_sink_add_word(IntPtr sink, ref OcrWordNative word);
    [LibraryImport(Lib)] internal static partial void lp_ocr_provider_init(ref OcrProviderNative provider);
    [LibraryImport(Lib)] internal static partial void lp_ocr_options_init(ref OcrOptionsNative options);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_ocr(DocumentHandle doc, int first, int count, ref OcrProviderNative provider,
                                                   ref OcrOptionsNative options, out int done);
    [LibraryImport(Lib)] internal static partial void lp_ocr_info_init(ref OcrInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_ocr_info(DocumentHandle doc, int page, ref OcrInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_remove_ocr(DocumentHandle doc, int page);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_save_clean_scans(DocumentHandle doc, string path, ref CleanScanOptionsNative options);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_arrange_pages(DocumentHandle doc, int* order, int count);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_rotate_pages(DocumentHandle doc, int* pages, int count, int degrees);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_extract_pages(DocumentHandle doc, int* order, int count, string path, uint flags);
    [LibraryImport(Lib)] internal static partial void lp_new_page_init(ref NewPage page);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_insert_blank_pages(DocumentHandle doc, int at, int count, ref NewPage page);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_insert_pages(DocumentHandle doc, int at, DocumentHandle src, int* pages, int count);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_set_page_margins(DocumentHandle doc, int page, double* margins);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_page_margins(DocumentHandle doc, int page, double* margins);
    [LibraryImport(Lib)] internal static partial byte* lp_standard_stamp(int index);
    [LibraryImport(Lib)] internal static partial int lp_markup_init_stamp(ref MarkupNative markup, byte* name);
    [LibraryImport(Lib)] internal static partial void lp_image_stamp_init(ref ImageStampNative stamp);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_add_image_stamp(DocumentHandle doc, int page, ref ImageStampNative stamp,
        byte* id, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_annot_hidden(DocumentHandle doc, int page, string id, int hidden);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_annot_layer(DocumentHandle doc, int page, string id, string? layer);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_export_xfdf(DocumentHandle doc, uint what, string? fileName, out IntPtr xfdf);
    [LibraryImport(Lib)] internal static partial byte* lp_xfdf_data(IntPtr xfdf, out nuint size);
    [LibraryImport(Lib)] internal static partial void lp_xfdf_close(IntPtr xfdf);
    [LibraryImport(Lib)] internal static partial void lp_xfdf_report_init(ref XfdfReportNative report);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_import_xfdf(DocumentHandle doc, byte* data, nuint size, uint what,
        ref XfdfReportNative report);
    [LibraryImport(Lib)] internal static partial void lp_outline_edit_init(ref OutlineEditNative edit);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_add_outline_item(DocumentHandle doc, int parent, int before,
        ref OutlineEditNative edit, out int index);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_set_outline_item(DocumentHandle doc, int index, ref OutlineEditNative edit);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_move_outline_item(DocumentHandle doc, int index, int parent, int before);
    [LibraryImport(Lib)] internal static partial Status lp_document_delete_outline_item(DocumentHandle doc, int index);
    [LibraryImport(Lib)] internal static partial void lp_file_annot_init(ref FileAnnotNative file);
    [LibraryImport(Lib)]
    internal static partial Status lp_document_add_file_annot(DocumentHandle doc, int page, ref FileAnnotNative file,
        byte* id, nuint cap);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_annot_rect(DocumentHandle doc, int page, string id, double x0, double y0,
        double x1, double y1);

    [LibraryImport(Lib)] internal static partial Status lp_document_attachments(DocumentHandle doc, out AttachmentsHandle attachments);
    [LibraryImport(Lib)] internal static partial void lp_attachments_close(IntPtr attachments);
    [LibraryImport(Lib)] internal static partial int lp_attachments_count(AttachmentsHandle attachments);
    [LibraryImport(Lib)] internal static partial void lp_attachment_init(ref AttachmentNative attachment);
    [LibraryImport(Lib)] internal static partial Status lp_attachments_get(AttachmentsHandle attachments, int index, ref AttachmentNative attachment);
    [LibraryImport(Lib)] internal static partial long lp_attachments_data(AttachmentsHandle attachments, int index, byte* buf, nuint cap);

    [LibraryImport(Lib)] internal static partial Status lp_document_fonts(DocumentHandle doc, IntPtr cancel, out IntPtr fonts);
    [LibraryImport(Lib)] internal static partial void lp_fonts_close(IntPtr fonts);
    [LibraryImport(Lib)] internal static partial int lp_fonts_count(IntPtr fonts);
    [LibraryImport(Lib)] internal static partial void lp_font_init(ref FontNative font);
    [LibraryImport(Lib)] internal static partial Status lp_fonts_get(IntPtr fonts, int index, ref FontNative font);

    [LibraryImport(Lib)] internal static partial void lp_form_info_init(ref FormInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_form_info(DocumentHandle doc, ref FormInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_form(DocumentHandle doc, out IntPtr form);
    [LibraryImport(Lib)] internal static partial void lp_form_close(IntPtr form);
    [LibraryImport(Lib)] internal static partial int lp_form_count(IntPtr form);
    [LibraryImport(Lib)] internal static partial void lp_field_init(ref FieldNative field);
    [LibraryImport(Lib)] internal static partial Status lp_form_get(IntPtr form, int index, ref FieldNative field);
    [LibraryImport(Lib)] internal static partial IntPtr lp_form_value(IntPtr form, int index, int k);
    [LibraryImport(Lib)] internal static partial Status lp_form_option(IntPtr form, int index, int k, out IntPtr exportValue, out IntPtr display);
    [LibraryImport(Lib)] internal static partial void lp_field_widget_init(ref FieldWidgetNative widget);
    [LibraryImport(Lib)] internal static partial Status lp_form_widget(IntPtr form, int index, int k, ref FieldWidgetNative widget);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_field(DocumentHandle doc, string name, string? value);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_set_field_values(DocumentHandle doc, string name, byte** values, int count);

    [LibraryImport(Lib)] internal static partial Status lp_document_signatures(DocumentHandle doc, out IntPtr sigs);
    [LibraryImport(Lib)] internal static partial void lp_signatures_close(IntPtr sigs);
    [LibraryImport(Lib)] internal static partial int lp_signatures_count(IntPtr sigs);
    [LibraryImport(Lib)] internal static partial int lp_signatures_revision_count(IntPtr sigs);
    [LibraryImport(Lib)] internal static partial void lp_signature_init(ref SignatureNative sig);
    [LibraryImport(Lib)] internal static partial Status lp_signatures_get(IntPtr sigs, int index, ref SignatureNative sig);
    [LibraryImport(Lib)] internal static partial void lp_signature_widget_init(ref SignatureWidgetNative widget);
    [LibraryImport(Lib)] internal static partial Status lp_signatures_widget(IntPtr sigs, int index, int k, ref SignatureWidgetNative widget);
    [LibraryImport(Lib)] internal static unsafe partial long lp_signatures_certificate(IntPtr sigs, int index, int k, byte* buf, nuint cap);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static unsafe partial Status lp_asic_open_memory(ContextHandle ctx, byte* data, nuint size, string? nameHint,
                                                              out IntPtr asic);
    [LibraryImport(Lib)] internal static partial void lp_asic_close(IntPtr asic);
    [LibraryImport(Lib)] internal static partial void lp_asic_info_init(ref AsicInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_asic_get_info(IntPtr asic, ref AsicInfoNative info);
    [LibraryImport(Lib)] internal static partial void lp_asic_object_init(ref AsicObjectNative obj);
    [LibraryImport(Lib)] internal static partial Status lp_asic_object_get(IntPtr asic, int index, ref AsicObjectNative obj);
    [LibraryImport(Lib)] internal static unsafe partial long lp_asic_object_data(IntPtr asic, int index, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial void lp_asic_signature_init(ref AsicSignatureNative sig);
    [LibraryImport(Lib)] internal static partial Status lp_asic_signature_get(IntPtr asic, int index, ref AsicSignatureNative sig);
    [LibraryImport(Lib)] internal static unsafe partial long lp_asic_signature_certificate(IntPtr asic, int index, int k, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial int lp_asic_signature_covers(IntPtr asic, int index, int k);
    [LibraryImport(Lib)] internal static partial void lp_asic_manifest_init(ref AsicManifestNative manifest);
    [LibraryImport(Lib)] internal static partial Status lp_asic_manifest_get(IntPtr asic, int index, ref AsicManifestNative manifest);
    [LibraryImport(Lib)] internal static partial void lp_asic_reference_init(ref AsicReferenceNative reference);
    [LibraryImport(Lib)] internal static partial Status lp_asic_manifest_reference(IntPtr asic, int index, int k, ref AsicReferenceNative reference);
    [LibraryImport(Lib)] internal static unsafe partial long lp_asic_data(IntPtr asic, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static partial void lp_asic_file_init(ref AsicFileNative file);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_asic_create(ContextHandle ctx, int kind, AsicFileNative* files, int count, long time, out IntPtr asic);
    [LibraryImport(Lib)] internal static partial void lp_asic_sign_options_init(ref AsicSignOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_asic_sign_prepare(IntPtr asic, ref AsicSignOptionsNative options, out AsicSignSessionHandle session);
    [LibraryImport(Lib)] internal static partial void lp_asic_timestamp_options_init(ref AsicTimestampOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_asic_timestamp_prepare(IntPtr asic, ref AsicTimestampOptionsNative options, out AsicSignSessionHandle session);
    [LibraryImport(Lib)] internal static unsafe partial long lp_asic_sign_session_data(AsicSignSessionHandle session, int what, byte* buf, nuint cap);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_asic_sign_session_load(byte* data, nuint size, out AsicSignSessionHandle session);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_asic_sign_session_set_signature(AsicSignSessionHandle session, byte* signature, nuint size, uint flags);
    [LibraryImport(Lib)] internal static unsafe partial Status lp_asic_sign_session_set_timestamp(AsicSignSessionHandle session, byte* reply, nuint size);
    [LibraryImport(Lib)] internal static partial Status lp_asic_sign_session_write(AsicSignSessionHandle session, IntPtr asic, out IntPtr result);
    [LibraryImport(Lib)] internal static partial void lp_asic_sign_session_close(IntPtr session);
    [LibraryImport(Lib)] internal static partial Status lp_asic_validation_begin(IntPtr asic, out ValidationHandle v);
    [LibraryImport(Lib)] internal static partial Status lp_asic_validation_apply(ValidationHandle v, IntPtr asic, int signature, out IntPtr result);

    [LibraryImport(Lib)] internal static unsafe partial Status lp_certificate_open(byte* data, nuint size, out IntPtr cert);
    [LibraryImport(Lib)] internal static partial void lp_certificate_close(IntPtr cert);
    [LibraryImport(Lib)] internal static partial void lp_certificate_info_init(ref CertificateInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_certificate_get_info(IntPtr cert, ref CertificateInfoNative info);

    [LibraryImport(Lib)] internal static partial Status lp_document_revisions(DocumentHandle doc, out IntPtr revs);
    [LibraryImport(Lib)] internal static partial void lp_revisions_close(IntPtr revs);
    [LibraryImport(Lib)] internal static partial int lp_revisions_count(IntPtr revs);
    [LibraryImport(Lib)] internal static partial void lp_revision_init(ref RevisionNative rev);
    [LibraryImport(Lib)] internal static partial Status lp_revisions_get(IntPtr revs, int index, ref RevisionNative rev);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_open_revision(DocumentHandle doc, int index, string? password, out DocumentHandle revision);

    [LibraryImport(Lib)] internal static partial Status lp_document_structure(DocumentHandle doc, out IntPtr structure);
    [LibraryImport(Lib)] internal static partial void lp_structure_close(IntPtr structure);
    [LibraryImport(Lib)] internal static partial int lp_structure_marked(IntPtr structure);
    [LibraryImport(Lib)] internal static partial int lp_structure_count(IntPtr structure);
    [LibraryImport(Lib)] internal static partial void lp_struct_element_init(ref StructElementNative element);
    [LibraryImport(Lib)] internal static partial Status lp_structure_get(IntPtr structure, int index, ref StructElementNative element);
    [LibraryImport(Lib)] internal static partial void lp_struct_item_init(ref StructItemNative item);
    [LibraryImport(Lib)] internal static partial Status lp_structure_get_item(IntPtr structure, int element, int index, ref StructItemNative item);

    [LibraryImport(Lib)] internal static partial int lp_text_find_mcid(TextHandle text, int mcid, int start, out int first, out int count);
    [LibraryImport(Lib)] internal static partial IntPtr lp_text_font(TextHandle text, int font, out uint style);
    [LibraryImport(Lib)] internal static partial int lp_text_hit(TextHandle text, double x, double y, double tolerance);
    [LibraryImport(Lib)] internal static partial int lp_text_word(TextHandle text, int index, out int first);
    [LibraryImport(Lib)] internal static partial int lp_text_selection(TextHandle text, int index, int count, QuadNative* quads, int cap);

    [LibraryImport(Lib)] internal static partial void lp_view_options_init(ref ViewOptionsNative options);
    [LibraryImport(Lib)] internal static partial Status lp_view_create(DocumentHandle doc, ref ViewOptionsNative options, out ViewHandle view);
    [LibraryImport(Lib)] internal static partial void lp_view_destroy(IntPtr view);
    [LibraryImport(Lib)] internal static partial Status lp_view_set_layout(ViewHandle view, double* rects, int count);
    [LibraryImport(Lib)] internal static partial Status lp_view_set_crops(ViewHandle view, double* boxes, int count);
    [LibraryImport(Lib)] internal static partial Status lp_view_set_render(ViewHandle view, ref RenderParams p);
    [LibraryImport(Lib)] internal static partial void lp_viewport_init(ref ViewportNative viewport);
    [LibraryImport(Lib)] internal static partial Status lp_view_update(ViewHandle view, ref ViewportNative viewport);
    [LibraryImport(Lib)] internal static partial int lp_view_take_ready(ViewHandle view, ViewTileNative* tiles, int cap);
    [LibraryImport(Lib)] internal static partial void lp_view_free_pixels(ViewHandle view, ulong id);
    [LibraryImport(Lib)] internal static partial int lp_view_take_evicted(ViewHandle view, ulong* ids, int cap);
    [LibraryImport(Lib)] internal static partial int lp_view_draw_list(ViewHandle view, ViewDrawNative* draws, int cap, out uint state);
    [LibraryImport(Lib)] internal static partial void lp_view_stats_init(ref ViewStatsNative stats);
    [LibraryImport(Lib)] internal static partial void lp_view_get_stats(ViewHandle view, ref ViewStatsNative stats);
    [LibraryImport(Lib)] internal static partial int lp_view_tile_infos(ViewHandle view, ViewTileInfoNative* infos, int cap);

    // ---- helpers

    internal static string? Utf8(IntPtr p) => p == IntPtr.Zero ? null : Marshal.PtrToStringUTF8(p);

    internal static string Utf8(byte* p) => p == null ? "" : Marshal.PtrToStringUTF8((IntPtr)p) ?? "";

    internal delegate nuint SizedString(byte* buf, nuint cap);

    // A string from a function that copies it into (buf, cap) and returns its full length.
    internal static string ReadString(SizedString f)
    {
        nuint n = f(null, 0);
        if (n == 0) return "";
        if (n > int.MaxValue - 1) throw new OutOfMemoryException();
        byte[] buf = new byte[(int)n + 1];
        fixed (byte* p = buf) f(p, n + 1);
        return System.Text.Encoding.UTF8.GetString(buf, 0, (int)n);
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    internal static void FreeMemory(void* user) => NativeMemory.Free(user);

    /// <summary>The structs whose size differs from the native library's, as "name managed/native".</summary>
    internal static List<string> LayoutMismatches()
    {
        var bad = new List<string>();
        Probe<ContextOptions>(&lp_context_options_init, nameof(ContextOptions), bad);
        Probe<DocumentInfoNative>(&lp_document_info_init, nameof(DocumentInfoNative), bad);
        Probe<OutlineItemNative>(&lp_outline_item_init, nameof(OutlineItemNative), bad);
        Probe<ActionNative>(&lp_action_init, nameof(ActionNative), bad);
        Probe<LoadOptions>(&lp_load_options_init, nameof(LoadOptions), bad);
        Probe<OpenOptions>(&lp_open_options_init, nameof(OpenOptions), bad);
        Probe<RenderParams>(&lp_render_params_init, nameof(RenderParams), bad);
        Probe<TextCharNative>(&lp_text_char_init, nameof(TextCharNative), bad);
        Probe<TextBlockNative>(&lp_text_block_init, nameof(TextBlockNative), bad);
        Probe<SearchOptionsNative>(&lp_search_options_init, nameof(SearchOptionsNative), bad);
        Probe<ChunkOptionsNative>(&lp_chunk_options_init, nameof(ChunkOptionsNative), bad);
        Probe<ReaderNative>(&lp_reader_init, nameof(ReaderNative), bad);
        Probe<PageBoxNative>(&lp_page_box_init, nameof(PageBoxNative), bad);
        Probe<PageImageNative>(&lp_page_image_init, nameof(PageImageNative), bad);
        Probe<ContentBoxOptionsNative>(&lp_content_box_options_init, nameof(ContentBoxOptionsNative), bad);
        Probe<ScanCropOptionsNative>(&lp_scan_crop_options_init, nameof(ScanCropOptionsNative), bad);
        Probe<EraserNative>(&lp_eraser_init, nameof(EraserNative), bad);
        Probe<RestyleNative>(&lp_restyle_init, nameof(RestyleNative), bad);
        Probe<OcrWordNative>(&lp_ocr_word_init, nameof(OcrWordNative), bad);
        Probe<OcrProviderNative>(&lp_ocr_provider_init, nameof(OcrProviderNative), bad);
        Probe<OcrOptionsNative>(&lp_ocr_options_init, nameof(OcrOptionsNative), bad);
        Probe<OcrInfoNative>(&lp_ocr_info_init, nameof(OcrInfoNative), bad);
        Probe<CleanScanOptionsNative>(&lp_clean_scan_options_init, nameof(CleanScanOptionsNative), bad);
        Probe<LinesOptionsNative>(&lp_lines_options_init, nameof(LinesOptionsNative), bad);
        Probe<HandwritingOptionsNative>(&lp_handwriting_options_init, nameof(HandwritingOptionsNative), bad);
        Probe<WritingRegionNative>(&lp_writing_region_init, nameof(WritingRegionNative), bad);
        Probe<LineNative>(&lp_line_init, nameof(LineNative), bad);
        Probe<LineWordNative>(&lp_line_word_init, nameof(LineWordNative), bad);
        Probe<ObjectInfoNative>(&lp_object_info_init, nameof(ObjectInfoNative), bad);
        Probe<SnapNative>(&lp_snap_init, nameof(SnapNative), bad);
        Probe<PageViewportNative>(&lp_page_viewport_init, nameof(PageViewportNative), bad);
        Probe<MeasurePointNative>(&lp_measure_point_init, nameof(MeasurePointNative), bad);
        Probe<MeasureNative>(&lp_measure_init, nameof(MeasureNative), bad);
        Probe<LinkNative>(&lp_link_init, nameof(LinkNative), bad);
        Probe<LayerNative>(&lp_layer_init, nameof(LayerNative), bad);
        Probe<LayerRowNative>(&lp_layer_row_init, nameof(LayerRowNative), bad);
        Probe<AnnotNative>(&lp_annot_init, nameof(AnnotNative), bad);
        Probe<InkStyleNative>(&lp_ink_style_init, nameof(InkStyleNative), bad);
        Probe<MarkupNative>(&MarkupInit, nameof(MarkupNative), bad);
        Probe<ShapeNative>(&lp_shape_init, nameof(ShapeNative), bad);
        Probe<InkSnapOptionsNative>(&lp_ink_snap_options_init, nameof(InkSnapOptionsNative), bad);
        Probe<InkSnapNative>(&lp_ink_snap_init, nameof(InkSnapNative), bad);
        Probe<InkWordNative>(&lp_ink_word_init, nameof(InkWordNative), bad);
        Probe<InkMatchNative>(&lp_ink_match_init, nameof(InkMatchNative), bad);
        Probe<AttachmentNative>(&lp_attachment_init, nameof(AttachmentNative), bad);
        Probe<FontNative>(&lp_font_init, nameof(FontNative), bad);
        Probe<FormInfoNative>(&lp_form_info_init, nameof(FormInfoNative), bad);
        Probe<FieldNative>(&lp_field_init, nameof(FieldNative), bad);
        Probe<FieldWidgetNative>(&lp_field_widget_init, nameof(FieldWidgetNative), bad);
        Probe<SignatureNative>(&lp_signature_init, nameof(SignatureNative), bad);
        Probe<SignatureWidgetNative>(&lp_signature_widget_init, nameof(SignatureWidgetNative), bad);
        Probe<AsicInfoNative>(&lp_asic_info_init, nameof(AsicInfoNative), bad);
        Probe<AsicObjectNative>(&lp_asic_object_init, nameof(AsicObjectNative), bad);
        Probe<AsicSignatureNative>(&lp_asic_signature_init, nameof(AsicSignatureNative), bad);
        Probe<AsicManifestNative>(&lp_asic_manifest_init, nameof(AsicManifestNative), bad);
        Probe<AsicReferenceNative>(&lp_asic_reference_init, nameof(AsicReferenceNative), bad);
        Probe<AsicFileNative>(&lp_asic_file_init, nameof(AsicFileNative), bad);
        Probe<AsicSignOptionsNative>(&lp_asic_sign_options_init, nameof(AsicSignOptionsNative), bad);
        Probe<AsicTimestampOptionsNative>(&lp_asic_timestamp_options_init, nameof(AsicTimestampOptionsNative), bad);
        Probe<RevisionNative>(&lp_revision_init, nameof(RevisionNative), bad);
        Probe<StructElementNative>(&lp_struct_element_init, nameof(StructElementNative), bad);
        Probe<StructItemNative>(&lp_struct_item_init, nameof(StructItemNative), bad);
        Probe<ViewerPrefsNative>(&lp_viewer_prefs_init, nameof(ViewerPrefsNative), bad);
        Probe<ViewOptionsNative>(&lp_view_options_init, nameof(ViewOptionsNative), bad);
        Probe<ViewportNative>(&lp_viewport_init, nameof(ViewportNative), bad);
        Probe<ViewStatsNative>(&lp_view_stats_init, nameof(ViewStatsNative), bad);
        // structs without a size field: their C sizes on 64-bit platforms
        if (IntPtr.Size == 8)
        {
            if (sizeof(ViewTileNative) != 88) bad.Add($"{nameof(ViewTileNative)} {sizeof(ViewTileNative)}/88");
            if (sizeof(ViewDrawNative) != 40) bad.Add($"{nameof(ViewDrawNative)} {sizeof(ViewDrawNative)}/40");
            if (sizeof(ViewTileInfoNative) != 64) bad.Add($"{nameof(ViewTileInfoNative)} {sizeof(ViewTileInfoNative)}/64");
            if (sizeof(InkStrokeNative) != 24) bad.Add($"{nameof(InkStrokeNative)} {sizeof(InkStrokeNative)}/24");
        }
        return bad;
    }

    private static void MarkupInit(ref MarkupNative markup) => lp_markup_init(ref markup, 1);

    private static void Probe<T>(delegate*<ref T, void> init, string name, List<string> bad) where T : unmanaged
    {
        const int room = 4096;  // more than any struct: an init that writes past the managed size stays inside
        byte* p = (byte*)NativeMemory.AllocZeroed(room);
        try
        {
            init(ref Unsafe.AsRef<T>(p));
            uint native = *(uint*)p;
            if (native != (uint)sizeof(T)) bad.Add($"{name} {sizeof(T)}/{native}");
        }
        finally
        {
            NativeMemory.Free(p);
        }
    }
}

