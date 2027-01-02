/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
 * SPDX-License-Identifier: MIT
 *
 * LeyendaPDF C API.
 *
 * Conventions
 * - Every fallible function returns lp_status; LP_OK is 0. Results come back through out-parameters, which
 *   are left untouched on failure. lp_error_message() describes the last failure on the calling thread.
 * - Handles are opaque. Each *_create / *_open / *_load has a matching *_destroy / *_close; passing NULL to
 *   those is allowed and does nothing.
 * - Structs that start with a 'size' field are initialized with their *_init function before use, which sets
 *   'size' and the defaults. Fields may be added at the end in later versions.
 * - Strings are UTF-8 and NUL-terminated, file paths included, on every platform.
 * - Functions that take (buf, cap) and return a size_t copy at most cap - 1 bytes and a terminating NUL into
 *   buf (when cap > 0) and return the full length without the NUL: call with (NULL, 0) to size the buffer.
 * - Lists (outline, links, annotations, attachments, form fields, structure) are copies that own their data:
 *   they stay valid after the page or document they come from is closed. *_count gives the number of items,
 *   *_get fills a struct whose strings live as long as the list, and a list may be read from any number of
 *   threads at once.
 * - Thread safety: a context and a document may be used from any number of threads at once. A loaded page
 *   is immutable: any number of threads may render it at the same time.
 * - Until version 1.0, anything in this API may change between releases.
 */
#ifndef LEYENDAPDF_H
#define LEYENDAPDF_H

#include <stddef.h>
#include <stdint.h>

#include "leyendapdf/leyendapdf_version.h"

#if defined(_WIN32) && defined(LEYENDAPDF_SHARED)
#if defined(LEYENDAPDF_BUILDING)
#define LP_API __declspec(dllexport)
#else
#define LP_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define LP_API __attribute__((visibility("default")))
#else
#define LP_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- version ---------------------------------------------------------------------------------------- */

/* The version of the library loaded at run time: (major << 16) | (minor << 8) | patch. Compare with
   LEYENDAPDF_VERSION to detect a header and a library that do not match. */
LP_API uint32_t lp_version(void);
LP_API const char* lp_version_string(void);

/* ---- status ----------------------------------------------------------------------------------------- */

typedef enum lp_status {
    LP_OK = 0,
    LP_ERR_ARGUMENT = 1,    /* null handle, index out of range, struct 'size' too small, bad bitmap      */
    LP_ERR_IO = 2,          /* the file cannot be opened or read                                         */
    LP_ERR_FORMAT = 3,      /* not a PDF, or damaged beyond repair                                       */
    LP_ERR_PASSWORD = 4,    /* encrypted: the password is missing or wrong                               */
    LP_ERR_UNSUPPORTED = 5, /* a feature this build or platform does not provide                         */
    LP_ERR_MEMORY = 6,
    LP_ERR_CANCELLED = 7,   /* the call's cancel token was fired                                         */
    LP_ERR_READ_ONLY = 8,   /* the document takes no edits or saves (damaged, or not permitted)          */
    LP_ERR_PENDING = 9      /* bytes of a document opened from a loader have not arrived yet (lp_loader) */
} lp_status;

/* Description of the last failure on the calling thread. Valid until the next call on this thread. */
LP_API const char* lp_error_message(void);

/* ---- context ---------------------------------------------------------------------------------------- */

typedef struct lp_context lp_context;

typedef struct lp_context_options {
    uint32_t size;
    int threads;          /* default threads per call; 0 = number of cores                                */
    const char* font_dir; /* substitutes for fonts that are not embedded; NULL = none                     */
    size_t cache_budget;  /* bytes of decoded images kept per document; 0 = keep all until trimmed        */
    const char* disk_cache_dir; /* folder (UTF-8) where views keep page images between runs, created if    */
                          /* missing; NULL = none. Best in a folder the system may clear and does not back up */
    uint64_t disk_cache_limit;  /* bytes the disk cache may use; 0 = 1 GB; least recently used go first    */
    int system_fonts;     /* 1 (default): a font that is not embedded is drawn with the same font installed  */
                          /* on the device when there is one (same name and style), before the substitutes   */
                          /* in font_dir. 0: substitutes only, the same output on every device.              */
                          /* Installed fonts are found on Apple systems, Windows, Linux (fontconfig) and     */
                          /* Android; elsewhere this changes nothing.                                        */
} lp_context_options;

LP_API void lp_context_options_init(lp_context_options* options);
/* options may be NULL for the defaults. */
LP_API lp_status lp_context_create(const lp_context_options* options, lp_context** out);
/* Documents opened in the context keep it alive until they are closed. */
LP_API void lp_context_destroy(lp_context* ctx);
/* Frees decoded images, and fonts no open page uses, until each open document keeps at most target_bytes of
   each (for a memory warning). Fonts no open page uses are also dropped on their own beyond a fixed amount. */
LP_API void lp_context_trim(lp_context* ctx, size_t target_bytes);
/* Empties the disk cache (LP_ERR_UNSUPPORTED without one). Waits for writes in progress. */
LP_API lp_status lp_context_clear_disk_cache(lp_context* ctx);
/* Bytes the disk cache uses, after the writes in progress; 0 without one. */
LP_API uint64_t lp_context_disk_cache_usage(lp_context* ctx);

/* ---- cancellation ----------------------------------------------------------------------------------- */

typedef struct lp_cancel lp_cancel;

LP_API lp_status lp_cancel_create(lp_cancel** out);
/* Any thread. Calls using the token return LP_ERR_CANCELLED as soon as they notice. */
LP_API void lp_cancel_fire(lp_cancel* cancel);
LP_API void lp_cancel_reset(lp_cancel* cancel);
LP_API void lp_cancel_destroy(lp_cancel* cancel);

/* ---- progress --------------------------------------------------------------------------------------- */

/* What long work is doing, with how much of it is done out of its total, in the stage's own units. */
typedef enum lp_stage {
    LP_STAGE_READ = 1,     /* the document's bytes read from an lp_reader: bytes                                */
    LP_STAGE_REPAIR = 2,   /* a damaged document rebuilt from its objects: bytes of the file                   */
    LP_STAGE_CONTENTS = 3  /* a page's contents interpreted: stored (compressed) bytes of its content streams; */
                           /* forms and annotations drawn from them do not move it on                         */
} lp_stage;

/* Called on the thread doing the work, at most about every 30 ms while a stage goes on, and once with done equal
   to total when it ends (not when the call fails); not at all once the call is cancelled. done never goes back
   within a stage. The callback must return quickly and must not call into the document or page being opened or
   loaded. */
typedef void (*lp_progress)(void* user, int stage, uint64_t done, uint64_t total);

/* ---- document --------------------------------------------------------------------------------------- */

typedef struct lp_document lp_document;

/* A source of document bytes for files that cannot be opened by path or descriptor. The whole document is
   read into memory when it is opened. */
typedef struct lp_reader {
    uint32_t size;
    uint64_t length;                                                         /* total bytes            */
    size_t (*read)(void* user, uint64_t offset, void* dst, size_t count);   /* bytes read, 0 on error */
    void (*close)(void* user);                                               /* may be NULL            */
    void* user;
} lp_reader;

LP_API void lp_reader_init(lp_reader* reader);

/* Strict specification profile: behaviours of ISO 32000 that are off by default, as bits of lp_open_options.strict
   and lp_document_set_strict. */
enum {
    LP_STRICT_TEXT_KNOCKOUT = 1,       /* no effect: text knockout (TK, true unless a graphics state sets it false)  */
                                       /* is always followed, so glyphs of one text object painted with transparency */
                                       /* do not add up where they overlap. The bit is still accepted               */
    LP_STRICT_DEFAULT_COLORSPACES = 2, /* /DefaultGray, /DefaultRGB and /DefaultCMYK in the resources replace the    */
                                       /* device colour spaces they name: colours, images and shadings, in pages,    */
                                       /* forms, patterns and glyphs, each with its own resources. Now the default:  */
                                       /* the bit applies them even under LP_COMPAT_IGNORE_DEFAULT_COLORSPACES       */
    LP_STRICT_TYPE3_RENDER_MODES = 4,  /* no effect: Type 3 glyphs are always painted in every text rendering mode  */
                                       /* but the invisible mode 3, the only one that applies to them. The bit is   */
                                       /* still accepted                                                             */
    LP_STRICT_DEEP_NESTING = 8,        /* lp_page_load interprets every page on a thread of its own with a large    */
                                       /* stack, which calls its progress callback. Without it only the pages whose */
                                       /* forms, Type 3 glyphs or soft masks nest past 64 levels are read again    */
                                       /* there, up to 2^24 operators (with it, 2^27)                               */
    LP_STRICT_POINT_BLEND = 16,        /* groups with a blend mode that is not linear (Darken, Difference, the non- */
                                       /* separable modes...) over detail finer than a pixel are blended point by   */
                                       /* point, at up to 32 x 32 points per pixel, rather than from each pixel's   */
                                       /* mean colour: closer to the infinitely fine result, slower. Now the        */
                                       /* default: the bit applies it even under LP_COMPAT_POINT_BLEND_MEAN. Read  */
                                       /* at render time                                                             */
    LP_STRICT_ALL = 31
};

/* Compatibility switches: default behaviours turned off, as bits of lp_open_options.compat and
   lp_document_set_compat. */
enum {
    LP_COMPAT_IGNORE_DEFAULT_COLORSPACES = 1, /* /DefaultGray, /DefaultRGB and /DefaultCMYK are not applied: device */
                                              /* colours stay device colours (unless LP_STRICT_DEFAULT_COLORSPACES) */
    LP_COMPAT_POINT_BLEND_MEAN = 2,           /* groups with a blend mode that is not linear are blended from each  */
                                              /* pixel's mean colour, faster (unless LP_STRICT_POINT_BLEND)         */
    LP_COMPAT_ALL = 3
};

typedef struct lp_open_options {
    uint32_t size;
    const char* password;  /* user or owner password; NULL for none (the empty password is always tried)      */
    lp_cancel* cancel;     /* optional: the open stops with LP_ERR_CANCELLED                                   */
    lp_progress progress;  /* optional: LP_STAGE_READ (lp_document_open_reader), LP_STAGE_REPAIR              */
    void* progress_user;
    uint32_t strict;       /* LP_STRICT_* bits (default 0: none); unknown bits give LP_ERR_ARGUMENT. Read only   */
                           /* when 'size' reaches it.                                                          */
    uint32_t compat;       /* LP_COMPAT_* bits (default 0: none); unknown bits give LP_ERR_ARGUMENT. Read only   */
                           /* when 'size' reaches it.                                                          */
    size_t point_texture_bytes; /* memory a page's point-sampled groups (LP_STRICT_POINT_BLEND) may take for their */
                           /* textures, in bytes (default 0: 512 MB). A page that would need more draws them with */
                           /* fewer points or coarser textures. Read only when 'size' reaches it.              */
    double point_work;     /* work a page's point-sampled groups may take, in points evaluated (default 0: 4e11, */
                           /* some 20 s of a desktop CPU). A page that would need more draws them with fewer     */
                           /* points, or some of them from each pixel's mean colour. Read only when 'size'      */
                           /* reaches it.                                                                       */
} lp_open_options;

LP_API void lp_open_options_init(lp_open_options* options);

/* options may be NULL for the defaults. On LP_ERR_PASSWORD no document is returned: open again with a
   password. */
LP_API lp_status lp_document_open_file(lp_context* ctx, const char* path, const lp_open_options* options,
                                       lp_document** out);
/* The descriptor stays the caller's and may be closed after the call (POSIX; LP_ERR_UNSUPPORTED on Windows). */
LP_API lp_status lp_document_open_fd(lp_context* ctx, int fd, const lp_open_options* options, lp_document** out);
/* data must stay valid until release(user) is called, when the document is gone; release may be NULL. */
LP_API lp_status lp_document_open_memory(lp_context* ctx, const void* data, size_t length,
                                         const lp_open_options* options, void (*release)(void* user), void* user,
                                         lp_document** out);
/* reader->close, if set, is called exactly once, at the latest when the document is gone. */
LP_API lp_status lp_document_open_reader(lp_context* ctx, const lp_reader* reader, const lp_open_options* options,
                                         lp_document** out);
/* Loaded pages keep the document alive until they are closed. */
LP_API void lp_document_close(lp_document* doc);
/* The LP_STRICT_* bits pages are loaded with (lp_open_options.strict at open). Pages loaded after the call use the
   new bits; pages already loaded keep theirs. Unknown bits give LP_ERR_ARGUMENT. */
LP_API lp_status lp_document_set_strict(lp_document* doc, uint32_t bits);
LP_API uint32_t lp_document_strict(const lp_document* doc);
/* The limits of point-sampled groups (lp_open_options.point_texture_bytes and point_work; 0: the default) for the
   renders that start after the call. */
LP_API lp_status lp_document_set_point_limits(lp_document* doc, size_t texture_bytes, double work);
/* The LP_COMPAT_* bits pages are loaded with, as for lp_document_set_strict. */
LP_API lp_status lp_document_set_compat(lp_document* doc, uint32_t bits);
LP_API uint32_t lp_document_compat(const lp_document* doc);

/* ---- loading in pieces ------------------------------------------------------------------------------ */

/* A document whose bytes arrive in pieces, in any order: a remote file read with range requests. The app
   fetches the byte ranges the engine asks for and hands them in; the document opens, and each page can be
   loaded, as soon as its own bytes are in, before the rest of the file. Linearized files open with their
   first page in one request.

   Loop: lp_loader_open (or lp_document_page_ready) returns LP_ERR_PENDING; lp_loader_needed lists the
   ranges to fetch; lp_loader_add hands them in; call again. Until the whole file is in, functions of the
   document that read beyond one page (search, outline, forms, signatures, saving...) return LP_ERR_PENDING
   and ask for the whole file; lp_page_load returns it for a page not ready. A view (lp_view) leaves pages
   not ready without tiles: update it again once their bytes are in. */
typedef struct lp_loader lp_loader;

typedef struct lp_byte_range {
    uint64_t offset;
    uint64_t length;
} lp_byte_range;

/* length: the size of the file in bytes. */
LP_API lp_status lp_loader_create(lp_context* ctx, uint64_t length, lp_loader** out);
/* Documents opened from the loader keep the bytes already received. */
LP_API void lp_loader_destroy(lp_loader* loader);
/* Any thread. Bytes of the file at 'offset'; any already received are ignored. */
LP_API lp_status lp_loader_add(lp_loader* loader, uint64_t offset, const void* data, size_t count);
/* The ranges asked for and not received yet, in file order. Fills up to max (out may be NULL with max 0)
   and returns how many there are. */
LP_API size_t lp_loader_needed(lp_loader* loader, lp_byte_range* out, size_t max);
/* Bytes received so far; the whole file is in when it equals the length. */
LP_API uint64_t lp_loader_received(lp_loader* loader);
/* Opens the document from the bytes received. LP_ERR_PENDING: more are needed (lp_loader_needed). Other
   errors as lp_document_open_file. May be called again after LP_OK for another handle. */
LP_API lp_status lp_loader_open(lp_loader* loader, const char* password, lp_document** out);
/* LP_OK when page 'index' and all it draws with are in (always, for a document not opened from a loader);
   LP_ERR_PENDING asks for the rest (lp_loader_needed). */
LP_API lp_status lp_document_page_ready(lp_document* doc, int index);

typedef struct lp_document_info {
    uint32_t size;
    int page_count;     /* as the file declares it until pages_complete; then the pages actually found  */
    int pages_complete; /* the whole page tree has been read                                            */
    int encrypted;
    int repaired;       /* the cross-reference was rebuilt from a damaged file                          */
    int32_t permissions;/* the /P permission bits of an encrypted file; -1 (all) when not encrypted      */
    double pdf_version; /* e.g. 1.7 or 2.0; 0 when the file does not say                                */
} lp_document_info;

LP_API void lp_document_info_init(lp_document_info* info);
LP_API lp_status lp_document_get_info(lp_document* doc, lp_document_info* out);
/* An identity of the file as 64 hexadecimal digits and a terminating zero, for caches and remembered view
   state: the same for the same bytes wherever the file is and whatever its name; an incremental save
   changes it. It is computed from part of the file's bytes, quickly for files of any size, so it is not a
   checksum of the whole file. */
LP_API lp_status lp_document_fingerprint(lp_document* doc, char out[65]);

typedef enum lp_file_state {
    LP_FILE_UNCHANGED = 0,
    LP_FILE_CHANGED = 1,  /* its size or modification time differs, or another file now has its path       */
    LP_FILE_MISSING = 2,  /* nothing has its path any more                                                    */
    LP_FILE_UNKNOWN = 3   /* opened from memory or a reader, or the file cannot be examined                   */
} lp_file_state;

/* Whether the file the document was opened from (by path or descriptor) changed since it was opened. Close
   the document and open the file again to see the new version. */
LP_API lp_file_state lp_document_file_state(lp_document* doc);
/* Edit generations, readable from any thread without waiting for the document: the document's changes with
   every edit and save, a page's with every edit of that page. A page loaded before an edit of it keeps
   showing what it showed: load it again when lp_page_generation differs from the page's generation. Pages
   beyond the page count known at open keep generation 0 and cannot be edited, until pages are arranged
   (lp_document_arrange_pages) or inserted, which makes every page known. */
LP_API uint64_t lp_document_generation(const lp_document* doc);
LP_API uint64_t lp_document_page_generation(const lp_document* doc, int page);
/* 1 when the document has edits not saved yet. */
LP_API int lp_document_is_dirty(const lp_document* doc);
/* Undo and redo. Every edit (annotations added, changed or deleted; form field values; pages arranged or
   rotated) is a step that lp_document_undo takes back, newest first, and lp_document_redo makes again; a new
   edit drops the steps that could be made again. Saving keeps them: a step taken back after a save is written
   by the next save. 'page' (NULL allowed) receives the (first) page the step changed, or -1 when it changed
   none (a field without widgets on known pages). LP_ERR_ARGUMENT when there is nothing to take back or to
   make again. */
LP_API lp_status lp_document_undo(lp_document* doc, int* page);
LP_API lp_status lp_document_redo(lp_document* doc, int* page);
/* The steps lp_document_undo and lp_document_redo can take. */
LP_API int lp_document_undo_count(lp_document* doc);
LP_API int lp_document_redo_count(lp_document* doc);
/* Reads the rest of the page tree, so that page_count is final. */
LP_API lp_status lp_document_complete_pages(lp_document* doc);

/* How the file asks to be shown at first (/PageLayout, /PageMode, /ViewerPreferences). An app may use these as
   the document's defaults; the reader's own choice wins. */
typedef enum lp_page_layout {
    LP_PAGE_LAYOUT_UNSET = 0,         /* the file does not say                                               */
    LP_PAGE_LAYOUT_SINGLE_PAGE = 1,   /* one page at a time                                                  */
    LP_PAGE_LAYOUT_ONE_COLUMN = 2,    /* pages in one continuous column                                      */
    LP_PAGE_LAYOUT_TWO_COLUMN_LEFT = 3,  /* continuous, two pages side by side, odd pages on the left        */
    LP_PAGE_LAYOUT_TWO_COLUMN_RIGHT = 4, /* continuous, two side by side, odd pages on the right             */
    LP_PAGE_LAYOUT_TWO_PAGE_LEFT = 5,    /* two pages at a time, odd pages on the left                       */
    LP_PAGE_LAYOUT_TWO_PAGE_RIGHT = 6    /* two pages at a time, odd pages on the right                      */
} lp_page_layout;

typedef enum lp_page_mode {
    LP_PAGE_MODE_UNSET = 0,           /* the file does not say (UseNone)                                     */
    LP_PAGE_MODE_NONE = 1,            /* no panel open                                                       */
    LP_PAGE_MODE_OUTLINES = 2,        /* the outline (bookmarks) panel open                                  */
    LP_PAGE_MODE_THUMBNAILS = 3,      /* the page thumbnails open                                            */
    LP_PAGE_MODE_FULL_SCREEN = 4,     /* full screen                                                         */
    LP_PAGE_MODE_LAYERS = 5,          /* the layers panel open                                               */
    LP_PAGE_MODE_ATTACHMENTS = 6      /* the attachments panel open                                          */
} lp_page_mode;

typedef struct lp_viewer_prefs {
    uint32_t size;
    int right_to_left;      /* 1: pages are read right to left (/Direction /R2L): spreads and page order    */
    int page_layout;        /* lp_page_layout                                                               */
    int page_mode;          /* lp_page_mode                                                                 */
    int display_title;      /* 1: show the document's title rather than the file name (/DisplayDocTitle)    */
    int fit_window;         /* 1: size the window to the first page (/FitWindow)                            */
    int hide_toolbar, hide_menubar, hide_window_ui; /* /HideToolbar, /HideMenubar, /HideWindowUI            */
} lp_viewer_prefs;

LP_API void lp_viewer_prefs_init(lp_viewer_prefs* prefs);
/* Everything 0 when the file says nothing. */
LP_API lp_status lp_document_viewer_prefs(lp_document* doc, lp_viewer_prefs* out);

typedef struct lp_page_box {
    uint32_t size;
    double x0, y0, x1, y1; /* the crop box (or media box) in page units, 1/72 inch; each side at most
                              1,440,000 (a larger box is taken as damaged and not used)              */
    int rotate;            /* 0, 90, 180 or 270, clockwise                                              */
} lp_page_box;

LP_API void lp_page_box_init(lp_page_box* box);
/* Page geometry without interpreting the page. index is 0-based. */
LP_API lp_status lp_document_page_box(lp_document* doc, int index, lp_page_box* out);
/* The size in pixels of the thumbnail image the file stores for a page, without loading the page; 0 x 0
   when it has none. */
LP_API lp_status lp_document_thumbnail_size(lp_document* doc, int index, int* width, int* height);

/* ---- repair report ---------------------------------------------------------------------------------- */

/* Damage found in the file and worked around. Each code is counted once per place where it was found (an
   object, a stream, a cross-reference section). Objects and streams are read as they are needed, so the counts
   grow as the document is used (pages loaded, lp_document_complete_pages): they report what has been found so
   far. A file without damage reports nothing. Per-page effects are reported by lp_page_problems. */
typedef enum lp_repair_code {
    LP_REPAIR_XREF_REBUILT = 1,     /* the cross-reference was rebuilt by scanning the file (info.repaired)     */
    LP_REPAIR_XREF_DAMAGED = 2,     /* a cross-reference section, or the startxref pointer to it, is unreadable */
    LP_REPAIR_XREF_OFFSET = 3,      /* a cross-reference entry does not point to its object                     */
    LP_REPAIR_TRUNCATED = 4,        /* the end of the file is missing (no startxref or %%EOF)                   */
    LP_REPAIR_TRAILER_MISSING = 5,  /* no trailer: the document catalog was found by scanning                   */
    LP_REPAIR_OBJECT_MISSING = 6,   /* a reference to an object the file does not contain                       */
    LP_REPAIR_OBJECT_DAMAGED = 7,   /* an object whose syntax is broken (it ends before its endobj)             */
    LP_REPAIR_STREAM_LENGTH = 8,    /* a stream's /Length is wrong or missing: its end was found by scanning    */
    LP_REPAIR_OBJECT_STREAM = 9,    /* an object stream that is unreadable or lacks objects it should hold      */
    LP_REPAIR_PAGE_TREE = 10,       /* page tree nodes unreadable or repeated, or a page count that is wrong    */
    LP_REPAIR_STREAM_DATA = 11,     /* compressed stream data damaged or cut short: decoded up to the damage    */
    LP_REPAIR_ENCRYPTION = 12,      /* an unusable encryption dictionary, ignored                               */
    LP_REPAIR_DUPLICATE_OBJECT = 13, /* an object found more than once while scanning: the last one is used     */
    LP_REPAIR_PAGE_BOX = 14         /* a page box ignored (not four numbers with an area: the inherited one or  */
                                    /* US Letter), or a crop box outside the media box (the media box shown)     */
} lp_repair_code;

typedef struct lp_repair {
    lp_repair_code code;
    uint32_t count;
} lp_repair;

/* Writes the codes found so far with their counts, in code order, at most cap of them into out, and returns how
   many codes have a count (call with NULL, 0 to size the array). 0 for a NULL document. Any thread. */
LP_API int lp_document_repairs(lp_document* doc, lp_repair* out, int cap);

/* ---- page ------------------------------------------------------------------------------------------- */

typedef struct lp_page lp_page;

/* What a page is loaded for. The intent selects the annotations drawn by their flags (/F) and the initial
   visibility of layers: the default configuration with its automatic states (/AS) for the intent's event.
   - LP_INTENT_VIEW: annotations without the Hidden and NoView flags; /AS entries for the View event.
   - LP_INTENT_PRINT: annotations with the Print flag and without Hidden; /AS entries for the Print event.
   - LP_INTENT_EXPORT: annotations as for LP_INTENT_PRINT; /AS entries for the Export event. */
typedef enum lp_intent {
    LP_INTENT_VIEW = 0,
    LP_INTENT_PRINT = 1,
    LP_INTENT_EXPORT = 2
} lp_intent;

/* Which annotations are drawn (lp_load_options.annotations). Popups are never drawn. */
enum {
    LP_ANNOTS_NONE = 0,
    LP_ANNOTS_ALL = 1,  /* every annotation the intent selects                                             */
    LP_ANNOTS_FORMS = 2 /* only form fields (widget annotations) the intent selects                        */
};

typedef struct lp_load_options {
    uint32_t size;
    int annotations;   /* LP_ANNOTS_*; default LP_ANNOTS_ALL                                              */
    lp_cancel* cancel; /* optional                                                                        */
    int text;          /* collect the page's text for lp_page_text; default 1                              */
    int intent;        /* lp_intent; default LP_INTENT_VIEW. Also the layer visibility of renders without */
                       /* lp_render_params.layers, of the page's text and of its images                   */
    lp_progress progress; /* optional: LP_STAGE_CONTENTS                                                   */
    void* progress_user;
} lp_load_options;

LP_API void lp_load_options_init(lp_load_options* options);
/* Interprets the page once. options may be NULL for the defaults. */
LP_API lp_status lp_page_load(lp_document* doc, int index, const lp_load_options* options, lp_page** out);
/* The page's generation when it was loaded (see lp_document_page_generation). */
LP_API uint64_t lp_page_generation(const lp_page* page);
LP_API void lp_page_close(lp_page* page);
LP_API lp_status lp_page_get_box(const lp_page* page, lp_page_box* out);

/* Content a limit left out while loading or rendering: the page is still drawn without it. */
enum {
    LP_DROP_MESH_SIZE = 1,
    LP_DROP_SHADING_COUNT = 2,
    LP_DROP_DASH_COUNT = 4,
    LP_DROP_FORM_DEPTH = 8,
    LP_DROP_MASK_DEPTH = 16,
    LP_DROP_PATTERN_DEPTH = 32,
    LP_DROP_GROUP_DEPTH = 64
};
/* LP_DROP_* bits for the page so far, from loading and from every render. */
LP_API uint32_t lp_page_dropped(const lp_page* page);

/* Content that damage in the file kept from being read completely: the page is drawn without it (only partly
   readable). Unlike LP_DROP_*, these come from errors in the file, not from limits. See also lp_document_repairs. */
enum {
    LP_PROBLEM_CONTENT_SYNTAX = 1,   /* unknown operators or malformed tokens in the page's content            */
    LP_PROBLEM_MISSING_RESOURCE = 2, /* a font, image, form, graphics state, colour space, pattern or shading  */
                                     /* the content names is missing                                           */
    LP_PROBLEM_STREAM_DATA = 4,      /* content stream data damaged or cut short                               */
    LP_PROBLEM_MISSING_CONTENT = 8,  /* a content stream of the page is missing                                */
    LP_PROBLEM_IMAGE = 16,           /* an image that cannot be decoded                                        */
    LP_PROBLEM_FONT = 32             /* an embedded font that cannot be read: a substitute font is used        */
};
/* LP_PROBLEM_* bits for the page so far, from loading and from every render (images are decoded when drawn).
   0 for a page read without errors. */
LP_API uint32_t lp_page_problems(const lp_page* page);

/* ---- render ----------------------------------------------------------------------------------------- */

typedef struct lp_layers lp_layers; /* see "layers" below */

typedef enum lp_pixel_format {
    LP_PIXEL_NATIVE = 0,      /* LP_BGRA8_PREMULTIPLIED on Apple platforms and Windows, else LP_RGBA8_PREMULTIPLIED */
    LP_RGBA8_PREMULTIPLIED = 1,
    LP_BGRA8_PREMULTIPLIED = 2,
    LP_RGBA8 = 3,             /* straight alpha                                                           */
    LP_BGRA8 = 4              /* straight alpha                                                           */
} lp_pixel_format;

/* Memory owned by the caller: height rows of stride bytes, 4 bytes per pixel. stride is a multiple of 4. */
typedef struct lp_bitmap {
    void* pixels;
    int width, height;
    size_t stride;
    lp_pixel_format format;
} lp_bitmap;

/* A display's colour profile: pages are drawn in sRGB and, with a profile, converted to the display's colours
   in one step. Created from the profile the system gives for the screen (an ICC profile, RGB); the app keeps
   showing the result as plain (SDR) content, so that on HDR or EDR screens white stays at the reference white. */
typedef struct lp_display_profile lp_display_profile;

LP_API lp_status lp_display_profile_create(const void* icc, size_t size, lp_display_profile** out);
LP_API void lp_display_profile_destroy(lp_display_profile* profile);
/* The profile's description, as it names itself. Valid while the profile exists. */
LP_API const char* lp_display_profile_name(const lp_display_profile* profile);
/* 1 when the display is sRGB, so that nothing changes. */
LP_API int lp_display_profile_is_srgb(const lp_display_profile* profile);
/* One colour, 0xRRGGBB, as the display needs it: for what the app draws around pages. */
LP_API uint32_t lp_display_color(const lp_display_profile* profile, uint32_t rgb);
/* A bitmap the app drew itself (sRGB) converted in place. */
LP_API lp_status lp_display_apply(const lp_display_profile* profile, lp_bitmap* bitmap);

typedef struct lp_render_params {
    uint32_t size;
    double matrix[6];     /* page units -> bitmap pixels: x' = a x + c y + e, y' = b x + d y + f          */
    uint32_t background;  /* 0xAARRGGBB painted first (default opaque white). With alpha 0 the bitmap's  */
                          /* current pixels are the backdrop; they must then be opaque.                   */
    int threads;          /* 0 = the context's default; 1 = the calling thread only                       */
    int thin_lines;       /* LP_THIN_LINES_*: how lines thinner than a pixel are drawn                     */
    lp_cancel* cancel;    /* optional                                                                     */
    const lp_layers* layers; /* which layers are shown; NULL: the document's default configuration         */
    /* How the page looks. Images keep their colours under look and paper, except on a page mostly covered */
    /* by images (a scan) or as night_images says; contrast and levels act on the finished pixels, images */
    /* included.                                                                                          */
    uint32_t look;        /* LP_LOOK_* bits                                                               */
    uint32_t paper;       /* 0xRRGGBB the page's white becomes, every other colour scaled with it          */
                          /* (default 0xFFFFFF: none); also applied to the background                     */
    int text_darken;      /* 0-100: text drawn darker (0: as the file says)                                */
    int contrast;         /* 0-100: contrast raised                                                       */
    int levels;           /* 0: full colour; 2-256: levels of grey (with LP_LOOK_COLOR_PANEL: per channel, */
                          /* 0 meaning 16)                                                                */
    int dither;           /* LP_DITHER_*: how colours between levels are drawn                            */
    int dither_x, dither_y; /* where the bitmap's top-left pixel lies in the whole page image at this     */
                          /* scale: ordered dither and the colour panel's layer then line up across tiles  */
    int night_images;     /* LP_NIGHT_IMAGES_*: which images LP_LOOK_NIGHT and paper act on                */
    int scan_bold;        /* 0-100: on a scanned page shown inverted, dark strokes widened by up to one    */
                          /* pixel first, so that light text on the dark page keeps its weight (default 50) */
    const lp_display_profile* display; /* optional: the colours converted for this display; NULL: sRGB.  */
                          /* A view keeps its own reference: the profile may be destroyed after the call. */
    int overprint;        /* LP_OVERPRINT_*: whether inks set to overprint mix with those below them, as they */
                          /* do on press (pages that set no overprint are drawn as usual either way)        */
    int jpx_decode;       /* LP_JPX_DECODE_*: whether JPEG 2000 images apply their Decode array            */
    int glyphs;           /* LP_GLYPHS_*: precision or speed in drawing text                               */
    uint64_t max_pixels;  /* 0: no limit. A bitmap of more pixels (width x height) is refused with           */
                          /* LP_ERR_MEMORY before anything is drawn: a caller sizing bitmaps from page boxes */
                          /* it does not control sets it. Read only when 'size' reaches it.                  */
} lp_render_params;

enum {
    LP_LOOK_NIGHT = 1,       /* lightness inverted, hue kept: dark page, light text                         */
    LP_LOOK_COLOR_PANEL = 2, /* a colour e-paper panel: stronger colours, colour at half resolution,         */
                             /* levels per channel                                                         */
    LP_LOOK_CLEAN_SCAN = 4   /* scanned pages as clean black and white: paper evened out, text lines drawn    */
                             /* level (the page turned by up to 8 degrees about its centre, so that it no     */
                             /* longer matches page units exactly: lp_page_scan_skew), specks removed;        */
                             /* other pages unchanged. The same pixels in tiles as in one bitmap.             */
};
enum {
    LP_NIGHT_IMAGES_AUTO = 0,   /* scanned pages inverted whole, other images kept (default)                  */
    LP_NIGHT_IMAGES_INVERT = 1, /* every image inverted with the page                                         */
    LP_NIGHT_IMAGES_KEEP = 2    /* no image inverted, scanned pages included                                  */
};
enum {
    LP_OVERPRINT_AUTO = 0, /* simulated in PDF/X documents (default)                                       */
    LP_OVERPRINT_ON = 1,   /* simulated in every document                                                  */
    LP_OVERPRINT_OFF = 2   /* never simulated                                                              */
};
enum {
    LP_JPX_DECODE_AUTO = 0,  /* applied when the image gives its colour space, as most readers do (default)  */
    LP_JPX_DECODE_STRICT = 1 /* ignored, as ISO 32000-1 7.4.9 reads (image masks excepted)                   */
};
enum {
    LP_THIN_LINES_OPAQUE = 0,   /* 1 px opaque, as mainstream viewers draw them (default)                      */
    LP_THIN_LINES_COVERAGE = 1, /* 1 px with an opacity in proportion to their width: their own ink            */
    LP_THIN_LINES_BALANCED = 2  /* 1 px opaque, but where many of them pack a region (hatching drawn line by   */
                                /* line) they fade towards their own ink instead of merging into a solid area */
};
enum {
    LP_GLYPHS_EXACT = 0, /* every glyph drawn at its exact position (default)                                 */
    LP_GLYPHS_FAST = 1   /* glyph positions rounded to a quarter pixel (up to 1/8 px off), so that a glyph     */
                         /* drawn once is reused wherever it appears again, by this and later renders of the  */
                         /* context: faster on text-heavy pages                                              */
};
enum {
    LP_DITHER_ORDERED = 0,   /* a fixed pattern: the same pixels in every tile                               */
    LP_DITHER_DIFFUSION = 1  /* error diffusion: smoother, for whole pages                                  */
};

LP_API void lp_render_params_init(lp_render_params* params);
/* The matrix that fits the page's rotated box to width_px pixels wide, magnified zoom times around the
   centre (zoom <= 1: no magnification). The bitmap height for it is lp_fit_height(box, width_px). */
LP_API void lp_fit_matrix(const lp_page_box* box, int width_px, double zoom, double out_matrix[6]);
LP_API int lp_fit_height(const lp_page_box* box, int width_px);
/* The matrix that fills a bitmap of width_px x height_px exactly with the page's rotated box: each side
   scaled on its own, so a size rounded from the page's proportions keeps them within a pixel on both sides
   (lp_fit_matrix scales by the width alone, and the height follows it). */
LP_API void lp_fit_matrix_size(const lp_page_box* box, int width_px, int height_px, double out_matrix[6]);
/* The matrix that draws the region x0,y0-x1,y1 (page units) of a page width_px pixels wide, with the page's
   rotation. Returns the bitmap height for it; 0 for an empty region. */
LP_API int lp_region_matrix(const lp_page_box* box, double x0, double y0, double x1, double y1, int width_px,
                            double out_matrix[6]);
/* Draws the page into dst. Pixels outside the page's content keep the background. On LP_ERR_CANCELLED the
   bitmap is partly drawn. */
LP_API lp_status lp_page_render(const lp_page* page, const lp_render_params* params, lp_bitmap* dst);
/* The turn LP_LOOK_CLEAN_SCAN gives the page about its crop box's centre, in radians, anticlockwise in page units:
   0 for pages that are not scans or whose lines already run level. Worked out on first use. */
LP_API lp_status lp_page_scan_skew(const lp_page* page, double* radians);
/* Draws the thumbnail image the file stores for a page (lp_document_thumbnail_size), scaled to fill dst, on
   white, without loading the page. LP_ERR_FORMAT when the page has none or it cannot be read. */
LP_API lp_status lp_document_thumbnail(lp_document* doc, int index, lp_bitmap* dst);

/* ---- images ------------------------------------------------------------------------------------------ */

/* The images the page draws, in drawing order, each time it draws one (an image drawn twice is listed twice).
   Hidden layers are left out. */
typedef struct lp_page_image {
    uint32_t size;
    double x0, y0, x1, y1;  /* bounding box in page units                                                */
    double matrix[6];       /* the image's unit square -> page units                                     */
    int width, height;      /* samples                                                                   */
    int stencil;            /* a mask painted with a colour                                               */
    int mcid;               /* marked-content id in the page's content (lp_struct_item), -1 when none     */
} lp_page_image;

LP_API void lp_page_image_init(lp_page_image* image);
LP_API int lp_page_image_count(const lp_page* page);
LP_API lp_status lp_page_get_image(const lp_page* page, int index, lp_page_image* out);

/* ---- objects at a point ---------------------------------------------------------------------------- */

typedef enum lp_object_kind {
    LP_OBJECT_NONE = 0,
    LP_OBJECT_PATH = 1,    /* a filled or stroked vector path                                                   */
    LP_OBJECT_TEXT = 2,    /* a run of text                                                                     */
    LP_OBJECT_IMAGE = 3,
    LP_OBJECT_SHADING = 4  /* a smooth shading painted over an area                                             */
} lp_object_kind;

typedef struct lp_object_info {
    uint32_t size;
    int kind;               /* lp_object_kind                                                                  */
    int filled, stroked;    /* paths and text: painted with the fill colour, with the stroke colour            */
    uint32_t fill_color;    /* 0xAARRGGBB as drawn (A: opacity); paths and text                                */
    uint32_t stroke_color;  /* 0xAARRGGBB as drawn; stroked paths                                              */
    double line_width;      /* stroked paths: page units; 0 = the thinnest line the device can draw            */
    double x0, y0, x1, y1;  /* bounding box in page units                                                      */
    const char* layer;      /* the name of the innermost layer (optional content) the object is in; NULL when  */
                            /* none. Valid while the page is open                                              */
    const char* font;       /* text: the font's name; NULL otherwise. Valid while the page is open             */
    int mcid;               /* marked-content id in the page's content (lp_struct_item), -1 when none          */
} lp_object_info;

LP_API void lp_object_info_init(lp_object_info* info);
/* What the page shows on top at x, y (page units), within tolerance page units: the last object drawn there,
   through forms, inside its clips; hidden layers are left out. kind is LP_OBJECT_NONE when there is nothing. */
LP_API lp_status lp_page_object_at(const lp_page* page, double x, double y, double tolerance, lp_object_info* out);

/* ---- snapping ---------------------------------------------------------------------------------------- */

typedef enum lp_snap_kind {  /* also bits of the kinds asked for */
    LP_SNAP_NONE = 0,
    LP_SNAP_ENDPOINT = 1,      /* where a segment or curve of a path starts or ends                                */
    LP_SNAP_INTERSECTION = 2,  /* where two paths, or a path and itself, cross or touch                            */
    LP_SNAP_MIDPOINT = 4,      /* the middle of a straight segment or of a curve                                   */
    LP_SNAP_ON_PATH = 8,       /* the nearest point on a path                                                      */
    LP_SNAP_ALL = 15
} lp_snap_kind;

typedef struct lp_snap {
    uint32_t size;
    int kind;         /* lp_snap_kind; LP_SNAP_NONE when nothing is within the radius                            */
    double x, y;      /* page units                                                                              */
    double distance;  /* from the point asked about, page units                                                 */
} lp_snap;

LP_API void lp_snap_init(lp_snap* snap);
/* The point of the page's vector paths to snap x, y (page units) to, within radius page units: the nearest
   endpoint or intersection; when there is none, the nearest midpoint; then the nearest point on a path. kinds:
   the lp_snap_kind bits allowed, 0 for all. Visible geometry only: hidden layers and what clips cut away are
   left out; forms are looked into. */
LP_API lp_status lp_page_snap(const lp_page* page, double x, double y, double radius, unsigned kinds, lp_snap* out);

/* ---- measurement --------------------------------------------------------------------------------- */
/* Viewports are regions of a page with their own measurement: a scale (drawings, plans) or geographic
   coordinates (maps). Where viewports overlap, the last one counts. */

typedef enum lp_measure_kind {
    LP_MEASURE_NONE = 0,   /* no measurement: lengths and areas in page units                                 */
    LP_MEASURE_SCALE = 1,  /* a scale: lengths and areas in the viewport's units                              */
    LP_MEASURE_GEO = 2     /* geographic: latitude and longitude; lengths and areas on the Earth's ellipsoid   */
} lp_measure_kind;

typedef struct lp_page_viewport {
    uint32_t size;
    double x0, y0, x1, y1;       /* page units                                                                  */
    const char* name;            /* "" when none                                                                */
    int kind;                    /* lp_measure_kind                                                             */
    const char* ratio;           /* scale: as the file writes it, e.g. "1 in = 10 ft"; "" otherwise             */
    const char* units;           /* scale: the units of coordinates                                             */
    const char* length_units;    /* scale: as the file names them; geo: m, km, ft, ft (US), mi or nmi          */
    const char* area_units;      /* scale: as the file names them; geo: m², km², ha, ac, ft² or mi²            */
    const char* crs;             /* geo: the coordinate system, as WKT or EPSG:n; "" when not given             */
} lp_page_viewport;
/* Strings are valid while the page is open. */

LP_API void lp_page_viewport_init(lp_page_viewport* viewport);
LP_API int lp_page_viewport_count(const lp_page* page);
LP_API lp_status lp_page_viewport_get(const lp_page* page, int index, lp_page_viewport* out);
/* The viewport measuring the point x, y (page units), or -1. */
LP_API int lp_page_viewport_at(const lp_page* page, double x, double y);

typedef struct lp_measure_point {
    uint32_t size;
    int viewport;    /* -1 when none                                                                            */
    int kind;        /* lp_measure_kind; LP_MEASURE_NONE also outside the area a map is valid in               */
    double x, y;     /* scale: coordinates in the viewport's units, from its origin                            */
    double lat, lon; /* geo: degrees; north and east positive                                                  */
} lp_measure_point;

LP_API void lp_measure_point_init(lp_measure_point* point);
/* What the point x, y (page units) is in its viewport's measurement. */
LP_API lp_status lp_page_measure_point(const lp_page* page, double x, double y, lp_measure_point* out);
/* The page point (page units) at latitude, longitude in a geo viewport. LP_ERR_ARGUMENT when the viewport is
   not geographic. */
LP_API lp_status lp_page_geo_to_point(const lp_page* page, int viewport, double lat, double lon, double* x, double* y);

typedef struct lp_measure {
    uint32_t size;
    int viewport;       /* whose measurement is used: the one of the first point; -1 when none            */
    int kind;           /* lp_measure_kind                                                                */
    double value;       /* the length or area in units                                                    */
    const char* units;  /* "pt" or "pt²" without a viewport. Valid while the page is open                */
} lp_measure;

LP_API void lp_measure_init(lp_measure* measure);
/* The length of the polyline through n points (xy: x0, y0, x1, y1, …; page units). */
LP_API lp_status lp_page_measure_length(const lp_page* page, const double* xy, int n, lp_measure* out);
/* The area of the polygon of n points (at least 3). On a map, its edges are geodesics (shortest paths on the
   ellipsoid). */
LP_API lp_status lp_page_measure_area(const lp_page* page, const double* xy, int n, lp_measure* out);

/* ---- content box ------------------------------------------------------------------------------------ */

typedef struct lp_content_box_options {
    uint32_t size;
    double resolution;  /* pixels per page unit looked at; default 1 (72 dpi); at most 4096 pixels a side   */
    int threshold;      /* 1-255: a pixel is content when a channel differs from the background by more;    */
                        /* default 24                                                                       */
    double min_size;    /* page units: rows and columns with less content count as margin (specks on scans);*/
                        /* default 2                                                                        */
    lp_cancel* cancel;  /* optional                                                                         */
} lp_content_box_options;

LP_API void lp_content_box_options_init(lp_content_box_options* options);
/* The smallest rectangle x0, y0, x1, y1 (page units, within the crop box, like lp_page_box) holding what the
   page draws apart from its background, the colour most common along the page's edge: white margins, white
   fills and the paper of a scan are left out. All 0 when the page shows nothing else. options may be NULL. */
LP_API lp_status lp_page_content_box(const lp_page* page, const lp_content_box_options* options, double out[4]);

/* Scans fitted to their content: on a scanned page, the box of what is printed or written on it, leaving out the
   scanner's borders and whatever else touches the page's edge, punch holes, and the shadow of the spine (the paper
   is evened out first); other pages as lp_page_content_box finds them. For the view to show as a crop
   (lp_view_set_crops); the file does not change. */
typedef struct lp_scan_crop_options {
    uint32_t size;
    double resolution;  /* pixels per page unit looked at; default 1.5; at most 4096 pixels a side            */
    double min_size;    /* page units: rows and columns with less ink count as margin; default 2           */
    double margin;      /* page units added around the content, within the crop box; default 12           */
    lp_cancel* cancel;  /* optional                                                                     */
} lp_scan_crop_options;

LP_API void lp_scan_crop_options_init(lp_scan_crop_options* options);
/* x0, y0, x1, y1 in page units; the whole crop box when the page shows nothing. options may be NULL. */
LP_API lp_status lp_page_scan_crop(const lp_page* page, const lp_scan_crop_options* options, double out[4]);
/* Uniform margins for the pages of a book: crops for 'count' pages from 'first' (4 doubles each into out), all of
   the same size, the largest content plus the margins, each placed around its page's content with the tops
   lined up, and kept within its crop box. Pages that show nothing get their whole crop box. */
LP_API lp_status lp_document_scan_crops(lp_document* doc, int first, int count, const lp_scan_crop_options* options,
                                        double* out);

/* ---- visual diff ------------------------------------------------------------------------------------ */

/* Two pages compared as drawn: both rendered at the same scale without their rotation, crop boxes aligned at
   the top left, and the pixels that differ grouped into regions. The pages may come from different documents,
   for example two revisions (lp_document_open_revision). */
typedef struct lp_diff lp_diff;

typedef struct lp_diff_options {
    uint32_t size;
    double resolution;  /* pixels per page unit compared; default 2 (144 dpi); at most 8192 pixels a side   */
    int threshold;      /* 1-255: a pixel differs when a channel differs by more; default 32                */
    int antialias;      /* nonzero (default): a pixel matching one within a pixel of it in the other page is */
                        /* not a difference (edges moved by less than a pixel, smoothing)                    */
    double merge;       /* page units: differences about this close form one region; default 6              */
    int min_pixels;     /* regions with fewer differing pixels are left out (specks); default 3             */
    double max_shift;   /* page units: the second page may be moved by up to this, as a whole, to line it up */
                        /* with the first (content shifted between versions); default 0                     */
    lp_cancel* cancel;  /* optional                                                                         */
} lp_diff_options;

LP_API void lp_diff_options_init(lp_diff_options* options);

enum {
    LP_DIFF_SAME = 0,
    LP_DIFF_REMOVED = 1, /* darker in the first page: drawn there, gone from the second                       */
    LP_DIFF_ADDED = 2,   /* darker in the second page                                                         */
    LP_DIFF_CHANGED = 3  /* a colour changed, or a region with both                                           */
};

typedef struct lp_diff_info {
    uint32_t size;
    int width, height;  /* the mask, in pixels: both pages' extent, rows top to bottom                      */
    double resolution;  /* pixels per page unit                                                             */
    double x0, y1;      /* the first page's crop box corner the mask starts at (left, top), page units      */
    double dx, dy;      /* page units the second page was moved by to line it up (see max_shift)           */
    int64_t pixels;     /* pixels that differ                                                               */
    int regions;        /* lp_diff_count                                                                    */
} lp_diff_info;

typedef struct lp_diff_region {
    uint32_t size;
    double x0, y0, x1, y1; /* in the first page's units                                                     */
    int kind;              /* LP_DIFF_REMOVED, ADDED or CHANGED                                             */
    int pixels;            /* pixels that differ in it                                                      */
} lp_diff_region;

/* options may be NULL. out is closed with lp_diff_close. */
LP_API lp_status lp_page_diff(const lp_page* a, const lp_page* b, const lp_diff_options* options, lp_diff** out);
LP_API void lp_diff_close(lp_diff* diff);
LP_API void lp_diff_info_init(lp_diff_info* info);
LP_API lp_status lp_diff_get_info(const lp_diff* diff, lp_diff_info* out);
/* The regions, largest first. */
LP_API int lp_diff_count(const lp_diff* diff);
LP_API void lp_diff_region_init(lp_diff_region* region);
LP_API lp_status lp_diff_get(const lp_diff* diff, int index, lp_diff_region* out);
/* One byte per pixel, LP_DIFF_SAME, REMOVED, ADDED or CHANGED, into width x height bytes with rows 'stride'
   bytes apart. Specks left out of the regions are LP_DIFF_SAME. */
LP_API lp_status lp_diff_mask(const lp_diff* diff, uint8_t* out, size_t stride);

/* ---- text ------------------------------------------------------------------------------------------- */

typedef struct lp_text lp_text;

/* bottom-left, bottom-right, top-right, top-left of the text (rotated with it), in page units */
typedef struct lp_quad {
    double x0, y0, x1, y1, x2, y2, x3, y3;
} lp_quad;

enum {
    LP_CHAR_INVISIBLE = 1, /* not painted (render mode 3, an OCR layer for example)                         */
    LP_CHAR_SYNTHETIC = 2  /* a space or line break between words, lines and blocks that the page lacks     */
};

typedef struct lp_text_char {
    uint32_t size;
    uint32_t code_point;
    lp_quad quad;          /* a point for line breaks                                                    */
    double font_size;      /* in page units                                                              */
    int line;
    int block;             /* the block (lp_text_get_block) it belongs to; -1 for a break between blocks  */
    uint32_t flags;        /* LP_CHAR_*                                                                  */
    int font;              /* index for lp_text_font; 0 when unknown                                     */
    int mcid;              /* marked-content id in the page's content (lp_struct_item), -1 when none     */
} lp_text_char;

/* The page's text in reading order: lines joined by "\n", blocks separated by an empty line. The text
   lives on after the page is closed, and keeps the document open until it is closed. LP_ERR_UNSUPPORTED
   when the page was loaded with text = 0. Right-to-left text (Arabic, Hebrew) is in logical order, the
   order it is read and typed in, whatever order the page draws it in; presentation forms are replaced by
   the letters they show. On pages that are mostly right-to-left, columns are read from the right. */
LP_API lp_status lp_page_text(lp_page* page, lp_text** out);
LP_API void lp_text_close(lp_text* text);
/* Characters (code points), synthetic ones included: indices below run over 0 .. count - 1. */
LP_API int lp_text_count(const lp_text* text);
LP_API void lp_text_char_init(lp_text_char* ch);
LP_API lp_status lp_text_get_char(const lp_text* text, int index, lp_text_char* out);
/* The next run of characters with marked-content id mcid at or after start, in *first and *count. Returns 0
   when there is none. */
LP_API int lp_text_find_mcid(const lp_text* text, int mcid, int start, int* first, int* count);
/* UTF-8 of count characters from index, NUL-terminated in buf when cap > 0 (cut at a character boundary).
   Returns the bytes the whole range needs, without the NUL. */
LP_API size_t lp_text_utf8(const lp_text* text, int index, int count, char* buf, size_t cap);

enum { LP_FONT_BOLD = 1, LP_FONT_ITALIC = 2, LP_FONT_MONO = 4, LP_FONT_SERIF = 8 };
/* The name of a font of the page ("" when unknown) and its LP_FONT_* style in *style (may be NULL). The
   name lives as long as the text. NULL when font is out of range. */
LP_API const char* lp_text_font(const lp_text* text, int font, uint32_t* style);

/* Blocks: the page text as typed units in reading order; in tagged documents their kinds come from the
   structure tree. Character ranges are stable references: for the same file and library version, (page,
   first, count) names the same text, to cite or highlight it. */
typedef enum lp_block_kind {
    LP_BLOCK_PARAGRAPH = 0,
    LP_BLOCK_HEADING,
    LP_BLOCK_LIST_ITEM,
    LP_BLOCK_CAPTION,       /* "Figure 3 …", "Table 2 …"                                               */
    LP_BLOCK_HEADER,        /* running header at the top of the page                                    */
    LP_BLOCK_FOOTER,        /* running footer, page number                                              */
    LP_BLOCK_TABLE_CELL     /* a cell's text; a cell may have several blocks (wrapped lines)            */
} lp_block_kind;

typedef struct lp_text_block {
    uint32_t size;
    lp_block_kind kind;
    int level;              /* headings: 1 (largest) to 6                                               */
    int first, count;       /* characters                                                               */
    double x0, y0, x1, y1;  /* page units                                                               */
    double font_size;       /* the most common in the block                                             */
    int bold, italic;       /* most of its characters                                                   */
    int table, row, col;    /* table cells: the page's table, row and column from 0; -1 otherwise       */
    int element;            /* tagged documents: the structure element (lp_structure_get), -1 when none */
    int rtl;                /* most of its lines run right to left (Arabic, Hebrew)                      */
} lp_text_block;

LP_API int lp_text_block_count(const lp_text* text);
LP_API void lp_text_block_init(lp_text_block* block);
LP_API lp_status lp_text_get_block(const lp_text* text, int index, lp_text_block* out);
/* A range as plain text: lines joined with spaces, words broken at a line end joined. Like lp_text_utf8. */
LP_API size_t lp_text_plain(const lp_text* text, int index, int count, char* buf, size_t cap);

enum { LP_MARKDOWN_HEADERS_FOOTERS = 1 };
/* The page as Markdown (headings, lists, bold and italic). Like lp_text_utf8. */
LP_API size_t lp_text_markdown(const lp_text* text, uint32_t flags, char* buf, size_t cap);
/* The page as JSON: {"page", "width", "height", "rotate", "body_font_size", "blocks": [{"kind", "level",
   "first", "count", "bbox", "font_size", "bold", "italic", "rtl", "text"}]}. Like lp_text_utf8. */
LP_API size_t lp_text_json(const lp_text* text, char* buf, size_t cap);
/* The character at page point (x, y), else the nearest within tolerance page units; -1 when none. */
LP_API int lp_text_hit(const lp_text* text, double x, double y, double tolerance);
/* The word around index: its first character and length (0 when index is not in a word). */
LP_API int lp_text_word(const lp_text* text, int index, int* first);
/* Quads covering characters [index, index + count), one per line, or one per piece of a line where
   right-to-left and left-to-right text mix. Returns how many there are; writes up to cap of them. */
LP_API int lp_text_selection(const lp_text* text, int index, int count, lp_quad* quads, int cap);

typedef struct lp_search_options {
    uint32_t size;
    int match_case;       /* default 0                                                                  */
    int match_diacritics; /* default 0: "e" also finds "é"                                              */
    int whole_word;       /* default 0                                                                  */
} lp_search_options;

LP_API void lp_search_options_init(lp_search_options* options);
/* The first match of query (UTF-8) at or after character start. Spaces match any run of white space, a
   hyphen that breaks a word across lines is skipped, and letter-spaced words ("A N E X O") also match without
   their spaces. Returns 1 and the match, or 0. options may be NULL. */
LP_API int lp_text_find(const lp_text* text, const char* query, const lp_search_options* options, int start,
                        int* match_index, int* match_count);
/* The text around characters [index, index + count) on one line: about context characters on each side,
   cut at words and marked "…" where cut. *match_offset and *match_length (may be NULL) locate the range in
   it, in bytes. Like lp_text_utf8. */
LP_API size_t lp_text_snippet(const lp_text* text, int index, int count, int context, char* buf, size_t cap,
                              int* match_offset, int* match_length);
/* Called for each match, in page order. Indices are those of lp_page_text for that page. Nonzero stops. */
typedef int (*lp_search_found)(void* user, int page, int match_index, int match_count);
/* Searches pages first .. last (inclusive; last < 0 means the last page). LP_ERR_CANCELLED when cancel
   fired. Thread-safe like lp_page_load: run it on a worker. */
LP_API lp_status lp_document_search(lp_document* doc, const char* query, const lp_search_options* options,
                                    int first, int last, lp_search_found found, void* user, lp_cancel* cancel);
/* Chunks: the text of pages first..last (last < 0: to the end) in pieces for indexing, in reading order. */
enum {
    LP_CHUNK_BLOCKS = 0,     /* one per block (lp_text_get_block); a table is one                          */
    LP_CHUNK_SECTIONS = 1    /* one per section: from a heading to the next, across pages                  */
};
typedef struct lp_chunk_options {
    uint32_t size;
    int mode;                /* LP_CHUNK_*                                                                 */
    int max_chars;           /* 0: no limit. Sections are cut between blocks, longer blocks between words   */
    int markdown;            /* the text as Markdown                                                       */
    int headers_footers;     /* include running headers and footers                                        */
} lp_chunk_options;

typedef struct lp_chunk {
    uint32_t size;
    const char* text;
    const char* headings;    /* the headings it is under, outermost first, joined with " > "               */
    int kind;                /* LP_CHUNK_BLOCKS: the lp_block_kind; LP_CHUNK_SECTIONS: -1                   */
    int level;               /* the heading level of a heading block or of the section's heading; 0 none   */
    int first_page, first_char;  /* where it starts: lp_page_text indices                                  */
    int last_page, end_char;     /* where it ends: one past its last character on last_page                */
    int continued;           /* a later piece of a section or block cut at max_chars; a block's pieces all  */
                             /* refer to the whole block                                                    */
} lp_chunk;

LP_API void lp_chunk_options_init(lp_chunk_options* options);
/* The chunk and its strings are valid during the call only. Nonzero stops. */
typedef int (*lp_chunk_found)(void* user, const lp_chunk* chunk);
LP_API lp_status lp_document_chunks(lp_document* doc, const lp_chunk_options* options, int first, int last,
                                    lp_chunk_found found, void* user, lp_cancel* cancel);

/* Like lp_document_search, with a snippet of each match (lp_text_snippet with context characters); the
   snippet is valid during the call only. */
typedef int (*lp_search_snippet_found)(void* user, int page, int match_index, int match_count, const char* snippet,
                                       int match_offset, int match_length);
LP_API lp_status lp_document_search_snippets(lp_document* doc, const char* query, const lp_search_options* options,
                                             int first, int last, int context, lp_search_snippet_found found,
                                             void* user, lp_cancel* cancel);

/* ---- text lines of images ---------------------------------------------------------------------------- */

/* The lines and words of text a page shows as it is drawn, found from its shapes without recognising them:
   for scanned pages and other images of text. Text darker than a light ground (found by its contrast with the
   paper, so light grey ink as black); lines running across the page as drawn (with the page's rotation),
   slanted by at most about 14 degrees. Deterministic. */
typedef struct lp_lines lp_lines;

typedef struct lp_lines_options {
    uint32_t size;
    double x0, y0, x1, y1; /* the region looked at, page units; all 0 (default) for the whole crop box      */
    double resolution;     /* pixels per page unit looked at; default 2 (144 dpi); at most 4096 pixels a side*/
    lp_cancel* cancel;     /* optional                                                                      */
} lp_lines_options;

typedef struct lp_line {
    uint32_t size;
    lp_quad quad;            /* the line's ink, its bottom along the lowest descender, turned with the line */
    double x0, y0, x1, y1;   /* the box of its ink                                                          */
    double bx0, by0, bx1, by1; /* the baseline, from where the line starts to where it ends               */
    double x_height;         /* above the baseline                                                          */
    int first_word, words;   /* lp_lines_get_word                                                           */
} lp_line;

typedef struct lp_line_word {
    uint32_t size;
    lp_quad quad;
    double x0, y0, x1, y1;
    int line;
} lp_line_word;

LP_API void lp_lines_options_init(lp_lines_options* options);
/* Coordinates in page units. options may be NULL. out is closed with lp_lines_close. */
LP_API lp_status lp_page_lines(const lp_page* page, const lp_lines_options* options, lp_lines** out);
/* The same for grey pixels (0 black, 255 white), width x height, rows 'stride' bytes apart, top to bottom:
   coordinates in pixels from the top left, y down, the quads' bottom edge the larger y. */
LP_API lp_status lp_grey_lines(const uint8_t* grey, int width, int height, size_t stride, lp_lines** out);
LP_API void lp_lines_close(lp_lines* lines);
/* Lines top to bottom, then left to right; words line by line, left to right. */
LP_API int lp_lines_count(const lp_lines* lines);
LP_API int lp_lines_word_count(const lp_lines* lines);
LP_API void lp_line_init(lp_line* line);
LP_API void lp_line_word_init(lp_line_word* word);
LP_API lp_status lp_lines_get(const lp_lines* lines, int index, lp_line* out);
LP_API lp_status lp_lines_get_word(const lp_lines* lines, int index, lp_line_word* out);

/* ---- navigation ------------------------------------------------------------------------------------- */

typedef enum lp_fit {
    LP_FIT_NONE = 0, /* no view given: show the page                                                       */
    LP_FIT_XYZ,      /* left, top, zoom                                                                     */
    LP_FIT_PAGE,     /* the whole page                                                                      */
    LP_FIT_H,        /* the page width, top at 'top'                                                        */
    LP_FIT_V,        /* the page height, left at 'left'                                                     */
    LP_FIT_RECT,     /* the rectangle left, bottom, right, top                                              */
    LP_FIT_BOX,      /* the bounding box of the page content                                                */
    LP_FIT_BOX_H,
    LP_FIT_BOX_V
} lp_fit;

typedef enum lp_action_kind {
    LP_ACTION_NONE = 0,
    LP_ACTION_GOTO,       /* a page of this document                                                       */
    LP_ACTION_URI,        /* uri                                                                            */
    LP_ACTION_REMOTE,     /* a page (page, or the named destination 'name') of another document, 'file'     */
    LP_ACTION_LAUNCH,     /* open 'file'                                                                    */
    LP_ACTION_NAMED,      /* 'name': NextPage, PrevPage, FirstPage, LastPage, …                             */
    LP_ACTION_JAVASCRIPT, /* a script; not run by the engine                                                */
    LP_ACTION_OTHER       /* 'name' is the action type                                                     */
} lp_action_kind;

/* Strings belong to the object the action came from and live as long as it; NULL when absent. */
typedef struct lp_action {
    uint32_t size;
    lp_action_kind kind;
    int page;       /* 0-based; -1 when unknown                                                           */
    lp_fit fit;
    double left, top, right, bottom, zoom; /* page units; NaN when the view leaves them unchanged          */
    const char* uri;
    const char* file;
    const char* name;
    int new_window;
} lp_action;

LP_API void lp_action_init(lp_action* action);

/* The outline (bookmarks), in pre-order. Empty when the document has none. */
typedef struct lp_outline lp_outline;

typedef struct lp_outline_item {
    uint32_t size;
    const char* title;  /* lives as long as the outline                                                    */
    int depth;          /* 0 at the top level                                                              */
    int parent;         /* index of the parent item, -1 at the top level                                   */
    int next;           /* index of the next sibling, -1 for the last                                      */
    int child_count;    /* children follow their parent directly                                           */
    int open;           /* shown expanded by default                                                       */
    int bold, italic;
    float color[3];     /* RGB, 0..1                                                                       */
} lp_outline_item;

LP_API lp_status lp_document_outline(lp_document* doc, lp_outline** out);
LP_API void lp_outline_close(lp_outline* outline);
LP_API int lp_outline_count(const lp_outline* outline);
LP_API void lp_outline_item_init(lp_outline_item* item);
LP_API lp_status lp_outline_get(const lp_outline* outline, int index, lp_outline_item* out);
LP_API lp_status lp_outline_action(const lp_outline* outline, int index, lp_action* out);

/* Outline editing. Items are addressed by their index in lp_document_outline as it is before the edit; read the
   outline again after each edit. Each edit is one undo step; it needs the permission to modify the document or
   to assemble it. */
typedef struct lp_outline_edit {
    uint32_t size;
    const char* title;   /* UTF-8; required when adding                                                    */
    int page;            /* the page it goes to; -1: none when adding, unchanged when setting               */
    double top;          /* with has_top, the page height shown at the top of the window, page units        */
    int has_top;         /* 0: the whole page fits the window                                               */
    int open;            /* its children shown by default                                                   */
    int bold, italic;
    float color[3];      /* RGB 0..1, default black                                                         */
} lp_outline_edit;

LP_API void lp_outline_edit_init(lp_outline_edit* edit);
/* Adds an item under 'parent' (-1: the top level) before its child 'before' (-1: after the last); the new item's
   index is written to 'index' (may be NULL). */
LP_API lp_status lp_document_add_outline_item(lp_document* doc, int parent, int before, const lp_outline_edit* edit,
                                              int* index);
/* Sets an item's title (NULL: unchanged), style, open state and, when edit->page >= 0, where it goes. */
LP_API lp_status lp_document_set_outline_item(lp_document* doc, int index, const lp_outline_edit* edit);
/* Moves an item, with its children, under 'parent' (-1: the top level) before its child 'before' (-1: last).
   LP_ERR_ARGUMENT when 'parent' is the item or one of its descendants. */
LP_API lp_status lp_document_move_outline_item(lp_document* doc, int index, int parent, int before);
/* Deletes an item with its children. */
LP_API lp_status lp_document_delete_outline_item(lp_document* doc, int index);

/* The link annotations of a page, in drawing order. */
typedef struct lp_links lp_links;

typedef struct lp_link {
    uint32_t size;
    double x0, y0, x1, y1; /* the active rectangle, page units                                            */
    int quad_count;        /* quadrilaterals that refine the area, from lp_link_quads                      */
} lp_link;

LP_API lp_status lp_page_links(const lp_page* page, lp_links** out);
LP_API void lp_links_close(lp_links* links);
LP_API int lp_links_count(const lp_links* links);
LP_API void lp_link_init(lp_link* link);
LP_API lp_status lp_links_get(const lp_links* links, int index, lp_link* out);
LP_API lp_status lp_links_action(const lp_links* links, int index, lp_action* out);
/* Copies up to cap quadrilaterals of a link; returns how many it has. */
LP_API int lp_links_quads(const lp_links* links, int index, lp_quad* quads, int cap);
/* The topmost link containing the point (page units), or -1. */
LP_API int lp_links_hit(const lp_links* links, double x, double y);

/* Resolves a named destination: LP_ACTION_GOTO with its page and view. LP_ERR_ARGUMENT when not found. */
LP_API lp_status lp_document_find_dest(lp_document* doc, const char* name, lp_action* out);

/* The label of a page ("iv", "A-3", …) into buf, NUL-terminated and truncated to cap. Returns the bytes
   the label needs without the NUL; 0 when the document defines no label for the page. */
LP_API size_t lp_document_page_label(lp_document* doc, int index, char* buf, size_t cap);
/* The first page whose label is 'label', or -1. */
LP_API int lp_document_page_from_label(lp_document* doc, const char* label);

/* ---- layers (optional content) ---------------------------------------------------------------------- */

/* The document's layers with a visibility state of their own, initially that of LP_INTENT_VIEW. Pass
   it in lp_render_params to render with that state; the pages need not be loaded again. A layers object
   may be changed while pages render with it: each render uses the state it finds when it starts. */
LP_API lp_status lp_document_layers(lp_document* doc, lp_layers** out);
LP_API void lp_layers_close(lp_layers* layers);
LP_API int lp_layers_count(const lp_layers* layers);

typedef struct lp_layer {
    uint32_t size;
    const char* name;  /* lives as long as the layers object                                             */
    int visible;       /* in this object's current state                                                 */
    int locked;        /* the document asks viewers not to let the user change it                        */
} lp_layer;

LP_API void lp_layer_init(lp_layer* layer);
LP_API lp_status lp_layers_get(const lp_layers* layers, int index, lp_layer* out);
/* Turning a layer on turns off the others of its radio-button groups. */
LP_API lp_status lp_layers_set_visible(lp_layers* layers, int index, int visible);

/* The layer panel as the document presents it: layers and labels, nested. */
typedef struct lp_layer_row {
    uint32_t size;
    int layer;         /* layer index, or -1 for a label                                                 */
    const char* label; /* for a label; NULL for a layer                                                  */
    int depth;
} lp_layer_row;

LP_API void lp_layer_row_init(lp_layer_row* row);
LP_API int lp_layers_row_count(const lp_layers* layers);
LP_API lp_status lp_layers_get_row(const lp_layers* layers, int row, lp_layer_row* out);

/* Alternate configurations the document defines (e.g. "Print", "Night"). */
LP_API int lp_layers_config_count(const lp_layers* layers);
LP_API const char* lp_layers_config_name(const lp_layers* layers, int config);
/* Sets the state to a configuration, with its automatic states for the object's intent; -1: the default one. */
LP_API lp_status lp_layers_apply_config(lp_layers* layers, int config);
/* Sets the object's intent (lp_intent; initially LP_INTENT_VIEW) and the state to the default configuration
   with the automatic states for the intent's event. Layers may be changed afterwards as before. */
LP_API lp_status lp_layers_apply_intent(lp_layers* layers, int intent);

/* ---- annotations and attachments ------------------------------------------------------------------- */

/* Every annotation of a page as data, in drawing order. Strings live as long as the annots object; empty
   strings are "" (never NULL). */
typedef struct lp_annots lp_annots;

enum {
    LP_ANNOT_HIDDEN = 2,    /* annotation flags (/F) of interest to a reader                             */
    LP_ANNOT_PRINT = 4,
    LP_ANNOT_NO_VIEW = 32,
    LP_ANNOT_READ_ONLY = 64,
    LP_ANNOT_LOCKED = 128
};

typedef struct lp_annot {
    uint32_t size;
    const char* type;      /* "Text", "Highlight", "Underline", "StrikeOut", "FreeText", "Ink", "Popup",  */
                           /* "FileAttachment", "Link", "Widget", …                                       */
    double x0, y0, x1, y1; /* page units                                                                  */
    const char* contents;  /* the comment text                                                            */
    const char* author;
    const char* subject;
    const char* name;      /* unique name within the page (/NM)                                           */
    const char* modified;  /* dates as written: "D:20240131120000+01'00'"                                 */
    const char* created;
    const char* state;     /* a review state set by a reply: "Accepted", "Rejected", "Completed", …       */
    const char* state_model; /* "Review" or "Marked"                                                     */
    int in_reply_to;       /* index of the annotation this one replies to; -1 when none                   */
    int reply_is_group;    /* grouped with in_reply_to rather than replying to it                         */
    int popup;             /* index of its popup annotation; -1 when none                                 */
    int parent;            /* for a popup: index of the annotation it shows; -1 otherwise                 */
    uint32_t flags;        /* LP_ANNOT_*                                                                  */
    int has_color;
    float color[3];        /* RGB, 0..1                                                                   */
    float opacity;
    int quad_count;        /* text markup quadrilaterals, from lp_annots_quads                            */
    int has_file;          /* a file attachment: file_name, file_size and lp_annots_file                  */
    const char* file_name;
    int64_t file_size;     /* as declared; -1 when not given                                              */
} lp_annot;

LP_API lp_status lp_page_annots(const lp_page* page, lp_annots** out);
LP_API void lp_annots_close(lp_annots* annots);
LP_API int lp_annots_count(const lp_annots* annots);
LP_API void lp_annot_init(lp_annot* annot);
LP_API lp_status lp_annots_get(const lp_annots* annots, int index, lp_annot* out);
LP_API int lp_annots_quads(const lp_annots* annots, int index, lp_quad* quads, int cap);
/* The attached file's contents: copies up to cap bytes and returns the full size; -1 when there is no file
   or it cannot be read. */
LP_API int64_t lp_annots_file(const lp_annots* annots, int index, void* buf, size_t cap);
/* The name of the layer (optional content) the annotation is in; "" when none. Lives as long as annots. */
LP_API const char* lp_annots_layer(const lp_annots* annots, int index);
/* The LP_MARKUP_* kind lp_document_set_markup takes for the annotation (LP_MARKUP_TAPE for tape, LP_MARKUP_REPLACE
   for a caret with struck-out text grouped with it); 0 for annotations that are not markup of those kinds. */
LP_API int lp_annots_markup_kind(const lp_annots* annots, int index);

/* ---- Editing. Edits are kept in memory until saved; pages show them once loaded again (see
   lp_document_page_generation). Annotations are addressed by their /NM (lp_annot.name), which an edit
   creates and a save keeps. A document repaired on opening takes edits but only lp_document_save_copy saves them. An encrypted document is
   saved encrypted, with its password and permissions; opened without the owner password it takes only the
   edits its permissions allow: annotations with "modify annotations", field values with that or "fill in
   forms" (LP_ERR_READ_ONLY otherwise). */
enum { LP_INK_NORMAL = 0, LP_INK_MULTIPLY = 1 };  /* blend: a pen, or a highlighter */
enum { LP_ANNOT_ID_MAX = 64 };                    /* bytes an id needs, with its terminating zero */

typedef struct lp_ink_style {
    uint32_t size;
    float color[3];  /* RGB, 0..1                                                                      */
    float width;     /* page units                                                                     */
    float opacity;   /* 0..1                                                                           */
    int blend;       /* LP_INK_NORMAL or LP_INK_MULTIPLY                                               */
} lp_ink_style;

typedef struct lp_ink_stroke {
    const float* points; /* x, y pairs in page units (the space of lp_annot's rectangle)                */
    const float* widths; /* one width per point (pen pressure), or NULL for the style's width           */
    int count;           /* points                                                                     */
} lp_ink_stroke;

LP_API void lp_ink_style_init(lp_ink_style* style);
/* Adds an ink annotation to a page; its id is written to 'id' (cap bytes, LP_ANNOT_ID_MAX suffice). */
LP_API lp_status lp_document_add_ink(lp_document* doc, int page, const lp_ink_stroke* strokes, int stroke_count,
                                     const lp_ink_style* style, char* id, size_t cap);
/* Draws an ink annotation again with another style (pressure kept, relative to the width). */
LP_API lp_status lp_document_set_ink_style(lp_document* doc, int page, const char* id, const lp_ink_style* style);
/* Removes an annotation, with its popup, from a page. */
LP_API lp_status lp_document_delete_annot(lp_document* doc, int page, const char* id);

/* Lasso selection. polygon: 'points' x, y pairs in page units, closed. An annotation is in when at least
   'fraction' (0 < fraction <= 1; 0 or less: one half) of its points lie inside: an ink's stroke points, a line's
   ends, a polygon's vertices, otherwise its rectangle's corners, edge middles and centre. Popups are left out.
   Writes the first cap indices (lp_annots order) to out; returns how many are in. */
LP_API int lp_annots_lasso(const lp_annots* annots, const double* polygon, int points, double fraction, int* out,
                           int cap);
/* Text inside the polygon: the characters whose centres lie inside, as runs of start, count pairs (two ints a
   run, lp_text indices). Writes the first cap runs; returns how many there are. */
LP_API int lp_text_lasso(const lp_text* text, const double* polygon, int points, int* runs, int cap);

/* Moves, resizes or turns annotations by matrix m (page units to page units), one step for all of them. Ink is
   drawn again from its moved points, its width scaled by the square root of the matrix's area scale; other kinds
   keep their appearance, carried along by the matrix, and their geometry (/Rect, /QuadPoints, /L, /Vertices,
   /CL) is moved with it. */
LP_API lp_status lp_document_transform_annots(lp_document* doc, int page, const char* const* ids, int count,
                                              const double m[6]);

/* What lp_document_restyle_annots changes. */
enum { LP_RESTYLE_COLOR = 1, LP_RESTYLE_WIDTH = 2, LP_RESTYLE_OPACITY = 4 };
typedef struct lp_restyle {
    uint32_t size;
    uint32_t what;           /* LP_RESTYLE_* bits                                                            */
    float color[3];          /* RGB 0..1                                                                     */
    float width;             /* page units, > 0; pen pressure kept, relative to it                           */
    float opacity;           /* 0..1                                                                         */
} lp_restyle;

LP_API void lp_restyle_init(lp_restyle* restyle);
/* Recolours, changes the width or the opacity of ink annotations, one step for all of them; anything else among
   ids: LP_ERR_UNSUPPORTED and nothing changes. */
LP_API lp_status lp_document_restyle_annots(lp_document* doc, int page, const char* const* ids, int count,
                                            const lp_restyle* restyle);

/* Erasers. path: 'points' x, y pairs in page units, the eraser's track (one point for a tap). By stroke: the ink
   strokes the track touches go, whole; by area: the parts of strokes within 'radius' of the track go, splitting
   strokes. An ink annotation left without strokes is removed. One step for the whole track. */
enum { LP_ERASE_STROKE = 0, LP_ERASE_AREA = 1 };
enum {
    LP_ERASE_HIGHLIGHTERS = 1, /* only highlighter ink (multiplied over the page)                                */
    LP_ERASE_ANNOTS = 2        /* by stroke: also other annotations the track crosses (not form fields, links)    */
};
typedef struct lp_eraser {
    uint32_t size;
    int mode;                  /* LP_ERASE_STROKE or LP_ERASE_AREA                                              */
    double radius;             /* page units; default 4                                                         */
    uint32_t flags;            /* LP_ERASE_* bits                                                               */
} lp_eraser;

LP_API void lp_eraser_init(lp_eraser* eraser);
/* changed (optional): how many annotations were changed or removed; 0 makes no step. */
LP_API lp_status lp_document_erase(lp_document* doc, int page, const float* path, int points, const lp_eraser* eraser,
                                   int* changed);
/* Scribble-to-erase: 1 when a stroke looks like a scribble (drawn back and forth over something), so the app can
   erase what it covers (lp_document_erase by stroke along it, with LP_ERASE_ANNOTS) instead of adding it. */
LP_API int lp_stroke_is_scribble(const float* points, int count);

/* Markup annotations other than ink, with their appearances. */
enum {
    LP_MARKUP_HIGHLIGHT = 1, /* text markup: quads                                                         */
    LP_MARKUP_UNDERLINE = 2,
    LP_MARKUP_STRIKEOUT = 3,
    LP_MARKUP_SQUIGGLY = 4,
    LP_MARKUP_NOTE = 5,      /* a sticky note: points holds its icon's top-left corner                        */
    LP_MARKUP_FREE_TEXT = 6, /* text shown on the page: rectangle, text, font_size                           */
    LP_MARKUP_LINE = 7,      /* points: its two ends                                                         */
    LP_MARKUP_SQUARE = 8,    /* rectangle                                                                    */
    LP_MARKUP_CIRCLE = 9,    /* rectangle: the ellipse inscribed in it                                       */
    LP_MARKUP_POLYGON = 10,  /* points: the vertices (3 or more)                                             */
    LP_MARKUP_POLYLINE = 11, /* points: the vertices (2 or more)                                             */
    LP_MARKUP_STAMP = 12,    /* rectangle and text                                                           */
    LP_MARKUP_CARET = 13,    /* text inserted: a caret after the last of quads; text: what to insert          */
    LP_MARKUP_REPLACE = 14,  /* text replaced: quads struck out and a caret after them, grouped (one          */
                             /* annotation for lp_document_delete_annot); text: the replacement               */
    LP_MARKUP_TAPE = 15      /* tape: an opaque strip of colour over the rectangle, hiding what is under it;   */
                             /* lp_document_set_annot_hidden lifts and lays it again                          */
};
/* Free text intents (lp_markup.intent). A callout's line: points holds its tip (where line_start is drawn) and
   optionally a knee; it meets the text box in the middle of the side facing the point before. */
enum { LP_FREE_TEXT_BOX = 0, LP_FREE_TEXT_TYPEWRITER = 1, LP_FREE_TEXT_CALLOUT = 2 };
enum { LP_ALIGN_LEFT = 0, LP_ALIGN_CENTER = 1, LP_ALIGN_RIGHT = 2 };
enum { LP_LINE_END_NONE = 0, LP_LINE_END_OPEN_ARROW, LP_LINE_END_CLOSED_ARROW, LP_LINE_END_CIRCLE, LP_LINE_END_SQUARE };

typedef struct lp_markup {
    uint32_t size;
    int kind;                /* LP_MARKUP_*                                                                  */
    const lp_quad* quads;    /* text markup: the text's quads, as lp_text_quads gives them                  */
    int quad_count;
    const float* points;     /* x, y pairs in page units                                                     */
    int point_count;
    double x0, y0, x1, y1;   /* the rectangle, page units                                                    */
    float color[3];          /* RGB 0..1: the mark, the line or border, the text                             */
    float opacity;           /* 0..1                                                                         */
    float width;             /* lines and borders, page units (0: no border on free text and stamps)         */
    int has_fill;            /* shapes, closed line endings, free text: filled with fill                     */
    float fill[3];
    int line_start, line_end; /* LP_LINE_END_*, lines and polylines                                          */
    float font_size;         /* free text                                                                    */
    const char* text;        /* free text, stamp: the text shown (UTF-8; drawn in Helvetica, characters      */
                             /* outside Windows-1252 as '?'); caret, replace: the text to put in (its comment) */
    const char* contents;    /* the comment (UTF-8), or NULL                                                 */
    const char* author;      /* or NULL                                                                      */
    int intent;              /* free text: LP_FREE_TEXT_*                                                     */
    int align;               /* free text: LP_ALIGN_*                                                         */
} lp_markup;

/* Defaults for a kind: its usual colour (yellow highlight and notes, red lines and shapes, black free text, blue
   carets, grey-blue tape), opacity 1, width 1, no fill, no line endings, font size 12, stamp text "Approved", a left-aligned text
   box. A markup whose size ends before intent (an older caller) is taken as a left-aligned text box. */
LP_API void lp_markup_init(lp_markup* markup, int kind);
/* Stamps. A stamp shows its text's first line as large as its rectangle allows and a second line, if any (who,
   when), smaller under it; its /Name is the first line without spaces, so "Not Approved" makes the standard
   /NotApproved. lp_standard_stamp gives the standard names (ISO 32000-2) in order, NULL after the last.
   lp_markup_init_stamp initialises a stamp markup for a standard name (or its label, "Not Approved"): its label
   and usual colour (green, red or blue), returning 1; for any other name the stamp shows that text, returning
   0. The text pointer is the library's or 'name': keep 'name' alive while the markup is used. */
LP_API const char* lp_standard_stamp(int index);
LP_API int lp_markup_init_stamp(lp_markup* markup, const char* name);

/* Shapes from ink: hand-drawn strokes recognised as a line, an arrow, a rectangle, an ellipse, a polygon or a
   polyline by geometric fitting (for example when the pen is held still at the end of a stroke), to be stored
   as the markup lp_shape_markup gives. */
enum {
    LP_SHAPE_NONE = 0,
    LP_SHAPE_LINE = 1,
    LP_SHAPE_ARROW = 2,      /* a line with a head drawn at one end (or both)                                    */
    LP_SHAPE_RECTANGLE = 3,  /* points: its 4 corners                                                            */
    LP_SHAPE_ELLIPSE = 4,    /* points: 32 around it                                                             */
    LP_SHAPE_POLYGON = 5,    /* closed, 3 to 8 corners                                                           */
    LP_SHAPE_POLYLINE = 6    /* open, 3 to 8 vertices                                                            */
};

typedef struct lp_shape {
    uint32_t size;
    int kind;                /* LP_SHAPE_*                                                                       */
    float points[64];        /* x, y pairs, page units: line ends (tail first), corners, vertices                */
    int point_count;
    double x0, y0, x1, y1;   /* a level rectangle or ellipse: its box; otherwise the points' box                */
    int level;               /* a rectangle or ellipse with its sides along the page's axes (within 10 degrees) */
    int arrow_start, arrow_end;
    double error;            /* mean distance of the ink from the shape, as a fraction of its size              */
} lp_shape;

LP_API void lp_shape_init(lp_shape* shape);
/* tolerance: how far the ink may stray, as a fraction of the shape's size; 0: 0.06. kind LP_SHAPE_NONE when
   nothing fits (keep the ink). */
LP_API lp_status lp_fit_shape(const lp_ink_stroke* strokes, int count, double tolerance, lp_shape* out);
/* The markup that stores the shape (after lp_markup_init's defaults for its kind): a Line with an arrow end, a
   Square or Circle when level, otherwise a Polygon or PolyLine. markup->points points into shape. */
LP_API lp_status lp_shape_markup(const lp_shape* shape, lp_markup* markup);

/* Handwritten notes made searchable: the text the app's recogniser read in an ink annotation, stored with it (as
   its comment, /Contents, and each word's place in a private entry), and found by lp_annots_find. */
typedef struct lp_ink_word {
    uint32_t size;
    const char* text;        /* UTF-8; copied when stored                                                    */
    lp_quad quad;            /* where the word lies, page units, as lp_text gives quads                     */
} lp_ink_word;

LP_API void lp_ink_word_init(lp_ink_word* word);
/* Stores the recognised words of an ink annotation, replacing earlier ones; count 0 takes them away. A comment
   the annotation had that did not come from here is kept. One undo step. */
LP_API lp_status lp_document_set_ink_text(lp_document* doc, int page, const char* id, const lp_ink_word* words,
                                          int count);
/* The recognised words of annotation 'index': writes the first cap to out (text valid while annots is open);
   returns how many it has. */
LP_API int lp_annots_ink_words(const lp_annots* annots, int index, lp_ink_word* out, int cap);

typedef struct lp_ink_match {
    uint32_t size;
    int annot;               /* lp_annots index                                                              */
    int first_word, word_count; /* the words it covers (lp_annots_ink_words)                                 */
    lp_quad quad;            /* covering those words                                                          */
} lp_ink_match;

LP_API void lp_ink_match_init(lp_ink_match* match);
/* Matches of query (UTF-8, as lp_text_find matches) in the handwritten notes of the page, in annotation and word
   order: writes the first cap to out; returns how many there are. options may be NULL. */
LP_API int lp_annots_find(const lp_annots* annots, const char* query, const lp_search_options* options,
                          lp_ink_match* out, int cap);

/* Handwriting on a page: regions of ink told apart as handwritten or printed (by how letters sit on a straight
   baseline, how alike their heights are, letters joined into long strokes, ink colour, and ink lying outside any
   printed line), for example the margin notes and signatures on a scan. Handwriting is never cleaned away nor
   reflowed by the engine; this lists it. Drawn without annotations unless the page was loaded with them. */
typedef struct lp_handwriting lp_handwriting;

typedef struct lp_handwriting_options {
    uint32_t size;
    double resolution;       /* pixels per page unit looked at; default 2; at most 4096 pixels a side           */
    lp_cancel* cancel;       /* optional                                                                     */
    int all_pages;           /* 0: only scanned pages are looked at (others have none); 1: every page        */
} lp_handwriting_options;

typedef struct lp_writing_region {
    uint32_t size;
    double x0, y0, x1, y1;   /* page units                                                                   */
    int handwritten;         /* 1: handwritten, 0: printed                                                   */
    float confidence;        /* 0.5-1                                                                        */
} lp_writing_region;

LP_API void lp_handwriting_options_init(lp_handwriting_options* options);
LP_API void lp_writing_region_init(lp_writing_region* region);
/* options may be NULL. out is closed with lp_handwriting_close. */
LP_API lp_status lp_page_handwriting(const lp_page* page, const lp_handwriting_options* options, lp_handwriting** out);
LP_API void lp_handwriting_close(lp_handwriting* regions);
/* Regions top to bottom. */
LP_API int lp_handwriting_count(const lp_handwriting* regions);
LP_API lp_status lp_handwriting_get(const lp_handwriting* regions, int index, lp_writing_region* out);

/* Ink that fits the text: a hand-drawn underline, strike-through or highlight stroke, shaky or crooked, matched to
   the line of text it targets, clipped to whole words and given as a text markup (Underline, StrikeOut, Squiggly
   for a wavy line, Highlight) with quads under the glyphs. A stroke that is not drawn along one line, or that two
   lines could claim about equally, gives kind 0: keep it as ink. Deterministic. */
enum { LP_INK_SNAP_PEN = 0, LP_INK_SNAP_HIGHLIGHTER = 1 };

typedef struct lp_ink_snap_options {
    uint32_t size;
    int tool;                /* LP_INK_SNAP_PEN (underlines and strikes) or LP_INK_SNAP_HIGHLIGHTER (covers)            */
    double width;            /* the pen's width, page units; a pen as wide as half the letters highlights      */
    double max_angle;        /* degrees between the stroke and the line; default 10                             */
    int by_char;             /* clip to characters (text) rather than whole words; default 0                    */
} lp_ink_snap_options;

typedef struct lp_ink_snap {
    uint32_t size;
    int kind;                /* LP_MARKUP_UNDERLINE, _STRIKEOUT, _SQUIGGLY or _HIGHLIGHT; 0: keep the ink       */
    int first, count;        /* lp_snap_ink_text: the characters (lp_text indices); lp_snap_ink_lines: the words */
    lp_quad quads[16];       /* for lp_markup.quads: one per line, or per piece of a line mixing directions     */
    int quad_count;
    double margin;           /* how clearly the line won over the next reading, 0..1                            */
} lp_ink_snap;

LP_API void lp_ink_snap_options_init(lp_ink_snap_options* options);
LP_API void lp_ink_snap_init(lp_ink_snap* snap);
/* A stroke ('points' x, y pairs in page units) against the page's text. options may be NULL. */
LP_API lp_status lp_snap_ink_text(const lp_text* text, const float* points, int count,
                                  const lp_ink_snap_options* options, lp_ink_snap* out);
/* The same against the lines of an image of text (lp_page_lines; scans without a text layer): the quads run from
   the lowest descender to the tallest letter of the words covered. */
LP_API lp_status lp_snap_ink_lines(const lp_lines* lines, const float* points, int count,
                                   const lp_ink_snap_options* options, lp_ink_snap* out);
/* Replaces ink annotation ink_id with the markup of snap (the ink's colour and opacity; a highlight multiplied
   over the page), in its place among the page's annotations; the ink is kept inside it so the snap can be undone.
   The markup's id is written to 'id'. One undo step. */
LP_API lp_status lp_document_snap_ink(lp_document* doc, int page, const char* ink_id, const lp_ink_snap* snap,
                                      char* id, size_t cap);
/* Turns a markup made by lp_document_snap_ink back into the ink it came from, whose id (the one it had) is
   written to ink_id. LP_ERR_ARGUMENT when the markup did not come from ink. One undo step. */
LP_API lp_status lp_document_unsnap_ink(lp_document* doc, int page, const char* id, char* ink_id, size_t cap);
/* 1 when annotation 'index' is a markup made from ink by lp_document_snap_ink. */
LP_API int lp_annots_snapped(const lp_annots* annots, int index);

/* Images and stickers: a stamp annotation showing an image over its rectangle (stretched to it). The image is
   RGBA pixels (straight alpha; transparent pixels show the page: stickers) or a JPEG file's bytes, kept as they
   are. */
typedef struct lp_image_stamp {
    uint32_t size;
    double x0, y0, x1, y1;   /* where it shows, page units                                                   */
    const uint8_t* rgba;     /* width x height pixels, R G B A bytes, rows 'stride' bytes apart; or NULL      */
    int width, height;       /* 1 to 16384                                                                   */
    size_t stride;
    const void* jpeg;        /* or a JPEG file (grey, RGB or CMYK), at most 64 MiB; used when not NULL        */
    size_t jpeg_size;
    float opacity;           /* 0..1, default 1                                                              */
    const char* name;        /* its /Name, letters and digits; NULL: "Image"                                  */
    const char* contents;    /* the comment (UTF-8), or NULL                                                 */
    const char* author;      /* or NULL                                                                      */
} lp_image_stamp;

LP_API void lp_image_stamp_init(lp_image_stamp* stamp);
LP_API lp_status lp_document_add_image_stamp(lp_document* doc, int page, const lp_image_stamp* stamp, char* id,
                                             size_t cap);
/* Moves and resizes a stamp (text or image): its appearance is stretched to the new rectangle. Other kinds give
   LP_ERR_UNSUPPORTED (use lp_document_set_markup). One undo step. */
LP_API lp_status lp_document_set_annot_rect(lp_document* doc, int page, const char* id, double x0, double y0,
                                            double x1, double y1);

/* Adds a markup annotation to a page; its id is written to 'id' (cap bytes, LP_ANNOT_ID_MAX suffice). */
LP_API lp_status lp_document_add_markup(lp_document* doc, int page, const lp_markup* markup, char* id, size_t cap);
/* Replaces a markup annotation's shape, style and texts (the kind stays the same); its id, replies, popup and
   creation date are kept. */
LP_API lp_status lp_document_set_markup(lp_document* doc, int page, const char* id, const lp_markup* markup);
/* Sets the comment (/Contents, UTF-8) of any annotation of the page; NULL or "" removes it. */
LP_API lp_status lp_document_set_annot_contents(lp_document* doc, int page, const char* id, const char* contents);
/* Hides or shows any annotation of the page (its LP_ANNOT_HIDDEN flag): tape is lifted and laid again this way.
   A hidden annotation is not drawn but is still listed, so it can be shown again. One undo step. */
LP_API lp_status lp_document_set_annot_hidden(lp_document* doc, int page, const char* id, int hidden);
/* Puts any annotation of the page in a layer (optional content) by name, made when the document has none of
   that name, visible by default and listed with the document's layers; NULL or "" takes it out of its layer.
   Hiding the layer (lp_layers_set_visible) hides every annotation in it. One undo step. */
LP_API lp_status lp_document_set_annot_layer(lp_document* doc, int page, const char* id, const char* layer);

/* File attachments: a file embedded in an annotation, shown as an icon at a point of the page. */
enum { LP_FILE_ICON_PUSH_PIN = 0, LP_FILE_ICON_PAPERCLIP = 1, LP_FILE_ICON_GRAPH = 2, LP_FILE_ICON_TAG = 3 };
typedef struct lp_file_annot {
    uint32_t size;
    double x, y;             /* the icon's top-left corner, page units; it is 20 x 20 page units              */
    const void* data;        /* the file's bytes, at most 1 GiB                                              */
    size_t data_size;
    const char* file_name;   /* UTF-8, required                                                              */
    const char* mime_type;   /* "application/pdf", …, or NULL                                                */
    const char* description; /* UTF-8, or NULL                                                               */
    int icon;                /* LP_FILE_ICON_*, default push pin                                              */
    float color[3];          /* RGB 0..1, default blue                                                       */
    const char* contents;    /* the comment (UTF-8), or NULL                                                 */
    const char* author;      /* or NULL                                                                      */
} lp_file_annot;

LP_API void lp_file_annot_init(lp_file_annot* file);
/* Adds a file attachment annotation; its id is written to 'id'. lp_annots_file reads the file back. */
LP_API lp_status lp_document_add_file_annot(lp_document* doc, int page, const lp_file_annot* file, char* id,
                                            size_t cap);

enum { LP_SAVE_APPEND = 1, LP_SAVE_DECRYPT = 2 };
/* Saves the edits as an incremental update: every byte of the file stays as it was and the edits are
   appended, so signatures stay valid. The file the document was opened from is appended to in place
   (LP_ERR_IO if it changed on disk); any other path gets the whole file. The document then stands for the
   file written. */
LP_API lp_status lp_document_save(lp_document* doc, const char* path);
/* The same to a descriptor open for writing: with LP_SAVE_APPEND, the file the document was opened from (its
   size must be the document's); otherwise the whole file is written from offset 0. POSIX only. */
LP_API lp_status lp_document_save_fd(lp_document* doc, int fd, uint32_t flags);
/* Signing (PAdES baseline B-B, ETSI.CAdES.detached) in two steps, so that keys never pass through the library:
   lp_document_sign_prepare makes the incremental update with room for the signature and gives the bytes to be
   signed; the signature value, made wherever the key is (a key store, a card, a remote service), completes it.
   A session can be stored (LP_SIGN_DATA_SESSION) and resumed with lp_sign_session_load, in another process,
   as long as the file stays the same. Encrypted documents are not signed (LP_ERR_UNSUPPORTED). */
typedef struct lp_sign_session lp_sign_session;
enum { LP_SIGN_SHA256 = 0, LP_SIGN_SHA384 = 1, LP_SIGN_SHA512 = 2 };
enum { LP_SIGN_RSA = 0, LP_SIGN_RSA_PSS = 1, LP_SIGN_ECDSA = 2 };
typedef struct lp_sign_options {
    size_t size;
    /* An unsigned signature field's full name; when no field has it, a new field of that name. NULL: a new
       field named "Signature1" (or the next number free). */
    const char* field;
    int page;                         /* a new field's widget: its page (default 0)                           */
    float rect[4];                    /* and its rectangle in page space, x0 y0 x1 y1; all 0: invisible       */
    const char* reason;               /* UTF-8, optional                                                      */
    const char* location;
    const char* contact_info;
    int64_t time;                     /* the signing time (/M), seconds since 1970 UTC; 0: now                */
    int digest;                       /* LP_SIGN_SHA*                                                         */
    int key_type;                     /* LP_SIGN_RSA, LP_SIGN_RSA_PSS or LP_SIGN_ECDSA                        */
    const void* certificate;          /* the signer's certificate, DER                                        */
    size_t certificate_size;
    const void* const* chain;         /* further certificates to embed (the issuers), DER                     */
    const size_t* chain_sizes;
    int chain_count;
    size_t reserve;                   /* bytes kept for the signature; 0: enough for it and a time-stamp     */
    int policy;                       /* LP_SIGN_POLICY_*; with a policy the reason is left out (it may still */
                                      /* be shown in the field's appearance)                                  */
    int certify;                      /* 0: an approval signature; 1, 2, 3: a certification signature that   */
                                      /* allows no changes, form filling and signing, or also annotations    */
                                      /* (only as the document's first signature)                             */
    /* What a visible signature shows (a new field with a rectangle, or an existing field's widgets):        */
    const char* text;                 /* a template: $$SUBJECTCN$$, $$ISSUERCN$$, $$CERTSERIAL$$, $$GIVENNAME$$,*/
                                      /* $$SURNAME$$, $$ORGANIZATION$$, $$TAXID$$, $$REASON$$, $$LOCATION$$,   */
                                      /* $$CONTACT$$, $$SIGNDATE=pattern$$ (yyyy MM dd HH hh mm ss a XXX Z,    */
                                      /* 'text'); '\n' breaks lines; NULL: "$$SUBJECTCN$$\n$$SIGNDATE$$";     */
                                      /* "": no text                                                          */
    float font_size;                  /* points; 0: the largest up to 12 that fits                            */
    float text_color[3];              /* RGB 0..1; default black                                              */
    const void* font;                 /* a TrueType font for the text, embedded as a subset; NULL: the        */
    size_t font_bytes;                /* context's Liberation Sans (font_dir), else Helvetica                 */
    const lp_image_stamp* image;      /* drawn under the text, fitted and centred (its pixels or JPEG only)   */
    int rotation;                     /* 0, 90, 180 or 270 degrees clockwise                                  */
    int utc_offset;                   /* minutes east of UTC, for dates shown                                 */
    int mask_tax_ids;                 /* Spanish DNI/NIE numbers in the text shown as ***4567**              */
    const int* pages;                 /* a new field's widgets on these pages (one field), instead of 'page'; */
    int page_count;                   /* -1: on every page                                                    */
    int new_page;                     /* a blank page like the last appended for the new field's widget       */
    const char* tsa_policy;           /* the time-stamp policy OID to ask for (LP_SIGN_DATA_TIMESTAMP_REQUEST)  */
} lp_sign_options;
/* Signature policies: the Spanish government's AGE policy v1.9 (OID 2.16.724.1.3.1.1.2.1.9). */
enum { LP_SIGN_POLICY_NONE = 0, LP_SIGN_POLICY_AGE_1_9 = 1 };
LP_API void lp_sign_options_init(lp_sign_options* options);
/* The document must have no unsaved edits, and stays as it is until lp_sign_session_write. A document certified
   with no changes allowed is refused (LP_ERR_READ_ONLY); see lp_document_sign_check for what else to tell the
   signer first. */
LP_API lp_status lp_document_sign_prepare(lp_document* doc, const lp_sign_options* options, lp_sign_session** out);

/* What to know before signing: certification, and whether earlier signatures still hold. Indices are those of
   lp_document_signatures; -1 when none. Digests and signature values are checked against the signer's
   certificate; whether that certificate is trusted, in force or revoked is not. */
typedef struct lp_sign_check {
    uint32_t size;
    int certified;              /* the certification signature's level (1, 2, 3); 0 when not certified        */
    int may_sign;               /* a further signature is allowed (not certified with no changes allowed)     */
    int may_certify;            /* a certification signature is allowed (nothing signed yet)                  */
    int signed_count;           /* signatures with a value                                                    */
    int digest_mismatches;      /* signatures whose signed bytes no longer have the digest they signed        */
    int first_digest_mismatch;
    int unchecked;              /* signatures whose digest could not be checked                                */
    int not_allowed;            /* signatures followed by changes they do not allow; with page content       */
    int first_not_allowed;      /* changed, a possible shadow attack                                           */
    int content_changed;        /* signatures followed by changes to page contents                            */
    int first_content_changed;
    int uncovered;              /* signatures whose byte range does not end where a revision ends             */
    int first_uncovered;
    int value_failures;         /* signatures whose value does not verify with the signer's certificate      */
    int first_value_failure;
    int values_unchecked;       /* signatures whose value could not be checked (no certificate, an algorithm  */
                                /* not handled)                                                               */
} lp_sign_check;
LP_API void lp_sign_check_init(lp_sign_check* check);
LP_API lp_status lp_document_sign_check(lp_document* doc, lp_sign_check* out);
enum {
    LP_SIGN_DATA_ATTRIBUTES = 0,  /* the DER signed attributes: the message to sign as it is                  */
    LP_SIGN_DATA_DIGEST = 1,      /* their digest, for keys that sign a digest                                */
    LP_SIGN_DATA_DIGEST_INFO = 2, /* the digest in a DigestInfo, for raw RSA PKCS#1 v1.5 keys (RSA only)      */
    LP_SIGN_DATA_SESSION = 3,     /* the session, to store and resume with lp_sign_session_load               */
    LP_SIGN_DATA_SIGNATURE = 4,   /* the CMS signature made by lp_sign_session_set_signature                  */
    /* An RFC 3161 time-stamp request (DER, application/timestamp-query) to send to a time-stamping authority:
       for a signature, over its signature value once set (PAdES B-T); for a document time-stamp, over the
       document. With a nonce of the session's and asking for the authority's certificate. */
    LP_SIGN_DATA_TIMESTAMP_REQUEST = 5,
    LP_SIGN_DATA_MANIFEST = 6     /* container sessions (lp_asic_sign_session): the manifest the signature or  */
                                  /* time-stamp signs; none for ASiC-S                                        */
};
/* Copies up to cap bytes of the data and returns its full size; -1 when there is none. */
LP_API int64_t lp_sign_session_data(const lp_sign_session* session, int what, void* buf, size_t cap);
LP_API lp_status lp_sign_session_load(const void* data, size_t size, lp_sign_session** out);
enum { LP_SIGN_ECDSA_RAW = 1 }; /* an ECDSA signature given as r and s, as key stores return it, not in DER */
/* The signature value of the signed attributes: the CMS signature is made from it. LP_ERR_ARGUMENT when it
   does not fit the space kept. */
LP_API lp_status lp_sign_session_set_signature(lp_sign_session* session, const void* signature, size_t size,
                                               uint32_t flags);
/* The authority's reply to LP_SIGN_DATA_TIMESTAMP_REQUEST (application/timestamp-reply, or the token alone):
   added to the signature as its signature time-stamp, or made the document time-stamp. LP_ERR_FORMAT when it is
   not a reply; LP_ERR_ARGUMENT when it is refused, does not answer the request (digest, nonce), the signature
   already has one, or it does not fit the space kept. The token's own signature is not checked here. */
LP_API lp_status lp_sign_session_set_timestamp(lp_sign_session* session, const void* reply, size_t size);
/* A document time-stamp (PAdES B-LTA, /SubFilter /ETSI.RFC3161): a session like a signature's, an invisible
   field, whose "signature" is the token of LP_SIGN_DATA_TIMESTAMP_REQUEST given with
   lp_sign_session_set_timestamp; lp_sign_session_write writes it. Same conditions as lp_document_sign_prepare. */
typedef struct lp_timestamp_options {
    size_t size;
    const char* field;   /* a new field's name; NULL: "Signature1" or the next number free                     */
    int digest;          /* LP_SIGN_SHA*                                                                    */
    size_t reserve;      /* bytes kept for the token; 0: 20480                                              */
    const char* policy;  /* the time-stamp policy OID to ask for; NULL: the authority's                     */
} lp_timestamp_options;
LP_API void lp_timestamp_options_init(lp_timestamp_options* options);
LP_API lp_status lp_document_timestamp_prepare(lp_document* doc, const lp_timestamp_options* options,
                                               lp_sign_session** out);

/* Validation data (PAdES B-LT): what the signatures need for a later validation without the network, gathered
   by the application and added as the document security store (/DSS). Begin lists what is missing for the
   certificates of every signature and time-stamp (and of what is added): an issuer not in the file, and for
   each certificate but trust anchors its revocation status, by OCSP or by CRL. The application fetches
   (an issuer from its URL, an OCSP response by POSTing lp_validation_request to the URL, a CRL from its URL)
   and gives each answer to lp_validation_add; lp_validation_apply then adds the store to the document as an
   edit (one undo step) to be saved as an incremental update, which leaves the signatures intact. Responses'
   own signatures are not checked here. */
typedef struct lp_validation lp_validation;
enum { LP_NEED_ISSUER = 0, LP_NEED_REVOCATION = 1 };
typedef struct lp_validation_need {
    uint32_t size;
    int kind;              /* LP_NEED_*                                                                       */
    int certificate;       /* the certificate it is for (lp_validation_certificate)                           */
    char subject[256];     /* its subject's common name, UTF-8                                                */
    char ocsp_url[512];    /* LP_NEED_REVOCATION: its OCSP responder, "" when none                            */
    char crl_url[512];     /* LP_NEED_REVOCATION: its first CRL distribution point, "" when none              */
    char issuer_url[512];  /* LP_NEED_ISSUER: where the issuer's certificate can be fetched, "" when unknown  */
} lp_validation_need;
LP_API void lp_validation_need_init(lp_validation_need* need);
LP_API lp_status lp_document_validation_begin(lp_document* doc, lp_validation** out);
/* Certificates known: from the signatures, their time-stamps, the store already in the file and what was added. */
LP_API int lp_validation_certificate_count(const lp_validation* v);
LP_API int64_t lp_validation_certificate(const lp_validation* v, int index, void* buf, size_t cap);
LP_API int lp_validation_need_count(const lp_validation* v);
LP_API lp_status lp_validation_get_need(const lp_validation* v, int index, lp_validation_need* out);
/* The OCSP request (DER, application/ocsp-request) for a revocation need; -1 when it has no issuer known. */
LP_API int64_t lp_validation_request(const lp_validation* v, int index, void* buf, size_t cap);
/* An answer: a certificate (DER or PEM), an OCSP response or a CRL (DER). LP_ERR_FORMAT when it is none of them;
   LP_ERR_ARGUMENT when it answers nothing needed (an OCSP response not successful or for other certificates, a
   CRL of another issuer, a certificate issuing none of those known). Needs change: an issuer added brings its
   own needs, a revocation answered goes. */
LP_API lp_status lp_validation_add(lp_validation* v, const void* data, size_t size);
/* Adds the store (/DSS /Certs /OCSPs /CRLs, kept with what the file has) to the document; LP_ERR_ARGUMENT when
   there is nothing to add. */
LP_API lp_status lp_validation_apply(lp_validation* v, lp_document* doc);
LP_API void lp_validation_close(lp_validation* v);

/* Writes the signed file to 'path', 'doc' standing for the file prepared (LP_ERR_ARGUMENT when its bytes are not
   those prepared): appended in place when it is the document's file, otherwise the whole file. When 'doc' is the
   document prepared and was not edited since, it then stands for the file written, like after lp_document_save;
   otherwise it stays as it was (open the file written to work with the signed document). */
LP_API lp_status lp_sign_session_write(lp_sign_session* session, lp_document* doc, const char* path);
LP_API void lp_sign_session_close(lp_sign_session* session);
/* Organising pages. The document's pages become 'order': 'count' indices of its current pages in their new
   order. A page not listed is deleted, a page listed elsewhere is moved, and a page listed again is copied
   there with its annotations (other than form fields' widgets). Links, outline items and the open action that
   lead to a deleted page lose that target; page labels follow their pages. One undo step. The page count
   changes (lp_document_get_info), and the pages whose index now shows something else get a new generation
   (lp_document_page_generation): load them again. Needs the document's permission to assemble it or to
   change it. LP_ERR_ARGUMENT for an index out of range; LP_ERR_UNSUPPORTED when the page tree cannot be
   edited (a damaged tree, or pages that are not indirect objects: save a copy and open it). */
LP_API lp_status lp_document_arrange_pages(lp_document* doc, const int* order, int count);
/* Turns the listed pages by 'degrees', a multiple of 90 (clockwise as the page is shown). One undo step. */
LP_API lp_status lp_document_rotate_pages(lp_document* doc, const int* pages, int count, int degrees);
/* Writes a new file of the pages listed in 'order' (as for lp_document_arrange_pages), with the document's
   edits, as lp_document_save_copy writes one ('flags' as there); the logical structure is left out. The
   document itself does not change. */
LP_API lp_status lp_document_extract_pages(lp_document* doc, const int* order, int count, const char* path,
                                           uint32_t flags);

typedef enum lp_page_template {
    LP_PAGE_BLANK = 0,
    LP_PAGE_LINED = 1,  /* lines across, from two rules below the top                                         */
    LP_PAGE_GRID = 2,   /* a square grid, centred                                                             */
    LP_PAGE_DOTTED = 3  /* dots on a square grid, centred                                                     */
} lp_page_template;

typedef struct lp_new_page {
    uint32_t size;
    double width, height;    /* points; 3 to 14400. Default A4: 595.2756 x 841.8898                          */
    int template_kind;       /* lp_page_template; default LP_PAGE_BLANK                                       */
    double spacing;          /* points between rules, grid lines or dots; 0 (default): 24 for rules, 5 mm else */
} lp_new_page;

LP_API void lp_new_page_init(lp_new_page* page);
/* Inserts 'count' new pages before page 'at' (the page count: after the last); 'page' NULL for blank A4.
   Page labels continue the numbering of the page before them. One undo step, as lp_document_arrange_pages. */
LP_API lp_status lp_document_insert_blank_pages(lp_document* doc, int at, int count, const lp_new_page* page);
/* Inserts copies of pages of another open document before page 'at' (the page count: to merge the documents):
   the 'count' indices listed in 'pages' in that order, or with 'pages' NULL all of them. The copies take what
   they use and their annotations, not form fields' widgets; their links lead to the copies of the pages they
   led to, and are left out when that page is not copied. 'src' is only read (with its edits) and may be closed
   after; its permissions must allow copying content (LP_ERR_READ_ONLY otherwise). Encrypted content is
   encrypted as 'doc' is when saved. One undo step, as lp_document_arrange_pages. */
LP_API lp_status lp_document_insert_pages(lp_document* doc, int at, lp_document* src, const int* pages, int count);
/* Margins beyond a page, to write beside it: 'margins' in points as the page is shown (after its rotation): left,
   top, right, bottom, each 0 to 14400, measured from the page's original size. The page grows (its crop box,
   and its media box as far as needed); the content stays where it is; the original boxes are kept in the page
   (/PieceInfo), and the trim box stays the original page. All zeros give the page its original size back.
   Refused with LP_ERR_READ_ONLY on a signed document, whose signed revision would no longer show what was
   signed: save a copy (lp_document_save_copy) and open it. One undo step; lay the pages out again. */
LP_API lp_status lp_document_set_page_margins(lp_document* doc, int page, const double margins[4]);
/* The margins set on a page with lp_document_set_page_margins; zeros when none. */
LP_API lp_status lp_document_page_margins(lp_document* doc, int page, double margins[4]);

/* Writes the document with its edits as a new file: only the objects it uses, renumbered, with a new
   cross-reference table. For damaged files, which take no incremental update, and for a clean copy; earlier
   revisions and the signatures over them are not kept. An encrypted document stays encrypted with its
   passwords and permissions unless 'flags' has LP_SAVE_DECRYPT. The document keeps standing for the file it
   was opened from, with its edits unsaved there. */
LP_API lp_status lp_document_save_copy(lp_document* doc, const char* path, uint32_t flags);

/* Clean black and white baked into a new file: scanned pages (those LP_LOOK_CLEAN_SCAN changes) become pages of
   their size as shown, each one image of 1 bit per pixel drawn as that look draws it (straightened); other pages
   are copied as lp_document_insert_pages copies them. The outline, form fields, logical structure and the
   scanned pages' text layers (OCR) are left out. Drawn in strips: memory stays bounded whatever the page size.
   options may be NULL. Needs the document's permission to copy its content. */
typedef struct lp_clean_scan_options {
    uint32_t size;
    double resolution;  /* pixels per page unit of the images; default 300 dpi (4.1667); at most 600 dpi   */
    lp_cancel* cancel;  /* optional                                                                     */
} lp_clean_scan_options;

LP_API void lp_clean_scan_options_init(lp_clean_scan_options* options);
LP_API lp_status lp_document_save_clean_scans(lp_document* doc, const char* path, const lp_clean_scan_options* options);

/* ---- OCR: an invisible text layer on scanned pages --------------------------------------------------------- */

/* The engine draws each page, hands the image to a recogniser the app provides (for example the system's), and
   writes the words it finds as invisible text over the page: search, selection, copy and text extraction then
   work as on any page. The layer carries its provenance (recogniser, version, languages, date) and is replaced
   when the page is recognised again. Each page is one step lp_document_undo takes back; lp_document_save writes
   it as an incremental update. */

/* A word found in the image: its text and where it lies, in image pixels (y down). */
typedef struct lp_ocr_word {
    uint32_t size;
    const char* text;      /* UTF-8; copied                                                                    */
    double quad[8];        /* corners along the text's direction: top left, top right, bottom right, bottom left */
    float confidence;      /* 0-1; < 0 when the recogniser does not say                                       */
} lp_ocr_word;

LP_API void lp_ocr_word_init(lp_ocr_word* word);

/* Where the recogniser puts what it finds, valid during the recognise call only. */
typedef struct lp_ocr_sink lp_ocr_sink;
LP_API lp_status lp_ocr_sink_add_word(lp_ocr_sink* sink, const lp_ocr_word* word);

/* image: RGBA8, rows top to bottom, valid during the call; languages: as lp_ocr_options gave them (may be NULL).
   Return LP_OK, LP_ERR_CANCELLED when cancel fired, or another status to stop with that error. Called on the
   thread that called lp_document_ocr, one page after another. */
typedef lp_status (*lp_ocr_recognise)(void* user, const lp_bitmap* image, const char* languages, lp_ocr_sink* sink,
                                       lp_cancel* cancel);

typedef struct lp_ocr_provider {
    uint32_t size;
    const char* name;           /* recorded with the layer, for example "Apple Vision"; required          */
    const char* version;        /* optional                                                             */
    int deterministic;          /* 1 when the same image always gives the same words; recorded            */
    lp_ocr_recognise recognise; /* required                                                             */
    void* user;
} lp_ocr_provider;

LP_API void lp_ocr_provider_init(lp_ocr_provider* provider);

enum {
    LP_OCR_SCANS = 0,       /* scanned pages without text of their own, and pages recognised before (default) */
    LP_OCR_NO_TEXT = 1,     /* any page without text of its own                                              */
    LP_OCR_ALL = 2          /* every page                                                                    */
};

typedef struct lp_ocr_options {
    uint32_t size;
    double resolution;      /* pixels per page unit of the image; default 300/72; 72/72 to 600/72              */
    const char* languages;  /* passed to the recogniser, for example "es,en"; optional                       */
    int pages;              /* LP_OCR_SCANS, LP_OCR_NO_TEXT or LP_OCR_ALL                                   */
    int clean;              /* 1 (default): the image in the clean scan look, black and white and level      */
    float min_confidence;   /* words below are left out; default 0                                          */
    lp_cancel* cancel;      /* optional; pages done stay done                                                */
} lp_ocr_options;

LP_API void lp_ocr_options_init(lp_ocr_options* options);
/* Recognises 'count' pages from 'first'; options may be NULL. done (optional): the pages that got a layer. */
LP_API lp_status lp_document_ocr(lp_document* doc, int first, int count, const lp_ocr_provider* provider,
                                 const lp_ocr_options* options, int* done);

/* The provenance of a page's text layer, when it has one from lp_document_ocr. */
typedef struct lp_ocr_info {
    uint32_t size;
    int present;            /* 0: the page has no such layer, the rest is empty                              */
    char provider[64];
    char version[32];
    char languages[32];
    char date[32];          /* PDF date                                                                      */
    int deterministic;
    int words;
} lp_ocr_info;

LP_API void lp_ocr_info_init(lp_ocr_info* info);
/* The page's layer, if any (info->present). */
LP_API lp_status lp_document_ocr_info(lp_document* doc, int page, lp_ocr_info* info);
/* Removes the page's text layer, one undo step; nothing when it has none. */
LP_API lp_status lp_document_remove_ocr(lp_document* doc, int page);

/* Files attached to the document itself. */
typedef struct lp_attachments lp_attachments;

typedef struct lp_attachment {
    uint32_t size;
    const char* name;
    const char* description;
    const char* mime;      /* e.g. "application/pdf"; "" when not given                                  */
    const char* created;
    const char* modified;
    int64_t file_size;     /* as declared; -1 when not given                                              */
    int locked;            /* the file is encrypted and its password not given yet: see
                              lp_document_unlock_attachments                                               */
} lp_attachment;

LP_API lp_status lp_document_attachments(lp_document* doc, lp_attachments** out);
LP_API void lp_attachments_close(lp_attachments* attachments);
LP_API int lp_attachments_count(const lp_attachments* attachments);
LP_API void lp_attachment_init(lp_attachment* attachment);
LP_API lp_status lp_attachments_get(const lp_attachments* attachments, int index, lp_attachment* out);
/* Like lp_annots_file. */
LP_API int64_t lp_attachments_data(const lp_attachments* attachments, int index, void* buf, size_t cap);
/* A document may encrypt only its attached files: it opens without a password, and its attachments (and file
   attachment annotations) cannot be read until their password, user or owner, is given here. LP_OK when it is
   right or nothing is locked, LP_ERR_PASSWORD when it is wrong. lp_document_attachments_locked tells whether
   they are locked. */
LP_API lp_status lp_document_unlock_attachments(lp_document* doc, const char* password);
LP_API int lp_document_attachments_locked(lp_document* doc);

/* ---- fonts ------------------------------------------------------------------------------------------ */

/* The fonts the document refers to, each font object once, in the order first found: those named in the
   resources of its pages, of the form XObjects, patterns, soft masks and Type3 fonts these reach, of its
   annotations' appearance streams, and of the form's default resources. The resources are read, not the
   content: a font named there but never drawn is listed too. Strings live as long as the list; empty strings
   are "" (never NULL). */
typedef struct lp_fonts lp_fonts;

typedef enum lp_font_type {
    LP_FONT_TYPE_UNKNOWN = 0, /* no /Subtype, or one not listed here                                         */
    LP_FONT_TYPE_TYPE1,       /* Type 1, compact (CFF) Type 1 included                                       */
    LP_FONT_TYPE_MMTYPE1,     /* multiple master                                                             */
    LP_FONT_TYPE_TRUETYPE,
    LP_FONT_TYPE_TYPE3,       /* glyphs drawn by content streams                                             */
    LP_FONT_TYPE_TYPE0,       /* composite, with a missing or unknown descendant font                       */
    LP_FONT_TYPE_CID_TYPE0,   /* composite, CFF-based (CIDFontType0)                                         */
    LP_FONT_TYPE_CID_TYPE2,   /* composite, TrueType-based (CIDFontType2)                                    */
    LP_FONT_TYPE_OPENTYPE     /* embedded as an OpenType program (FontFile3 /OpenType), simple or composite  */
} lp_font_type;

typedef struct lp_font {
    uint32_t size;
    const char* name;         /* /BaseFont without the subset prefix; "" when the font names none          */
    int subset;               /* the name has a subset prefix ("ABCDEF+"): only the glyphs used are embedded */
    lp_font_type type;
    int composite;            /* a Type0 font                                                                */
    int embedded;             /* the font program is in the file; always for Type3 fonts                     */
    const char* substitute;   /* not embedded: the font the engine draws it with, e.g. "texgyreheros-bold"  */
                              /* (or an installed font's PostScript name, e.g. "Arial-BoldMT");             */
                              /* "" when embedded                                                            */
    int substitute_available; /* the substitute was found in the context's font_dir; when not, the font's   */
                              /* text is not drawn                                                           */
    const char* encoding;     /* "WinAnsiEncoding", "Identity-H", the name of an embedded CMap, …; "custom"  */
                              /* for an encoding with /Differences or an unnamed CMap; "" for the font's own */
    int page;                 /* the first page that refers to it; -1 when only the form's default resources */
    int substitute_installed; /* substitute names a font installed on the device (system_fonts), not one    */
                              /* from font_dir                                                               */
} lp_font;

/* Reads the resources of every page, without loading the pages: run it on a worker. LP_ERR_CANCELLED when
   cancel (may be NULL) fired. */
LP_API lp_status lp_document_fonts(lp_document* doc, lp_cancel* cancel, lp_fonts** out);
LP_API void lp_fonts_close(lp_fonts* fonts);
LP_API int lp_fonts_count(const lp_fonts* fonts);
LP_API void lp_font_init(lp_font* font);
LP_API lp_status lp_fonts_get(const lp_fonts* fonts, int index, lp_font* out);

/* ---- form report: XFA and scripts ------------------------------------------------------------------- */

enum {
    LP_XFA_NONE = 0,    /* no XFA form                                                                    */
    LP_XFA_HYBRID = 1,  /* XFA together with AcroForm fields and pages that show them: the document is     */
                        /* shown and filled through its AcroForm fields                                    */
    LP_XFA_ONLY = 2     /* dynamic XFA (/NeedsRendering) or XFA without AcroForm fields: the pages hold     */
                        /* only what a reader without XFA shows, often a "please wait" message             */
};

typedef struct lp_form_info {
    uint32_t size;
    int xfa;               /* LP_XFA_*                                                                    */
    int needs_rendering;   /* the document asks to be drawn from its XFA form                             */
    int has_calculations;  /* fields whose values a script computes (calculate actions, calculation order) */
    int has_scripts;       /* fields with keystroke, format or validate JavaScript                         */
    int field_count;       /* AcroForm fields that hold a value (not their parents)                        */
    int has_document_scripts; /* other JavaScript: document-level scripts, the open action, document and     */
                              /* page actions, annotation and button actions, bookmarks; with or without a   */
                              /* form                                                                        */
} lp_form_info;

/* The engine does not run JavaScript: with has_calculations, computed values in the file may be stale; with
   has_scripts, formatting and checks of values are not applied; with has_document_scripts, what those scripts
   do (on opening, on clicks) does not happen. */
LP_API void lp_form_info_init(lp_form_info* info);
LP_API lp_status lp_document_form_info(lp_document* doc, lp_form_info* out);

/* ---- form fields ------------------------------------------------------------------------------------ */

/* The document's interactive form fields as data, in tree order. Strings live as long as the form object;
   empty strings are "" (never NULL). */
typedef struct lp_form lp_form;

typedef enum lp_field_type {
    LP_FIELD_UNKNOWN = 0,
    LP_FIELD_TEXT,
    LP_FIELD_CHECKBOX,
    LP_FIELD_RADIO,
    LP_FIELD_BUTTON,    /* a push button                                                                 */
    LP_FIELD_COMBO,
    LP_FIELD_LIST,
    LP_FIELD_SIGNATURE
} lp_field_type;

enum {                  /* some of the field flags (/Ff)                                                 */
    LP_FIELD_READ_ONLY = 1,
    LP_FIELD_REQUIRED = 2,
    LP_FIELD_NO_EXPORT = 4,
    LP_FIELD_MULTILINE = 1 << 12,
    LP_FIELD_PASSWORD = 1 << 13,
    LP_FIELD_MULTISELECT = 1 << 21
};

typedef struct lp_field {
    uint32_t size;
    const char* name;          /* fully qualified, e.g. "applicant.address.city"                          */
    const char* label;         /* the name shown to users (/TU); "" when not given                        */
    lp_field_type type;
    uint32_t flags;
    const char* value;         /* the first value; "" when none. A check box or radio group: the state    */
                               /* name of the button that is on ("Off" when none)                         */
    int value_count;           /* several for a list with more than one selection                        */
    const char* default_value;
    int option_count;          /* choices of a combo box or list                                          */
    int widget_count;          /* places the field appears                                                */
    int max_length;            /* text fields; -1 when not limited                                        */
    int is_signed;             /* a signature field with a signature                                      */
    int has_calculation;       /* a script computes its value (calculate action); not run by the engine   */
    int has_scripts;           /* keystroke, format or validate JavaScript; not run by the engine         */
} lp_field;

typedef struct lp_field_widget {
    uint32_t size;
    int page;                  /* 0-based; -1 when not found                                              */
    double x0, y0, x1, y1;     /* page units                                                              */
    const char* on_state;      /* a check box or radio button: its state name when on                     */
    int on;                    /* it is on                                                                */
} lp_field_widget;

LP_API lp_status lp_document_form(lp_document* doc, lp_form** out);
LP_API void lp_form_close(lp_form* form);
LP_API int lp_form_count(const lp_form* form);
LP_API void lp_field_init(lp_field* field);
LP_API lp_status lp_form_get(const lp_form* form, int index, lp_field* out);
/* The k-th value of a field; NULL when out of range. */
LP_API const char* lp_form_value(const lp_form* form, int index, int k);
LP_API lp_status lp_form_option(const lp_form* form, int index, int k, const char** export_value,
                                const char** display);
LP_API void lp_field_widget_init(lp_field_widget* widget);
LP_API lp_status lp_form_widget(const lp_form* form, int index, int k, lp_field_widget* out);

/* Sets a field's value by its fully qualified name and draws its widgets again; the document becomes dirty.
   A text field takes the text (UTF-8; cut to its maximum length); a check box or radio group the state name of
   the button to turn on, or "Off" (or "" or NULL) for none; a combo box or list an option's export value or
   display text, or any text for an editable combo box; "" or NULL clears it. Scripts are not run: a value a
   script would compute or reformat is not updated. Read-only fields can be set too. LP_ERR_ARGUMENT for an
   unknown field or a value the field does not take, LP_ERR_UNSUPPORTED for push buttons and signatures. */
LP_API lp_status lp_document_set_field(lp_document* doc, const char* name, const char* value);
/* Several values: a list that allows several selections (LP_FIELD_MULTISELECT). count 0 clears the field. */
LP_API lp_status lp_document_set_field_values(lp_document* doc, const char* name, const char* const* values,
                                              int count);

/* ---- XFDF ------------------------------------------------------------------------------------------- */

/* Annotations and form data as XFDF (ISO 19444-1), to exchange with other readers or keep apart from the file. */
enum { LP_XFDF_ANNOTS = 1, LP_XFDF_FIELDS = 2 };
typedef struct lp_xfdf lp_xfdf;

/* Writes the document's comments and markup (not links, widgets or popups: a popup is written with its
   annotation) and, with LP_XFDF_FIELDS, the values of its form fields (not push buttons or signatures).
   'file_name' (UTF-8, may be NULL) is written as the PDF the data belongs to. An annotation's appearance is not
   written: an image stamp comes back as a stamp of its name. */
LP_API lp_status lp_document_export_xfdf(lp_document* doc, uint32_t what, const char* file_name, lp_xfdf** out);
/* The XFDF, UTF-8; 'size' (may be NULL) gets its length. Lives as long as 'xfdf'. */
LP_API const char* lp_xfdf_data(const lp_xfdf* xfdf, size_t* size);
LP_API void lp_xfdf_close(lp_xfdf* xfdf);

typedef struct lp_xfdf_report {
    uint32_t size;
    int annots_added;     /* new annotations                                                               */
    int annots_replaced;  /* annotations of the same name on the same page, replaced                        */
    int annots_skipped;   /* of a kind not imported, on a page the document does not have, or not drawable   */
    int fields_set;
    int fields_skipped;   /* not in the form, or a value the field does not take                            */
    int same_document;    /* 1: the XFDF names this document (its file identifier); 0: another; -1 unknown  */
} lp_xfdf_report;

LP_API void lp_xfdf_report_init(lp_xfdf_report* report);
/* Reads XFDF: with LP_XFDF_ANNOTS its annotations are added to their pages, replacing those of the same name
   on the page, and drawn; with LP_XFDF_FIELDS the form fields it names are set. One undo step. What cannot be
   imported is counted in 'report' (may be NULL) and left out. LP_ERR_FORMAT when the data is not well-formed
   XFDF (a document type declaration is refused), LP_ERR_READ_ONLY when the document's permissions allow
   neither. */
LP_API lp_status lp_document_import_xfdf(lp_document* doc, const void* data, size_t size, uint32_t what,
                                         lp_xfdf_report* report);

/* ---- signatures ------------------------------------------------------------------------------------- */

/* The document's digital signatures: their data, and whether each one's digest and value still hold (not
   whether its certificate is trusted, in force or revoked). Signatures come from the form's signature fields, from signature widgets on pages that the form does not
   list, and from the catalog's /Perms. Strings live as long as the report; empty strings are "". Signatures are
   ordered by the revision they sign; those that sign none come last. */
typedef struct lp_signatures lp_signatures;

typedef enum lp_signature_kind {
    LP_SIGNATURE_APPROVAL = 0,
    LP_SIGNATURE_CERTIFICATION,  /* DocMDP: limits what later revisions may change                       */
    LP_SIGNATURE_USAGE_RIGHTS,   /* /Perms /UR3: enables features in some viewers                        */
    LP_SIGNATURE_TIMESTAMP       /* a document time stamp                                                */
} lp_signature_kind;

typedef enum lp_signature_source {
    LP_SIGNATURE_FROM_FIELD = 0, /* a signature field of the form                                        */
    LP_SIGNATURE_FROM_PAGE,      /* a signature widget on a page that the form does not list             */
    LP_SIGNATURE_FROM_PERMS      /* only in the catalog's /Perms                                          */
} lp_signature_source;

enum {                           /* what revisions after the signed one changed                           */
    LP_SIGNATURE_CHANGED_FORM = 1,         /* field values, fields added or removed                      */
    LP_SIGNATURE_CHANGED_ANNOTATIONS = 2,  /* annotations other than form widgets                        */
    LP_SIGNATURE_CHANGED_SIGNATURES = 4,   /* signature fields, their values and appearances              */
    LP_SIGNATURE_CHANGED_DSS = 8,          /* validation data (document security store)                  */
    LP_SIGNATURE_CHANGED_CONTENT = 16,     /* page contents, resources, sizes or the page tree           */
    LP_SIGNATURE_CHANGED_OTHER = 32
};

typedef enum lp_signature_verdict {
    LP_SIGNATURE_UNCHANGED = 0,  /* nothing changed after it (or it signs no revision)                   */
    LP_SIGNATURE_CHANGED_ALLOWED,/* only what its kind, or the document's certification, permits          */
    LP_SIGNATURE_CHANGED_NOT_ALLOWED
} lp_signature_verdict;

typedef enum lp_check {
    LP_CHECK_NOT_DONE = 0,       /* what the check needs is missing, or uses an algorithm not handled       */
    LP_CHECK_PASSED,
    LP_CHECK_FAILED
} lp_check;

typedef struct lp_signature {
    uint32_t size;
    lp_signature_kind kind;
    lp_signature_source source;
    const char* field_name;    /* fully qualified; "" for /Perms                                          */
    int is_signed;             /* the field has a signature value                                         */
    const char* signer;        /* /Name, else the common name of the signing certificate                  */
    const char* time;          /* /M as written, else the CMS signing time as "D:YYYYMMDDHHmmSSZ"        */
    const char* reason;
    const char* location;
    const char* contact;
    const char* filter;        /* e.g. "Adobe.PPKLite"                                                    */
    const char* sub_filter;    /* e.g. "adbe.pkcs7.detached", "ETSI.CAdES.detached"                       */
    int mdp_level;             /* certification: 1 no changes, 2 form filling and signing, 3 also        */
                               /* annotations; 0 otherwise                                                */
    int widget_count;
    int revision;              /* 0-based revision the byte range ends with; -1 when none                 */
    int byte_range_ok;         /* two ranges from the file start around the /Contents string             */
    int covers_revision;       /* byte_range_ok and it ends where a revision ends                          */
    uint32_t changes;          /* LP_SIGNATURE_CHANGED_* bits                                              */
    lp_signature_verdict verdict;
    int timestamped;           /* its CMS holds a signature time-stamp (PAdES B-T)                          */
    lp_check digest;           /* the bytes its byte range covers still have the digest it signed           */
    lp_check value;            /* its value verifies with the public key of the signer's certificate        */
                               /* (RSA PKCS#1 v1.5, RSA-PSS, ECDSA P-256/P-384/P-521)                       */
    lp_check signing_certificate; /* the signing-certificate attribute names that certificate; not done   */
                               /* when the signature has none                                               */
} lp_signature;

typedef struct lp_signature_widget {
    uint32_t size;
    int page;                  /* 0-based; -1 when not found                                              */
    double x0, y0, x1, y1;     /* page units                                                              */
    int visible;               /* a non-empty rectangle, not hidden                                       */
} lp_signature_widget;

LP_API lp_status lp_document_signatures(lp_document* doc, lp_signatures** out);
LP_API void lp_signatures_close(lp_signatures* sigs);
LP_API int lp_signatures_count(const lp_signatures* sigs);
/* Revisions of the document: 1 plus the incremental updates; 0 when they could not be read. */
LP_API int lp_signatures_revision_count(const lp_signatures* sigs);
LP_API void lp_signature_init(lp_signature* sig);
LP_API lp_status lp_signatures_get(const lp_signatures* sigs, int index, lp_signature* out);
LP_API void lp_signature_widget_init(lp_signature_widget* widget);
LP_API lp_status lp_signatures_widget(const lp_signatures* sigs, int index, int k, lp_signature_widget* out);
/* The certificates a signature embeds, the signer's first: the k-th one's DER copied into buf (up to cap bytes);
   returns its size, or -1 when there is no k-th certificate. */
LP_API int64_t lp_signatures_certificate(const lp_signatures* sigs, int index, int k, void* buf, size_t cap);

/* ---- certificates ----------------------------------------------------------------------------------- */

typedef struct lp_certificate lp_certificate;

enum {                                    /* key usage bits (RFC 5280)                                      */
    LP_KEY_USAGE_DIGITAL_SIGNATURE = 1, LP_KEY_USAGE_NON_REPUDIATION = 2, LP_KEY_USAGE_KEY_ENCIPHERMENT = 4,
    LP_KEY_USAGE_DATA_ENCIPHERMENT = 8, LP_KEY_USAGE_KEY_AGREEMENT = 16, LP_KEY_USAGE_KEY_CERT_SIGN = 32,
    LP_KEY_USAGE_CRL_SIGN = 64, LP_KEY_USAGE_ENCIPHER_ONLY = 128, LP_KEY_USAGE_DECIPHER_ONLY = 256
};
enum { LP_QC_ESIGN = 1, LP_QC_ESEAL = 2, LP_QC_WEB = 4 };  /* qualified certificate types                 */
typedef enum lp_certificate_profile {
    LP_CERT_PROFILE_NONE = 0,
    LP_CERT_PROFILE_PUBLIC_EMPLOYEE,      /* Spanish public sector: public employee                         */
    LP_CERT_PROFILE_SEAL,                 /* an electronic seal (Spanish public sector, or QC type eseal)   */
    LP_CERT_PROFILE_WEBSITE               /* a website or electronic office                                  */
} lp_certificate_profile;

/* Strings live as long as the certificate; "" when absent. */
typedef struct lp_certificate_info {
    uint32_t size;
    const char* subject;             /* RFC 4514: "CN=..., O=..., C=..."                                      */
    const char* issuer;
    const char* common_name;
    const char* issuer_common_name;
    const char* given_name;
    const char* surnames;
    const char* tax_id;              /* the holder's tax or personal number (a Spanish NIF/NIE, for example), */
                                     /* without its "IDCES-" style prefix                                    */
    const char* organization;
    const char* organization_id;     /* the organisation's identifier, without its "VATES-" style prefix     */
    const char* email;
    const char* serial;              /* hexadecimal                                                           */
    int64_t not_before, not_after;   /* seconds since 1970 UTC                                                */
    int has_key_usage;
    uint32_t key_usage;              /* LP_KEY_USAGE_* bits                                                   */
    int is_ca;
    int self_signed;
    int key_type;                    /* LP_SIGN_RSA or LP_SIGN_ECDSA; -1 for other keys                       */
    int key_bits;                    /* RSA modulus or EC curve size; 0 when not known                        */
    int qualified;                   /* a qualified certificate (EU)                                          */
    int qscd;                        /* its key is on a qualified signature creation device                    */
    uint32_t qc_types;               /* LP_QC_* bits                                                          */
    lp_certificate_profile profile;
} lp_certificate_info;

/* A certificate from its DER, or PEM ("-----BEGIN CERTIFICATE-----"). */
LP_API lp_status lp_certificate_open(const void* data, size_t size, lp_certificate** out);
LP_API void lp_certificate_close(lp_certificate* cert);
LP_API void lp_certificate_info_init(lp_certificate_info* info);
LP_API lp_status lp_certificate_get_info(const lp_certificate* cert, lp_certificate_info* out);

/* ---- signature containers (ASiC) -------------------------------------------------------------------- */

/* Associated signature containers (ETSI EN 319 162-1): a ZIP file with data objects and signatures over them.
   ASiC-S signs one data object with a CAdES signature (META-INF/signature.p7s), a time-stamp token
   (META-INF/timestamp.tst) or XAdES (META-INF/signatures.xml); ASiC-E signs manifests (META-INF/ASiCManifest*.xml)
   that list data objects with their digests, each with a CAdES signature or a time-stamp token. Each CAdES
   signature, counter-signature and token is checked over what it signs, like lp_signature (not whether its
   certificate is trusted, in force or revoked); XAdES signatures and evidence records (META-INF/evidencerecord*)
   are listed, not checked. Legacy BDOC containers read as ASiC-E. A container owns its data: strings are UTF-8
   and live as long as it does, and it may be read from any number of threads at once. */
typedef struct lp_asic lp_asic;

typedef enum lp_asic_kind { LP_ASIC_S = 0, LP_ASIC_E } lp_asic_kind;

typedef enum lp_asic_format {
    LP_ASIC_CADES = 0,           /* a CMS signature file (.p7s)                                          */
    LP_ASIC_TIMESTAMP,           /* a time-stamp token file (.tst)                                       */
    LP_ASIC_XADES,               /* an XML signature (not checked)                                       */
    LP_ASIC_EVIDENCE_RECORD      /* an evidence record, RFC 4998 or RFC 6283 (not checked)               */
} lp_asic_format;

typedef enum lp_asic_level {     /* what the signature holds; each level needs the ones before it         */
    LP_ASIC_LEVEL_NONE = 0,      /* no signing-certificate attribute, or not CAdES                       */
    LP_ASIC_LEVEL_B_B,           /* signed attributes with the signing certificate                       */
    LP_ASIC_LEVEL_B_T,           /* a signature time-stamp                                               */
    LP_ASIC_LEVEL_B_LT,          /* revocation values                                                    */
    LP_ASIC_LEVEL_B_LTA          /* an archive time-stamp: the attribute, or an archive manifest over it  */
} lp_asic_level;                 /* B-LTA is reported only for a signature that is B-LT as well             */

typedef struct lp_asic_info {
    uint32_t size;
    lp_asic_kind kind;
    const char* mime_type;       /* the mimetype entry; "" without one                                    */
    int object_count;
    int signature_count;
    int manifest_count;
    int main_object;             /* as lp_asic_main_object                                                */
    const char* problems;        /* what does not conform in the container itself, "; " between them;     */
                                 /* "" when nothing                                                       */
} lp_asic_info;

typedef struct lp_asic_object {
    uint32_t size;
    const char* name;            /* its path in the container                                             */
    uint64_t length;             /* bytes                                                                 */
    const char* mime_type;       /* as a manifest gives it, else from the name's extension; "" if unknown */
    int signature_count;         /* signatures that cover it                                              */
} lp_asic_object;

typedef struct lp_asic_signature {
    uint32_t size;
    const char* name;            /* its file, e.g. "META-INF/signature.p7s"                               */
    lp_asic_format format;
    int manifest;                /* the manifest it signs (ASiC-E); -1 when none                          */
    int cover_count;             /* data objects it covers (lp_asic_signature_covers)                     */
    int certificate_count;       /* lp_asic_signature_certificate                                         */
    const char* signer;          /* common name of the signer's certificate (the authority's for a token) */
    int has_signing_time;
    int64_t signing_time;        /* seconds since 1970 UTC: the signing-time attribute, or a token's time */
    const char* digest_algorithm;/* "SHA-256", "SHA-384"...; "" when not known                            */
    lp_asic_level level;
    int timestamped;             /* a signature time-stamp token                                          */
    int64_t timestamp_time;      /* its time; 0 without one                                               */
    lp_check timestamp;          /* that token's imprint is the digest of the signature value, and its    */
                                 /* own signature verifies                                                */
    lp_check digest;             /* the digest it signs (a token's imprint) is that of what it signs: the */
                                 /* data object (ASiC-S) or its manifest (ASiC-E)                         */
    lp_check value;              /* its value verifies with the public key of the signer's certificate    */
    lp_check signing_certificate;/* the signing-certificate attribute names that certificate              */
    lp_check references;         /* ASiC-E: each reference of its manifest has the digest of its file     */
    const char* problems;        /* why checks failed or were not done, "; " between them; "" when none   */
    int counter_signature_of;    /* a counter-signature: the signature whose value it signs (its digest   */
                                 /* check is over that value); -1 otherwise. It covers no data objects.   */
} lp_asic_signature;

typedef struct lp_asic_manifest {
    uint32_t size;
    const char* name;            /* e.g. "META-INF/ASiCManifest.xml"                                      */
    int is_archive;              /* an ASiCArchiveManifest                                                */
    const char* signature_name;  /* the file its SigReference names                                       */
    int signature;               /* that file's signature; -1 when the container lacks it                 */
    int reference_count;         /* lp_asic_manifest_reference                                            */
    lp_check references;         /* each reference names a file of the container with the digest given    */
    const char* problems;        /* "" when none                                                          */
    int is_evidence_record;      /* an ASiCEvidenceRecordManifest: signature_name is an evidence record   */
} lp_asic_manifest;

typedef struct lp_asic_reference {
    uint32_t size;
    const char* uri;             /* as written                                                            */
    const char* mime_type;       /* "" when not given                                                     */
    int object;                  /* the data object it names; -1 for files in META-INF or missing ones    */
    int found;                   /* the container has the file it names                                   */
    int rootfile;                /* marked as the root file                                               */
    lp_check digest;             /* the digest given is that of the file                                  */
} lp_asic_reference;

/* Reads a container from memory (copied) and checks its signatures. name_hint, its file name (may be NULL),
   tells ASiC-S from ASiC-E by the extension (.asics, .scs, .asice, .sce) when there is no mimetype entry and the
   content does not tell. LP_ERR_FORMAT when it is not a ZIP archive, an entry is encrypted, damaged, unsafely
   named, duplicated or too large (or too compressed), the archive holds bytes outside its entries, or it is not
   an ASiC container: neither its mimetype, nor the files in META-INF, nor the extension of name_hint say so.
   A container without signatures, or with another mimetype, opens with the problems noted. */
LP_API lp_status lp_asic_open_memory(lp_context* ctx, const void* data, size_t size, const char* name_hint,
                                     lp_asic** out);
LP_API void lp_asic_close(lp_asic* asic);
LP_API void lp_asic_info_init(lp_asic_info* info);
LP_API lp_status lp_asic_get_info(const lp_asic* asic, lp_asic_info* out);
LP_API int lp_asic_object_count(const lp_asic* asic);
LP_API int lp_asic_signature_count(const lp_asic* asic);
LP_API int lp_asic_manifest_count(const lp_asic* asic);
/* The data object to show: the single object of ASiC-S, else the root file a manifest names, else the first PDF,
   else the only object; -1 when none. A PDF opens with lp_document_open_memory on lp_asic_object_data. */
LP_API int lp_asic_main_object(const lp_asic* asic);
LP_API void lp_asic_object_init(lp_asic_object* object);
LP_API lp_status lp_asic_object_get(const lp_asic* asic, int index, lp_asic_object* out);
/* A data object's bytes copied into buf (up to cap bytes); returns its size, or -1 when there is no such object. */
LP_API int64_t lp_asic_object_data(const lp_asic* asic, int index, void* buf, size_t cap);
LP_API void lp_asic_signature_init(lp_asic_signature* sig);
LP_API lp_status lp_asic_signature_get(const lp_asic* asic, int index, lp_asic_signature* out);
/* The certificates a signature embeds, the signer's first: the k-th one's DER copied into buf (up to cap bytes);
   returns its size, or -1 when there is no k-th certificate. */
LP_API int64_t lp_asic_signature_certificate(const lp_asic* asic, int index, int k, void* buf, size_t cap);
/* The index of the k-th data object a signature covers; -1 when there is none. */
LP_API int lp_asic_signature_covers(const lp_asic* asic, int index, int k);
LP_API void lp_asic_manifest_init(lp_asic_manifest* manifest);
LP_API lp_status lp_asic_manifest_get(const lp_asic* asic, int index, lp_asic_manifest* out);
LP_API void lp_asic_reference_init(lp_asic_reference* ref);
LP_API lp_status lp_asic_manifest_reference(const lp_asic* asic, int index, int k, lp_asic_reference* out);
/* The container's bytes (its ZIP file) copied into buf (up to cap bytes); returns their size. */
LP_API int64_t lp_asic_data(const lp_asic* asic, void* buf, size_t cap);

/* Making containers and signing them. A container is never changed: each step that writes gives a new one, which
   keeps every entry of the one it was given byte for byte, so signatures already there stay as they were. */
typedef struct lp_asic_file {
    size_t size;
    const char* name;            /* its path in the container, UTF-8; not "mimetype" nor in META-INF        */
    const void* data;
    size_t length;
} lp_asic_file;
LP_API void lp_asic_file_init(lp_asic_file* file);
/* A new container of 'count' files, in order: the mimetype entry first (stored), the files deflated. ASiC-S takes
   exactly one file. 'time' dates the entries (seconds since 1970 UTC; 0: 1980-01-01). LP_ERR_ARGUMENT for a name
   that is not a relative file path, is reserved or repeats. */
LP_API lp_status lp_asic_create(lp_context* ctx, int kind, const lp_asic_file* files, int count,
                                int64_t time, lp_asic** out);

/* Signing a container (CAdES baseline B-B, ETSI EN 319 122-1) in steps, as lp_document_sign_prepare: the session
   gives what to sign (LP_SIGN_DATA_ATTRIBUTES, _DIGEST, _DIGEST_INFO), the signature value made wherever the key is
   completes it, and lp_asic_sign_session_write gives the signed container. ASiC-E: a new manifest
   (META-INF/ASiCManifest<N>.xml) lists the data objects signed with their digests, and the signature
   (META-INF/signature<N>.p7s) signs it, beside any signatures already there. ASiC-S: the signature
   (META-INF/signature.p7s) signs the single data object; a container that has a signature takes no other.
   A session can be stored (LP_SIGN_DATA_SESSION) and resumed with lp_asic_sign_session_load, as long as the
   container stays the same. B-T: LP_SIGN_DATA_TIMESTAMP_REQUEST once the value is set, and the reply given to
   lp_asic_sign_session_set_timestamp. The entries added are dated with the signing time (now when there is no
   signing-time attribute). */
typedef struct lp_asic_sign_session lp_asic_sign_session;
/* Commitment types (ETSI EN 319 122-1, commitment-type-indication). */
enum {
    LP_COMMITMENT_NONE = 0,
    LP_COMMITMENT_ORIGIN = 1,    /* proof of origin                                                        */
    LP_COMMITMENT_RECEIPT = 2,   /* proof of receipt                                                       */
    LP_COMMITMENT_DELIVERY = 3,  /* proof of delivery                                                      */
    LP_COMMITMENT_SENDER = 4,    /* proof of sender                                                        */
    LP_COMMITMENT_APPROVAL = 5,  /* proof of approval                                                      */
    LP_COMMITMENT_CREATION = 6   /* proof of creation                                                      */
};
typedef struct lp_asic_sign_options {
    size_t size;
    const char* const* objects;       /* ASiC-E: the names of the data objects to sign; NULL: all of them    */
    int object_count;
    const char* rootfile;             /* the object marked as the root file; NULL: the main object if signed */
    int64_t time;                     /* the signing-time attribute, seconds since 1970 UTC; 0: now; -1: none */
    int digest;                       /* LP_SIGN_SHA*, for the signature and the manifest's digests          */
    int key_type;                     /* LP_SIGN_RSA, LP_SIGN_RSA_PSS or LP_SIGN_ECDSA                        */
    const void* certificate;          /* the signer's certificate, DER                                        */
    size_t certificate_size;
    const void* const* chain;         /* further certificates to embed (the issuers), DER                     */
    const size_t* chain_sizes;
    int chain_count;
    int policy;                       /* LP_SIGN_POLICY_*                                                     */
    int commitment;                   /* LP_COMMITMENT_*                                                      */
    const char* country;              /* signer-location: a country code (ISO 3166), UTF-8; NULL: none        */
    const char* locality;             /* and a locality; NULL: none                                           */
    const char* tsa_policy;           /* the time-stamp policy OID to ask for (LP_SIGN_DATA_TIMESTAMP_REQUEST)  */
} lp_asic_sign_options;
LP_API void lp_asic_sign_options_init(lp_asic_sign_options* options);
/* LP_ERR_ARGUMENT for options out of range, objects the container lacks, a root file not signed, or an ASiC-S
   container that cannot take the signature. */
LP_API lp_status lp_asic_sign_prepare(const lp_asic* asic, const lp_asic_sign_options* options,
                                      lp_asic_sign_session** out);
/* An archive time-stamp (B-LTA), the reply to its LP_SIGN_DATA_TIMESTAMP_REQUEST given to
   lp_asic_sign_session_set_timestamp. ASiC-E: a new archive manifest, META-INF/ASiCArchiveManifest.xml, lists every
   file of the container with its digest, and a time-stamp token (META-INF/timestamp<N>.tst) is over it; an earlier
   archive manifest of that name moves, unchanged, to META-INF/ASiCArchiveManifest<N>.xml, where the new one lists
   it. ASiC-S: an archive-time-stamp-v3 attribute (ETSI EN 319 122-1) is added to the signature, its token carrying
   the ats-hash-index-v3. Adding another later renews it. The signature reaches B-LTA when it is B-LT already
   (lp_asic_validation_apply first). Entries added are dated now. LP_ERR_ARGUMENT for a container without
   signatures, or an ASiC-S signature file that is not a CMS signature of one signer. */
typedef struct lp_asic_timestamp_options {
    size_t size;
    int digest;          /* LP_SIGN_SHA*                                                                    */
    const char* policy;  /* the time-stamp policy OID to ask for; NULL: the authority's                     */
} lp_asic_timestamp_options;
LP_API void lp_asic_timestamp_options_init(lp_asic_timestamp_options* options);
LP_API lp_status lp_asic_timestamp_prepare(const lp_asic* asic, const lp_asic_timestamp_options* options,
                                           lp_asic_sign_session** out);
/* As lp_sign_session_data, with LP_SIGN_DATA_MANIFEST; LP_SIGN_DATA_SIGNATURE gives the signature file's bytes
   (the CMS, or the token of an archive time-stamp). */
LP_API int64_t lp_asic_sign_session_data(const lp_asic_sign_session* session, int what, void* buf, size_t cap);
LP_API lp_status lp_asic_sign_session_load(const void* data, size_t size, lp_asic_sign_session** out);
/* As lp_sign_session_set_signature and lp_sign_session_set_timestamp. */
LP_API lp_status lp_asic_sign_session_set_signature(lp_asic_sign_session* session, const void* signature,
                                                    size_t size, uint32_t flags);
LP_API lp_status lp_asic_sign_session_set_timestamp(lp_asic_sign_session* session, const void* reply, size_t size);
/* The signed container, from 'asic' the container prepared (LP_ERR_ARGUMENT when its bytes are not those
   prepared, or nothing is set yet): its entries as they are and the new ones after them. */
LP_API lp_status lp_asic_sign_session_write(const lp_asic_sign_session* session, const lp_asic* asic,
                                            lp_asic** out);
LP_API void lp_asic_sign_session_close(lp_asic_sign_session* session);
/* Validation data (B-LT) for a container's CAdES signatures, gathered as for a document (lp_validation_*): begin
   lists what the certificates of its signatures and time-stamps need; lp_asic_validation_apply gives a new
   container where signature 'signature' (lp_asic_signature_get; -1: each CAdES signature that is not B-LTA yet)
   holds every certificate, OCSP response and CRL known in its SignedData. Only that signature file
   changes. LP_ERR_ARGUMENT when it is not such a signature, or when nothing would change. */
LP_API lp_status lp_asic_validation_begin(const lp_asic* asic, lp_validation** out);
LP_API lp_status lp_asic_validation_apply(const lp_validation* v, const lp_asic* asic, int signature, lp_asic** out);

/* ---- revisions -------------------------------------------------------------------------------------- */

/* The document's revisions: the original and one per incremental update, oldest first. A revision is the file
   from its start up to the end of an update; lp_signature.revision gives the revision a signature signs.
   A file whose cross-reference was rebuilt, or whose chain of updates cannot be followed, has none. */
typedef struct lp_revisions lp_revisions;

typedef struct lp_revision {
    uint32_t size;
    uint64_t length;   /* bytes of the file up to the end of the revision                            */
    int objects;       /* objects the revision writes                                                */
    int freed;         /* objects the revision marks free                                            */
} lp_revision;

LP_API lp_status lp_document_revisions(lp_document* doc, lp_revisions** out);
LP_API void lp_revisions_close(lp_revisions* revs);
LP_API int lp_revisions_count(const lp_revisions* revs);
LP_API void lp_revision_init(lp_revision* rev);
LP_API lp_status lp_revisions_get(const lp_revisions* revs, int index, lp_revision* out);
/* Opens the document as it was at revision 'index' (from lp_document_revisions): its own document, which reads
   the bytes of 'doc' and keeps it alive until it is closed. password as for lp_document_open_file. */
LP_API lp_status lp_document_open_revision(lp_document* doc, int index, const char* password, lp_document** out);

/* ---- metadata --------------------------------------------------------------------------------------- */

/* A document information entry ("Title", "Author", "Subject", "Keywords", "Creator", "Producer",
   "CreationDate", "ModDate", or any other key) into buf, like lp_document_page_label. Dates are returned as
   written, e.g. "D:20240131120000+01'00'". */
LP_API size_t lp_document_metadata(lp_document* doc, const char* key, char* buf, size_t cap);
/* The XMP metadata packet of the document, like lp_document_page_label; 0 when there is none. */
LP_API size_t lp_document_xmp(lp_document* doc, char* buf, size_t cap);

/* ---- logical structure (tagged PDF) ------------------------------------------------------------------ */

typedef struct lp_structure lp_structure;

/* The structure tree; empty (count 0) when the document is not tagged. */
LP_API lp_status lp_document_structure(lp_document* doc, lp_structure** out);
LP_API void lp_structure_close(lp_structure* structure);
/* Nonzero when the document says it is tagged (/MarkInfo /Marked). */
LP_API int lp_structure_marked(const lp_structure* structure);
LP_API int lp_structure_count(const lp_structure* structure);

/* Elements in depth-first order. Strings live as long as the structure; "" when absent. */
typedef struct lp_struct_element {
    uint32_t size;
    const char* type;        /* as in the file ("H1", "P", "Figure", or a custom type)                      */
    const char* role;        /* the standard type it maps to; "" when none                                  */
    const char* title;
    const char* alt;         /* alternate description (figures, formulas)                                   */
    const char* actual_text; /* replacement text                                                            */
    const char* expansion;   /* of an abbreviation                                                          */
    const char* id;
    const char* lang;        /* own or inherited                                                            */
    int parent;              /* -1 at the top                                                               */
    int depth;
    int page;                /* -1 when not known                                                           */
    int item_count;
    int has_bbox;
    double x0, y0, x1, y1;   /* layout bounding box, when has_bbox                                          */
} lp_struct_element;

LP_API void lp_struct_element_init(lp_struct_element* element);
LP_API lp_status lp_structure_get(const lp_structure* structure, int index, lp_struct_element* out);

typedef enum lp_struct_item_kind {
    LP_STRUCT_ELEMENT = 0,   /* a child element                                                             */
    LP_STRUCT_CONTENT,       /* marked content: the characters (lp_text_char.mcid) and images of a page     */
    LP_STRUCT_OBJECT         /* an object, such as an annotation                                            */
} lp_struct_item_kind;

/* An element's children in order. */
typedef struct lp_struct_item {
    uint32_t size;
    lp_struct_item_kind kind;
    int element;             /* LP_STRUCT_ELEMENT                                                           */
    int page;                /* LP_STRUCT_CONTENT, LP_STRUCT_OBJECT; -1 when not known                      */
    int mcid;                /* LP_STRUCT_CONTENT                                                           */
    int in_form;             /* LP_STRUCT_CONTENT inside a form XObject: not matched by page text           */
    uint32_t object;         /* LP_STRUCT_OBJECT: object number                                             */
} lp_struct_item;

LP_API void lp_struct_item_init(lp_struct_item* item);
LP_API lp_status lp_structure_get_item(const lp_structure* structure, int element, int index, lp_struct_item* out);

/* ---- tools for AI agents ---------------------------------------------------------------------------- */

/* A catalogue of read-only tools over one document, for an AI agent: an application lists them to its model
   and runs the calls the model makes. Tools: document_info, outline, page_text, search, page_layout,
   region_image, annotations, chunks. Pages are numbered from 1 in arguments and results.

   The catalogue as a JSON array of {"name", "description", "inputSchema", "annotations"} (the shape of a
   Model Context Protocol tool). Like lp_text_utf8. */
LP_API size_t lp_tools_json(char* buf, size_t cap);

typedef struct lp_tool_result lp_tool_result;

/* Runs the tool 'name' with 'arguments', a JSON object (NULL or "" for none; unknown members are ignored).
   LP_OK gives a result, also when the tool reports a problem to the model (lp_tool_result_is_error);
   other statuses are failures of the call: unknown tool or arguments that are not a JSON object
   (LP_ERR_ARGUMENT), LP_ERR_CANCELLED, LP_ERR_MEMORY. Calls on the same document may run on several threads
   at once. */
LP_API lp_status lp_tool_call(lp_document* doc, const char* name, const char* arguments, lp_cancel* cancel,
                              lp_tool_result** out);
LP_API void lp_tool_result_close(lp_tool_result* result);
/* The result for the model: JSON, Markdown or a message (UTF-8). Lives as long as the result. */
LP_API const char* lp_tool_result_text(const lp_tool_result* result);
/* 1 when the text tells the model what was wrong with its call (page out of range, missing argument, …). */
LP_API int lp_tool_result_is_error(const lp_tool_result* result);
/* An image that goes with the text (region_image): its bytes and size, NULL when there is none. *mime (may
   be NULL) is set to its type, "image/png". Lives as long as the result. */
LP_API const void* lp_tool_result_image(const lp_tool_result* result, size_t* size, const char** mime);

/* ---- view ------------------------------------------------------------------------------------------- */

/* Tiles for a scrolling, zooming viewer. The app lays the pages out and moves the camera; each frame it tells
   the view what is visible, takes the tiles that are ready (to upload or keep), drops the ones the view
   evicts, and draws the list the view gives. The view renders on its own threads, keeps a preview of every
   page, predicts from the motion, cancels work no longer wanted and keeps memory within the budget.
   The view's functions are called from one thread at a time (the app's drawing thread), except the wake
   callback, which the view calls from its own threads. */

typedef struct lp_view lp_view;

typedef struct lp_view_options {
    uint32_t size;
    int threads;            /* render threads; 0 = one less than the cores (at least 1)                   */
    int tile_size;          /* tile side in pixels; default 256                                           */
    size_t memory_budget;   /* bytes of tile pixels the view and the app hold together; default 256 MB     */
    int preview_size;       /* long side of each page's preview in pixels; default 256; 0 = no previews    */
    lp_pixel_format format; /* default LP_PIXEL_NATIVE                                                    */
    int annotations;        /* LP_ANNOTS_*; default LP_ANNOTS_ALL                                         */
    int intent;             /* lp_intent; default LP_INTENT_VIEW                                          */
    void (*wake)(void* user); /* optional: something is ready to take; called from a render thread        */
    void* user;
    int disk_cache;         /* LP_VIEW_DISK_* bits: what is kept in the context's disk cache, if it has    */
                            /* one, and read back from it; default both                                   */
    int exact_scale;        /* 1 = at rest, the sharp tiles are drawn at the viewport's own scale (a level */
                            /* >= LP_VIEW_EXACT), for screens that must get them pixel for pixel; default 0 */
} lp_view_options;

enum {
    LP_VIEW_DISK_PREVIEWS = 1, /* every page's preview                                                        */
    LP_VIEW_DISK_SCREEN = 2    /* the sharp tiles of the screen, so a document opens again where it was left  */
};

LP_API void lp_view_options_init(lp_view_options* options);
/* The view keeps the document open until lp_view_destroy. */
LP_API lp_status lp_view_create(lp_document* doc, const lp_view_options* options, lp_view** out);
/* Stops the render threads (waits for them), so it must not be called from the wake callback. Pixels the
   view handed out are freed. */
LP_API void lp_view_destroy(lp_view* view);

/* Where each page lies: count rectangles of 4 doubles (x, y, width, height) in layout units, the app's own
   space (for example points at zoom 1, y down). Page i fills rects[i] with its own rotation; pages from count
   on are not shown. Tiles of pages whose rectangle changed size are evicted. When the document's pages are
   arranged (lp_document_arrange_pages), the next lp_view_update takes the new page count: lay the pages out
   again. */
LP_API lp_status lp_view_set_layout(lp_view* view, const double* rects, int count);
/* Pages shown cropped: page i shows the region boxes[4i .. 4i+3] (x0, y0, x1, y1 in page units, for example from
   lp_document_scan_crops) stretched to its layout rectangle, which should have the region's proportions; a region
   of zeros, and pages from count on, show their whole crop box. The tiles of pages whose region changed are
   evicted. */
LP_API lp_status lp_view_set_crops(lp_view* view, const double* boxes, int count);
/* How pages are drawn: background, thin_lines, layers, look, paper, text_darken, contrast, levels, dither
   (matrix, threads, cancel and dither_x/y are the view's), checked as lp_page_render checks them. Previews
   draw lines thinner than a pixel by coverage whatever thin_lines asks, since they are shown enlarged. A change
   evicts every tile. The layers, if any, must stay open until the next lp_view_set_render or lp_view_destroy;
   after changing their state, call lp_view_set_render again. */
LP_API lp_status lp_view_set_render(lp_view* view, const lp_render_params* params);

enum {
    LP_VIEWPORT_MOVING = 1 /* a finger is down or the camera animates: sharp tiles wait for the target    */
};

typedef struct lp_viewport {
    uint32_t size;
    double x, y, width, height;   /* the visible area in layout units                                     */
    double scale;                 /* device pixels per layout unit                                        */
    double vx, vy;                /* motion in layout units per second                                    */
    double target_x, target_y;    /* centre where the motion will stop (fling end, page turn)             */
    double target_scale;          /* scale it will stop at; 0 = no target                                 */
    uint32_t flags;               /* LP_VIEWPORT_*                                                        */
} lp_viewport;

LP_API void lp_viewport_init(lp_viewport* viewport);
/* The visible area changed (or every frame: an unchanged viewport costs little). Reschedules the work. */
LP_API lp_status lp_view_update(lp_view* view, const lp_viewport* viewport);

enum { LP_VIEW_PREVIEW = -100 }; /* lp_view_tile.level of a page's preview                                */
/* Levels from LP_VIEW_EXACT on draw (level - LP_VIEW_EXACT) / 65536 device pixels per layout unit: the
   viewport's scale, with lp_view_options.exact_scale. Placed with the page's origin on a whole device pixel,
   tile (tx, ty) starts tx * tile_size, ty * tile_size pixels from it and maps 1:1 to the screen. */
enum { LP_VIEW_EXACT = 1 << 28 };

typedef struct lp_view_tile {
    uint64_t id;                  /* names the tile until it is evicted; never 0                          */
    int page, level, tx, ty;      /* level n draws 2^(n/2) device pixels per layout unit (see LP_VIEW_EXACT) */
    double x, y, width, height;   /* where the tile goes, in layout units                                 */
    int pixel_width, pixel_height;
    size_t stride;
    lp_pixel_format format;       /* the bytes' order: LP_PIXEL_NATIVE given as the format it stands for    */
    const void* pixels;           /* valid until lp_view_free_pixels, or until lp_view_take_evicted gives */
                                  /* the id                                                               */
} lp_view_tile;

/* Moves up to cap newly finished tiles into out; returns how many. Each is the app's to draw until the view
   evicts it, and counts against the memory budget until then (the app holds a copy or the pixels). */
LP_API int lp_view_take_ready(lp_view* view, lp_view_tile* out, int cap);
/* The app has its own copy (a texture): the view frees the pixels. The tile stays listed for drawing. */
LP_API void lp_view_free_pixels(lp_view* view, uint64_t id);
/* Moves up to cap ids of tiles the app must drop (and never draw again) into out; returns how many. */
LP_API int lp_view_take_evicted(lp_view* view, uint64_t* out, int cap);

typedef struct lp_view_draw {
    uint64_t id;
    double x, y, width, height;   /* destination in layout units (the tile's own rectangle)              */
} lp_view_draw;

enum {
    LP_VIEW_COMPLETE = 1, /* every visible page shows sharp tiles at the viewport's scale (also when no  */
                          /* page is visible)                                                            */
    LP_VIEW_BUSY = 2      /* tiles are being rendered or are queued                                       */
};

/* What to draw for the last viewport, bottom to top: previews, a coarser complete level, then the sharp level
   once every visible tile of it has been taken (all at once, never a mix). Returns how many entries there
   are (they are written up to cap); *state receives LP_VIEW_* bits (may be NULL). Only taken tiles are
   listed. */
LP_API int lp_view_draw_list(lp_view* view, lp_view_draw* out, int cap, uint32_t* state);

/* How hard the view works, changeable at any time (battery saver, heat, a busy app). */
typedef struct lp_view_tuning {
    uint32_t size;
    int threads;     /* render threads at work, 1 to those created; 0 = all                                 */
    int prefetch;    /* screens rendered ahead along the motion, 0-8; default 8 (0: none, the screen only)  */
    int background;  /* 1 = previews of pages away from the screen while nothing else is waiting (default); */
                     /* they wait while the viewport moves                                                  */
} lp_view_tuning;

LP_API void lp_view_tuning_init(lp_view_tuning* tuning);
LP_API lp_status lp_view_tune(lp_view* view, const lp_view_tuning* tuning);

typedef struct lp_view_stats {
    uint32_t size;
    int queued, rendering;        /* tile jobs waiting and running                                         */
    int tiles, previews;          /* tiles and previews the view or the app holds                         */
    size_t bytes;                 /* their pixels, as counted against the budget                          */
    int64_t rendered;             /* tiles and previews rendered since creation                           */
    int64_t cancelled;            /* renders stopped because they were no longer wanted                   */
    double render_ms;             /* average render time of a tile                                        */
    int level;                    /* the sharp level for the last viewport                                */
    int64_t from_disk;            /* tiles and previews read from the disk cache since creation           */
    /* For a developer overlay. Counts are since creation; times in milliseconds.                          */
    int queued_by_priority[4];    /* waiting jobs: 0 screen, 1 zoom target, 2 ahead of the motion,        */
                                  /* 3 background previews                                                */
    int held_back;                /* waiting jobs held back: by the memory budget, or background work     */
                                  /* while the viewport moves                                             */
    size_t budget;                /* the memory budget                                                    */
    size_t pixel_bytes;           /* tile pixels the view itself still holds (not yet freed by the app)   */
    double render_ms_p95, render_ms_max; /* over the last 256 renders                                     */
    double preview_ms;            /* average render time of a preview                                     */
    int64_t page_loads;           /* pages loaded (parsed) to render tiles                                */
    double page_load_ms;          /* their average time                                                   */
    int64_t screen_wanted, screen_present; /* screen tiles wanted at each update, and how many were       */
                                  /* already there: the in-memory hit rate                                */
    int64_t disk_misses;          /* disk cache lookups that found nothing usable                         */
    double disk_read_ms;          /* average time of a disk cache hit                                     */
    uint64_t disk_usage;          /* bytes the context's disk cache uses (0 without one)                  */
    size_t disk_pending;          /* pixel bytes waiting to be written to it                              */
    int64_t updates;              /* lp_view_update calls                                                 */
} lp_view_stats;

LP_API void lp_view_stats_init(lp_view_stats* stats);
LP_API void lp_view_get_stats(lp_view* view, lp_view_stats* out);

/* Every tile and preview the view knows of, for a developer overlay that colours them by state. */
enum {
    LP_TILE_DRAWABLE = 0,  /* the app has taken it                                                        */
    LP_TILE_READY = 1,     /* finished, not taken yet                                                     */
    LP_TILE_RENDERING = 2,
    LP_TILE_QUEUED = 3,
    LP_TILE_HELD_BACK = 4  /* queued, held back by the memory budget or (background) by motion            */
};

typedef struct lp_view_tile_info {
    int page, level, tx, ty;
    double x, y, width, height;   /* where it goes, in layout units                                       */
    int state;                    /* LP_TILE_*                                                            */
    int priority;                 /* 0-3 as in lp_view_stats.queued_by_priority for queued tiles; else -1 */
    int from_disk;                /* drawable or ready: read from the disk cache                         */
    float ms;                     /* drawable or ready: time it took to render or read                    */
} lp_view_tile_info;

/* Writes up to cap entries to out (drawable and ready first, then rendering, then queued in priority order);
   returns how many there are in all. */
LP_API int lp_view_tile_infos(lp_view* view, lp_view_tile_info* out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* LEYENDAPDF_H */
