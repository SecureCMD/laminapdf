/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
   SPDX-License-Identifier: MIT */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#else
#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#endif
#include "mcp.h"

#include <leyendapdf/leyendapdf.h>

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
static void jv_write(sbuf* b, const jv* v) {
    switch (v->t) {
        case J_NULL: sb_puts(b, "null"); break;
        case J_BOOL: sb_puts(b, v->b ? "true" : "false"); break;
        case J_NUM: sb_printf(b, "%.17g", v->n); break;
        case J_STR: sb_json(b, v->s, v->len); break;
        default:
            sb_puts(b, v->t == J_OBJ ? "{" : "[");
            for (size_t i = 0; i < v->len; ++i) {
                if (i) sb_puts(b, ",");
                if (v->t == J_OBJ) {
                    sb_jsons(b, v->k[i]);
                    sb_puts(b, ":");
                }
                jv_write(b, &v->a[i]);
            }
            sb_puts(b, v->t == J_OBJ ? "}" : "]");
    }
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
        fprintf(stderr, "leyenda-mcp: cannot find %s\n", path);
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
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !is_pdf_name(fd.cFileName)) continue;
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
            fprintf(stderr, "leyenda-mcp: cannot find %s\n", paths[i]);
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

static void list_documents(mcp_server* s, sbuf* t) {
    sb_puts(t, "[");
    for (int i = 0; i < s->count; ++i) {
        if (i) sb_puts(t, ",");
        sb_puts(t, "{\"file\":");
        sb_jsons(t, s->files[i].name);
        sb_puts(t, ",\"path\":");
        sb_jsons(t, s->files[i].path);
        sbuf err = {0};
        lp_document* d = open_doc(s, &s->files[i], &err);
        if (d) {
            char title[512];
            sb_printf(t, ",\"pages\":%d", page_count(d));
            if (lp_document_metadata(d, "Title", title, sizeof title) > 0) {
                sb_puts(t, ",\"title\":");
                sb_jsons(t, title);
            }
        } else {
            sb_puts(t, ",\"error\":");
            sb_jsons(t, err.p);
        }
        free(err.p);
        sb_puts(t, "}");
    }
    sb_puts(t, "]");
}

/* The library's tools, each with a "file" argument, after list_documents. */
static char* tools_list(void) {
    sbuf b = {0};
    const size_t n = lp_tools_json(NULL, 0);
    char* json = (char*)malloc(n + 1);
    if (!json) abort();
    lp_tools_json(json, n + 1);
    jv cat;
    const int ok = jparse(json, n, &cat) && cat.t == J_ARR;
    free(json);
    sb_puts(&b, "[{\"name\":\"list_documents\",\"description\":\"The PDF files this server can read, with page "
                "counts and titles.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":"
                "{\"readOnlyHint\":true,\"openWorldHint\":false}}");
    for (size_t i = 0; ok && i < cat.len; ++i) {
        const jv* tool = &cat.a[i];
        sb_puts(&b, ",{");
        for (size_t k = 0; tool->t == J_OBJ && k < tool->len; ++k) {
            if (k) sb_puts(&b, ",");
            sb_jsons(&b, tool->k[k]);
            sb_puts(&b, ":");
            const jv* v = &tool->a[k];
            if (strcmp(tool->k[k], "inputSchema") || v->t != J_OBJ) {
                jv_write(&b, v);
                continue;
            }
            sb_puts(&b, "{");
            for (size_t m = 0; m < v->len; ++m) {
                if (m) sb_puts(&b, ",");
                sb_jsons(&b, v->k[m]);
                sb_puts(&b, ":");
                if (strcmp(v->k[m], "properties") || v->a[m].t != J_OBJ) {
                    jv_write(&b, &v->a[m]);
                    continue;
                }
                sbuf props = {0};
                jv_write(&props, &v->a[m]);
                sb_puts(&b, "{\"file\":{\"type\":\"string\",\"description\":\"A file from list_documents (name or "
                            "path); may be left out when only one file is served\"}");
                if (props.n > 2) sb_puts(&b, ","), sb_put(&b, props.p + 1, props.n - 1);
                else sb_puts(&b, "}");
                free(props.p);
            }
            sb_puts(&b, "}");
        }
        sb_puts(&b, "}");
    }
    if (ok) jv_free(&cat);
    sb_puts(&b, "]");
    return sb_take(&b);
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
        sb_puts(&b, ",\"capabilities\":{\"tools\":{\"listChanged\":false}},\"serverInfo\":{\"name\":\"leyenda-mcp\",\"version\":");
        sb_jsons(&b, lp_version_string());
        sb_puts(&b, "},\"instructions\":");
        sb_jsons(&b, "Reads local PDF files with LeyendaPDF. Start with list_documents; use outline and search to find "
                     "what you need, page_text to read it, page_layout for structure and tables, region_image to look at "
                     "figures or scanned pages. Pages are numbered from 1.");
        sb_puts(&b, "}}");
        reply = sb_take(&b);
    } else if (!strcmp(method, "ping")) {
        begin_result(&b, id);
        sb_puts(&b, "{}}");
        reply = sb_take(&b);
    } else if (!strcmp(method, "tools/list")) {
        char* list = tools_list();
        begin_result(&b, id);
        sb_puts(&b, "{\"tools\":");
        sb_puts(&b, list);
        sb_puts(&b, "}}");
        free(list);
        reply = sb_take(&b);
    } else if (!strcmp(method, "tools/call")) {
        const char* name = jstr(params, "name");
        const jv* args = jget(params, "arguments");
        sbuf text = {0}, image = {0};
        int is_error = 0;
        if (!name) {
            reply = rpc_error(id, -32602, "Missing tool name");
        } else if (args && args->t != J_OBJ && args->t != J_NULL) {
            reply = rpc_error(id, -32602, "\"arguments\" must be an object");
        } else if (!strcmp(name, "list_documents")) {
            list_documents(s, &text);
        } else {
            served* f = find_file(s, jstr(args, "file"), &text);
            lp_document* d = f ? open_doc(s, f, &text) : NULL;
            if (!d) {
                is_error = 1;
            } else {
                sbuf a = {0};
                if (args && args->t == J_OBJ) jv_write(&a, args);
                lp_tool_result* r = NULL;
                const lp_status st = lp_tool_call(d, name, a.p, NULL, &r);
                free(a.p);
                if (st == LP_OK) {
                    size_t n = 0;
                    const void* png = lp_tool_result_image(r, &n, NULL);
                    if (png) base64(&image, (const unsigned char*)png, n);
                    sb_puts(&text, lp_tool_result_text(r));
                    is_error = lp_tool_result_is_error(r);
                    lp_tool_result_close(r);
                } else if (st == LP_ERR_ARGUMENT) {
                    reply = rpc_error(id, -32602, lp_error_message());
                } else {
                    sb_puts(&text, lp_error_message());
                    is_error = 1;
                }
            }
        }
        if (!reply) {
            begin_result(&b, id);
            sb_puts(&b, "{\"content\":[");
            if (image.n) {
                sb_puts(&b, "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"");
                sb_put(&b, image.p, image.n);
                sb_puts(&b, "\"},");
            }
            sb_puts(&b, "{\"type\":\"text\",\"text\":");
            sb_json(&b, text.p ? text.p : "", text.n);
            sb_printf(&b, "}],\"isError\":%s}}", is_error ? "true" : "false");
            reply = sb_take(&b);
        }
        free(text.p);
        free(image.p);
    } else {
        reply = rpc_error(id, -32601, "Method not found");
    }
    jv_free(&m);
    return reply;
}
