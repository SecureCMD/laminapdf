/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
 * SPDX-License-Identifier: MIT
 *
 * JNI functions of com.securecmd.laminapdf.Native over the LaminaPDF C API.
 *
 * Strings cross the boundary as UTF-8 byte arrays. Failures throw LaminaException with the lp_status code
 * and lp_error_message(). Handles are passed as jlong.
 */
#include <jni.h>
#include <laminapdf/laminapdf.h>

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define FN(name) JNICALL Java_com_securecmd_laminapdf_Native_##name
#define PTR(type, h) ((type*)(intptr_t)(h))
#define HANDLE(p) ((jlong)(intptr_t)(p))

static struct {
    jclass exception;
    jmethodID exception_init;
    jmethodID search_hit;
    jmethodID chunk_found;
    jmethodID outline_item;
    jmethodID tool_result;
} g;

static jclass global_class(JNIEnv* env, const char* name) {
    jclass local = (*env)->FindClass(env, name);
    jclass global;
    if (!local) return NULL;
    global = (jclass)(*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);
    return global;
}

static jmethodID method_of(JNIEnv* env, const char* class_name, const char* name, const char* signature) {
    jclass c = (*env)->FindClass(env, class_name);
    jmethodID m;
    if (!c) return NULL;
    m = (*env)->GetMethodID(env, c, name, signature);
    (*env)->DeleteLocalRef(env, c);
    return m;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    JNIEnv* env = NULL;
    (void)reserved;
    if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    g.exception = global_class(env, "com/securecmd/laminapdf/LaminaException");
    if (!g.exception) return JNI_ERR;
    g.exception_init = (*env)->GetMethodID(env, g.exception, "<init>", "(I[B)V");
    g.search_hit = method_of(env, "com/securecmd/laminapdf/SearchSink", "hit", "(III[BII)Z");
    g.chunk_found = method_of(env, "com/securecmd/laminapdf/ChunkSink", "chunk", "([B[BIIIIIIZ)Z");
    g.outline_item = method_of(env, "com/securecmd/laminapdf/OutlineSink", "item", "([BIIIIZZZII[B)V");
    g.tool_result = method_of(env, "com/securecmd/laminapdf/ToolSink", "result", "([BZ[B[B)V");
    if (!g.exception_init || !g.search_hit || !g.chunk_found || !g.outline_item || !g.tool_result) return JNI_ERR;
    return JNI_VERSION_1_6;
}

/* ---- helpers ------------------------------------------------------------------------------------------ */

static jbyteArray bytes_of(JNIEnv* env, const char* s, size_t n) {
    jbyteArray a;
    if (n > (size_t)INT_MAX) n = 0;
    a = (*env)->NewByteArray(env, (jsize)n);
    if (a && n) (*env)->SetByteArrayRegion(env, a, 0, (jsize)n, (const jbyte*)s);
    return a;
}

static jbyteArray string_of(JNIEnv* env, const char* s) { return s ? bytes_of(env, s, strlen(s)) : NULL; }

/* Throws LaminaException(status, message), unless an exception is already pending. */
static void throw_message(JNIEnv* env, lp_status status, const char* text) {
    jbyteArray message;
    jobject ex;
    if ((*env)->ExceptionCheck(env)) return;
    message = string_of(env, text ? text : "");
    if (!message) return;
    ex = (*env)->NewObject(env, g.exception, g.exception_init, (jint)status, message);
    if (ex) (*env)->Throw(env, (jthrowable)ex);
}

/* Throws LaminaException(status, lp_error_message()). */
static void throw_status(JNIEnv* env, lp_status status) { throw_message(env, status, lp_error_message()); }

/* A NUL-terminated copy of a UTF-8 byte array; NULL for a null array. Sets *failed when out of memory. */
static char* cstring(JNIEnv* env, jbyteArray a, int* failed) {
    jsize n;
    char* s;
    if (!a) return NULL;
    n = (*env)->GetArrayLength(env, a);
    s = (char*)malloc((size_t)n + 1);
    if (!s) {
        *failed = 1;
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte*)s);
    s[n] = 0;
    return s;
}

/* Functions that write a NUL-terminated string into a buffer and return the bytes it needs. */
typedef size_t (*fetch_fn)(const void* arg, char* buf, size_t cap);

/* The whole string as a byte array; NULL when it is empty and empty_is_null is set. */
static jbyteArray fetch(JNIEnv* env, fetch_fn fn, const void* arg, int empty_is_null) {
    size_t n = fn(arg, NULL, 0), m;
    char* buf;
    jbyteArray a;
    if (n == 0) return empty_is_null ? NULL : (*env)->NewByteArray(env, 0);
    if (n >= (size_t)INT_MAX) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    buf = (char*)malloc(n + 1);
    if (!buf) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    m = fn(arg, buf, n + 1);
    a = bytes_of(env, buf, m < n ? m : n);
    free(buf);
    return a;
}

static void box_out(JNIEnv* env, const lp_page_box* b, jdoubleArray out) {
    jdouble v[5];
    v[0] = b->x0;
    v[1] = b->y0;
    v[2] = b->x1;
    v[3] = b->y1;
    v[4] = b->rotate;
    (*env)->SetDoubleArrayRegion(env, out, 0, 5, v);
}

static void box_in(JNIEnv* env, jdoubleArray in, lp_page_box* b) {
    jdouble v[5];
    (*env)->GetDoubleArrayRegion(env, in, 0, 5, v);
    lp_page_box_init(b);
    b->x0 = v[0];
    b->y0 = v[1];
    b->x1 = v[2];
    b->y1 = v[3];
    b->rotate = (int)v[4];
}

/* ---- library ------------------------------------------------------------------------------------------ */

JNIEXPORT jint FN(version)(JNIEnv* env, jclass cls) {
    (void)env;
    (void)cls;
    return (jint)lp_version();
}

JNIEXPORT jbyteArray FN(versionString)(JNIEnv* env, jclass cls) {
    (void)cls;
    return string_of(env, lp_version_string());
}

static size_t tools_json(const void* arg, char* buf, size_t cap) {
    (void)arg;
    return lp_tools_json(buf, cap);
}

JNIEXPORT jbyteArray FN(toolsJson)(JNIEnv* env, jclass cls) {
    (void)cls;
    return fetch(env, tools_json, NULL, 0);
}

/* ---- context ------------------------------------------------------------------------------------------ */

JNIEXPORT jlong FN(contextCreate)(JNIEnv* env, jclass cls, jint threads, jbyteArray font_dir, jlong cache_budget) {
    lp_context_options o;
    lp_context* ctx = NULL;
    lp_status s;
    int failed = 0;
    char* dir = cstring(env, font_dir, &failed);
    (void)cls;
    if (failed) return 0;
    lp_context_options_init(&o);
    o.threads = threads;
    o.font_dir = dir;
    o.cache_budget = cache_budget > 0 ? (size_t)cache_budget : 0;
    s = lp_context_create(&o, &ctx);
    free(dir);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(ctx);
}

JNIEXPORT void FN(contextDestroy)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_context_destroy(PTR(lp_context, h));
}

JNIEXPORT void FN(contextTrim)(JNIEnv* env, jclass cls, jlong h, jlong target) {
    (void)env;
    (void)cls;
    lp_context_trim(PTR(lp_context, h), target > 0 ? (size_t)target : 0);
}

/* ---- cancellation ------------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(cancelCreate)(JNIEnv* env, jclass cls) {
    lp_cancel* c = NULL;
    lp_status s = lp_cancel_create(&c);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(c);
}

JNIEXPORT void FN(cancelFire)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_cancel_fire(PTR(lp_cancel, h));
}

JNIEXPORT void FN(cancelReset)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_cancel_reset(PTR(lp_cancel, h));
}

JNIEXPORT void FN(cancelDestroy)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_cancel_destroy(PTR(lp_cancel, h));
}

/* ---- document ----------------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(documentOpenFile)(JNIEnv* env, jclass cls, jlong ctx, jbyteArray path, jbyteArray password) {
    lp_document* doc = NULL;
    lp_status s;
    int failed = 0;
    char* p = cstring(env, path, &failed);
    char* pw = failed ? NULL : cstring(env, password, &failed);
    (void)cls;
    if (failed) {
        free(p);
        return 0;
    }
    s = lp_document_open_file(PTR(lp_context, ctx), p, pw, &doc);
    free(p);
    free(pw);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(doc);
}

static void release_memory(void* user) { free(user); }

JNIEXPORT jlong FN(documentOpenMemory)(JNIEnv* env, jclass cls, jlong ctx, jbyteArray data, jbyteArray password) {
    lp_document* doc = NULL;
    lp_status s;
    int failed = 0;
    const jsize n = (*env)->GetArrayLength(env, data);
    void* copy = malloc(n > 0 ? (size_t)n : 1);
    char* pw;
    (void)cls;
    if (!copy) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    if (!ctx) { /* lp_document_open_memory would not release the copy */
        free(copy);
        throw_message(env, LP_ERR_ARGUMENT, "null argument");
        return 0;
    }
    (*env)->GetByteArrayRegion(env, data, 0, n, (jbyte*)copy);
    pw = cstring(env, password, &failed);
    if (failed) {
        free(copy);
        return 0;
    }
    /* The copy belongs to the document from here on, also when opening fails. */
    s = lp_document_open_memory(PTR(lp_context, ctx), copy, (size_t)n, pw, release_memory, copy, &doc);
    free(pw);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(doc);
}

JNIEXPORT void FN(documentClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_document_close(PTR(lp_document, h));
}

JNIEXPORT void FN(documentInfo)(JNIEnv* env, jclass cls, jlong h, jdoubleArray out) {
    lp_document_info info;
    lp_status s;
    jdouble v[6];
    (void)cls;
    lp_document_info_init(&info);
    s = lp_document_get_info(PTR(lp_document, h), &info);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    v[0] = info.page_count;
    v[1] = info.pages_complete;
    v[2] = info.encrypted;
    v[3] = info.repaired;
    v[4] = info.permissions;
    v[5] = info.pdf_version;
    (*env)->SetDoubleArrayRegion(env, out, 0, 6, v);
}

JNIEXPORT void FN(documentCompletePages)(JNIEnv* env, jclass cls, jlong h) {
    lp_status s = lp_document_complete_pages(PTR(lp_document, h));
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jbyteArray FN(documentFingerprint)(JNIEnv* env, jclass cls, jlong h) {
    char fp[65];
    lp_status s = lp_document_fingerprint(PTR(lp_document, h), fp);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    fp[64] = 0;
    return string_of(env, fp);
}

typedef struct doc_key {
    lp_document* doc;
    const char* key;
    int index;
} doc_key;

static size_t metadata_fn(const void* arg, char* buf, size_t cap) {
    const doc_key* k = (const doc_key*)arg;
    return lp_document_metadata(k->doc, k->key, buf, cap);
}

static size_t xmp_fn(const void* arg, char* buf, size_t cap) {
    return lp_document_xmp(((const doc_key*)arg)->doc, buf, cap);
}

static size_t label_fn(const void* arg, char* buf, size_t cap) {
    const doc_key* k = (const doc_key*)arg;
    return lp_document_page_label(k->doc, k->index, buf, cap);
}

JNIEXPORT jbyteArray FN(documentMetadata)(JNIEnv* env, jclass cls, jlong h, jbyteArray key) {
    doc_key k;
    jbyteArray r;
    int failed = 0;
    char* name = cstring(env, key, &failed);
    (void)cls;
    if (failed) return NULL;
    k.doc = PTR(lp_document, h);
    k.key = name;
    k.index = 0;
    r = fetch(env, metadata_fn, &k, 1);
    free(name);
    return r;
}

JNIEXPORT jbyteArray FN(documentXmp)(JNIEnv* env, jclass cls, jlong h) {
    doc_key k;
    (void)cls;
    k.doc = PTR(lp_document, h);
    k.key = NULL;
    k.index = 0;
    return fetch(env, xmp_fn, &k, 1);
}

JNIEXPORT jbyteArray FN(documentPageLabel)(JNIEnv* env, jclass cls, jlong h, jint index) {
    doc_key k;
    (void)cls;
    k.doc = PTR(lp_document, h);
    k.key = NULL;
    k.index = index;
    return fetch(env, label_fn, &k, 1);
}

JNIEXPORT jint FN(documentPageFromLabel)(JNIEnv* env, jclass cls, jlong h, jbyteArray label) {
    int failed = 0, r;
    char* s = cstring(env, label, &failed);
    (void)cls;
    if (failed) return -1;
    r = lp_document_page_from_label(PTR(lp_document, h), s ? s : "");
    free(s);
    return r;
}

JNIEXPORT void FN(documentPageBox)(JNIEnv* env, jclass cls, jlong h, jint index, jdoubleArray out) {
    lp_page_box b;
    lp_status s;
    (void)cls;
    lp_page_box_init(&b);
    s = lp_document_page_box(PTR(lp_document, h), index, &b);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    box_out(env, &b, out);
}

JNIEXPORT void FN(documentOutline)(JNIEnv* env, jclass cls, jlong h, jobject sink) {
    lp_outline* o = NULL;
    lp_status s = lp_document_outline(PTR(lp_document, h), &o);
    int i, n;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    n = lp_outline_count(o);
    for (i = 0; i < n && !(*env)->ExceptionCheck(env); ++i) {
        lp_outline_item it;
        lp_action a;
        jbyteArray title, uri;
        lp_outline_item_init(&it);
        lp_action_init(&a);
        s = lp_outline_get(o, i, &it);
        if (s != LP_OK) {
            throw_status(env, s);
            break;
        }
        if (lp_outline_action(o, i, &a) != LP_OK) lp_action_init(&a);
        title = string_of(env, it.title ? it.title : "");
        uri = a.kind == LP_ACTION_URI ? string_of(env, a.uri) : NULL;
        if (!(*env)->ExceptionCheck(env))
            (*env)->CallVoidMethod(env, sink, g.outline_item, title, (jint)it.depth, (jint)it.parent, (jint)it.next,
                                   (jint)it.child_count, (jboolean)(it.open != 0), (jboolean)(it.bold != 0),
                                   (jboolean)(it.italic != 0), (jint)a.kind, (jint)a.page, uri);
        if (title) (*env)->DeleteLocalRef(env, title);
        if (uri) (*env)->DeleteLocalRef(env, uri);
    }
    lp_outline_close(o);
}

static void search_options(lp_search_options* o, jboolean match_case, jboolean diacritics, jboolean whole_word) {
    lp_search_options_init(o);
    o->match_case = match_case ? 1 : 0;
    o->match_diacritics = diacritics ? 1 : 0;
    o->whole_word = whole_word ? 1 : 0;
}

typedef struct callback {
    JNIEnv* env;
    jobject sink;
} callback;

static int on_search_hit(void* user, int page, int match_index, int match_count, const char* snippet,
                         int match_offset, int match_length) {
    const callback* c = (const callback*)user;
    JNIEnv* env = c->env;
    jbyteArray text = string_of(env, snippet ? snippet : "");
    jboolean more;
    if (!text) return 1;
    more = (*env)->CallBooleanMethod(env, c->sink, g.search_hit, (jint)page, (jint)match_index, (jint)match_count,
                                     text, (jint)match_offset, (jint)match_length);
    (*env)->DeleteLocalRef(env, text);
    return (*env)->ExceptionCheck(env) || !more;
}

JNIEXPORT void FN(documentSearch)(JNIEnv* env, jclass cls, jlong h, jbyteArray query, jboolean match_case,
                                  jboolean diacritics, jboolean whole_word, jint first, jint last, jint context,
                                  jlong cancel, jobject sink) {
    lp_search_options o;
    callback c;
    lp_status s;
    int failed = 0;
    char* q = cstring(env, query, &failed);
    (void)cls;
    if (failed) return;
    search_options(&o, match_case, diacritics, whole_word);
    c.env = env;
    c.sink = sink;
    s = lp_document_search_snippets(PTR(lp_document, h), q ? q : "", &o, first, last, context, on_search_hit, &c,
                                    PTR(lp_cancel, cancel));
    free(q);
    if (s != LP_OK) throw_status(env, s);
}

static int on_chunk(void* user, const lp_chunk* k) {
    const callback* c = (const callback*)user;
    JNIEnv* env = c->env;
    jbyteArray text = string_of(env, k->text ? k->text : "");
    jbyteArray headings = text ? string_of(env, k->headings ? k->headings : "") : NULL;
    jboolean more = JNI_FALSE;
    if (headings)
        more = (*env)->CallBooleanMethod(env, c->sink, g.chunk_found, text, headings, (jint)k->kind, (jint)k->level,
                                         (jint)k->first_page, (jint)k->first_char, (jint)k->last_page,
                                         (jint)k->end_char, (jboolean)(k->continued != 0));
    if (text) (*env)->DeleteLocalRef(env, text);
    if (headings) (*env)->DeleteLocalRef(env, headings);
    return (*env)->ExceptionCheck(env) || !more;
}

JNIEXPORT void FN(documentChunks)(JNIEnv* env, jclass cls, jlong h, jint mode, jint max_chars, jboolean markdown,
                                  jboolean headers_footers, jint first, jint last, jlong cancel, jobject sink) {
    lp_chunk_options o;
    callback c;
    lp_status s;
    (void)cls;
    lp_chunk_options_init(&o);
    o.mode = mode;
    o.max_chars = max_chars;
    o.markdown = markdown ? 1 : 0;
    o.headers_footers = headers_footers ? 1 : 0;
    c.env = env;
    c.sink = sink;
    s = lp_document_chunks(PTR(lp_document, h), &o, first, last, on_chunk, &c, PTR(lp_cancel, cancel));
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(toolCall)(JNIEnv* env, jclass cls, jlong h, jbyteArray name, jbyteArray arguments, jlong cancel,
                            jobject sink) {
    lp_tool_result* r = NULL;
    lp_status s;
    int failed = 0;
    char* n = cstring(env, name, &failed);
    char* args = failed ? NULL : cstring(env, arguments, &failed);
    jbyteArray text, image = NULL, mime_bytes = NULL;
    const void* png;
    const char* mime = NULL;
    size_t size = 0;
    (void)cls;
    if (failed) {
        free(n);
        return;
    }
    s = lp_tool_call(PTR(lp_document, h), n ? n : "", args, PTR(lp_cancel, cancel), &r);
    free(n);
    free(args);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    text = string_of(env, lp_tool_result_text(r) ? lp_tool_result_text(r) : "");
    png = lp_tool_result_image(r, &size, &mime);
    if (text && png && size > 0) {
        image = (*env)->NewByteArray(env, size > (size_t)INT_MAX ? 0 : (jsize)size);
        if (image) (*env)->SetByteArrayRegion(env, image, 0, (*env)->GetArrayLength(env, image), (const jbyte*)png);
        mime_bytes = image ? string_of(env, mime ? mime : "") : NULL;
    }
    if (text && !(*env)->ExceptionCheck(env))
        (*env)->CallVoidMethod(env, sink, g.tool_result, text, (jboolean)(lp_tool_result_is_error(r) != 0), image,
                               mime_bytes);
    lp_tool_result_close(r);
}

/* ---- page --------------------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(pageLoad)(JNIEnv* env, jclass cls, jlong doc, jint index, jboolean annotations, jboolean text,
                             jlong cancel) {
    lp_load_options o;
    lp_page* page = NULL;
    lp_status s;
    (void)cls;
    lp_load_options_init(&o);
    o.annotations = annotations ? 1 : 0;
    o.text = text ? 1 : 0;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_page_load(PTR(lp_document, doc), index, &o, &page);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(page);
}

JNIEXPORT void FN(pageClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_page_close(PTR(lp_page, h));
}

JNIEXPORT void FN(pageBox)(JNIEnv* env, jclass cls, jlong h, jdoubleArray out) {
    lp_page_box b;
    lp_status s;
    (void)cls;
    lp_page_box_init(&b);
    s = lp_page_get_box(PTR(lp_page, h), &b);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    box_out(env, &b, out);
}

JNIEXPORT jint FN(pageDropped)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jint)lp_page_dropped(PTR(lp_page, h));
}

JNIEXPORT void FN(fitMatrix)(JNIEnv* env, jclass cls, jdoubleArray box, jint width, jdouble zoom, jdoubleArray out) {
    lp_page_box b;
    double m[6];
    (void)cls;
    box_in(env, box, &b);
    lp_fit_matrix(&b, width, zoom, m);
    (*env)->SetDoubleArrayRegion(env, out, 0, 6, m);
}

JNIEXPORT jint FN(fitHeight)(JNIEnv* env, jclass cls, jdoubleArray box, jint width) {
    lp_page_box b;
    (void)cls;
    box_in(env, box, &b);
    return lp_fit_height(&b, width);
}

JNIEXPORT jint FN(regionMatrix)(JNIEnv* env, jclass cls, jdoubleArray box, jdouble x0, jdouble y0, jdouble x1,
                                jdouble y1, jint width, jdoubleArray out) {
    lp_page_box b;
    double m[6] = {0, 0, 0, 0, 0, 0};
    int height;
    (void)cls;
    box_in(env, box, &b);
    height = lp_region_matrix(&b, x0, y0, x1, y1, width, m);
    (*env)->SetDoubleArrayRegion(env, out, 0, 6, m);
    return height;
}

static lp_status render(JNIEnv* env, jlong h, void* pixels, jint width, jint height, jint stride, jint format,
                        jdoubleArray matrix, jint background, jint threads, jboolean thin_lines, jlong cancel) {
    lp_render_params p;
    lp_bitmap b;
    lp_render_params_init(&p);
    (*env)->GetDoubleArrayRegion(env, matrix, 0, 6, p.matrix);
    p.background = (uint32_t)background;
    p.threads = threads;
    p.thin_lines = thin_lines ? 1 : 0;
    p.cancel = PTR(lp_cancel, cancel);
    b.pixels = pixels;
    b.width = width;
    b.height = height;
    b.stride = (size_t)stride;
    b.format = (lp_pixel_format)format;
    return lp_page_render(PTR(lp_page, h), &p, &b);
}

static int bitmap_fits(jint width, jint height, jint stride, jlong capacity) {
    return width > 0 && height > 0 && stride >= 4 && (int64_t)stride / 4 >= width &&
           (int64_t)stride * height <= (int64_t)capacity;
}

JNIEXPORT void FN(pageRender)(JNIEnv* env, jclass cls, jlong h, jbyteArray pixels, jint width, jint height,
                              jint stride, jint format, jdoubleArray matrix, jint background, jint threads,
                              jboolean thin_lines, jlong cancel) {
    jbyte* px;
    lp_status s;
    (void)cls;
    if (!bitmap_fits(width, height, stride, (*env)->GetArrayLength(env, pixels))) {
        throw_message(env, LP_ERR_ARGUMENT, "bitmap size, stride or buffer capacity out of range");
        return;
    }
    px = (*env)->GetByteArrayElements(env, pixels, NULL);
    if (!px) return;
    s = render(env, h, px, width, height, stride, format, matrix, background, threads, thin_lines, cancel);
    (*env)->ReleaseByteArrayElements(env, pixels, px, 0);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(pageRenderBuffer)(JNIEnv* env, jclass cls, jlong h, jobject buffer, jint width, jint height,
                                    jint stride, jint format, jdoubleArray matrix, jint background, jint threads,
                                    jboolean thin_lines, jlong cancel) {
    void* px = (*env)->GetDirectBufferAddress(env, buffer);
    const jlong capacity = (*env)->GetDirectBufferCapacity(env, buffer);
    lp_status s;
    (void)cls;
    if (!px || !bitmap_fits(width, height, stride, capacity)) {
        throw_message(env, LP_ERR_ARGUMENT, "bitmap size, stride or buffer capacity out of range");
        return;
    }
    s = render(env, h, px, width, height, stride, format, matrix, background, threads, thin_lines, cancel);
    if (s != LP_OK) throw_status(env, s);
}

/* ---- text --------------------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(pageText)(JNIEnv* env, jclass cls, jlong page) {
    lp_text* t = NULL;
    lp_status s = lp_page_text(PTR(lp_page, page), &t);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(t);
}

JNIEXPORT void FN(textClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_text_close(PTR(lp_text, h));
}

JNIEXPORT jint FN(textCount)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return lp_text_count(PTR(lp_text, h));
}

typedef struct text_range {
    const lp_text* text;
    int index, count;
    uint32_t flags;
} text_range;

static size_t utf8_fn(const void* arg, char* buf, size_t cap) {
    const text_range* r = (const text_range*)arg;
    return lp_text_utf8(r->text, r->index, r->count, buf, cap);
}

static size_t plain_fn(const void* arg, char* buf, size_t cap) {
    const text_range* r = (const text_range*)arg;
    return lp_text_plain(r->text, r->index, r->count, buf, cap);
}

static size_t markdown_fn(const void* arg, char* buf, size_t cap) {
    const text_range* r = (const text_range*)arg;
    return lp_text_markdown(r->text, r->flags, buf, cap);
}

static size_t json_fn(const void* arg, char* buf, size_t cap) {
    return lp_text_json(((const text_range*)arg)->text, buf, cap);
}

static jbyteArray text_fetch(JNIEnv* env, fetch_fn fn, jlong h, jint index, jint count, jint flags) {
    text_range r;
    r.text = PTR(lp_text, h);
    r.index = index;
    r.count = count;
    r.flags = (uint32_t)flags;
    return fetch(env, fn, &r, 0);
}

JNIEXPORT jbyteArray FN(textUtf8)(JNIEnv* env, jclass cls, jlong h, jint index, jint count) {
    (void)cls;
    return text_fetch(env, utf8_fn, h, index, count, 0);
}

JNIEXPORT jbyteArray FN(textPlain)(JNIEnv* env, jclass cls, jlong h, jint index, jint count) {
    (void)cls;
    return text_fetch(env, plain_fn, h, index, count, 0);
}

JNIEXPORT jbyteArray FN(textMarkdown)(JNIEnv* env, jclass cls, jlong h, jint flags) {
    (void)cls;
    return text_fetch(env, markdown_fn, h, 0, 0, flags);
}

JNIEXPORT jbyteArray FN(textJson)(JNIEnv* env, jclass cls, jlong h) {
    (void)cls;
    return text_fetch(env, json_fn, h, 0, 0, 0);
}

/* The snippet's bytes; out receives the match's byte offset and length in it. */
JNIEXPORT jbyteArray FN(textSnippet)(JNIEnv* env, jclass cls, jlong h, jint index, jint count, jint context,
                                     jintArray out) {
    const lp_text* t = PTR(lp_text, h);
    int at = 0, len = 0;
    size_t n = lp_text_snippet(t, index, count, context, NULL, 0, NULL, NULL), m;
    char* buf = n < (size_t)INT_MAX ? (char*)malloc(n + 1) : NULL;
    jbyteArray a;
    jint v[2];
    (void)cls;
    if (!buf) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    m = lp_text_snippet(t, index, count, context, buf, n + 1, &at, &len);
    a = bytes_of(env, buf, m < n ? m : n);
    free(buf);
    v[0] = at;
    v[1] = len;
    (*env)->SetIntArrayRegion(env, out, 0, 2, v);
    return a;
}

JNIEXPORT jboolean FN(textFind)(JNIEnv* env, jclass cls, jlong h, jbyteArray query, jboolean match_case,
                                jboolean diacritics, jboolean whole_word, jint start, jintArray out) {
    lp_search_options o;
    int failed = 0, found, at = 0, len = 0;
    char* q = cstring(env, query, &failed);
    jint v[2];
    (void)cls;
    if (failed) return JNI_FALSE;
    search_options(&o, match_case, diacritics, whole_word);
    found = lp_text_find(PTR(lp_text, h), q ? q : "", &o, start, &at, &len);
    free(q);
    if (!found) return JNI_FALSE;
    v[0] = at;
    v[1] = len;
    (*env)->SetIntArrayRegion(env, out, 0, 2, v);
    return JNI_TRUE;
}
