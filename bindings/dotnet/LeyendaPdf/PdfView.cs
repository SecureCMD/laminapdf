// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;

namespace LeyendaPdf;

/// <summary>What a view keeps in its context's disk cache and reads back from it (<see cref="ViewOptions.DiskCache"/>).</summary>
[Flags]
public enum ViewDiskCache
{
    /// <summary>Nothing.</summary>
    None = 0,
    /// <summary>Every page's preview.</summary>
    Previews = 1,
    /// <summary>The sharp tiles of the screen, so that a document opens again where it was left.</summary>
    Screen = 2,
}

/// <summary>Settings of a <see cref="PdfView"/>.</summary>
public sealed record ViewOptions
{
    /// <summary>Render threads; 0 for one less than the cores (at least 1).</summary>
    public int Threads { get; init; }
    /// <summary>Tile side in pixels, 16 to 4096.</summary>
    public int TileSize { get; init; } = 256;
    /// <summary>Bytes of tile pixels the view and the app hold together.</summary>
    public long MemoryBudget { get; init; } = 256L << 20;
    /// <summary>Long side of each page's preview in pixels, up to 4096; 0 for no previews.</summary>
    public int PreviewSize { get; init; } = 256;
    /// <summary>The layout of the tiles' pixels.</summary>
    public PixelFormat Format { get; init; } = PixelFormat.Native;
    /// <summary>The annotations drawn.</summary>
    public AnnotationFilter Annotations { get; init; } = AnnotationFilter.All;
    /// <summary>What pages are drawn for: it selects the annotations drawn and the visibility of layers.</summary>
    public RenderIntent Intent { get; init; } = RenderIntent.View;
    /// <summary>What is kept in the context's disk cache, if it has one, and read back from it.</summary>
    public ViewDiskCache DiskCache { get; init; } = ViewDiskCache.Previews | ViewDiskCache.Screen;
    /// <summary>At rest, the sharp tiles are drawn at the viewport's own scale (levels from <see cref="PdfView.ExactLevel"/> on),
    /// for screens that must get them pixel for pixel.</summary>
    public bool ExactScale { get; init; }
}

/// <summary>Where a page lies in the layout, in layout units: the app's own space (for example points at zoom 1, y down).</summary>
public readonly record struct ViewRect(double X, double Y, double Width, double Height);

/// <summary>The visible area of a <see cref="PdfView"/> and how it moves.</summary>
/// <param name="X">Left of the visible area, in layout units.</param>
/// <param name="Y">Top of the visible area, in layout units.</param>
/// <param name="Width">Width of the visible area, in layout units.</param>
/// <param name="Height">Height of the visible area, in layout units.</param>
/// <param name="Scale">Device pixels per layout unit; more than 0.</param>
public readonly record struct Viewport(double X, double Y, double Width, double Height, double Scale)
{
    /// <summary>Horizontal motion in layout units per second.</summary>
    public double VelocityX { get; init; }
    /// <summary>Vertical motion in layout units per second.</summary>
    public double VelocityY { get; init; }
    /// <summary>Horizontal centre where the motion will stop (end of a fling, page turn).</summary>
    public double TargetX { get; init; }
    /// <summary>Vertical centre where the motion will stop.</summary>
    public double TargetY { get; init; }
    /// <summary>The scale the motion will stop at; 0 for no target.</summary>
    public double TargetScale { get; init; }
    /// <summary>A finger is down or the camera animates: sharp tiles wait for the target.</summary>
    public bool Moving { get; init; }
}

/// <summary>A tile or page preview of a <see cref="PdfView"/>.</summary>
/// <param name="Id">Names the tile until it is evicted (<see cref="PdfView.TakeEvicted"/>); never 0.</param>
/// <param name="Page">The page, from 0.</param>
/// <param name="Level">Level n draws 2^(n/2) device pixels per layout unit; <see cref="PdfView.PreviewLevel"/> for a
/// page's preview.</param>
/// <param name="TileX">Column of the tile in its level.</param>
/// <param name="TileY">Row of the tile in its level.</param>
/// <param name="X">Left of where the tile goes, in layout units.</param>
/// <param name="Y">Top of where the tile goes, in layout units.</param>
/// <param name="Width">Width of where the tile goes, in layout units.</param>
/// <param name="Height">Height of where the tile goes, in layout units.</param>
/// <param name="PixelWidth">Width in pixels.</param>
/// <param name="PixelHeight">Height in pixels.</param>
/// <param name="Stride">Bytes per row of pixels.</param>
/// <param name="Format">The layout of the pixels.</param>
public readonly record struct ViewTile(ulong Id, int Page, int Level, int TileX, int TileY, double X, double Y, double Width,
                                       double Height, int PixelWidth, int PixelHeight, int Stride, PixelFormat Format)
{
    /// <summary>A page's preview rather than a tile.</summary>
    public bool IsPreview => Level == PdfView.PreviewLevel;
}

/// <summary>A finished tile with a copy of its pixels: <see cref="ViewTile.PixelHeight"/> rows of
/// <see cref="ViewTile.Stride"/> bytes.</summary>
public sealed record ReadyTile(ViewTile Tile, byte[] Pixels);

/// <summary>Receives a finished tile; <paramref name="pixels"/> are valid during the call only.</summary>
public delegate void ReadyTileHandler(in ViewTile tile, ReadOnlySpan<byte> pixels);

/// <summary>An entry of <see cref="ViewDrawList"/>: a tile and where it is drawn, in layout units.</summary>
public readonly record struct ViewDraw(ulong Id, double X, double Y, double Width, double Height);

/// <summary>The state of a view after its last viewport.</summary>
[Flags]
public enum ViewState
{
    /// <summary>Neither complete nor busy.</summary>
    None = 0,
    /// <summary>Every visible page shows sharp tiles at the viewport's scale (also when no page is visible).</summary>
    Complete = 1,
    /// <summary>Tiles are being rendered or are queued.</summary>
    Busy = 2,
}

/// <summary>What to draw for the last viewport, bottom to top, and the view's state.</summary>
public sealed record ViewDrawList(IReadOnlyList<ViewDraw> Items, ViewState State)
{
    /// <summary>Every visible page shows sharp tiles.</summary>
    public bool IsComplete => State.HasFlag(ViewState.Complete);
    /// <summary>Tiles are being rendered or are queued.</summary>
    public bool IsBusy => State.HasFlag(ViewState.Busy);
}

/// <summary>Counters of a <see cref="PdfView"/>. Counts are since the view was created; times in milliseconds.</summary>
public sealed record ViewStats
{
    /// <summary>Tile jobs waiting.</summary>
    public int Queued { get; init; }
    /// <summary>Tile jobs running.</summary>
    public int Rendering { get; init; }
    /// <summary>Tiles the view or the app holds.</summary>
    public int Tiles { get; init; }
    /// <summary>Previews the view or the app holds.</summary>
    public int Previews { get; init; }
    /// <summary>Bytes of their pixels, as counted against the memory budget.</summary>
    public long Bytes { get; init; }
    /// <summary>Tiles and previews rendered.</summary>
    public long Rendered { get; init; }
    /// <summary>Renders stopped because they were no longer wanted.</summary>
    public long Cancelled { get; init; }
    /// <summary>Average render time of a tile.</summary>
    public double RenderMilliseconds { get; init; }
    /// <summary>The sharp level for the last viewport.</summary>
    public int Level { get; init; }
    /// <summary>Tiles and previews read from the disk cache.</summary>
    public long FromDisk { get; init; }
    /// <summary>Waiting jobs by priority: 0 screen, 1 zoom target, 2 ahead of the motion, 3 background previews.</summary>
    public IReadOnlyList<int> QueuedByPriority { get; init; } = [0, 0, 0, 0];
    /// <summary>Waiting jobs the memory budget holds back.</summary>
    public int HeldBack { get; init; }
    /// <summary>The memory budget in bytes.</summary>
    public long Budget { get; init; }
    /// <summary>Bytes of tile pixels the view itself still holds (not yet taken and freed).</summary>
    public long PixelBytes { get; init; }
    /// <summary>The 95th percentile render time over the last 256 renders.</summary>
    public double RenderMillisecondsP95 { get; init; }
    /// <summary>The longest render time over the last 256 renders.</summary>
    public double RenderMillisecondsMax { get; init; }
    /// <summary>Average render time of a preview.</summary>
    public double PreviewMilliseconds { get; init; }
    /// <summary>Pages loaded to render tiles.</summary>
    public long PageLoads { get; init; }
    /// <summary>Their average load time.</summary>
    public double PageLoadMilliseconds { get; init; }
    /// <summary>Screen tiles wanted at each update.</summary>
    public long ScreenWanted { get; init; }
    /// <summary>Of <see cref="ScreenWanted"/>, those already present in memory.</summary>
    public long ScreenPresent { get; init; }
    /// <summary>Disk cache lookups that found nothing usable.</summary>
    public long DiskMisses { get; init; }
    /// <summary>Average time of a disk cache hit.</summary>
    public double DiskReadMilliseconds { get; init; }
    /// <summary>Bytes the context's disk cache uses; 0 without one.</summary>
    public long DiskUsage { get; init; }
    /// <summary>Pixel bytes waiting to be written to the disk cache.</summary>
    public long DiskPending { get; init; }
    /// <summary>Calls of <see cref="PdfView.Update"/>.</summary>
    public long Updates { get; init; }
}

/// <summary>The state of a tile in <see cref="PdfView.TileInfos"/>.</summary>
public enum TileState
{
    /// <summary>The app has taken it.</summary>
    Drawable = 0,
    /// <summary>Finished, not taken yet.</summary>
    Ready = 1,
    /// <summary>Being rendered.</summary>
    Rendering = 2,
    /// <summary>Waiting to be rendered.</summary>
    Queued = 3,
    /// <summary>Waiting, but the memory budget holds it back.</summary>
    HeldBack = 4,
}

/// <summary>A tile or preview a view knows of, for a developer overlay.</summary>
/// <param name="Page">The page, from 0.</param>
/// <param name="Level">Its level; <see cref="PdfView.PreviewLevel"/> for a preview.</param>
/// <param name="TileX">Column in its level.</param>
/// <param name="TileY">Row in its level.</param>
/// <param name="X">Left of where it goes, in layout units.</param>
/// <param name="Y">Top of where it goes, in layout units.</param>
/// <param name="Width">Width of where it goes, in layout units.</param>
/// <param name="Height">Height of where it goes, in layout units.</param>
/// <param name="State">Its state.</param>
/// <param name="Priority">For a queued tile, 0-3 as in <see cref="ViewStats.QueuedByPriority"/>; otherwise -1.</param>
/// <param name="FromDisk">Drawable or ready: read from the disk cache.</param>
/// <param name="Milliseconds">Drawable or ready: the time it took to render or read.</param>
public readonly record struct ViewTileInfo(int Page, int Level, int TileX, int TileY, double X, double Y, double Width,
                                           double Height, TileState State, int Priority, bool FromDisk, float Milliseconds);

/// <summary>
/// Tiles for a scrolling, zooming viewer. The app lays the pages out (<see cref="SetLayout"/>) and moves the camera; each
/// frame it tells the view what is visible (<see cref="Update"/>), takes the tiles that are ready (<see cref="TakeReady(int)"/>),
/// drops the ones the view evicts (<see cref="TakeEvicted"/>) and draws the list the view gives (<see cref="DrawList"/>).
/// The view renders on its own threads, keeps a preview of every page, predicts from the motion and keeps memory within
/// the budget. Its methods may be called from any thread; they run one at a time. The view keeps its document open until
/// it is disposed.
/// </summary>
public sealed class PdfView : IDisposable
{
    /// <summary>The <see cref="ViewTile.Level"/> of a page's preview.</summary>
    public const int PreviewLevel = -100;
    /// <summary>Levels from this one on draw (level - ExactLevel) / 65536 device pixels per layout unit (<see cref="ViewOptions.ExactScale"/>).</summary>
    public const int ExactLevel = 1 << 28;

    private readonly ViewHandle handle;
    private readonly Lock gate = new();

    /// <summary>Creates a view of a document.</summary>
    /// <param name="document">The document; it stays open while the view lives.</param>
    /// <param name="options">Settings; null for the defaults.</param>
    /// <param name="wake">Called from a render thread when something is ready to take. It should only signal the app's
    /// drawing thread: it must not call the view, and exceptions it throws are ignored.</param>
    /// <exception cref="LeyendaException">Options out of range (<see cref="Status.Argument"/>).</exception>
    public unsafe PdfView(PdfDocument document, ViewOptions? options = null, Action? wake = null)
    {
        ArgumentNullException.ThrowIfNull(document);
        options ??= new ViewOptions();
        ViewOptionsNative o = default;
        Native.lp_view_options_init(ref o);
        o.threads = options.Threads;
        o.tile_size = options.TileSize;
        o.memory_budget = (nuint)Math.Max(0, options.MemoryBudget);
        o.preview_size = options.PreviewSize;
        o.format = (int)options.Format;
        o.annotations = (int)options.Annotations;
        o.intent = (int)options.Intent;
        o.disk_cache = (int)options.DiskCache;
        o.exact_scale = options.ExactScale ? 1 : 0;
        GCHandle gc = default;
        if (wake is not null)
        {
            gc = GCHandle.Alloc(wake);
            o.wake = &OnWake;
            o.user = (void*)GCHandle.ToIntPtr(gc);
        }
        Status s = Native.lp_view_create(document.Handle, ref o, out ViewHandle h);
        if (s != Status.Ok)
        {
            if (gc.IsAllocated) gc.Free();
            h.Dispose();
            throw LeyendaException.Create(s);
        }
        h.Wake = gc;
        handle = h;
        Document = document;
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnWake(void* user)
    {
        try
        {
            ((Action)GCHandle.FromIntPtr((IntPtr)user).Target!)();
        }
        catch
        {
            // nothing may cross into native code
        }
    }

    /// <summary>The document the view shows.</summary>
    public PdfDocument Document { get; }

    /// <summary>Where each page lies: page i fills <c>rects[i]</c> with its own rotation; pages from
    /// <c>rects.Length</c> on are not shown. Tiles of pages whose rectangle changed size are evicted.</summary>
    public unsafe void SetLayout(ReadOnlySpan<ViewRect> rects)
    {
        var flat = new double[checked(rects.Length * 4)];
        for (int i = 0; i < rects.Length; ++i)
        {
            flat[4 * i] = rects[i].X;
            flat[4 * i + 1] = rects[i].Y;
            flat[4 * i + 2] = rects[i].Width;
            flat[4 * i + 3] = rects[i].Height;
        }
        lock (gate)
        {
            fixed (double* p = flat) LeyendaException.Check(Native.lp_view_set_layout(handle, p, rects.Length));
        }
    }

    /// <summary>Pages shown cropped: page i shows the region <c>boxes[i]</c> (page units, for example from
    /// <see cref="PdfDocument.ScanCrops"/>) stretched to its layout rectangle, which should have the region's
    /// proportions; null, and pages from <c>boxes.Length</c> on, show their whole crop box. Tiles of pages whose region
    /// changed are evicted.</summary>
    public unsafe void SetCrops(ReadOnlySpan<PageRect?> boxes)
    {
        var flat = new double[checked(boxes.Length * 4)];
        for (int i = 0; i < boxes.Length; ++i)
        {
            if (boxes[i] is not { } b) continue;
            flat[4 * i] = b.X0;
            flat[4 * i + 1] = b.Y0;
            flat[4 * i + 2] = b.X1;
            flat[4 * i + 3] = b.Y1;
        }
        lock (gate)
        {
            fixed (double* p = flat) LeyendaException.Check(Native.lp_view_set_crops(handle, p, boxes.Length));
        }
    }

    /// <summary>How pages are drawn: the background and the options' layers, thin lines and look. The view chooses the
    /// threads and the dither origin itself. A change evicts every tile. The layers are used as they change, until another
    /// call replaces them.</summary>
    /// <exception cref="LeyendaException">An option out of range (<see cref="Status.Argument"/>).</exception>
    public void SetRender(uint background = 0xFFFFFFFF, RenderOptions? options = null)
    {
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        p.background = background;
        if (options is not null)
        {
            p.thin_lines = (int)options.ThinLines;
            p.look = (uint)options.Look;
            p.paper = options.Paper;
            p.text_darken = options.TextDarken;
            p.contrast = options.Contrast;
            p.levels = options.Levels;
            p.dither = (int)options.Dither;
            p.night_images = (int)options.NightImages;
            p.scan_bold = options.ScanBold;
            p.overprint = (int)options.Overprint;
            p.glyphs = (int)options.Glyphs;
            p.max_pixels = options.MaxPixels;
        }
        SafeHandle? layers = options?.Layers?.Handle;
        lock (gate)
        {
            bool added = false;
            layers?.DangerousAddRef(ref added);
            try
            {
                p.layers = layers?.DangerousGetHandle() ?? IntPtr.Zero;
                using var display = new SafeRef(options?.Display?.Handle);  // the view keeps its own reference
                p.display = display.Pointer;
                LeyendaException.Check(Native.lp_view_set_render(handle, ref p));
            }
            catch
            {
                if (added) layers!.DangerousRelease();
                throw;
            }
            // the layers stay open until replaced or the view is disposed
            handle.Layers?.DangerousRelease();
            handle.Layers = added ? layers : null;
        }
    }

    /// <summary>The visible area changed (or every frame: an unchanged viewport costs little). Reschedules the work.</summary>
    /// <exception cref="LeyendaException">A scale that is not positive or an area that is not finite (<see cref="Status.Argument"/>).</exception>
    public void Update(in Viewport viewport)
    {
        ViewportNative v = default;
        Native.lp_viewport_init(ref v);
        v.x = viewport.X;
        v.y = viewport.Y;
        v.width = viewport.Width;
        v.height = viewport.Height;
        v.scale = viewport.Scale;
        v.vx = viewport.VelocityX;
        v.vy = viewport.VelocityY;
        v.target_x = viewport.TargetX;
        v.target_y = viewport.TargetY;
        v.target_scale = viewport.TargetScale;
        v.flags = viewport.Moving ? 1u : 0u;
        lock (gate) LeyendaException.Check(Native.lp_view_update(handle, ref v));
    }

    /// <summary>Takes up to <paramref name="max"/> newly finished tiles with a copy of their pixels. Each is the app's to
    /// draw until the view evicts it, and counts against the memory budget until then.</summary>
    public IReadOnlyList<ReadyTile> TakeReady(int max = int.MaxValue)
    {
        var list = new List<ReadyTile>();
        TakeReady((in ViewTile t, ReadOnlySpan<byte> px) => list.Add(new ReadyTile(t, px.ToArray())), max);
        return list;
    }

    /// <summary>Takes up to <paramref name="max"/> newly finished tiles and hands each to <paramref name="handler"/> with
    /// its pixels, which are valid during the call only (to upload them to a texture, for example). Each tile is the app's
    /// to draw until the view evicts it, and counts against the memory budget until then. Returns how many were taken. When
    /// the handler throws, the tiles taken in the same call are still the app's.</summary>
    public unsafe int TakeReady(ReadyTileHandler handler, int max = int.MaxValue)
    {
        ArgumentNullException.ThrowIfNull(handler);
        const int batch = 16;
        ViewTileNative* buf = stackalloc ViewTileNative[batch];
        int total = 0;
        lock (gate)
        {
            while (total < max)
            {
                int n = Native.lp_view_take_ready(handle, buf, Math.Min(batch, max - total));
                if (n <= 0) break;
                total += n;
                int freed = 0;
                try
                {
                    for (int i = 0; i < n; ++i)
                    {
                        ref ViewTileNative t = ref buf[i];
                        var tile = new ViewTile(t.id, t.page, t.level, t.tx, t.ty, t.x, t.y, t.width, t.height, t.pixel_width,
                                                t.pixel_height, checked((int)t.stride), (PixelFormat)t.format);
                        var px = t.pixels == IntPtr.Zero
                            ? ReadOnlySpan<byte>.Empty
                            : new ReadOnlySpan<byte>((void*)t.pixels, checked(t.pixel_height * (int)t.stride));
                        handler(in tile, px);
                        Native.lp_view_free_pixels(handle, t.id);
                        freed = i + 1;
                    }
                }
                finally
                {
                    for (int i = freed; i < n; ++i) Native.lp_view_free_pixels(handle, buf[i].id);
                }
                if (n < batch) break;
            }
        }
        return total;
    }

    /// <summary>The ids of tiles the app must drop and never draw again.</summary>
    public unsafe IReadOnlyList<ulong> TakeEvicted()
    {
        const int batch = 256;
        ulong* buf = stackalloc ulong[batch];
        var ids = new List<ulong>();
        lock (gate)
        {
            while (true)
            {
                int n = Native.lp_view_take_evicted(handle, buf, batch);
                for (int i = 0; i < n; ++i) ids.Add(buf[i]);
                if (n < batch) break;
            }
        }
        return ids;
    }

    /// <summary>What to draw for the last viewport, bottom to top: previews, a coarser complete level, then the sharp level
    /// once every visible tile of it has been taken (all at once, never a mix). Only taken tiles are listed.</summary>
    public unsafe ViewDrawList DrawList()
    {
        lock (gate)
        {
            int cap = 64;
            while (true)
            {
                var buf = new ViewDrawNative[cap];
                int n;
                uint state;
                fixed (ViewDrawNative* p = buf) n = Native.lp_view_draw_list(handle, p, cap, out state);
                if (n > cap)
                {
                    cap = n;
                    continue;
                }
                var items = new ViewDraw[Math.Max(0, n)];
                for (int i = 0; i < items.Length; ++i)
                    items[i] = new ViewDraw(buf[i].id, buf[i].x, buf[i].y, buf[i].width, buf[i].height);
                return new ViewDrawList(items, (ViewState)state);
            }
        }
    }

    /// <summary>The view's counters.</summary>
    public unsafe ViewStats Stats
    {
        get
        {
            ViewStatsNative s = default;
            Native.lp_view_stats_init(ref s);
            lock (gate) Native.lp_view_get_stats(handle, ref s);
            return new ViewStats
            {
                Queued = s.queued,
                Rendering = s.rendering,
                Tiles = s.tiles,
                Previews = s.previews,
                Bytes = (long)s.bytes,
                Rendered = s.rendered,
                Cancelled = s.cancelled,
                RenderMilliseconds = s.render_ms,
                Level = s.level,
                FromDisk = s.from_disk,
                QueuedByPriority = [s.queued_by_priority[0], s.queued_by_priority[1], s.queued_by_priority[2], s.queued_by_priority[3]],
                HeldBack = s.held_back,
                Budget = (long)s.budget,
                PixelBytes = (long)s.pixel_bytes,
                RenderMillisecondsP95 = s.render_ms_p95,
                RenderMillisecondsMax = s.render_ms_max,
                PreviewMilliseconds = s.preview_ms,
                PageLoads = s.page_loads,
                PageLoadMilliseconds = s.page_load_ms,
                ScreenWanted = s.screen_wanted,
                ScreenPresent = s.screen_present,
                DiskMisses = s.disk_misses,
                DiskReadMilliseconds = s.disk_read_ms,
                DiskUsage = (long)Math.Min(s.disk_usage, long.MaxValue),
                DiskPending = (long)s.disk_pending,
                Updates = s.updates,
            };
        }
    }

    /// <summary>Every tile and preview the view knows of, for a developer overlay: drawable and ready first, then rendering,
    /// then queued in priority order.</summary>
    public unsafe IReadOnlyList<ViewTileInfo> TileInfos()
    {
        lock (gate)
        {
            int cap = Native.lp_view_tile_infos(handle, null, 0);
            while (true)
            {
                if (cap <= 0) return [];
                var buf = new ViewTileInfoNative[cap];
                int n;
                fixed (ViewTileInfoNative* p = buf) n = Native.lp_view_tile_infos(handle, p, cap);
                if (n > cap)
                {
                    cap = n;
                    continue;
                }
                var list = new ViewTileInfo[n];
                for (int i = 0; i < n; ++i)
                {
                    ref ViewTileInfoNative t = ref buf[i];
                    list[i] = new ViewTileInfo(t.page, t.level, t.tx, t.ty, t.x, t.y, t.width, t.height, (TileState)t.state,
                                               t.priority, t.from_disk != 0, t.ms);
                }
                return list;
            }
        }
    }

    /// <summary>Stops the render threads, waiting for them, and frees the view. Do not call it from the wake callback.</summary>
    public void Dispose()
    {
        lock (gate) handle.Dispose();
    }
}
