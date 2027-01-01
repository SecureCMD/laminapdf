// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Tiles for a scrolling, zooming viewer (lp_view_*), on the public API.
#include <leyendapdf/leyendapdf.h>

#include "internal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <string>
#include <vector>

#include "disk_cache.h"
#include "display_profile.h"

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg);  // sets lp_error_message
void retainDocument(lp_document* d);
void releaseDocument(lp_document* d);
DiskCache* diskCacheOf(lp_document* d);
const std::string& fontDirOf(lp_document* d);
const std::string& fontsIdOf(lp_document* d);
}  // namespace leyenda::capi
using leyenda::capi::DiskCache;
using leyenda::capi::fail;

namespace {

constexpr int kMinLevel = -40, kMaxLevel = 16;
// Previews are shown several times enlarged (a 256 px page on a screen of 1000 or more): a line of width 0, the
// thinnest a device draws, gets a quarter of a preview pixel, about one screen pixel, instead of a whole one that
// the enlargement turns into a bar.
constexpr float kPreviewHairline = 0.25f;
constexpr size_t kMaxTilesPerClass = 2048;
constexpr int kMaxCoverage = 4096;  // a level needing more tiles for the screen is never complete

struct Key {
    int page = 0, level = 0, tx = 0, ty = 0;
    bool operator==(const Key&) const = default;
};

struct KeyHash {
    size_t operator()(const Key& k) const {
        uint64_t h = uint64_t(uint32_t(k.page)) * 0x9E3779B97F4A7C15ull;
        h ^= (uint64_t(uint32_t(k.level)) << 40) ^ (uint64_t(uint32_t(k.tx)) << 20) ^ uint64_t(uint32_t(k.ty));
        h *= 0xBF58476D1CE4E5B9ull;
        return size_t(h ^ (h >> 31));
    }
};

// FNV-1a over the values that decide a tile's pixels.
struct Hasher {
    uint64_t h = 0xcbf29ce484222325ull;
    void bytes(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    }
    template <class T>
    void add(T v) {
        bytes(&v, sizeof v);
    }
    void add(const std::string& s) {
        add(uint64_t(s.size()));
        bytes(s.data(), s.size());
    }
};

struct Rect {
    double x = 0, y = 0, w = 0, h = 0;
    double right() const { return x + w; }
    double bottom() const { return y + h; }
    bool intersects(const Rect& o) const { return x < o.right() && o.x < right() && y < o.bottom() && o.y < bottom(); }
};

double levelScale(int level) {
    if (level >= LP_VIEW_EXACT) return double(level - LP_VIEW_EXACT) / 65536.0;
    return std::pow(2.0, level / 2.0);
}

int levelFor(double scale) {
    if (!(scale > 0)) return 0;
    int l = int(std::ceil(2 * std::log2(scale) - 1e-9));
    return std::clamp(l, kMinLevel, kMaxLevel);
}

// The level of the scale itself, unless one of the steps already is (or the scale is outside them).
int exactLevelFor(double scale) {
    const int l = levelFor(scale);
    const double q = std::round(scale * 65536.0);
    if (std::abs(levelScale(l) - scale) <= 1e-9 * scale || scale < levelScale(kMinLevel) ||
        scale > levelScale(kMaxLevel) || q < 1)
        return l;
    return LP_VIEW_EXACT + int(q);
}

// A page drawn at some pixel size, cut in tiles.
struct Grid {
    int width = 1, height = 1, columns = 1, rows = 1;
};

struct Tile {
    uint64_t id = 0;
    Key key;
    Rect rect;
    int pw = 0, ph = 0;
    std::vector<uint8_t> pixels;
    size_t bytes = 0;
    bool taken = false;
    uint64_t lastWanted = 0;
    float ms = 0;  // to render or read
    bool fromDisk = false;
};

struct Job {
    Key key;
    int cls = 0;
    bool done = false;  // started, or nothing to do
};

struct InFlight {
    lp_cancel* cancel = nullptr;
    uint64_t pageGen = 0;
};

struct PageSlot {
    std::mutex m;
    lp_page* page = nullptr;
    bool failed = false;
    ~PageSlot() {
        if (page) lp_page_close(page);
    }
};

}  // namespace

struct lp_view {
    lp_document* doc = nullptr;
    lp_view_options opt{};
    int pageCount = 0;
    std::vector<lp_page_box> boxes;  // read on demand; size = pageCount
    std::vector<char> boxRead;

    std::mutex m;
    std::condition_variable cv;
    bool stop = false;
    std::vector<std::thread> threads;

    // Layout and drawing parameters.
    std::vector<Rect> rects;
    std::vector<std::array<double, 4>> crops;  // per page: the region shown (page units); all 0: the crop box
    std::vector<uint64_t> pageGen;  // bumped when a page's tiles become stale
    std::vector<uint64_t> editGen;  // the document's page generations last seen
    uint64_t docGen = 0;
    lp_render_params params{};
    std::shared_ptr<lp_display_profile> display;  // params.display: the view's own reference
    bool haveViewport = false;
    lp_viewport vp{};
    int level = 0;
    uint64_t frame = 0;

    // Work.
    std::vector<Job> queue;
    size_t head = 0;
    std::unordered_map<Key, InFlight, KeyHash> inFlight;
    std::unordered_set<Key, KeyHash> screen;  // what the screen and the target need, kept whatever the budget
    std::unordered_map<Key, std::unique_ptr<Tile>, KeyHash> tiles;
    std::unordered_map<uint64_t, Key> byId;
    std::vector<uint64_t> ready, evicted;
    // Pixels of evicted tiles the app took and has not freed: alive until it learns of the eviction.
    std::unordered_map<uint64_t, std::vector<uint8_t>> graveyard;
    uint64_t nextId = 1;
    size_t bytes = 0;

    // Loaded pages, least recently used dropped.
    std::unordered_map<int, std::pair<std::shared_ptr<PageSlot>, uint64_t>> pages;
    uint64_t pageClock = 0;
    size_t pagesKept = 8;

    int rendering = 0;
    int active = 1;        // threads allowed to render
    int prefetch = 8;      // screens ahead
    bool background = true;
    int64_t rendered = 0, cancelled = 0, renderMicros = 0, renderCount = 0, fromDisk = 0;
    // Diagnostics.
    int64_t previewMicros = 0, previewCount = 0, pageLoads = 0, pageLoadMicros = 0, diskMisses = 0,
            diskMicros = 0, screenWanted = 0, screenPresent = 0, updates = 0;
    std::array<int32_t, 256> recent{};  // the last renders' times, microseconds
    size_t recentCount = 0;

    // Disk cache: the context's, under the document's fingerprint; salts for the view's options and the
    // render parameters. Not used with a layer selection, which it cannot tell apart.
    DiskCache* disk = nullptr;
    std::string docId;
    uint64_t salt = 0, paramsSalt = 0;
    bool diskParams = true;
};

namespace {

const lp_page_box& boxOf(lp_view* v, int page) {
    if (!v->boxRead[size_t(page)]) {
        lp_page_box b;
        lp_page_box_init(&b);
        const lp_status st = lp_document_page_box(v->doc, page, &b);
        if (st != LP_OK) {
            b.x0 = b.y0 = 0;
            b.x1 = 612;
            b.y1 = 792;
            b.rotate = 0;
        }
        v->boxes[size_t(page)] = b;
        v->boxRead[size_t(page)] = st != LP_ERR_PENDING;  // read again once its bytes are in
    }
    return v->boxes[size_t(page)];
}

Grid gridFor(const Rect& r, int level, int tileSize) {
    Grid g;
    const double s = levelScale(level);
    g.width = std::max(1, int(std::lround(r.w * s)));
    g.height = std::max(1, int(std::lround(r.h * s)));
    g.columns = (g.width + tileSize - 1) / tileSize;
    g.rows = (g.height + tileSize - 1) / tileSize;
    return g;
}

Grid previewGrid(const Rect& r, int size) {
    Grid g;
    if (r.w >= r.h) {
        g.width = size;
        g.height = std::max(1, int(std::lround(size * r.h / std::max(r.w, 1e-9))));
    } else {
        g.height = size;
        g.width = std::max(1, int(std::lround(size * r.w / std::max(r.h, 1e-9))));
    }
    return g;
}

// The tile's pixel rectangle and its place in the layout.
void tileGeometry(lp_view* v, const Key& k, int* px, int* py, int* pw, int* ph, int* fullW, int* fullH, Rect* where) {
    const Rect& r = v->rects[size_t(k.page)];
    const int T = v->opt.tile_size;
    Grid g;
    if (k.level == LP_VIEW_PREVIEW) {
        g = previewGrid(r, v->opt.preview_size);
        *px = *py = 0;
        *pw = g.width;
        *ph = g.height;
    } else {
        g = gridFor(r, k.level, T);
        *px = k.tx * T;
        *py = k.ty * T;
        *pw = std::min(T, g.width - *px);
        *ph = std::min(T, g.height - *py);
    }
    *fullW = g.width;
    *fullH = g.height;
    where->x = r.x + r.w * *px / g.width;
    where->y = r.y + r.h * *py / g.height;
    where->w = r.w * *pw / g.width;
    where->h = r.h * *ph / g.height;
}

void hashParams(lp_view* v) {
    const lp_render_params& p = v->params;
    Hasher h;
    h.add(p.background);
    h.add(p.thin_lines);
    h.add(p.look);
    h.add(p.paper);
    h.add(p.text_darken);
    h.add(p.contrast);
    h.add(p.levels);
    h.add(p.dither);
    h.add(p.night_images);
    h.add(p.scan_bold);
    h.add(p.overprint);
    h.add(p.jpx_decode);
    h.add(p.glyphs);
    h.add(v->display && v->display->t && !v->display->t->identity() ? v->display->t->hash() : uint64_t(0));
    v->paramsSalt = h.h;
    v->diskParams = p.layers == nullptr;
}

uint64_t diskKey(lp_view* v, const Key& k, int fullW, int fullH) {
    Hasher h;
    h.add(v->salt);
    h.add(v->paramsSalt);
    h.add(k.page);
    h.add(k.level);
    if (k.level == LP_VIEW_PREVIEW) h.add(uint32_t(3));  // how previews are drawn: thin lines by coverage, hairlines
    h.add(k.tx);
    h.add(k.ty);
    h.add(fullW);
    h.add(fullH);
    return h.h;
}

// Called with v->m held: queued work that waits for memory to be freed or for the motion to stop.
bool heldBack(lp_view* v, const Job& j) {
    return (j.cls >= 2 && v->bytes >= v->opt.memory_budget) || (j.cls == 3 && (v->vp.flags & LP_VIEWPORT_MOVING));
}

bool valid(lp_view* v, const Key& k) {
    if (k.page < 0 || k.page >= int(v->rects.size())) return false;
    const Rect& r = v->rects[size_t(k.page)];
    if (!(r.w > 0 && r.h > 0)) return false;
    if (k.level == LP_VIEW_PREVIEW) return v->opt.preview_size > 0;
    const Grid g = gridFor(r, k.level, v->opt.tile_size);
    return k.tx >= 0 && k.ty >= 0 && k.tx < g.columns && k.ty < g.rows;
}

// Called with v->m held. Removes a tile; the app is told when it had taken it.
void dropTile(lp_view* v, std::unordered_map<Key, std::unique_ptr<Tile>, KeyHash>::iterator it) {
    Tile& t = *it->second;
    v->bytes -= t.bytes;
    v->byId.erase(t.id);
    if (t.taken) {
        v->evicted.push_back(t.id);
        if (!t.pixels.empty()) v->graveyard[t.id] = std::move(t.pixels);
    }
    else
        v->ready.erase(std::remove(v->ready.begin(), v->ready.end(), t.id), v->ready.end());
    v->tiles.erase(it);
}

// Called with v->m held: least recently wanted first, previews last, never what the last viewport wants.
void governMemory(lp_view* v) {
    while (v->bytes > v->opt.memory_budget) {
        auto victim = v->tiles.end();
        for (auto it = v->tiles.begin(); it != v->tiles.end(); ++it) {
            const Tile& t = *it->second;
            if (t.lastWanted == v->frame) continue;
            if (victim == v->tiles.end()) {
                victim = it;
                continue;
            }
            const Tile& b = *victim->second;
            const bool tp = t.key.level == LP_VIEW_PREVIEW, bp = b.key.level == LP_VIEW_PREVIEW;
            if (tp != bp ? bp : t.lastWanted < b.lastWanted) victim = it;
        }
        if (victim == v->tiles.end()) return;
        dropTile(v, victim);
    }
}

void evictPage(lp_view* v, int page) {
    for (auto it = v->tiles.begin(); it != v->tiles.end();) {
        auto next = std::next(it);
        if (it->first.page == page) dropTile(v, it);
        it = next;
    }
    for (auto& [k, f] : v->inFlight)
        if (k.page == page) lp_cancel_fire(f.cancel);
}

// Called with v->m held: the view takes the document's page count, as pages are arranged. Pages beyond it lose
// their tiles, their loaded page and their place in the layout.
void followPageCount(lp_view* v, std::vector<std::shared_ptr<PageSlot>>& dropped) {
    lp_document_info info;
    lp_document_info_init(&info);
    if (lp_document_get_info(v->doc, &info) != LP_OK) return;
    const int n = std::max(0, info.page_count);
    if (n == v->pageCount) return;
    for (int i = n; i < v->pageCount; ++i) {
        evictPage(v, i);
        if (auto it = v->pages.find(i); it != v->pages.end()) {
            dropped.push_back(std::move(it->second.first));
            v->pages.erase(it);
        }
    }
    v->boxes.resize(size_t(n));
    v->boxRead.resize(size_t(n), 0);
    v->pageGen.resize(size_t(n), 0);
    v->editGen.resize(size_t(n), 0);
    if (v->rects.size() > size_t(n)) v->rects.resize(size_t(n));
    v->pageCount = n;
}

// Called with v->m held: pages edited since last seen lose their tiles, their loaded page and their box.
void followEdits(lp_view* v, std::vector<std::shared_ptr<PageSlot>>& dropped) {
    const uint64_t g = lp_document_generation(v->doc);
    if (g == v->docGen) return;
    v->docGen = g;
    followPageCount(v, dropped);
    for (int i = 0; i < v->pageCount; ++i) {
        const uint64_t pg = lp_document_page_generation(v->doc, i);
        if (pg == v->editGen[size_t(i)]) continue;
        v->editGen[size_t(i)] = pg;
        ++v->pageGen[size_t(i)];
        evictPage(v, i);
        v->boxRead[size_t(i)] = 0;
        if (auto it = v->pages.find(i); it != v->pages.end()) {
            dropped.push_back(std::move(it->second.first));
            v->pages.erase(it);
        }
    }
}

// Called with v->m held.
std::shared_ptr<PageSlot> slotFor(lp_view* v, int page, std::vector<std::shared_ptr<PageSlot>>& dropped) {
    auto it = v->pages.find(page);
    if (it != v->pages.end()) {
        it->second.second = ++v->pageClock;
        return it->second.first;
    }
    auto slot = std::make_shared<PageSlot>();
    v->pages[page] = {slot, ++v->pageClock};
    while (v->pages.size() > v->pagesKept) {
        auto oldest = v->pages.end();
        for (auto p = v->pages.begin(); p != v->pages.end(); ++p)
            if (p->second.first.use_count() == 1 && (oldest == v->pages.end() || p->second.second < oldest->second.second))
                oldest = p;
        if (oldest == v->pages.end()) break;
        dropped.push_back(std::move(oldest->second.first));  // closed outside the lock
        v->pages.erase(oldest);
    }
    return slot;
}

void renderJob(lp_view* v, const Key& key, lp_cancel* cancel, uint64_t gen) {
    std::shared_ptr<PageSlot> slot;
    std::vector<std::shared_ptr<PageSlot>> dropped;
    int px, py, pw, ph, fw, fh;
    Rect where;
    lp_render_params params;
    std::shared_ptr<lp_display_profile> display;
    lp_page_box box;
    const bool preview = key.level == LP_VIEW_PREVIEW;
    DiskCache* disk = nullptr;
    uint64_t dkey = 0;
    int active = 1;
    std::array<double, 4> crop{};
    {
        std::lock_guard<std::mutex> lk(v->m);
        if (!valid(v, key)) {  // the page went while the job waited
            v->inFlight.erase(key);
            --v->rendering;
            ++v->cancelled;
            return;
        }
        slot = slotFor(v, key.page, dropped);
        tileGeometry(v, key, &px, &py, &pw, &ph, &fw, &fh, &where);
        params = v->params;
        // A preview is shown enlarged: lines thinner than one of its pixels get their share of it, as on the
        // screen, instead of a whole pixel that the enlargement turns into a bar.
        if (preview) params.thin_lines = LP_THIN_LINES_COVERAGE;
        display = v->display;  // alive while this tile is drawn
        active = v->active;
        box = boxOf(v, key.page);
        if (size_t(key.page) < v->crops.size()) crop = v->crops[size_t(key.page)];
        if (v->disk && v->diskParams && v->editGen[size_t(key.page)] == 0 &&
            (v->opt.disk_cache & (preview ? LP_VIEW_DISK_PREVIEWS : LP_VIEW_DISK_SCREEN))) {
            disk = v->disk;
            dkey = diskKey(v, key, fw, fh);
            if (crop[2] > crop[0]) {  // the region shown is part of what the pixels are
                Hasher hc;
                hc.add(dkey);
                for (double c : crop) hc.add(c);
                dkey = hc.h;
            }
        }
    }
    dropped.clear();
    lp_status st = LP_OK;
    bool failed = false, fromDisk = false;
    auto tile = std::make_unique<Tile>();
    tile->key = key;
    tile->rect = where;
    tile->pw = pw;
    tile->ph = ph;
    tile->bytes = size_t(pw) * size_t(ph) * 4;
    const auto start = std::chrono::steady_clock::now();
    try {
        tile->pixels.resize(tile->bytes);
    } catch (const std::bad_alloc&) {
        st = LP_ERR_MEMORY;
    }
    auto since = [](std::chrono::steady_clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t).count();
    };
    const bool looked = st == LP_OK && disk;
    if (looked)
        fromDisk = disk->get(v->docId, preview ? 'p' : 's', dkey, pw, ph, uint32_t(v->opt.format), tile->pixels.data());
    bool loaded = false;
    int64_t loadUs = 0;
    if (st == LP_OK && !fromDisk) {
        std::lock_guard<std::mutex> lk(slot->m);
        if (!slot->page && !slot->failed) {
            const auto loadStart = std::chrono::steady_clock::now();
            loaded = true;
            lp_load_options lo;
            lp_load_options_init(&lo);
            lo.annotations = v->opt.annotations;
            lo.intent = v->opt.intent;
            lo.text = 0;
            lo.cancel = cancel;
            st = lp_page_load(v->doc, key.page, &lo, &slot->page);
            if (st != LP_OK && st != LP_ERR_CANCELLED && st != LP_ERR_PENDING) slot->failed = true;
            loadUs = since(loadStart);
        }
        failed = slot->failed;
        if (failed) st = LP_OK;
    }
    if (st == LP_OK && !fromDisk) {
        // The page's box fitted to the full image (fw x fh, stretched if the layout says so), shifted to the tile.
        double m[6];
        int fitH = 0;
        if (crop[2] > crop[0] && crop[3] > crop[1]) fitH = lp_region_matrix(&box, crop[0], crop[1], crop[2], crop[3], fw, m);
        if (fitH <= 0) {
            lp_fit_matrix(&box, fw, 1, m);
            fitH = lp_fit_height(&box, fw);
        }
        fitH = std::max(1, fitH);
        const double k = double(fh) / fitH;
        m[1] *= k;
        m[3] *= k;
        m[5] *= k;
        m[4] -= px;
        m[5] -= py;
        std::memcpy(params.matrix, m, sizeof m);
        // A preview is one job for a whole page: on a heavy page it would come last; it takes a few threads.
        params.threads = preview ? std::max(1, std::min(4, active)) : 1;
        params.cancel = cancel;
        params.dither_x = px;
        params.dither_y = py;
        lp_bitmap bm{tile->pixels.data(), pw, ph, size_t(pw) * 4, v->opt.format};
        if (failed) {
            // A page that cannot be read: plain background, so the screen still completes.
            const uint32_t bg = params.background >> 24 ? params.background : 0xFFFFFFFFu;
            uint8_t px4[4] = {uint8_t(bg >> 16), uint8_t(bg >> 8), uint8_t(bg), uint8_t(bg >> 24)};
            lp_pixel_format f = v->opt.format;
#if defined(__APPLE__) || defined(_WIN32)
            if (f == LP_PIXEL_NATIVE) f = LP_BGRA8_PREMULTIPLIED;
#else
            if (f == LP_PIXEL_NATIVE) f = LP_RGBA8_PREMULTIPLIED;
#endif
            if (f == LP_BGRA8_PREMULTIPLIED || f == LP_BGRA8) std::swap(px4[0], px4[2]);
            for (size_t i = 0; i < tile->bytes; i += 4) std::memcpy(&tile->pixels[i], px4, 4);
        } else {
            st = lpPageRender(slot->page, &params, &bm, preview ? kPreviewHairline : 0.f);
        }
    }
    const int64_t us = since(start);
    tile->ms = float(us) / 1000.0f;
    tile->fromDisk = fromDisk;
    bool woke = false;
    std::vector<uint8_t> keep;  // a copy for the disk cache
    {
        std::lock_guard<std::mutex> lk(v->m);
        v->inFlight.erase(key);
        --v->rendering;
        if (looked && !fromDisk) ++v->diskMisses;
        if (loaded) {
            ++v->pageLoads;
            v->pageLoadMicros += loadUs;
        }
        if (st == LP_ERR_PENDING) {
            // Not received yet: no tile; asked for again by the next update.
        } else if (st == LP_ERR_CANCELLED || (st == LP_OK && (!valid(v, key) || gen != v->pageGen[size_t(key.page)]))) {
            ++v->cancelled;
        } else if (st == LP_OK && !v->tiles.count(key)) {
            if (fromDisk) {
                ++v->fromDisk;
                v->diskMicros += us;
            } else {
                ++v->rendered;
                v->renderMicros += us;
                ++v->renderCount;
                v->recent[v->recentCount++ % v->recent.size()] = int32_t(std::min<int64_t>(us, INT32_MAX));
                if (preview) {
                    v->previewMicros += us;
                    ++v->previewCount;
                }
                // Previews are kept; sharp tiles only when the screen or the target shows them.
                if (disk && !failed && (preview || v->screen.count(key))) {
                    try {
                        keep = tile->pixels;
                    } catch (const std::bad_alloc&) {
                    }
                }
            }
            tile->id = v->nextId++;
            // The page may have moved (same size) while the tile rendered: its place is taken now.
            {
                int qx, qy, qw, qh, qfw, qfh;
                tileGeometry(v, key, &qx, &qy, &qw, &qh, &qfw, &qfh, &tile->rect);
            }
            tile->lastWanted = v->screen.count(key) ? v->frame : v->frame - 1;
            v->bytes += tile->bytes;
            v->byId[tile->id] = key;
            v->ready.push_back(tile->id);
            v->tiles[key] = std::move(tile);
            governMemory(v);
            woke = true;
        }
    }
    v->cv.notify_all();
    if (!keep.empty()) disk->put(v->docId, preview ? 'p' : 's', dkey, pw, ph, uint32_t(v->opt.format), std::move(keep));
    if (woke && v->opt.wake) v->opt.wake(v->opt.user);
}

void worker(lp_view* v, int index) {
    lp_cancel* cancel = nullptr;
    if (lp_cancel_create(&cancel) != LP_OK) return;
    std::unique_lock<std::mutex> lk(v->m);
    while (!v->stop) {
        if (index >= v->active) {  // resting while fewer threads are wanted
            v->cv.wait(lk);
            continue;
        }
        Job job;
        bool found = false;
        // Beyond the budget only what the screen and the target need is rendered: other work is passed over
        // (kept for when memory is freed), not waited for.
        for (size_t i = v->head; i < v->queue.size(); ++i) {
            Job& j = v->queue[i];
            if (!j.done && (v->tiles.count(j.key) || v->inFlight.count(j.key) || !valid(v, j.key))) j.done = true;
            if (j.done) {
                if (i == v->head) ++v->head;
                continue;
            }
            if (heldBack(v, j)) continue;
            j.done = true;
            if (i == v->head) ++v->head;
            job = j;
            found = true;
            break;
        }
        if (!found) {
            v->cv.wait(lk);
            continue;
        }
        lp_cancel_reset(cancel);
        const uint64_t gen = v->pageGen[size_t(job.key.page)];
        v->inFlight[job.key] = InFlight{cancel, gen};
        ++v->rendering;
        lk.unlock();
        renderJob(v, job.key, cancel, gen);
        lk.lock();
    }
    lk.unlock();
    lp_cancel_destroy(cancel);
}

// The tiles of a page at a level that cover area (layout units), nearest the centre (cx, cy) first.
void tilesIn(lp_view* v, int page, int level, const Rect& area, double cx, double cy,
             std::vector<std::pair<double, Key>>& out, size_t limit) {
    const Rect& r = v->rects[size_t(page)];
    const Grid g = gridFor(r, level, v->opt.tile_size);
    const double sx = g.width / r.w, sy = g.height / r.h, T = v->opt.tile_size;
    const int tx0 = std::max(0, int(std::floor((area.x - r.x) * sx / T)));
    const int ty0 = std::max(0, int(std::floor((area.y - r.y) * sy / T)));
    const int tx1 = std::min(g.columns - 1, int(std::floor((area.right() - r.x) * sx / T)));
    const int ty1 = std::min(g.rows - 1, int(std::floor((area.bottom() - r.y) * sy / T)));
    for (int ty = ty0; ty <= ty1; ++ty)
        for (int tx = tx0; tx <= tx1; ++tx) {
            if (out.size() >= limit) return;
            const double x = r.x + (tx + 0.5) * T / sx, y = r.y + (ty + 0.5) * T / sy;
            out.push_back({std::hypot(x - cx, y - cy), Key{page, level, tx, ty}});
        }
}

void pagesIn(lp_view* v, const Rect& area, std::vector<int>& out) {
    for (int i = 0; i < int(v->rects.size()); ++i) {
        const Rect& r = v->rects[size_t(i)];
        if (r.w > 0 && r.h > 0 && r.intersects(area)) out.push_back(i);
    }
}

Rect viewRect(const lp_viewport& p) { return Rect{p.x, p.y, p.width, p.height}; }

// Called with v->m held: the work for the current viewport, most important first.
void schedule(lp_view* v) {
    v->queue.clear();
    v->screen.clear();
    v->head = 0;
    if (!v->haveViewport || v->rects.empty()) return;
    const lp_viewport& p = v->vp;
    const Rect view = viewRect(p);
    const double cx = view.x + view.w / 2, cy = view.y + view.h / 2;
    const bool previews = v->opt.preview_size > 0;
    const double speed = std::hypot(p.vx, p.vy);
    const bool fast = (p.flags & LP_VIEWPORT_MOVING) && speed > 2 * std::max(view.w, view.h);
    std::unordered_set<Key, KeyHash> seen;
    auto add = [&](const Key& k, int cls) {
        if (!seen.insert(k).second) return;
        v->queue.push_back(Job{k, cls});
    };
    auto addTiles = [&](int cls, const std::vector<int>& pages, int level, const Rect& area) {
        std::vector<std::pair<double, Key>> ks;
        const double ax = area.x + area.w / 2, ay = area.y + area.h / 2;
        for (int pg : pages) tilesIn(v, pg, level, area, ax, ay, ks, kMaxTilesPerClass);
        std::sort(ks.begin(), ks.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& [d, k] : ks) add(k, cls);
    };

    // Previews first, they are cheap and keep pages from showing blank: the screen's, where the motion stops,
    // and ahead along the motion (as far as half a second of it, at least one screen; down at rest). Then
    // the sharp tiles in the same order.
    std::vector<int> visible;
    pagesIn(v, view, visible);
    std::sort(visible.begin(), visible.end(), [&](int a, int b) {
        const Rect &ra = v->rects[size_t(a)], &rb = v->rects[size_t(b)];
        return std::hypot(ra.x + ra.w / 2 - cx, ra.y + ra.h / 2 - cy) <
               std::hypot(rb.x + rb.w / 2 - cx, rb.y + rb.h / 2 - cy);
    });
    std::vector<int> target;
    Rect t{};
    if (p.target_scale > 0) {
        const double k = p.scale / p.target_scale;
        t = Rect{p.target_x - view.w * k / 2, p.target_y - view.h * k / 2, view.w * k, view.h * k};
        pagesIn(v, t, target);
    }
    double dx = 0, dy = 1;
    if (speed > 0) dx = p.vx / speed, dy = p.vy / speed;
    const Rect next{view.x + dx * view.w, view.y + dy * view.h, view.w, view.h};
    std::vector<int> ahead;
    pagesIn(v, next, ahead);
    if (previews) {
        for (int pg : visible) add(Key{pg, LP_VIEW_PREVIEW, 0, 0}, 0);
        for (int pg : target) add(Key{pg, LP_VIEW_PREVIEW, 0, 0}, 1);
        // Along the motion: the pages the next half second crosses, nearest first.
        const double reach = std::max(1.0, speed * 0.5 / std::max(std::abs(dx) * view.w + std::abs(dy) * view.h, 1e-9));
        const int steps = int(std::min(double(v->prefetch), std::ceil(reach)));
        for (int k = 1; k <= steps; ++k) {
            const Rect a{view.x + dx * view.w * k, view.y + dy * view.h * k, view.w, view.h};
            std::vector<int> pages;
            pagesIn(v, a, pages);
            for (int pg : pages) add(Key{pg, LP_VIEW_PREVIEW, 0, 0}, 2);
        }
    }
    if (!fast) addTiles(0, visible, v->level, view);
    if (p.target_scale > 0) addTiles(1, target, levelFor(p.target_scale), t);
    if (!fast && v->prefetch > 0) addTiles(2, ahead, v->level, next);

    // 3: previews of every page, outward from the screen, as many as a quarter of the budget holds.
    if (previews && v->background) {
        const int n = int(v->rects.size());
        const size_t each = size_t(v->opt.preview_size) * size_t(v->opt.preview_size) * 4;
        const size_t most = std::max<size_t>(1, v->opt.memory_budget / 4 / std::max<size_t>(each, 1));
        const int centre = visible.empty() ? 0 : visible.front();
        size_t added = 0;
        for (int d = 0; d < n && added < most; ++d)
            for (int pg : {centre + d, centre - d}) {
                if (pg < 0 || pg >= n || (d == 0 && pg != centre + d)) continue;
                add(Key{pg, LP_VIEW_PREVIEW, 0, 0}, 3);
                ++added;
            }
    }

    // Wanted tiles are fresh: the screen's and the target's are kept whatever the budget; prefetch and
    // background ones only go after everything older. Work no longer wanted stops.
    for (const Job& j : v->queue) {
        if (j.cls <= 1) v->screen.insert(j.key);
        auto it = v->tiles.find(j.key);
        if (it != v->tiles.end()) it->second->lastWanted = j.cls <= 1 ? v->frame : v->frame - 1;
    }
    for (auto& [k, f] : v->inFlight)
        if (!seen.count(k)) lp_cancel_fire(f.cancel);
}

}  // namespace

void lp_view_options_init(lp_view_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->tile_size = 256;
    o->memory_budget = size_t(256) << 20;
    o->preview_size = 256;
    o->format = LP_PIXEL_NATIVE;
    o->annotations = LP_ANNOTS_ALL;
    o->intent = LP_INTENT_VIEW;
    o->disk_cache = LP_VIEW_DISK_PREVIEWS | LP_VIEW_DISK_SCREEN;
}

lp_status lp_view_create(lp_document* doc, const lp_view_options* options, lp_view** out) {
    if (out) *out = nullptr;
    if (!doc || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (options && options->size < sizeof(lp_view_options)) return fail(LP_ERR_ARGUMENT, "options size too small");
    lp_view_options o;
    lp_view_options_init(&o);
    if (options) o = *options;
    if (o.tile_size < 16 || o.tile_size > 4096) return fail(LP_ERR_ARGUMENT, "tile_size out of range (16-4096)");
    if (o.preview_size < 0 || o.preview_size > 4096) return fail(LP_ERR_ARGUMENT, "preview_size out of range (0-4096)");
    if (o.memory_budget == 0) o.memory_budget = size_t(256) << 20;
    if (o.format < LP_PIXEL_NATIVE || o.format > LP_BGRA8) return fail(LP_ERR_ARGUMENT, "bad pixel format");
#if defined(__APPLE__) || defined(_WIN32)
    if (o.format == LP_PIXEL_NATIVE) o.format = LP_BGRA8_PREMULTIPLIED;  // tiles say what their bytes are
#else
    if (o.format == LP_PIXEL_NATIVE) o.format = LP_RGBA8_PREMULTIPLIED;
#endif
    lp_document_info info;
    lp_document_info_init(&info);
    lp_status st = lp_document_get_info(doc, &info);
    if (st != LP_OK) return st;
    int threads = o.threads;
    if (threads <= 0) threads = std::max(1, int(std::thread::hardware_concurrency()) - 1);
    threads = std::min(threads, 64);
    lp_view* v = nullptr;
    try {
        v = new lp_view;
        leyenda::capi::retainDocument(doc);
        v->doc = doc;
        v->opt = o;
        v->pageCount = std::max(0, info.page_count);
        v->boxes.resize(size_t(v->pageCount));
        v->boxRead.assign(size_t(v->pageCount), 0);
        v->pageGen.assign(size_t(v->pageCount), 0);
        v->editGen.resize(size_t(v->pageCount));
        for (int i = 0; i < v->pageCount; ++i) v->editGen[size_t(i)] = lp_document_page_generation(doc, i);
        v->docGen = lp_document_generation(doc);
        v->pagesKept = std::max<size_t>(8, size_t(threads) * 2);
        lp_render_params_init(&v->params);
        hashParams(v);
        lp_viewport_init(&v->vp);
        char print[65];
        if (o.disk_cache && leyenda::capi::diskCacheOf(doc) && lp_document_fingerprint(doc, print) == LP_OK) {
            v->disk = leyenda::capi::diskCacheOf(doc);
            v->docId = print;
            Hasher h;
            h.add(std::string("view-1"));
            h.add(std::string(lp_version_string()));
            h.add(leyenda::capi::fontDirOf(doc));
            h.add(leyenda::capi::fontsIdOf(doc));
            h.add(int(o.format));
            h.add(o.annotations);
            h.add(o.intent);
            h.add(o.tile_size);
            h.add(o.preview_size);
            v->salt = h.h;
        }
        v->active = threads;
        for (int i = 0; i < threads; ++i) v->threads.emplace_back(worker, v, i);
    } catch (...) {
        if (v) lp_view_destroy(v);
        return fail(LP_ERR_MEMORY, "out of memory");
    }
    *out = v;
    return LP_OK;
}

void lp_view_destroy(lp_view* v) {
    if (!v) return;
    {
        std::lock_guard<std::mutex> lk(v->m);
        v->stop = true;
        for (auto& [k, f] : v->inFlight) lp_cancel_fire(f.cancel);
    }
    v->cv.notify_all();
    for (auto& t : v->threads) t.join();
    v->pages.clear();
    v->tiles.clear();
    if (v->doc) leyenda::capi::releaseDocument(v->doc);
    delete v;
}

lp_status lp_view_set_layout(lp_view* v, const double* rects, int count) {
    if (!v || (count > 0 && !rects) || count < 0) return fail(LP_ERR_ARGUMENT, "null argument or negative count");
    count = std::min(count, v->pageCount);
    try {
        std::lock_guard<std::mutex> lk(v->m);
        std::vector<Rect> next;
        next.resize(size_t(count));
        for (int i = 0; i < count; ++i) {
            Rect r{rects[4 * i], rects[4 * i + 1], rects[4 * i + 2], rects[4 * i + 3]};
            if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.w) || !std::isfinite(r.h) || r.w < 0 ||
                r.h < 0)
                r = Rect{};
            next[size_t(i)] = r;
        }
        for (int i = 0; i < v->pageCount; ++i) {
            const Rect old = size_t(i) < v->rects.size() ? v->rects[size_t(i)] : Rect{};
            const Rect now = i < count ? next[size_t(i)] : Rect{};
            if (old.w != now.w || old.h != now.h) {
                ++v->pageGen[size_t(i)];
                evictPage(v, i);
            } else if (old.x != now.x || old.y != now.y) {
                // Moved, same size: the pixels stay; the tiles' places change.
                for (auto& [k, t] : v->tiles)
                    if (k.page == i) {
                        t->rect.x += now.x - old.x;
                        t->rect.y += now.y - old.y;
                    }
            }
        }
        v->rects = std::move(next);
        schedule(v);
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
    v->cv.notify_all();
    return LP_OK;
}

lp_status lp_view_set_crops(lp_view* v, const double* boxes, int count) {
    if (!v || (count > 0 && !boxes) || count < 0) return fail(LP_ERR_ARGUMENT, "null argument or negative count");
    count = std::min(count, v->pageCount);
    try {
        std::lock_guard<std::mutex> lk(v->m);
        std::vector<std::array<double, 4>> next(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            std::array<double, 4> c{boxes[4 * i], boxes[4 * i + 1], boxes[4 * i + 2], boxes[4 * i + 3]};
            bool ok = true;
            for (double x : c) ok = ok && std::isfinite(x);
            if (!ok || !(c[2] > c[0] && c[3] > c[1])) c = {};
            next[size_t(i)] = c;
        }
        for (int i = 0; i < v->pageCount; ++i) {
            const std::array<double, 4> old = size_t(i) < v->crops.size() ? v->crops[size_t(i)] : std::array<double, 4>{};
            const std::array<double, 4> now = i < count ? next[size_t(i)] : std::array<double, 4>{};
            if (old != now) {
                ++v->pageGen[size_t(i)];
                evictPage(v, i);
            }
        }
        v->crops = std::move(next);
        schedule(v);
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
    v->cv.notify_all();
    return LP_OK;
}

lp_status lp_view_set_render(lp_view* v, const lp_render_params* params) {
    if (!v || !params || params->size < sizeof(lp_render_params)) return fail(LP_ERR_ARGUMENT, "null argument or params size too small");
    if (params->look & ~uint32_t(LP_LOOK_NIGHT | LP_LOOK_COLOR_PANEL | LP_LOOK_CLEAN_SCAN))
        return fail(LP_ERR_ARGUMENT, "unknown look");
    if (params->text_darken < 0 || params->text_darken > 100 || params->contrast < 0 || params->contrast > 100)
        return fail(LP_ERR_ARGUMENT, "text_darken and contrast are 0-100");
    if (params->levels != 0 && (params->levels < 2 || params->levels > 256))
        return fail(LP_ERR_ARGUMENT, "levels is 0 or 2-256");
    if (params->dither != LP_DITHER_ORDERED && params->dither != LP_DITHER_DIFFUSION)
        return fail(LP_ERR_ARGUMENT, "unknown dither");
    {
        std::lock_guard<std::mutex> lk(v->m);
        v->params = *params;
        v->params.cancel = nullptr;
        v->display = params->display ? std::make_shared<lp_display_profile>(*params->display) : nullptr;
        v->params.display = v->display.get();
        hashParams(v);
        for (int i = 0; i < int(v->pageGen.size()); ++i) {
            ++v->pageGen[size_t(i)];
            evictPage(v, i);
        }
        schedule(v);
    }
    v->cv.notify_all();
    return LP_OK;
}

void lp_view_tuning_init(lp_view_tuning* t) {
    if (!t) return;
    std::memset(t, 0, sizeof *t);
    t->size = sizeof *t;
    t->prefetch = 8;
    t->background = 1;
}

lp_status lp_view_tune(lp_view* v, const lp_view_tuning* t) {
    if (!v || !t || t->size < sizeof(lp_view_tuning)) return fail(LP_ERR_ARGUMENT, "null argument or tuning size too small");
    if (t->threads < 0 || t->prefetch < 0 || t->prefetch > 8)
        return fail(LP_ERR_ARGUMENT, "threads is 0 or more; prefetch is 0-8");
    try {
        std::lock_guard<std::mutex> lk(v->m);
        const int all = int(v->threads.size());
        v->active = t->threads == 0 ? all : std::min(t->threads, all);
        v->prefetch = t->prefetch;
        v->background = t->background != 0;
        schedule(v);
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
    v->cv.notify_all();
    return LP_OK;
}

void lp_viewport_init(lp_viewport* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
    p->scale = 1;
}

lp_status lp_view_update(lp_view* v, const lp_viewport* p) {
    if (!v || !p || p->size < sizeof(lp_viewport)) return fail(LP_ERR_ARGUMENT, "null argument or viewport size too small");
    if (!(p->scale > 0) || !std::isfinite(p->scale) || !(p->width >= 0) || !(p->height >= 0) || !std::isfinite(p->x) ||
        !std::isfinite(p->y) || !std::isfinite(p->width) || !std::isfinite(p->height))
        return fail(LP_ERR_ARGUMENT, "viewport needs a positive scale and a finite area");
    std::vector<std::shared_ptr<PageSlot>> dropped;  // closed outside the lock
    try {
        std::lock_guard<std::mutex> lk(v->m);
        followEdits(v, dropped);
        v->vp = *p;
        if (!std::isfinite(v->vp.vx) || !std::isfinite(v->vp.vy)) v->vp.vx = v->vp.vy = 0;
        if (!(v->vp.target_scale > 0) || !std::isfinite(v->vp.target_scale) || !std::isfinite(v->vp.target_x) ||
            !std::isfinite(v->vp.target_y))
            v->vp.target_scale = 0;
        v->haveViewport = true;
        v->level = v->opt.exact_scale && !(p->flags & LP_VIEWPORT_MOVING) ? exactLevelFor(p->scale) : levelFor(p->scale);
        ++v->frame;
        ++v->updates;
        schedule(v);
        for (const Job& j : v->queue)
            if (j.cls == 0) {
                ++v->screenWanted;
                if (v->tiles.count(j.key)) ++v->screenPresent;
            }
        governMemory(v);
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
    v->cv.notify_all();
    return LP_OK;
}

int lp_view_take_ready(lp_view* v, lp_view_tile* out, int cap) {
    if (!v || !out || cap <= 0) return 0;
    std::lock_guard<std::mutex> lk(v->m);
    int n = 0;
    size_t i = 0;
    for (; i < v->ready.size() && n < cap; ++i) {
        auto k = v->byId.find(v->ready[i]);
        if (k == v->byId.end()) continue;
        Tile& t = *v->tiles.at(k->second);
        t.taken = true;
        lp_view_tile& o = out[n++];
        std::memset(&o, 0, sizeof o);
        o.id = t.id;
        o.page = t.key.page;
        o.level = t.key.level;
        o.tx = t.key.tx;
        o.ty = t.key.ty;
        o.x = t.rect.x;
        o.y = t.rect.y;
        o.width = t.rect.w;
        o.height = t.rect.h;
        o.pixel_width = t.pw;
        o.pixel_height = t.ph;
        o.stride = size_t(t.pw) * 4;
        o.format = v->opt.format;
        o.pixels = t.pixels.data();
    }
    v->ready.erase(v->ready.begin(), v->ready.begin() + long(i));
    return n;
}

void lp_view_free_pixels(lp_view* v, uint64_t id) {
    if (!v) return;
    std::lock_guard<std::mutex> lk(v->m);
    auto k = v->byId.find(id);
    if (k == v->byId.end()) {
        v->graveyard.erase(id);  // evicted, and the app has not been told yet
        return;
    }
    Tile& t = *v->tiles.at(k->second);
    if (!t.taken) return;
    std::vector<uint8_t>().swap(t.pixels);
}

int lp_view_take_evicted(lp_view* v, uint64_t* out, int cap) {
    if (!v || !out || cap <= 0) return 0;
    std::lock_guard<std::mutex> lk(v->m);
    const int n = int(std::min<size_t>(size_t(cap), v->evicted.size()));
    std::copy(v->evicted.begin(), v->evicted.begin() + n, out);
    for (int i = 0; i < n; ++i) v->graveyard.erase(out[i]);
    v->evicted.erase(v->evicted.begin(), v->evicted.begin() + n);
    return n;
}

int lp_view_draw_list(lp_view* v, lp_view_draw* out, int cap, uint32_t* state) {
    if (state) *state = 0;
    if (!v) return 0;
    std::lock_guard<std::mutex> lk(v->m);
    uint32_t st = 0;
    if (v->rendering > 0 || v->head < v->queue.size()) {
        // Work held back (by the budget, or background work during motion) does not count.
        for (size_t i = v->head; i < v->queue.size() && !(st & LP_VIEW_BUSY); ++i)
            if (!heldBack(v, v->queue[i]) && !v->tiles.count(v->queue[i].key) && valid(v, v->queue[i].key))
                st |= LP_VIEW_BUSY;
        if (v->rendering > 0) st |= LP_VIEW_BUSY;
    }
    if (!v->ready.empty()) st |= LP_VIEW_BUSY;
    int n = 0;
    auto emit = [&](const Tile& t) {
        if (n < cap && out) out[n] = lp_view_draw{t.id, t.rect.x, t.rect.y, t.rect.w, t.rect.h};
        ++n;
    };
    if (!v->haveViewport) {
        if (state) *state = st;
        return 0;
    }
    const Rect view = viewRect(v->vp);
    std::vector<int> visible;
    pagesIn(v, view, visible);
    // Under everything, each visible page's preview; a page without one yet shows whatever tiles of it the
    // app holds (coarsest first), so that it is never blank while there is something to show.
    for (int pg : visible) {
        auto it = v->tiles.find(Key{pg, LP_VIEW_PREVIEW, 0, 0});
        if (it != v->tiles.end() && it->second->taken) {
            emit(*it->second);
            continue;
        }
        std::vector<const Tile*> any;
        for (auto& [k, t] : v->tiles)
            if (k.page == pg && t->taken && k.level != LP_VIEW_PREVIEW && t->rect.intersects(view)) any.push_back(t.get());
        std::sort(any.begin(), any.end(),
                  [](const Tile* a, const Tile* b) { return levelScale(a->key.level) < levelScale(b->key.level); });
        for (const Tile* t : any) emit(*t);
    }
    // A level is complete when the app holds every tile of it the screen shows.
    auto complete = [&](int level, std::vector<const Tile*>* tilesOut) {
        std::vector<std::pair<double, Key>> ks;
        for (int pg : visible) {
            tilesIn(v, pg, level, view, 0, 0, ks, kMaxCoverage + 1);
            if (ks.size() > size_t(kMaxCoverage)) return false;
        }
        for (auto& [d, k] : ks) {
            auto it = v->tiles.find(k);
            if (it == v->tiles.end() || !it->second->taken) return false;
            if (tilesOut) tilesOut->push_back(it->second.get());
        }
        return true;
    };
    std::vector<const Tile*> shown;
    if (visible.empty()) {
        st |= LP_VIEW_COMPLETE;  // nothing to show, nothing missing
    } else if (complete(v->level, &shown)) {
        st |= LP_VIEW_COMPLETE;
    } else {
        shown.clear();
        // The complete level nearest the sharp one, finer first on a tie.
        std::vector<int> levels;
        for (auto& [k, t] : v->tiles)
            if (k.level != LP_VIEW_PREVIEW && k.level != v->level && t->taken &&
                std::find(levels.begin(), levels.end(), k.level) == levels.end() &&
                std::find(visible.begin(), visible.end(), k.page) != visible.end())
                levels.push_back(k.level);
        std::sort(levels.begin(), levels.end(), [&](int a, int b) {
            const double s = std::log2(levelScale(v->level));
            const double da = std::abs(std::log2(levelScale(a)) - s), db = std::abs(std::log2(levelScale(b)) - s);
            return da != db ? da < db : levelScale(a) > levelScale(b);
        });
        for (int l : levels) {
            shown.clear();
            if (complete(l, &shown)) break;
            shown.clear();
        }
    }
    for (const Tile* t : shown) emit(*t);
    if (state) *state = st;
    return n;
}

void lp_view_stats_init(lp_view_stats* s) {
    if (!s) return;
    std::memset(s, 0, sizeof *s);
    s->size = sizeof *s;
}

void lp_view_get_stats(lp_view* v, lp_view_stats* s) {
    if (!v || !s || s->size < sizeof(lp_view_stats)) return;
    const uint32_t size = s->size;
    std::memset(s, 0, sizeof *s);
    s->size = size;
    std::lock_guard<std::mutex> lk(v->m);
    int queued = 0;
    for (size_t i = v->head; i < v->queue.size(); ++i) {
        const Job& j = v->queue[i];
        if (v->tiles.count(j.key) || v->inFlight.count(j.key) || !valid(v, j.key)) continue;
        ++queued;
        ++s->queued_by_priority[std::clamp(j.cls, 0, 3)];
        if (heldBack(v, j)) ++s->held_back;
    }
    s->queued = queued;
    s->rendering = v->rendering;
    s->tiles = s->previews = 0;
    for (auto& [k, t] : v->tiles) (k.level == LP_VIEW_PREVIEW ? s->previews : s->tiles)++;
    s->bytes = v->bytes;
    s->rendered = v->rendered;
    s->cancelled = v->cancelled;
    s->render_ms = v->renderCount ? double(v->renderMicros) / 1000.0 / double(v->renderCount) : 0;
    s->level = v->level;
    s->from_disk = v->fromDisk;
    s->budget = v->opt.memory_budget;
    for (auto& [k, t] : v->tiles) s->pixel_bytes += t->pixels.size();
    for (auto& [id, px] : v->graveyard) s->pixel_bytes += px.size();
    const size_t n = std::min(v->recentCount, v->recent.size());
    if (n) {
        std::vector<int32_t> r(v->recent.begin(), v->recent.begin() + long(n));
        std::sort(r.begin(), r.end());
        s->render_ms_p95 = r[std::min(n - 1, n * 95 / 100)] / 1000.0;
        s->render_ms_max = r.back() / 1000.0;
    }
    s->preview_ms = v->previewCount ? double(v->previewMicros) / 1000.0 / double(v->previewCount) : 0;
    s->page_loads = v->pageLoads;
    s->page_load_ms = v->pageLoads ? double(v->pageLoadMicros) / 1000.0 / double(v->pageLoads) : 0;
    s->screen_wanted = v->screenWanted;
    s->screen_present = v->screenPresent;
    s->disk_misses = v->diskMisses;
    s->disk_read_ms = v->fromDisk ? double(v->diskMicros) / 1000.0 / double(v->fromDisk) : 0;
    if (v->disk) {
        s->disk_usage = v->disk->usageNow();
        s->disk_pending = v->disk->pending();
    }
    s->updates = v->updates;
}

int lp_view_tile_infos(lp_view* v, lp_view_tile_info* out, int cap) {
    if (!v) return 0;
    std::lock_guard<std::mutex> lk(v->m);
    int n = 0;
    auto emit = [&](const Key& k, int state, int priority, const Tile* t) {
        if (out && n < cap) {
            lp_view_tile_info& o = out[n];
            std::memset(&o, 0, sizeof o);
            o.page = k.page;
            o.level = k.level;
            o.tx = k.tx;
            o.ty = k.ty;
            int px, py, pw, ph, fw, fh;
            Rect where;
            tileGeometry(v, k, &px, &py, &pw, &ph, &fw, &fh, &where);
            o.x = t ? t->rect.x : where.x;
            o.y = t ? t->rect.y : where.y;
            o.width = t ? t->rect.w : where.w;
            o.height = t ? t->rect.h : where.h;
            o.state = state;
            o.priority = priority;
            o.from_disk = t && t->fromDisk;
            o.ms = t ? t->ms : 0;
        }
        ++n;
    };
    for (auto& [k, t] : v->tiles)
        if (t->taken) emit(k, LP_TILE_DRAWABLE, -1, t.get());
    for (auto& [k, t] : v->tiles)
        if (!t->taken) emit(k, LP_TILE_READY, -1, t.get());
    for (auto& [k, f] : v->inFlight)
        if (valid(v, k)) emit(k, LP_TILE_RENDERING, -1, nullptr);
    for (int cls = 0; cls <= 3; ++cls)
        for (size_t i = v->head; i < v->queue.size(); ++i) {
            const Job& j = v->queue[i];
            if (std::clamp(j.cls, 0, 3) != cls || v->tiles.count(j.key) || v->inFlight.count(j.key) || !valid(v, j.key))
                continue;
            emit(j.key, heldBack(v, j) ? LP_TILE_HELD_BACK : LP_TILE_QUEUED, cls, nullptr);
        }
    return n;
}
