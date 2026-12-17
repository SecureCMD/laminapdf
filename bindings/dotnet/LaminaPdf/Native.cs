// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace LaminaPdf;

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

[StructLayout(LayoutKind.Sequential)]
internal struct ContextOptions
{
    public uint size;
    public int threads;
    public IntPtr font_dir;
    public nuint cache_budget;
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
internal struct LoadOptions
{
    public uint size;
    public int annotations;
    public IntPtr cancel;
    public int text;
    public int intent;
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

internal static unsafe partial class Native
{
    private const string Lib = "laminapdf";

    [LibraryImport(Lib)] internal static partial uint lp_version();
    [LibraryImport(Lib)] internal static partial IntPtr lp_version_string();
    [LibraryImport(Lib)] internal static partial IntPtr lp_error_message();

    [LibraryImport(Lib)] internal static partial void lp_context_options_init(ref ContextOptions options);
    [LibraryImport(Lib)] internal static partial Status lp_context_create(ref ContextOptions options, out ContextHandle ctx);
    [LibraryImport(Lib)] internal static partial void lp_context_destroy(IntPtr ctx);
    [LibraryImport(Lib)] internal static partial void lp_context_trim(ContextHandle ctx, nuint target);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_open_file(ContextHandle ctx, string path, string? password, out DocumentHandle doc);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial Status lp_document_open_memory(ContextHandle ctx, void* data, nuint length, string? password,
        delegate* unmanaged[Cdecl]<void*, void> release, void* user, out DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial void lp_document_close(IntPtr doc);
    [LibraryImport(Lib)] internal static partial void lp_document_info_init(ref DocumentInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_get_info(DocumentHandle doc, ref DocumentInfoNative info);
    [LibraryImport(Lib)] internal static partial Status lp_document_complete_pages(DocumentHandle doc);
    [LibraryImport(Lib)] internal static partial Status lp_document_fingerprint(DocumentHandle doc, byte* out65);
    [LibraryImport(Lib)] internal static partial Status lp_document_page_box(DocumentHandle doc, int index, ref PageBoxNative box);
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
        Probe<RenderParams>(&lp_render_params_init, nameof(RenderParams), bad);
        Probe<TextCharNative>(&lp_text_char_init, nameof(TextCharNative), bad);
        Probe<TextBlockNative>(&lp_text_block_init, nameof(TextBlockNative), bad);
        Probe<SearchOptionsNative>(&lp_search_options_init, nameof(SearchOptionsNative), bad);
        Probe<ChunkOptionsNative>(&lp_chunk_options_init, nameof(ChunkOptionsNative), bad);
        return bad;
    }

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

