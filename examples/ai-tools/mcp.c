/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
   SPDX-License-Identifier: MIT */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#else
#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#endif
#include "mcp.h"

#include <laminapdf/laminapdf.h>
#include <zlib.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#include <limits.h>
#endif

#define MAX_FILES 4096
#define CACHE 4
#define MAX_PAGES_PER_CALL 50

/* ------------------------------------------------------------------------------------------ strings */

typedef struct sbuf {
    char* p;
    size_t n, cap;
} sbuf;

static void sb_put(sbuf* b, const char* s, size_t len) {
    if (b->n + len + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->n + len + 1) c *= 2;
        char* q = (char*)realloc(b->p, c);
        if (!q) abort();
        b->p = q, b->cap = c;
    }
    memcpy(b->p + b->n, s, len);
    b->n += len;
    b->p[b->n] = 0;
}
static void sb_puts(sbuf* b, const char* s) { sb_put(b, s, strlen(s)); }
static void sb_printf(sbuf* b, const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if ((size_t)k < sizeof tmp) {
        sb_put(b, tmp, (size_t)k);
        return;
    }
    char* big = (char*)malloc((size_t)k + 1);
    if (!big) abort();
    va_start(ap, fmt);
    vsnprintf(big, (size_t)k + 1, fmt, ap);
    va_end(ap);
    sb_put(b, big, (size_t)k);
    free(big);
}
/* A JSON string literal of UTF-8 text. */
static void sb_json(sbuf* b, const char* s, size_t len) {
    sb_put(b, "\"", 1);
    size_t run = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        const char* esc = NULL;
        char u[8];
        if (c == '"') esc = "\\\"";
        else if (c == '\\') esc = "\\\\";
        else if (c == '\n') esc = "\\n";
        else if (c == '\r') esc = "\\r";
        else if (c == '\t') esc = "\\t";
        else if (c < 0x20) snprintf(u, sizeof u, "\\u%04x", c), esc = u;
        if (!esc) continue;
        sb_put(b, s + run, i - run);
        sb_puts(b, esc);
        run = i + 1;
    }
    sb_put(b, s + run, len - run);
    sb_put(b, "\"", 1);
}
static void sb_jsons(sbuf* b, const char* s) { sb_json(b, s ? s : "", s ? strlen(s) : 0); }
static char* sb_take(sbuf* b) {
    if (!b->p) sb_put(b, "", 0);
    char* p = b->p;
    b->p = NULL, b->n = b->cap = 0;
    return p;
}

/* -------------------------------------------------------------------------------------------- JSON */

enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct jv {
    int t;
    int b;
    double n;
    char* s;
    size_t len; /* string bytes; array or object members */
    struct jv* a;
    char** k;
} jv;

typedef struct jparser {
    const char *p, *e;
    int depth;
} jparser;

static void jv_free(jv* v) {
    if (!v) return;
    free(v->s);
    if (v->t == J_ARR || v->t == J_OBJ) {
        for (size_t i = 0; i < v->len; ++i) {
            jv_free(&v->a[i]);
            if (v->k) free(v->k[i]);
        }
        free(v->a);
        free(v->k);
    }
    memset(v, 0, sizeof *v);
}

static void jws(jparser* j) {
    while (j->p < j->e && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) ++j->p;
}

static void utf8_put(sbuf* b, uint32_t c) {
    char o[4];
    size_t n;
    if (c < 0x80) o[0] = (char)c, n = 1;
    else if (c < 0x800) o[0] = (char)(0xC0 | c >> 6), o[1] = (char)(0x80 | (c & 63)), n = 2;
    else if (c < 0x10000)
        o[0] = (char)(0xE0 | c >> 12), o[1] = (char)(0x80 | (c >> 6 & 63)), o[2] = (char)(0x80 | (c & 63)), n = 3;
    else
        o[0] = (char)(0xF0 | c >> 18), o[1] = (char)(0x80 | (c >> 12 & 63)), o[2] = (char)(0x80 | (c >> 6 & 63)),
        o[3] = (char)(0x80 | (c & 63)), n = 4;
    sb_put(b, o, n);
}

static int jhex4(jparser* j, uint32_t* out) {
    if (j->e - j->p < 4) return 0;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        char c = *j->p++;
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static int jstring(jparser* j, sbuf* out) {
    if (j->p >= j->e || *j->p != '"') return 0;
    ++j->p;
    while (j->p < j->e) {
        char c = *j->p++;
        if (c == '"') {
            sb_put(out, "", 0);
            return 1;
        }
        if ((unsigned char)c < 0x20) return 0;
        if (c != '\\') {
            sb_put(out, &c, 1);
            continue;
        }
        if (j->p >= j->e) return 0;
        c = *j->p++;
        switch (c) {
            case '"': case '\\': case '/': sb_put(out, &c, 1); break;
            case 'b': sb_puts(out, "\b"); break;
            case 'f': sb_puts(out, "\f"); break;
            case 'n': sb_puts(out, "\n"); break;
            case 'r': sb_puts(out, "\r"); break;
            case 't': sb_puts(out, "\t"); break;
            case 'u': {
                uint32_t u;
                if (!jhex4(j, &u)) return 0;
                if (u >= 0xD800 && u < 0xDC00 && j->e - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                    uint32_t lo;
                    j->p += 2;
                    if (!jhex4(j, &lo)) return 0;
                    if (lo >= 0xDC00 && lo < 0xE000) u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    else u = 0xFFFD;
                } else if (u >= 0xD800 && u < 0xE000) {
                    u = 0xFFFD;
                }
                utf8_put(out, u);
                break;
            }
            default: return 0;
        }
    }
    return 0;
}

static int jvalue(jparser* j, jv* v);

static int jpush(jv* v, size_t* cap, int keyed) {
    if (v->len == *cap) {
        size_t c = *cap ? *cap * 2 : 4;
        jv* a = (jv*)realloc(v->a, c * sizeof *a);
        if (!a) return 0;
        v->a = a;
        if (keyed) {
            char** k = (char**)realloc(v->k, c * sizeof *k);
            if (!k) return 0;
            v->k = k;
        }
        *cap = c;
    }
    memset(&v->a[v->len], 0, sizeof v->a[0]);
    if (keyed) v->k[v->len] = NULL;
    return 1;
}

static int jvalue(jparser* j, jv* v) {
    memset(v, 0, sizeof *v);
    jws(j);
    if (j->p >= j->e || ++j->depth > 64) return 0;
    int ok = 0;
    const char c = *j->p;
    if (c == '{' || c == '[') {
        const int obj = c == '{';
        v->t = obj ? J_OBJ : J_ARR;
        size_t cap = 0;
        ++j->p;
        jws(j);
        if (j->p < j->e && *j->p == (obj ? '}' : ']')) {
            ++j->p;
            ok = 1;
        } else {
            for (;;) {
                if (!jpush(v, &cap, obj)) break;
                if (obj) {
                    sbuf key = {0};
                    jws(j);
                    if (!jstring(j, &key)) {
                        free(key.p);
                        break;
                    }
                    v->k[v->len] = sb_take(&key);
                    jws(j);
                    if (j->p >= j->e || *j->p != ':') {
                        free(v->k[v->len]);
                        break;
                    }
                    ++j->p;
                }
                if (!jvalue(j, &v->a[v->len])) {
                    if (obj) free(v->k[v->len]);
                    jv_free(&v->a[v->len]);
                    break;
                }
                v->len++;
                jws(j);
                if (j->p < j->e && *j->p == ',') {
                    ++j->p;
                    continue;
                }
                if (j->p < j->e && *j->p == (obj ? '}' : ']')) {
                    ++j->p;
                    ok = 1;
                }
                break;
            }
        }
    } else if (c == '"') {
        sbuf s = {0};
        if (jstring(j, &s)) {
            v->t = J_STR;
            v->len = s.n;
            v->s = sb_take(&s);
            ok = 1;
        } else {
            free(s.p);
        }
    } else if (c == 't' && j->e - j->p >= 4 && !memcmp(j->p, "true", 4)) {
        v->t = J_BOOL, v->b = 1, j->p += 4, ok = 1;
    } else if (c == 'f' && j->e - j->p >= 5 && !memcmp(j->p, "false", 5)) {
        v->t = J_BOOL, v->b = 0, j->p += 5, ok = 1;
    } else if (c == 'n' && j->e - j->p >= 4 && !memcmp(j->p, "null", 4)) {
        v->t = J_NULL, j->p += 4, ok = 1;
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        char tmp[64];
        size_t n = 0;
        while (j->p + n < j->e && n < sizeof tmp - 1 && strchr("+-0123456789.eE", j->p[n])) ++n;
        memcpy(tmp, j->p, n);
        tmp[n] = 0;
        char* end;
        v->n = strtod(tmp, &end);
        if (end == tmp + n) {
            v->t = J_NUM;
            j->p += n;
            ok = 1;
        }
    }
    --j->depth;
    if (!ok) jv_free(v);
    return ok;
}

static int jparse(const char* s, size_t len, jv* out) {
    jparser j = {s, s + len, 0};
    if (!jvalue(&j, out)) return 0;
    jws(&j);
    if (j.p != j.e) {
        jv_free(out);
        return 0;
    }
    return 1;
}

static const jv* jget(const jv* o, const char* key) {
    if (!o || o->t != J_OBJ) return NULL;
    for (size_t i = 0; i < o->len; ++i)
        if (!strcmp(o->k[i], key)) return &o->a[i];
    return NULL;
}
static const char* jstr(const jv* o, const char* key) {
    const jv* v = jget(o, key);
    return v && v->t == J_STR ? v->s : NULL;
}
/* An integer argument; def when absent. 0 when present but not a whole number in range. */
static int jint(const jv* o, const char* key, long def, long lo, long hi, long* out) {
    const jv* v = jget(o, key);
    if (!v || v->t == J_NULL) {
        *out = def;
        return 1;
    }
    if (v->t != J_NUM || !(v->n >= (double)lo && v->n <= (double)hi) || v->n != (double)(long)v->n) return 0;
    *out = (long)v->n;
    return 1;
}
static int jbool(const jv* o, const char* key, int def) {
    const jv* v = jget(o, key);
    return v && v->t == J_BOOL ? v->b : def;
}

/* -------------------------------------------------------------------------------------------- server */

typedef struct served {
    char* path; /* canonical */
    char* name; /* file name */
} served;

typedef struct cached {
    served* file;
    lp_document* doc;
    unsigned long used;
} cached;

struct mcp_server {
    lp_context* ctx;
    served files[MAX_FILES];
    int count;
    cached cache[CACHE];
    unsigned long tick;
};

static char* dupstr(const char* s) {
    size_t n = strlen(s) + 1;
    char* d = (char*)malloc(n);
    if (!d) abort();
    memcpy(d, s, n);
    return d;
}

static char* canonical(const char* path) {
#if defined(_WIN32)
    char buf[MAX_PATH * 4];
    return _fullpath(buf, path, sizeof buf) ? dupstr(buf) : NULL;
#else
    char buf[PATH_MAX];
    return realpath(path, buf) ? dupstr(buf) : NULL;
#endif
}

static const char* base_name(const char* p) {
    const char* b = p;
    for (const char* q = p; *q; ++q)
        if (*q == '/' || *q == '\\') b = q + 1;
    return b;
}

static int is_pdf_name(const char* n) {
    size_t l = strlen(n);
    return l > 4 && n[l - 4] == '.' && tolower((unsigned char)n[l - 3]) == 'p' &&
           tolower((unsigned char)n[l - 2]) == 'd' && tolower((unsigned char)n[l - 1]) == 'f';
}

static void add_file(mcp_server* s, const char* path) {
    if (s->count >= MAX_FILES) return;
    char* c = canonical(path);
    if (!c) {
        fprintf(stderr, "lamina-mcp: cannot find %s\n", path);
        return;
    }
    for (int i = 0; i < s->count; ++i)
        if (!strcmp(s->files[i].path, c)) {
            free(c);
            return;
        }
    s->files[s->count].path = c;
    s->files[s->count].name = dupstr(base_name(c));
    s->count++;
}

static void add_folder(mcp_server* s, const char* dir) {
    sbuf p = {0};
#if defined(_WIN32)
    sb_printf(&p, "%s\\*.pdf", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(p.p, &fd);
    free(p.p);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        sbuf f = {0};
        sb_printf(&f, "%s\\%s", dir, fd.cFileName);
        add_file(s, f.p);
        free(f.p);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    (void)p;
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        if (!is_pdf_name(e->d_name)) continue;
        sbuf f = {0};
        sb_printf(&f, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(f.p, &st) == 0 && S_ISREG(st.st_mode)) add_file(s, f.p);
        free(f.p);
    }
    closedir(d);
#endif
}

mcp_server* mcp_create(const char* const* paths, int count) {
    mcp_server* s = (mcp_server*)calloc(1, sizeof *s);
    if (!s) return NULL;
    if (lp_context_create(NULL, &s->ctx) != LP_OK) {
        free(s);
        return NULL;
    }
    for (int i = 0; i < count; ++i) {
        struct stat st;
        if (stat(paths[i], &st) != 0) {
            fprintf(stderr, "lamina-mcp: cannot find %s\n", paths[i]);
            continue;
        }
        if ((st.st_mode & S_IFMT) == S_IFDIR) add_folder(s, paths[i]);
        else add_file(s, paths[i]);
    }
    return s;
}

void mcp_destroy(mcp_server* s) {
    if (!s) return;
    for (int i = 0; i < CACHE; ++i) lp_document_close(s->cache[i].doc);
    for (int i = 0; i < s->count; ++i) free(s->files[i].path), free(s->files[i].name);
    lp_context_destroy(s->ctx);
    free(s);
}

int mcp_file_count(const mcp_server* s) { return s ? s->count : 0; }

/* The served file a "file" argument names: its full path, or its file name when that is unique. */
static served* find_file(mcp_server* s, const char* arg, sbuf* err) {
    if (!arg || !*arg) {
        if (s->count == 1) return &s->files[0];
        sb_puts(err, "Missing argument \"file\" (see list_documents).");
        return NULL;
    }
    served* hit = NULL;
    int n = 0;
    for (int i = 0; i < s->count; ++i) {
        if (!strcmp(s->files[i].path, arg)) return &s->files[i];
        if (!strcmp(s->files[i].name, arg)) hit = &s->files[i], ++n;
    }
    if (n == 1) return hit;
    sb_printf(err, n > 1 ? "Several files are named \"%s\": give the full path (see list_documents)."
                         : "\"%s\" is not one of the files this server was started with (see list_documents).",
              arg);
    return NULL;
}

static lp_document* open_doc(mcp_server* s, served* f, sbuf* err) {
    int slot = 0;
    for (int i = 0; i < CACHE; ++i) {
        if (s->cache[i].file == f && s->cache[i].doc) {
            s->cache[i].used = ++s->tick;
            return s->cache[i].doc;
        }
        if (s->cache[i].used < s->cache[slot].used) slot = i;
    }
    lp_document* d = NULL;
    if (lp_document_open_file(s->ctx, f->path, NULL, &d) != LP_OK) {
        sb_printf(err, "Cannot open %s: %s", f->name, lp_error_message());
        return NULL;
    }
    lp_document_complete_pages(d);
    lp_document_close(s->cache[slot].doc);
    s->cache[slot].file = f;
    s->cache[slot].doc = d;
    s->cache[slot].used = ++s->tick;
    return d;
}

static int page_count(lp_document* d) {
    lp_document_info info;
    lp_document_info_init(&info);
    return lp_document_get_info(d, &info) == LP_OK ? info.page_count : 0;
}

static void put_label(sbuf* b, lp_document* d, int index) {
    char label[128];
    if (lp_document_page_label(d, index, label, sizeof label) > 0) {
        char num[16];
        snprintf(num, sizeof num, "%d", index + 1);
        if (strcmp(label, num) != 0) {
            sb_puts(b, ",\"label\":");
            sb_jsons(b, label);
        }
    }
}

/* ---------------------------------------------------------------------------------------------- PNG */

static uint32_t crc_table[256];
static void crc_init(void) {
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
static uint32_t crc(uint32_t c, const unsigned char* p, size_t n) {
    c ^= 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static void put32(sbuf* b, uint32_t v) {
    unsigned char o[4] = {(unsigned char)(v >> 24), (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v};
    sb_put(b, (const char*)o, 4);
}
static void png_chunk(sbuf* b, const char* type, const unsigned char* data, size_t n) {
    put32(b, (uint32_t)n);
    sb_put(b, type, 4);
    if (n) sb_put(b, (const char*)data, n);
    uint32_t c = crc(0, (const unsigned char*)type, 4);
    c = crc(c, data, n);
    put32(b, c);
}
/* RGB PNG of RGBA pixels, each row with the filter (none, sub, up) that gives the smallest sum. */
static int png_encode(sbuf* out, const uint32_t* rgba, int w, int h) {
    static int init = 0;
    if (!init) crc_init(), init = 1;
    const size_t row = (size_t)w * 3 + 1, raw = row * (size_t)h;
    unsigned char* r = (unsigned char*)malloc(raw);
    unsigned char* cur = (unsigned char*)malloc(row * 4);
    if (!r || !cur) abort();
    unsigned char* prev = cur + row; /* the previous row's RGB, zero above the first */
    memset(prev, 0, row);
    for (int y = 0; y < h; ++y) {
        const unsigned char* s = (const unsigned char*)(rgba + (size_t)y * (size_t)w);
        unsigned char* px = cur;
        for (int x = 0; x < w; ++x, s += 4) *px++ = s[0], *px++ = s[1], *px++ = s[2];
        unsigned char* best = cur + 2 * row;
        unsigned char* tryf = cur + 3 * row;
        unsigned long bestsum = (unsigned long)-1;
        for (int f = 0; f < 3; ++f) {
            unsigned long sum = 0;
            tryf[0] = (unsigned char)f;
            for (size_t i = 0; i + 1 < row; ++i) {
                const unsigned char a = i >= 3 ? cur[i - 3] : 0, v = cur[i];
                const unsigned char d = (unsigned char)(f == 0 ? v : f == 1 ? v - a : v - prev[i]);
                tryf[i + 1] = d;
                sum += d < 128 ? d : 256u - d;
            }
            if (sum < bestsum) {
                bestsum = sum;
                unsigned char* t = best;
                best = tryf, tryf = t;
            }
        }
        memcpy(r + row * (size_t)y, best, row);
        memcpy(prev, cur, row - 1);
    }
    free(cur);
    uLongf zn = compressBound((uLong)raw);
    unsigned char* z = (unsigned char*)malloc(zn);
    if (!z) abort();
    const int ok = compress2(z, &zn, r, (uLong)raw, 6) == Z_OK;
    free(r);
    if (ok) {
        static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        sb_put(out, (const char*)sig, 8);
        unsigned char ihdr[13] = {0};
        for (int i = 0; i < 4; ++i)
            ihdr[i] = (unsigned char)((uint32_t)w >> (24 - 8 * i)), ihdr[4 + i] = (unsigned char)((uint32_t)h >> (24 - 8 * i));
        ihdr[8] = 8, ihdr[9] = 2;
        png_chunk(out, "IHDR", ihdr, 13);
        png_chunk(out, "IDAT", z, zn);
        png_chunk(out, "IEND", NULL, 0);
    }
    free(z);
    return ok;
}

static void base64(sbuf* out, const unsigned char* p, size_t n) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char q[4];
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        const uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8 | p[i + 2];
        q[0] = t[v >> 18], q[1] = t[v >> 12 & 63], q[2] = t[v >> 6 & 63], q[3] = t[v & 63];
        sb_put(out, q, 4);
    }
    if (i < n) {
        const uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0);
        q[0] = t[v >> 18], q[1] = t[v >> 12 & 63], q[2] = i + 1 < n ? t[v >> 6 & 63] : '=', q[3] = '=';
        sb_put(out, q, 4);
    }
}

/* ------------------------------------------------------------------------------------------- tools */

typedef struct tool_out {
    sbuf text;  /* the text content, or the error message */
    sbuf image; /* base64 PNG, when not empty */
} tool_out;

/* Arguments common to the page tools: the document and a 1-based page. */
static lp_document* doc_arg(mcp_server* s, const jv* args, tool_out* o) {
    served* f = find_file(s, jstr(args, "file"), &o->text);
    return f ? open_doc(s, f, &o->text) : NULL;
}

static int page_arg(const jv* args, const char* key, long def, lp_document* d, long* out, tool_out* o) {
    const int n = page_count(d);
    if (!jint(args, key, def, 1, n > 0 ? n : 1, out) || n <= 0) {
        sb_printf(&o->text, "\"%s\" must be a page number from 1 to %d.", key, n);
        return 0;
    }
    return 1;
}

static int t_list_documents(mcp_server* s, const jv* args, tool_out* o) {
    (void)args;
    sb_puts(&o->text, "[");
    for (int i = 0; i < s->count; ++i) {
        if (i) sb_puts(&o->text, ",");
        sb_puts(&o->text, "{\"file\":");
        sb_jsons(&o->text, s->files[i].name);
        sb_puts(&o->text, ",\"path\":");
        sb_jsons(&o->text, s->files[i].path);
        sbuf err = {0};
        lp_document* d = open_doc(s, &s->files[i], &err);
        if (d) {
            char title[512];
            sb_printf(&o->text, ",\"pages\":%d", page_count(d));
            if (lp_document_metadata(d, "Title", title, sizeof title) > 0) {
                sb_puts(&o->text, ",\"title\":");
                sb_jsons(&o->text, title);
            }
        } else {
            sb_puts(&o->text, ",\"error\":");
            sb_jsons(&o->text, err.p);
        }
        free(err.p);
        sb_puts(&o->text, "}");
    }
    sb_puts(&o->text, "]");
    return 1;
}

static int t_document_info(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    if (!d) return 0;
    lp_document_info info;
    lp_document_info_init(&info);
    lp_document_get_info(d, &info);
    sb_printf(&o->text, "{\"pages\":%d,\"pdf_version\":%.1f,\"encrypted\":%s", info.page_count, info.pdf_version,
              info.encrypted ? "true" : "false");
    static const char* keys[] = {"Title", "Author", "Subject", "Keywords", "Creator", "Producer", "CreationDate", "ModDate"};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
        char v[1024];
        if (lp_document_metadata(d, keys[i], v, sizeof v) == 0) continue;
        sb_printf(&o->text, ",\"%c", tolower((unsigned char)keys[i][0]));
        sb_puts(&o->text, keys[i] + 1);
        sb_puts(&o->text, "\":");
        sb_jsons(&o->text, v);
    }
    lp_outline* toc = NULL;
    if (lp_document_outline(d, &toc) == LP_OK) sb_printf(&o->text, ",\"outline_items\":%d", lp_outline_count(toc));
    lp_outline_close(toc);
    lp_structure* st = NULL;
    if (lp_document_structure(d, &st) == LP_OK)
        sb_printf(&o->text, ",\"tagged\":%s", lp_structure_count(st) > 0 ? "true" : "false");
    lp_structure_close(st);
    lp_attachments* at = NULL;
    if (lp_document_attachments(d, &at) == LP_OK && lp_attachments_count(at) > 0) {
        sb_puts(&o->text, ",\"attachments\":[");
        for (int i = 0; i < lp_attachments_count(at); ++i) {
            lp_attachment a;
            lp_attachment_init(&a);
            if (lp_attachments_get(at, i, &a) != LP_OK) continue;
            if (i) sb_puts(&o->text, ",");
            sb_jsons(&o->text, a.name);
        }
        sb_puts(&o->text, "]");
    }
    lp_attachments_close(at);
    lp_page_box box;
    lp_page_box_init(&box);
    if (info.page_count > 0 && lp_document_page_box(d, 0, &box) == LP_OK)
        sb_printf(&o->text, ",\"first_page\":{\"width\":%.1f,\"height\":%.1f,\"rotate\":%d}", box.x1 - box.x0,
                  box.y1 - box.y0, box.rotate);
    sb_puts(&o->text, "}");
    return 1;
}

static int t_outline(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    long max;
    if (!d) return 0;
    if (!jint(args, "max_items", 1000, 1, 100000, &max)) {
        sb_puts(&o->text, "\"max_items\" must be from 1 to 100000.");
        return 0;
    }
    lp_outline* toc = NULL;
    if (lp_document_outline(d, &toc) != LP_OK) {
        sb_puts(&o->text, lp_error_message());
        return 0;
    }
    const int n = lp_outline_count(toc);
    sb_puts(&o->text, "[");
    for (int i = 0; i < n && i < max; ++i) {
        lp_outline_item it;
        lp_action act;
        lp_outline_item_init(&it);
        lp_action_init(&act);
        lp_outline_get(toc, i, &it);
        lp_outline_action(toc, i, &act);
        if (i) sb_puts(&o->text, ",");
        sb_printf(&o->text, "{\"level\":%d,\"title\":", it.depth + 1);
        sb_jsons(&o->text, it.title);
        if (act.page >= 0) sb_printf(&o->text, ",\"page\":%d", act.page + 1);
        else if (act.kind == LP_ACTION_URI && act.uri) sb_puts(&o->text, ",\"uri\":"), sb_jsons(&o->text, act.uri);
        sb_puts(&o->text, "}");
    }
    sb_puts(&o->text, "]");
    if (n > max) sb_printf(&o->text, "\n(%d of %d items; raise max_items for more)", (int)max, n);
    lp_outline_close(toc);
    return 1;
}

/* Loads a page and its text. */
static int load_text(lp_document* d, int index, lp_page** pg, lp_text** tx, tool_out* o) {
    *pg = NULL, *tx = NULL;
    if (lp_page_load(d, index, NULL, pg) != LP_OK || lp_page_text(*pg, tx) != LP_OK) {
        sb_printf(&o->text, "Page %d: %s", index + 1, lp_error_message());
        lp_page_close(*pg);
        return 0;
    }
    return 1;
}

static int t_page_text(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    long first, last, max;
    if (!d || !page_arg(args, "page", 1, d, &first, o) || !page_arg(args, "last_page", first, d, &last, o)) return 0;
    if (last < first) last = first;
    if (last - first >= MAX_PAGES_PER_CALL) last = first + MAX_PAGES_PER_CALL - 1;
    if (!jint(args, "max_chars", 40000, 100, 1000000, &max)) {
        sb_puts(&o->text, "\"max_chars\" must be from 100 to 1000000.");
        return 0;
    }
    const char* fmt = jstr(args, "format");
    const int plain = fmt && !strcmp(fmt, "text");
    const uint32_t flags = jbool(args, "headers_footers", 0) ? LP_MARKDOWN_HEADERS_FOOTERS : 0;
    for (long p = first; p <= last; ++p) {
        lp_page* pg;
        lp_text* tx;
        if (!load_text(d, (int)p - 1, &pg, &tx, o)) return 0;
        char label[64] = "";
        char num[16];
        snprintf(num, sizeof num, "%ld", p);
        lp_document_page_label(d, (int)p - 1, label, sizeof label);
        sb_printf(&o->text, "%s<!-- page %ld%s%s%s -->\n\n", o->text.n ? "\n" : "", p, *label && strcmp(label, num) ? " (" : "",
                  *label && strcmp(label, num) ? label : "", *label && strcmp(label, num) ? ")" : "");
        size_t n = plain ? lp_text_utf8(tx, 0, lp_text_count(tx), NULL, 0) : lp_text_markdown(tx, flags, NULL, 0);
        char* t = (char*)malloc(n + 1);
        if (!t) abort();
        if (plain) lp_text_utf8(tx, 0, lp_text_count(tx), t, n + 1);
        else lp_text_markdown(tx, flags, t, n + 1);
        sb_put(&o->text, t, n);
        if (!n) sb_puts(&o->text, "(no text on this page; it may be a scan or a drawing: try region_image)\n");
        free(t);
        lp_text_close(tx);
        lp_page_close(pg);
        if (o->text.n > (size_t)max) {
            size_t cut = (size_t)max;
            while (cut > 0 && ((unsigned char)o->text.p[cut] & 0xC0) == 0x80) --cut;
            o->text.n = cut;
            o->text.p[cut] = 0;
            sb_printf(&o->text, "\n\n[cut at %ld characters on page %ld; call again with page=%ld]", max, p, p);
            return 1;
        }
    }
    if (last < page_count(d) && args && jget(args, "last_page"))
        sb_printf(&o->text, "\n\n[pages %ld-%ld of %d]", first, last, page_count(d));
    return 1;
}

typedef struct search_ctx {
    sbuf* out;
    lp_document* doc;
    long max;
    int hits;
} search_ctx;

static int on_hit(void* user, int page, int index, int count, const char* snippet, int off, int len) {
    search_ctx* c = (search_ctx*)user;
    if (c->hits >= c->max) return 1;
    if (c->hits++) sb_puts(c->out, ",");
    sb_printf(c->out, "{\"page\":%d", page + 1);
    put_label(c->out, c->doc, page);
    sb_printf(c->out, ",\"char\":%d,\"length\":%d,\"snippet\":", index, count);
    /* the match marked **like this** */
    sbuf t = {0};
    const size_t n = strlen(snippet);
    if (off >= 0 && len >= 0 && (size_t)off + (size_t)len <= n) {
        sb_put(&t, snippet, (size_t)off);
        sb_puts(&t, "**");
        sb_put(&t, snippet + off, (size_t)len);
        sb_puts(&t, "**");
        sb_puts(&t, snippet + off + len);
    } else {
        sb_puts(&t, snippet);
    }
    sb_json(c->out, t.p, t.n);
    free(t.p);
    sb_puts(c->out, "}");
    return 0;
}

static int t_search(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    long first, last, max, context;
    if (!d) return 0;
    const char* q = jstr(args, "query");
    if (!q || !*q) {
        sb_puts(&o->text, "Missing argument \"query\".");
        return 0;
    }
    const int n = page_count(d);
    if (!page_arg(args, "first_page", 1, d, &first, o) || !page_arg(args, "last_page", n, d, &last, o)) return 0;
    if (!jint(args, "max_results", 50, 1, 1000, &max) || !jint(args, "context", 60, 0, 500, &context)) {
        sb_puts(&o->text, "\"max_results\" must be 1-1000 and \"context\" 0-500.");
        return 0;
    }
    lp_search_options so;
    lp_search_options_init(&so);
    so.match_case = jbool(args, "match_case", 0);
    so.whole_word = jbool(args, "whole_word", 0);
    sb_puts(&o->text, "{\"query\":");
    sb_jsons(&o->text, q);
    sb_puts(&o->text, ",\"hits\":[");
    search_ctx c = {&o->text, d, max, 0};
    lp_document_search_snippets(d, q, &so, (int)first - 1, (int)last - 1, (int)context, on_hit, &c, NULL);
    sb_printf(&o->text, "],\"count\":%d%s}", c.hits, c.hits >= max ? ",\"more\":true" : "");
    return 1;
}

static int t_page_layout(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    long p;
    if (!d || !page_arg(args, "page", 1, d, &p, o)) return 0;
    lp_page* pg;
    lp_text* tx;
    if (!load_text(d, (int)p - 1, &pg, &tx, o)) return 0;
    size_t n = lp_text_json(tx, NULL, 0);
    char* t = (char*)malloc(n + 1);
    if (!t) abort();
    lp_text_json(tx, t, n + 1);
    /* the layout's object, with the page's images added before its closing brace */
    if (n && t[n - 1] == '}') {
        sb_put(&o->text, t, n - 1);
        sb_puts(&o->text, ",\"images\":[");
        for (int i = 0; i < lp_page_image_count(pg); ++i) {
            lp_page_image im;
            lp_page_image_init(&im);
            lp_page_get_image(pg, i, &im);
            if (i) sb_puts(&o->text, ",");
            sb_printf(&o->text, "{\"bbox\":[%.1f,%.1f,%.1f,%.1f],\"pixels\":[%d,%d]}", im.x0, im.y0, im.x1, im.y1,
                      im.width, im.height);
        }
        sb_puts(&o->text, "]}");
    } else {
        sb_put(&o->text, t, n);
    }
    free(t);
    lp_text_close(tx);
    lp_page_close(pg);
    return 1;
}

static int t_region_image(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    long p, width;
    if (!d || !page_arg(args, "page", 1, d, &p, o)) return 0;
    if (!jint(args, "width", 1024, 16, 2048, &width)) {
        sb_puts(&o->text, "\"width\" must be from 16 to 2048 pixels.");
        return 0;
    }
    lp_page* pg = NULL;
    lp_load_options lo;
    lp_load_options_init(&lo);
    lo.text = 0;
    if (lp_page_load(d, (int)p - 1, &lo, &pg) != LP_OK) {
        sb_printf(&o->text, "Page %ld: %s", p, lp_error_message());
        return 0;
    }
    lp_page_box box;
    lp_page_box_init(&box);
    lp_page_get_box(pg, &box);
    lp_render_params rp;
    lp_render_params_init(&rp);
    const jv* bb = jget(args, "bbox");
    double r[4] = {box.x0, box.y0, box.x1, box.y1};
    int h;
    if (bb && bb->t == J_ARR) {
        if (bb->len != 4) {
            sb_puts(&o->text, "\"bbox\" must be [x0, y0, x1, y1] in page units (as page_layout gives them).");
            lp_page_close(pg);
            return 0;
        }
        for (int i = 0; i < 4; ++i) {
            if (bb->a[i].t != J_NUM) {
                sb_puts(&o->text, "\"bbox\" must be four numbers.");
                lp_page_close(pg);
                return 0;
            }
        }
        /* in order, and within the page */
        const double ax = bb->a[0].n, ay = bb->a[1].n, bx = bb->a[2].n, by = bb->a[3].n;
        r[0] = ax < bx ? ax : bx, r[2] = ax < bx ? bx : ax, r[1] = ay < by ? ay : by, r[3] = ay < by ? by : ay;
        if (r[0] < box.x0) r[0] = box.x0;
        if (r[1] < box.y0) r[1] = box.y0;
        if (r[2] > box.x1) r[2] = box.x1;
        if (r[3] > box.y1) r[3] = box.y1;
        if (r[2] - r[0] < 1 || r[3] - r[1] < 1) {
            sb_printf(&o->text, "The region is outside the page or smaller than 1 unit; the page is [%.1f, %.1f, %.1f, %.1f].",
                      box.x0, box.y0, box.x1, box.y1);
            lp_page_close(pg);
            return 0;
        }
        h = lp_region_matrix(&box, r[0], r[1], r[2], r[3], (int)width, rp.matrix);
    } else {
        lp_fit_matrix(&box, (int)width, 0, rp.matrix);
        h = lp_fit_height(&box, (int)width);
    }
    if (h > 4096) {  /* a tall region: narrower, to keep the image within 4096 px */
        width = width * 4096 / h;
        if (width < 1) width = 1;
        if (bb && bb->t == J_ARR) h = lp_region_matrix(&box, r[0], r[1], r[2], r[3], (int)width, rp.matrix);
        else lp_fit_matrix(&box, (int)width, 0, rp.matrix), h = lp_fit_height(&box, (int)width);
    }
    if (h <= 0 || h > 4096) {
        sb_puts(&o->text, "The region is empty or too thin.");
        lp_page_close(pg);
        return 0;
    }
    uint32_t* px = (uint32_t*)malloc((size_t)width * (size_t)h * 4);
    if (!px) abort();
    lp_bitmap bm = {px, (int)width, h, (size_t)width * 4, LP_RGBA8};
    const lp_status st = lp_page_render(pg, &rp, &bm);
    lp_page_close(pg);
    if (st != LP_OK) {
        sb_printf(&o->text, "Page %ld: %s", p, lp_error_message());
        free(px);
        return 0;
    }
    sbuf png = {0};
    const int encoded = png_encode(&png, px, (int)width, h);
    free(px);
    if (!encoded) {
        sb_puts(&o->text, "Cannot encode the image.");
        free(png.p);
        return 0;
    }
    base64(&o->image, (const unsigned char*)png.p, png.n);
    free(png.p);
    sb_printf(&o->text, "Page %ld, region [%.1f, %.1f, %.1f, %.1f] in page units, %ld x %d pixels.", p, r[0], r[1], r[2],
              r[3], width, h);
    return 1;
}

typedef struct chunk_ctx {
    sbuf* out;
    long max;
    int n;
} chunk_ctx;

static int on_chunk(void* user, const lp_chunk* c) {
    chunk_ctx* x = (chunk_ctx*)user;
    if (x->n >= x->max) return 1;
    if (x->n++) sb_puts(x->out, ",");
    sb_printf(x->out, "{\"start\":{\"page\":%d,\"char\":%d},\"end\":{\"page\":%d,\"char\":%d}", c->first_page + 1,
              c->first_char, c->last_page + 1, c->end_char);
    if (*c->headings) sb_puts(x->out, ",\"headings\":"), sb_jsons(x->out, c->headings);
    sb_puts(x->out, ",\"text\":");
    sb_jsons(x->out, c->text);
    sb_puts(x->out, "}");
    return 0;
}

static int t_chunks(mcp_server* s, const jv* args, tool_out* o) {
    lp_document* d = doc_arg(s, args, o);
    long first, last, maxc, max;
    if (!d) return 0;
    if (!page_arg(args, "first_page", 1, d, &first, o) || !page_arg(args, "last_page", page_count(d), d, &last, o))
        return 0;
    if (!jint(args, "max_chars", 2000, 0, 100000, &maxc) || !jint(args, "max_chunks", 200, 1, 5000, &max)) {
        sb_puts(&o->text, "\"max_chars\" must be 0-100000 and \"max_chunks\" 1-5000.");
        return 0;
    }
    lp_chunk_options co;
    lp_chunk_options_init(&co);
    const char* mode = jstr(args, "mode");
    co.mode = mode && !strcmp(mode, "blocks") ? LP_CHUNK_BLOCKS : LP_CHUNK_SECTIONS;
    co.max_chars = (int)maxc;
    co.markdown = jbool(args, "markdown", 1);
    sb_puts(&o->text, "{\"chunks\":[");
    chunk_ctx c = {&o->text, max, 0};
    lp_document_chunks(d, &co, (int)first - 1, (int)last - 1, on_chunk, &c, NULL);
    sb_printf(&o->text, "],\"count\":%d%s}", c.n, c.n >= max ? ",\"more\":true" : "");
    return 1;
}

typedef struct tool {
    const char* name;
    int (*run)(mcp_server*, const jv*, tool_out*);
    const char* description;
    const char* schema; /* inputSchema properties and required */
} tool;

#define FILE_PROP "\"file\":{\"type\":\"string\",\"description\":\"A file from list_documents (name or path); optional when only one is served\"}"
#define PAGE_PROP(k, d) "\"" k "\":{\"type\":\"integer\",\"minimum\":1,\"description\":\"" d "\"}"

static const tool tools[] = {
    {"list_documents", t_list_documents, "The PDF files this server can read, with page counts and titles.",
     "\"properties\":{}"},
    {"document_info", t_document_info,
     "Metadata of a PDF: pages, title, author, dates, producer, whether it has an outline or tags, attachments.",
     "\"properties\":{" FILE_PROP "}"},
    {"outline", t_outline, "The document's table of contents (bookmarks): level, title and page of each entry.",
     "\"properties\":{" FILE_PROP ",\"max_items\":{\"type\":\"integer\",\"minimum\":1}}"},
    {"page_text", t_page_text,
     "Text of one page or a range of pages (at most 50), as Markdown with headings, lists and tables, or plain text. "
     "Pages are numbered from 1.",
     "\"properties\":{" FILE_PROP "," PAGE_PROP("page", "First page, from 1") "," PAGE_PROP("last_page", "Last page (default: page)")
     ",\"format\":{\"type\":\"string\",\"enum\":[\"markdown\",\"text\"]},\"headers_footers\":{\"type\":\"boolean\",\"description\":"
     "\"Include running headers and footers\"},\"max_chars\":{\"type\":\"integer\",\"minimum\":100}},\"required\":[\"page\"]"},
    {"search", t_search,
     "Finds text in the document; returns each hit's page, character position and a snippet of the text around it.",
     "\"properties\":{" FILE_PROP ",\"query\":{\"type\":\"string\"},\"match_case\":{\"type\":\"boolean\"},\"whole_word\":"
     "{\"type\":\"boolean\"}," PAGE_PROP("first_page", "From this page") "," PAGE_PROP("last_page", "To this page")
     ",\"max_results\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000},\"context\":{\"type\":\"integer\",\"minimum\":0,"
     "\"description\":\"Characters of context on each side\"}},\"required\":[\"query\"]"},
    {"page_layout", t_page_layout,
     "A page's structure as JSON: its size, and its blocks (heading with level, paragraph, list item, caption, table "
     "cell with row and column, header, footer) with bounding boxes, character ranges, font size and text; and its images "
     "with bounding boxes and pixel sizes. Boxes are in page units (1/72 inch, origin at the bottom left).",
     "\"properties\":{" FILE_PROP "," PAGE_PROP("page", "Page, from 1") "},\"required\":[\"page\"]"},
    {"region_image", t_region_image,
     "Renders a page, or a region of it, as a PNG image: for figures, drawings, scans and anything the text does not "
     "capture.",
     "\"properties\":{" FILE_PROP "," PAGE_PROP("page", "Page, from 1") ",\"bbox\":{\"type\":\"array\",\"items\":{\"type\":"
     "\"number\"},\"minItems\":4,\"maxItems\":4,\"description\":\"x0, y0, x1, y1 in page units, as page_layout gives them; "
     "the whole page when absent\"},\"width\":{\"type\":\"integer\",\"minimum\":16,\"maximum\":2048,\"description\":"
     "\"Image width in pixels (default 1024)\"}},\"required\":[\"page\"]"},
    {"chunks", t_chunks,
     "The document's text in pieces for reading in parts or indexing: by section (from a heading to the next) or by "
     "block, with the headings above each piece and where it starts and ends.",
     "\"properties\":{" FILE_PROP ",\"mode\":{\"type\":\"string\",\"enum\":[\"sections\",\"blocks\"]},\"max_chars\":"
     "{\"type\":\"integer\",\"minimum\":0,\"description\":\"Longest piece (0: no limit; default 2000)\"},\"markdown\":"
     "{\"type\":\"boolean\"}," PAGE_PROP("first_page", "From this page") "," PAGE_PROP("last_page", "To this page")
     ",\"max_chunks\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":5000}}"},
};

/* -------------------------------------------------------------------------------------------- protocol */

static void put_id(sbuf* b, const jv* id) {
    if (!id) sb_puts(b, "null");
    else if (id->t == J_STR) sb_json(b, id->s, id->len);
    else if (id->t == J_NUM) sb_printf(b, "%.17g", id->n);
    else sb_puts(b, "null");
}

static char* rpc_error(const jv* id, int code, const char* message) {
    sbuf b = {0};
    sb_puts(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    put_id(&b, id);
    sb_printf(&b, ",\"error\":{\"code\":%d,\"message\":", code);
    sb_jsons(&b, message);
    sb_puts(&b, "}}");
    return sb_take(&b);
}

static void begin_result(sbuf* b, const jv* id) {
    sb_puts(b, "{\"jsonrpc\":\"2.0\",\"id\":");
    put_id(b, id);
    sb_puts(b, ",\"result\":");
}

char* mcp_handle(mcp_server* s, const char* msg, size_t len) {
    jv m;
    if (!jparse(msg, len, &m)) return rpc_error(NULL, -32700, "Parse error");
    if (m.t != J_OBJ) {
        jv_free(&m);
        return rpc_error(NULL, -32600, "Invalid request");
    }
    const jv* id = jget(&m, "id");
    const char* method = jstr(&m, "method");
    const jv* params = jget(&m, "params");
    char* reply = NULL;
    sbuf b = {0};
    if (!method) {
        reply = NULL;  /* a response to us, or nothing we understand without an id */
        if (id && !jget(&m, "result") && !jget(&m, "error")) reply = rpc_error(id, -32600, "Invalid request");
    } else if (!id) {
        reply = NULL;  /* notification: notifications/initialized, cancelled, ... */
    } else if (!strcmp(method, "initialize")) {
        static const char* known[] = {"2025-06-18", "2025-03-26", "2024-11-05"};
        const char* want = jstr(params, "protocolVersion");
        const char* ver = known[0];
        for (size_t i = 0; want && i < sizeof known / sizeof known[0]; ++i)
            if (!strcmp(want, known[i])) ver = known[i];
        begin_result(&b, id);
        sb_puts(&b, "{\"protocolVersion\":");
        sb_jsons(&b, ver);
        sb_puts(&b, ",\"capabilities\":{\"tools\":{\"listChanged\":false}},\"serverInfo\":{\"name\":\"lamina-mcp\",\"version\":");
        sb_jsons(&b, lp_version_string());
        sb_puts(&b, "},\"instructions\":");
        sb_jsons(&b, "Reads local PDF files with LaminaPDF. Start with list_documents; use outline and search to find "
                     "what you need, page_text to read it, page_layout for structure and tables, region_image to look at "
                     "figures or scanned pages. Pages are numbered from 1.");
        sb_puts(&b, "}}");
        reply = sb_take(&b);
    } else if (!strcmp(method, "ping")) {
        begin_result(&b, id);
        sb_puts(&b, "{}}");
        reply = sb_take(&b);
    } else if (!strcmp(method, "tools/list")) {
        begin_result(&b, id);
        sb_puts(&b, "{\"tools\":[");
        for (size_t i = 0; i < sizeof tools / sizeof tools[0]; ++i) {
            if (i) sb_puts(&b, ",");
            sb_puts(&b, "{\"name\":");
            sb_jsons(&b, tools[i].name);
            sb_puts(&b, ",\"description\":");
            sb_jsons(&b, tools[i].description);
            sb_puts(&b, ",\"inputSchema\":{\"type\":\"object\",");
            sb_puts(&b, tools[i].schema);
            sb_puts(&b, "},\"annotations\":{\"readOnlyHint\":true,\"openWorldHint\":false}}");
        }
        sb_puts(&b, "]}}");
        reply = sb_take(&b);
    } else if (!strcmp(method, "tools/call")) {
        const char* name = jstr(params, "name");
        const jv* args = jget(params, "arguments");
        const tool* t = NULL;
        for (size_t i = 0; name && i < sizeof tools / sizeof tools[0]; ++i)
            if (!strcmp(tools[i].name, name)) t = &tools[i];
        if (!t) {
            reply = rpc_error(id, -32602, "Unknown tool");
        } else if (args && args->t != J_OBJ) {
            reply = rpc_error(id, -32602, "\"arguments\" must be an object");
        } else {
            tool_out o = {{0}, {0}};
            const int ok = t->run(s, args, &o);
            begin_result(&b, id);
            sb_puts(&b, "{\"content\":[");
            if (ok && o.image.n) {
                sb_puts(&b, "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"");
                sb_put(&b, o.image.p, o.image.n);
                sb_puts(&b, "\"},");
            }
            sb_puts(&b, "{\"type\":\"text\",\"text\":");
            sb_json(&b, o.text.p ? o.text.p : "", o.text.n);
            sb_printf(&b, "}],\"isError\":%s}}", ok ? "false" : "true");
            free(o.text.p);
            free(o.image.p);
            reply = sb_take(&b);
        }
    } else {
        reply = rpc_error(id, -32601, "Method not found");
    }
    jv_free(&m);
    return reply;
}
