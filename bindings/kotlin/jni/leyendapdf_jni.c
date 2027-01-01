/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
 * SPDX-License-Identifier: MIT
 *
 * JNI functions of com.securecmd.leyendapdf.Native over the LeyendaPDF C API.
 *
 * Strings cross the boundary as UTF-8 byte arrays. Failures throw LeyendaException with the lp_status code
 * and lp_error_message(). Handles are passed as jlong.
 */
#include <jni.h>
#include <leyendapdf/leyendapdf.h>

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#endif

#define FN(name) JNICALL Java_com_securecmd_leyendapdf_Native_##name
#define PTR(type, h) ((type*)(intptr_t)(h))
#define HANDLE(p) ((jlong)(intptr_t)(p))

static struct {
    JavaVM* vm;
    jclass exception;
    jmethodID exception_init;
    jclass packed;
    jmethodID packed_init;
    jclass byte_array;
    jmethodID search_hit;
    jmethodID chunk_found;
    jmethodID tool_result;
    jmethodID reader_read;
    jmethodID reader_close;
    jmethodID progress;
    jmethodID ocr_recognize;
    jmethodID wake;
#ifndef _WIN32
    pthread_key_t detach_key; /* set on render threads attached by view_wake; detaches them when they end */
    int detach_key_ok;
#endif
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

#ifndef _WIN32
static void detach_thread(void* value) {
    (void)value;
    (*g.vm)->DetachCurrentThread(g.vm);
}
#endif

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    JNIEnv* env = NULL;
    (void)reserved;
    if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    g.vm = vm;
    g.exception = global_class(env, "com/securecmd/leyendapdf/LeyendaException");
    g.packed = global_class(env, "com/securecmd/leyendapdf/Packed");
    g.byte_array = global_class(env, "[B");
    if (!g.exception || !g.packed || !g.byte_array) return JNI_ERR;
    g.exception_init = (*env)->GetMethodID(env, g.exception, "<init>", "(I[B)V");
    g.packed_init = (*env)->GetMethodID(env, g.packed, "<init>", "([I[D[[B)V");
    g.search_hit = method_of(env, "com/securecmd/leyendapdf/SearchSink", "hit", "(III[BII)Z");
    g.chunk_found = method_of(env, "com/securecmd/leyendapdf/ChunkSink", "chunk", "([B[BIIIIIIZ)Z");
    g.tool_result = method_of(env, "com/securecmd/leyendapdf/ToolSink", "result", "([BZ[B[B)V");
    g.reader_read = method_of(env, "com/securecmd/leyendapdf/DocumentReader", "read", "(JLjava/nio/ByteBuffer;)I");
    g.reader_close = method_of(env, "com/securecmd/leyendapdf/DocumentReader", "close", "()V");
    g.wake = method_of(env, "com/securecmd/leyendapdf/WakeListener", "wake", "()V");
    g.progress = method_of(env, "com/securecmd/leyendapdf/ProgressSink", "progress", "(IJJ)V");
    g.ocr_recognize = method_of(env, "com/securecmd/leyendapdf/OcrSink", "recognize", "([BII)[Ljava/lang/Object;");
    if (!g.exception_init || !g.packed_init || !g.search_hit || !g.chunk_found || !g.tool_result || !g.reader_read ||
        !g.reader_close || !g.wake || !g.progress || !g.ocr_recognize)
        return JNI_ERR;
#ifndef _WIN32
    g.detach_key_ok = pthread_key_create(&g.detach_key, detach_thread) == 0;
#endif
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

/* Throws LeyendaException(status, message), unless an exception is already pending. */
static void throw_message(JNIEnv* env, lp_status status, const char* text) {
    jbyteArray message;
    jobject ex;
    if ((*env)->ExceptionCheck(env)) return;
    message = string_of(env, text ? text : "");
    if (!message) return;
    ex = (*env)->NewObject(env, g.exception, g.exception_init, (jint)status, message);
    if (ex) (*env)->Throw(env, (jthrowable)ex);
}

/* Throws LeyendaException(status, lp_error_message()). */
static void throw_status(JNIEnv* env, lp_status status) { throw_message(env, status, lp_error_message()); }

/* A ProgressSink called on the calling thread. Once it throws it is not called again: the exception is kept
   (the engine may still call other Java code) and is what the call throws when it returns. */
typedef struct progress_sink {
    JNIEnv* env;
    jobject sink;
    jthrowable error; /* local reference */
} progress_sink;

static void progress_call(void* user, int stage, uint64_t done, uint64_t total) {
    progress_sink* p = (progress_sink*)user;
    if (p->error || (*p->env)->ExceptionCheck(p->env)) return;
    (*p->env)->CallVoidMethod(p->env, p->sink, g.progress, (jint)stage, (jlong)done, (jlong)total);
    if ((*p->env)->ExceptionCheck(p->env)) {
        p->error = (*p->env)->ExceptionOccurred(p->env);
        (*p->env)->ExceptionClear(p->env);
    }
}

static void progress_init(progress_sink* p, JNIEnv* env, jobject sink) {
    p->env = env;
    p->sink = sink;
    p->error = NULL;
}

/* Open options with a password, a cancel token and a progress sink (each may be absent). */
static void open_options(lp_open_options* o, const char* password, jlong cancel, progress_sink* p, JNIEnv* env,
                         jobject sink) {
    lp_open_options_init(o);
    o->password = password;
    o->cancel = PTR(lp_cancel, cancel);
    progress_init(p, env, sink);
    if (sink) {
        o->progress = progress_call;
        o->progress_user = p;
    }
}

/* After an open: the document, or 0 with an exception thrown (the progress sink's, else the status's). */
static jlong opened(JNIEnv* env, lp_status s, lp_document* doc, const progress_sink* p) {
    if (p->error || (*env)->ExceptionCheck(env)) {
        if (s == LP_OK) lp_document_close(doc);
        if (p->error && !(*env)->ExceptionCheck(env)) (*env)->Throw(env, p->error);
        return 0;
    }
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(doc);
}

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

/* Records of a list for com.securecmd.leyendapdf.Packed: integers, doubles and strings, each in the order the
   Kotlin side reads them back. Strings are referenced, not copied: they must stay valid until pack_finish. */
typedef struct pack {
    jint* ints;
    size_t ni, ci;
    jdouble* dbl;
    size_t nd, cd;
    const char** strs;
    size_t ns, cs;
    int failed;
} pack;

static void* grow(void* p, size_t* cap, size_t need, size_t item, int* failed) {
    size_t n = *cap ? *cap : 16;
    void* q;
    if (need <= *cap) return p;
    while (n < need) n *= 2;
    q = realloc(p, n * item);
    if (!q) {
        *failed = 1;
        return p;
    }
    *cap = n;
    return q;
}

static void pack_int(pack* p, int64_t v) {
    if (p->failed) return;
    p->ints = (jint*)grow(p->ints, &p->ci, p->ni + 1, sizeof(jint), &p->failed);
    if (!p->failed) p->ints[p->ni++] = (jint)v;
}

static void pack_long(pack* p, int64_t v) {
    pack_int(p, (int32_t)(uint32_t)((uint64_t)v >> 32));
    pack_int(p, (int32_t)(uint32_t)((uint64_t)v & 0xFFFFFFFFu));
}

static void pack_double(pack* p, double v) {
    if (p->failed) return;
    p->dbl = (jdouble*)grow(p->dbl, &p->cd, p->nd + 1, sizeof(jdouble), &p->failed);
    if (!p->failed) p->dbl[p->nd++] = v;
}

/* NULL stays null. */
static void pack_string(pack* p, const char* v) {
    if (p->failed) return;
    p->strs = (const char**)grow((void*)p->strs, &p->cs, p->ns + 1, sizeof(const char*), &p->failed);
    if (!p->failed) p->strs[p->ns++] = v;
}

static void pack_quads(pack* p, const lp_quad* q, int n) {
    int i;
    for (i = 0; i < n; ++i) {
        pack_double(p, q[i].x0);
        pack_double(p, q[i].y0);
        pack_double(p, q[i].x1);
        pack_double(p, q[i].y1);
        pack_double(p, q[i].x2);
        pack_double(p, q[i].y2);
        pack_double(p, q[i].x3);
        pack_double(p, q[i].y3);
    }
}

static void pack_action(pack* p, const lp_action* a) {
    pack_int(p, a->kind);
    pack_int(p, a->page);
    pack_int(p, a->fit);
    pack_int(p, a->new_window != 0);
    pack_double(p, a->left);
    pack_double(p, a->top);
    pack_double(p, a->right);
    pack_double(p, a->bottom);
    pack_double(p, a->zoom);
    pack_string(p, a->uri);
    pack_string(p, a->file);
    pack_string(p, a->name);
}

static void pack_free(pack* p) {
    free(p->ints);
    free(p->dbl);
    free((void*)p->strs);
    memset(p, 0, sizeof *p);
}

/* The Packed object, or NULL with an exception pending. Frees the pack. */
static jobject pack_finish(JNIEnv* env, pack* p) {
    jintArray ints = NULL;
    jdoubleArray dbl = NULL;
    jobjectArray strs = NULL;
    jobject r = NULL;
    size_t i;
    if (p->failed || p->ni > (size_t)INT_MAX || p->nd > (size_t)INT_MAX || p->ns > (size_t)INT_MAX) {
        pack_free(p);
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    ints = (*env)->NewIntArray(env, (jsize)p->ni);
    if (ints && p->ni) (*env)->SetIntArrayRegion(env, ints, 0, (jsize)p->ni, p->ints);
    dbl = ints ? (*env)->NewDoubleArray(env, (jsize)p->nd) : NULL;
    if (dbl && p->nd) (*env)->SetDoubleArrayRegion(env, dbl, 0, (jsize)p->nd, p->dbl);
    strs = dbl ? (*env)->NewObjectArray(env, (jsize)p->ns, g.byte_array, NULL) : NULL;
    for (i = 0; strs && i < p->ns && !(*env)->ExceptionCheck(env); ++i) {
        jbyteArray b;
        if (!p->strs[i]) continue;
        b = string_of(env, p->strs[i]);
        if (!b) break;
        (*env)->SetObjectArrayElement(env, strs, (jsize)i, b);
        (*env)->DeleteLocalRef(env, b);
    }
    if (strs && !(*env)->ExceptionCheck(env)) r = (*env)->NewObject(env, g.packed, g.packed_init, ints, dbl, strs);
    if (ints) (*env)->DeleteLocalRef(env, ints);
    if (dbl) (*env)->DeleteLocalRef(env, dbl);
    if (strs) (*env)->DeleteLocalRef(env, strs);
    pack_free(p);
    return r;
}

/* A byte array of an attached file: fn(list, index, buf, cap) returns the full size, -1 when there is none. */
typedef int64_t (*file_fn)(const void* list, int index, void* buf, size_t cap);

static jbyteArray file_bytes(JNIEnv* env, file_fn fn, const void* list, int index) {
    int64_t n = fn(list, index, NULL, 0), m;
    void* buf;
    jbyteArray a;
    if (n < 0) return NULL;
    if (n >= (int64_t)INT_MAX) {
        throw_message(env, LP_ERR_MEMORY, "attached file too large");
        return NULL;
    }
    buf = malloc(n > 0 ? (size_t)n : 1);
    if (!buf) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    m = fn(list, index, buf, (size_t)n);
    if (m < 0) {
        free(buf);
        return NULL;
    }
    a = bytes_of(env, (const char*)buf, (size_t)(m < n ? m : n));
    free(buf);
    return a;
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

JNIEXPORT jlong FN(contextCreate)(JNIEnv* env, jclass cls, jint threads, jbyteArray font_dir, jlong cache_budget,
                                  jbyteArray disk_cache_dir, jlong disk_cache_limit, jboolean system_fonts) {
    lp_context_options o;
    lp_context* ctx = NULL;
    lp_status s;
    int failed = 0;
    char* dir = cstring(env, font_dir, &failed);
    char* disk = failed ? NULL : cstring(env, disk_cache_dir, &failed);
    (void)cls;
    if (failed) {
        free(dir);
        return 0;
    }
    lp_context_options_init(&o);
    o.threads = threads;
    o.font_dir = dir;
    o.cache_budget = cache_budget > 0 ? (size_t)cache_budget : 0;
    o.disk_cache_dir = disk;
    o.disk_cache_limit = disk_cache_limit > 0 ? (uint64_t)disk_cache_limit : 0;
    o.system_fonts = system_fonts ? 1 : 0;
    s = lp_context_create(&o, &ctx);
    free(dir);
    free(disk);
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

JNIEXPORT void FN(contextClearDiskCache)(JNIEnv* env, jclass cls, jlong h) {
    lp_status s = lp_context_clear_disk_cache(PTR(lp_context, h));
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jlong FN(contextDiskCacheUsage)(JNIEnv* env, jclass cls, jlong h) {
    const uint64_t n = lp_context_disk_cache_usage(PTR(lp_context, h));
    (void)env;
    (void)cls;
    return n > (uint64_t)INT64_MAX ? (jlong)INT64_MAX : (jlong)n;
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

JNIEXPORT jlong FN(documentOpenFile)(JNIEnv* env, jclass cls, jlong ctx, jbyteArray path, jbyteArray password,
                                     jlong cancel, jobject progress) {
    lp_document* doc = NULL;
    lp_open_options o;
    progress_sink ps;
    lp_status s;
    int failed = 0;
    char* p = cstring(env, path, &failed);
    char* pw = failed ? NULL : cstring(env, password, &failed);
    (void)cls;
    if (failed) {
        free(p);
        return 0;
    }
    open_options(&o, pw, cancel, &ps, env, progress);
    s = lp_document_open_file(PTR(lp_context, ctx), p, &o, &doc);
    free(p);
    free(pw);
    return opened(env, s, doc, &ps);
}

static void release_memory(void* user) { free(user); }

JNIEXPORT jlong FN(documentOpenMemory)(JNIEnv* env, jclass cls, jlong ctx, jbyteArray data, jbyteArray password,
                                       jlong cancel, jobject progress) {
    lp_document* doc = NULL;
    lp_open_options o;
    progress_sink ps;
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
    open_options(&o, pw, cancel, &ps, env, progress);
    s = lp_document_open_memory(PTR(lp_context, ctx), copy, (size_t)n, &o, release_memory, copy, &doc);
    free(pw);
    return opened(env, s, doc, &ps);
}

JNIEXPORT jlong FN(documentOpenFd)(JNIEnv* env, jclass cls, jlong ctx, jint fd, jbyteArray password, jlong cancel,
                                   jobject progress) {
    lp_document* doc = NULL;
    lp_open_options o;
    progress_sink ps;
    lp_status s;
    int failed = 0;
    char* pw = cstring(env, password, &failed);
    (void)cls;
    if (failed) return 0;
    open_options(&o, pw, cancel, &ps, env, progress);
    s = lp_document_open_fd(PTR(lp_context, ctx), fd, &o, &doc);
    free(pw);
    return opened(env, s, doc, &ps);
}

/* A DocumentReader behind an lp_reader. While the document is being opened, 'error' points to the opening
   call's slot for the first exception the reader throws; 'closed' records a close during that call. */
typedef struct reader_source {
    jobject reader; /* global reference */
    jthrowable* error;
    int closed;
} reader_source;

/* The calling thread's JNIEnv, attaching the thread when it is not attached; *attached is set then. */
static JNIEnv* thread_env(int* attached) {
    JNIEnv* env = NULL;
    *attached = 0;
    if ((*g.vm)->GetEnv(g.vm, (void**)&env, JNI_VERSION_1_6) == JNI_OK) return env;
#ifdef __ANDROID__
    if ((*g.vm)->AttachCurrentThread(g.vm, &env, NULL) != JNI_OK) return NULL;
#else
    if ((*g.vm)->AttachCurrentThread(g.vm, (void**)&env, NULL) != JNI_OK) return NULL;
#endif
    *attached = 1;
    return env;
}

/* Clears a pending exception, keeping the first one for the opening call when there is one. */
static void reader_exception(JNIEnv* env, reader_source* r, int keep) {
    jthrowable t = (*env)->ExceptionOccurred(env);
    if (!t) return;
    (*env)->ExceptionClear(env);
    if (keep && r->error && !*r->error) *r->error = (jthrowable)(*env)->NewGlobalRef(env, t);
    (*env)->DeleteLocalRef(env, t);
}

static size_t reader_read(void* user, uint64_t offset, void* dst, size_t count) {
    reader_source* r = (reader_source*)user;
    int attached;
    JNIEnv* env = thread_env(&attached);
    jobject buffer;
    jint n = 0;
    if (!env) return 0;
    if (count > (size_t)INT_MAX) count = (size_t)INT_MAX;
    if (offset > (uint64_t)INT64_MAX) offset = (uint64_t)INT64_MAX;
    buffer = (*env)->NewDirectByteBuffer(env, dst, (jlong)count);
    if (buffer) {
        n = (*env)->CallIntMethod(env, r->reader, g.reader_read, (jlong)offset, buffer);
        (*env)->DeleteLocalRef(env, buffer);
    }
    if ((*env)->ExceptionCheck(env)) {
        reader_exception(env, r, 1);
        n = 0;
    }
    if (attached) (*g.vm)->DetachCurrentThread(g.vm);
    return n > 0 && (size_t)n <= count ? (size_t)n : 0;
}

static void reader_close(void* user) {
    reader_source* r = (reader_source*)user;
    int attached;
    JNIEnv* env = thread_env(&attached);
    if (env) {
        (*env)->CallVoidMethod(env, r->reader, g.reader_close);
        reader_exception(env, r, 0); /* exceptions from close are ignored */
        (*env)->DeleteGlobalRef(env, r->reader);
        if (attached) (*g.vm)->DetachCurrentThread(g.vm);
    }
    if (r->error) {
        r->closed = 1; /* freed by the opening call */
        return;
    }
    free(r);
}

JNIEXPORT jlong FN(documentOpenReader)(JNIEnv* env, jclass cls, jlong ctx, jobject reader, jlong length,
                                       jbyteArray password, jlong cancel, jobject progress) {
    lp_document* doc = NULL;
    lp_open_options o;
    progress_sink ps;
    lp_reader rd;
    lp_status s;
    jthrowable error = NULL;
    int failed = 0, closed;
    char* pw = cstring(env, password, &failed);
    reader_source* r = failed ? NULL : (reader_source*)calloc(1, sizeof *r);
    (void)cls;
    if (r) r->reader = (*env)->NewGlobalRef(env, reader);
    if (!r || !r->reader) {
        free(pw);
        free(r);
        if (!failed) throw_message(env, LP_ERR_MEMORY, "out of memory");
        error = (*env)->ExceptionOccurred(env);
        (*env)->ExceptionClear(env);
        (*env)->CallVoidMethod(env, reader, g.reader_close);
        (*env)->ExceptionClear(env);
        if (error) (*env)->Throw(env, error);
        return 0;
    }
    r->error = &error;
    lp_reader_init(&rd);
    rd.length = length > 0 ? (uint64_t)length : 0;
    rd.read = reader_read;
    rd.close = reader_close;
    rd.user = r;
    open_options(&o, pw, cancel, &ps, env, progress);
    s = lp_document_open_reader(PTR(lp_context, ctx), &rd, &o, &doc);
    free(pw);
    closed = r->closed;
    if (closed) {
        free(r);
    } else {
        r->error = NULL; /* closed later, when the document is gone */
    }
    if (error) { /* the reader's own exception explains the failure */
        jthrowable t = (jthrowable)(*env)->NewLocalRef(env, error);
        (*env)->DeleteGlobalRef(env, error);
        if (s == LP_OK) lp_document_close(doc);
        if (t) (*env)->Throw(env, t);
        return 0;
    }
    return opened(env, s, doc, &ps);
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

JNIEXPORT jint FN(documentFileState)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jint)lp_document_file_state(PTR(lp_document, h));
}

JNIEXPORT jlong FN(documentGeneration)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jlong)lp_document_generation(PTR(lp_document, h));
}

JNIEXPORT jlong FN(documentPageGeneration)(JNIEnv* env, jclass cls, jlong h, jint index) {
    (void)env;
    (void)cls;
    return (jlong)lp_document_page_generation(PTR(lp_document, h), (int)index);
}

JNIEXPORT jboolean FN(documentIsDirty)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return lp_document_is_dirty(PTR(lp_document, h)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void FN(documentSetPointLimits)(JNIEnv* env, jclass cls, jlong h, jlong textureBytes, jdouble work) {
    lp_status s;
    (void)cls;
    if (textureBytes < 0) {
        throw_status(env, LP_ERR_ARGUMENT);
        return;
    }
    s = lp_document_set_point_limits(PTR(lp_document, h), (size_t)textureBytes, (double)work);
    if (s != LP_OK) throw_status(env, s);
}

/* The page the step changed, or -1. */
JNIEXPORT jint FN(documentUndo)(JNIEnv* env, jclass cls, jlong h) {
    int page = -1;
    lp_status s;
    (void)cls;
    s = lp_document_undo(PTR(lp_document, h), &page);
    if (s != LP_OK) throw_status(env, s);
    return (jint)page;
}

/* The page the step changed, or -1. */
JNIEXPORT jint FN(documentRedo)(JNIEnv* env, jclass cls, jlong h) {
    int page = -1;
    lp_status s;
    (void)cls;
    s = lp_document_redo(PTR(lp_document, h), &page);
    if (s != LP_OK) throw_status(env, s);
    return (jint)page;
}

JNIEXPORT jint FN(documentUndoCount)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jint)lp_document_undo_count(PTR(lp_document, h));
}

JNIEXPORT jint FN(documentRedoCount)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jint)lp_document_redo_count(PTR(lp_document, h));
}

/* right_to_left, page_layout, page_mode, display_title, fit_window, hide_toolbar, hide_menubar, hide_window_ui */
JNIEXPORT void FN(documentViewerPrefs)(JNIEnv* env, jclass cls, jlong h, jintArray out) {
    lp_viewer_prefs prefs;
    lp_status s;
    jint v[8];
    (void)cls;
    lp_viewer_prefs_init(&prefs);
    s = lp_document_viewer_prefs(PTR(lp_document, h), &prefs);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    v[0] = prefs.right_to_left;
    v[1] = prefs.page_layout;
    v[2] = prefs.page_mode;
    v[3] = prefs.display_title;
    v[4] = prefs.fit_window;
    v[5] = prefs.hide_toolbar;
    v[6] = prefs.hide_menubar;
    v[7] = prefs.hide_window_ui;
    (*env)->SetIntArrayRegion(env, out, 0, 8, v);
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

/* width, height; 0, 0 when the page stores no thumbnail. */
JNIEXPORT void FN(documentThumbnailSize)(JNIEnv* env, jclass cls, jlong h, jint index, jintArray out) {
    int w = 0, ht = 0;
    jint v[2];
    lp_status s;
    (void)cls;
    s = lp_document_thumbnail_size(PTR(lp_document, h), index, &w, &ht);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    v[0] = w;
    v[1] = ht;
    (*env)->SetIntArrayRegion(env, out, 0, 2, v);
}

static int bitmap_fits(jint width, jint height, jint stride, jlong capacity);

JNIEXPORT void FN(documentThumbnail)(JNIEnv* env, jclass cls, jlong h, jint index, jbyteArray pixels, jint width,
                                     jint height, jint stride, jint format) {
    jbyte* px;
    lp_bitmap b;
    lp_status s;
    (void)cls;
    if (!bitmap_fits(width, height, stride, (*env)->GetArrayLength(env, pixels))) {
        throw_message(env, LP_ERR_ARGUMENT, "bitmap size, stride or buffer capacity out of range");
        return;
    }
    px = (*env)->GetByteArrayElements(env, pixels, NULL);
    if (!px) return;
    b.pixels = px;
    b.width = width;
    b.height = height;
    b.stride = (size_t)stride;
    b.format = (lp_pixel_format)format;
    s = lp_document_thumbnail(PTR(lp_document, h), index, &b);
    (*env)->ReleaseByteArrayElements(env, pixels, px, 0);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jobject FN(documentOutline)(JNIEnv* env, jclass cls, jlong h) {
    lp_outline* o = NULL;
    lp_status s = lp_document_outline(PTR(lp_document, h), &o);
    pack p;
    int i, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_outline_count(o);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_outline_item it;
        lp_action a;
        lp_outline_item_init(&it);
        lp_action_init(&a);
        s = lp_outline_get(o, i, &it);
        if (s != LP_OK) {
            pack_free(&p);
            lp_outline_close(o);
            throw_status(env, s);
            return NULL;
        }
        if (lp_outline_action(o, i, &a) != LP_OK) lp_action_init(&a);
        pack_string(&p, it.title ? it.title : "");
        pack_int(&p, it.depth);
        pack_int(&p, it.parent);
        pack_int(&p, it.next);
        pack_int(&p, it.child_count);
        pack_int(&p, it.open != 0);
        pack_int(&p, it.bold != 0);
        pack_int(&p, it.italic != 0);
        pack_double(&p, it.color[0]);
        pack_double(&p, it.color[1]);
        pack_double(&p, it.color[2]);
        pack_action(&p, &a);
    }
    r = pack_finish(env, &p);
    lp_outline_close(o);
    return r;
}

/* The action of a named destination; NULL when the document has none of that name. */
JNIEXPORT jobject FN(documentFindDest)(JNIEnv* env, jclass cls, jlong h, jbyteArray name) {
    lp_action a;
    lp_status s;
    pack p;
    int failed = 0;
    char* n = cstring(env, name, &failed);
    (void)cls;
    if (failed) return NULL;
    lp_action_init(&a);
    s = lp_document_find_dest(PTR(lp_document, h), n ? n : "", &a);
    free(n);
    if (s == LP_ERR_ARGUMENT && h) return NULL;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    pack_action(&p, &a);
    return pack_finish(env, &p);
}

/* Pairs of (code, count). */
JNIEXPORT jintArray FN(documentRepairs)(JNIEnv* env, jclass cls, jlong h) {
    lp_document* doc = PTR(lp_document, h);
    lp_repair* r = NULL;
    jint* v = NULL;
    jintArray a = NULL;
    int n, m, i;
    (void)cls;
    for (;;) { /* the counts may grow while other threads use the document */
        n = lp_document_repairs(doc, NULL, 0);
        if (n <= 0) return (*env)->NewIntArray(env, 0);
        r = (lp_repair*)malloc((size_t)n * sizeof *r);
        if (!r) break;
        m = lp_document_repairs(doc, r, n);
        if (m <= n) {
            n = m;
            break;
        }
        free(r);
        r = NULL;
    }
    v = r ? (jint*)malloc((size_t)n * 2 * sizeof *v) : NULL;
    if (!v) {
        free(r);
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    for (i = 0; i < n; ++i) {
        v[2 * i] = (jint)r[i].code;
        v[2 * i + 1] = (jint)r[i].count;
    }
    a = (*env)->NewIntArray(env, 2 * n);
    if (a) (*env)->SetIntArrayRegion(env, a, 0, 2 * n, v);
    free(v);
    free(r);
    return a;
}

/* xfa, needs_rendering, has_calculations, has_scripts, field_count, has_document_scripts. */
JNIEXPORT jintArray FN(documentFormInfo)(JNIEnv* env, jclass cls, jlong h) {
    lp_form_info fi;
    lp_status s;
    jint v[6];
    jintArray a;
    (void)cls;
    lp_form_info_init(&fi);
    s = lp_document_form_info(PTR(lp_document, h), &fi);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    v[0] = fi.xfa;
    v[1] = fi.needs_rendering;
    v[2] = fi.has_calculations;
    v[3] = fi.has_scripts;
    v[4] = fi.field_count;
    v[5] = fi.has_document_scripts;
    a = (*env)->NewIntArray(env, 6);
    if (a) (*env)->SetIntArrayRegion(env, a, 0, 6, v);
    return a;
}

JNIEXPORT jobject FN(documentForm)(JNIEnv* env, jclass cls, jlong h) {
    lp_form* f = NULL;
    lp_status s = lp_document_form(PTR(lp_document, h), &f);
    pack p;
    int i, k, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_form_count(f);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_field x;
        lp_field_init(&x);
        s = lp_form_get(f, i, &x);
        if (s != LP_OK) break;
        pack_string(&p, x.name);
        pack_string(&p, x.label);
        pack_int(&p, x.type);
        pack_int(&p, (int32_t)x.flags);
        pack_string(&p, x.value);
        pack_string(&p, x.default_value);
        pack_int(&p, x.max_length);
        pack_int(&p, x.is_signed != 0);
        pack_int(&p, x.has_calculation != 0);
        pack_int(&p, x.has_scripts != 0);
        pack_int(&p, x.value_count);
        for (k = 0; k < x.value_count; ++k) pack_string(&p, lp_form_value(f, i, k));
        pack_int(&p, x.option_count);
        for (k = 0; k < x.option_count; ++k) {
            const char *ev = NULL, *disp = NULL;
            if (lp_form_option(f, i, k, &ev, &disp) != LP_OK) ev = disp = NULL;
            pack_string(&p, ev);
            pack_string(&p, disp);
        }
        pack_int(&p, x.widget_count);
        for (k = 0; k < x.widget_count; ++k) {
            lp_field_widget w;
            lp_field_widget_init(&w);
            if (lp_form_widget(f, i, k, &w) != LP_OK) {
                lp_field_widget_init(&w);
                w.page = -1;
            }
            pack_int(&p, w.page);
            pack_int(&p, w.on != 0);
            pack_double(&p, w.x0);
            pack_double(&p, w.y0);
            pack_double(&p, w.x1);
            pack_double(&p, w.y1);
            pack_string(&p, w.on_state);
        }
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_form_close(f);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_form_close(f);
    return r;
}

JNIEXPORT jobject FN(documentFonts)(JNIEnv* env, jclass cls, jlong h, jlong cancel) {
    lp_fonts* f = NULL;
    lp_status s = lp_document_fonts(PTR(lp_document, h), PTR(lp_cancel, cancel), &f);
    pack p;
    int i, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_fonts_count(f);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_font x;
        lp_font_init(&x);
        s = lp_fonts_get(f, i, &x);
        if (s != LP_OK) break;
        pack_string(&p, x.name);
        pack_string(&p, x.substitute);
        pack_string(&p, x.encoding);
        pack_int(&p, x.type);
        pack_int(&p, x.subset != 0);
        pack_int(&p, x.composite != 0);
        pack_int(&p, x.embedded != 0);
        pack_int(&p, x.substitute_available != 0);
        pack_int(&p, x.page);
        pack_int(&p, x.substitute_installed != 0);
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_fonts_close(f);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_fonts_close(f);
    return r;
}

JNIEXPORT jobject FN(documentAttachments)(JNIEnv* env, jclass cls, jlong h) {
    lp_attachments* at = NULL;
    lp_status s = lp_document_attachments(PTR(lp_document, h), &at);
    pack p;
    int i, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_attachments_count(at);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_attachment x;
        lp_attachment_init(&x);
        s = lp_attachments_get(at, i, &x);
        if (s != LP_OK) break;
        pack_string(&p, x.name);
        pack_string(&p, x.description);
        pack_string(&p, x.mime);
        pack_string(&p, x.created);
        pack_string(&p, x.modified);
        pack_long(&p, x.file_size);
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_attachments_close(at);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_attachments_close(at);
    return r;
}

static int64_t attachment_file(const void* list, int index, void* buf, size_t cap) {
    return lp_attachments_data((const lp_attachments*)list, index, buf, cap);
}

/* The contents of attachment index; NULL when there is none or it cannot be read. */
JNIEXPORT jbyteArray FN(documentAttachmentData)(JNIEnv* env, jclass cls, jlong h, jint index) {
    lp_attachments* at = NULL;
    lp_status s = lp_document_attachments(PTR(lp_document, h), &at);
    jbyteArray r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    r = file_bytes(env, attachment_file, at, index);
    lp_attachments_close(at);
    return r;
}

JNIEXPORT jobject FN(documentStructure)(JNIEnv* env, jclass cls, jlong h) {
    lp_structure* st = NULL;
    lp_status s = lp_document_structure(PTR(lp_document, h), &st);
    pack p;
    int i, k, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    pack_int(&p, lp_structure_marked(st) != 0);
    n = lp_structure_count(st);
    pack_int(&p, n);
    for (i = 0; i < n && s == LP_OK; ++i) {
        lp_struct_element e;
        lp_struct_element_init(&e);
        s = lp_structure_get(st, i, &e);
        if (s != LP_OK) break;
        pack_string(&p, e.type);
        pack_string(&p, e.role);
        pack_string(&p, e.title);
        pack_string(&p, e.alt);
        pack_string(&p, e.actual_text);
        pack_string(&p, e.expansion);
        pack_string(&p, e.id);
        pack_string(&p, e.lang);
        pack_int(&p, e.parent);
        pack_int(&p, e.depth);
        pack_int(&p, e.page);
        pack_int(&p, e.has_bbox != 0);
        pack_double(&p, e.x0);
        pack_double(&p, e.y0);
        pack_double(&p, e.x1);
        pack_double(&p, e.y1);
        pack_int(&p, e.item_count);
        for (k = 0; k < e.item_count; ++k) {
            lp_struct_item it;
            lp_struct_item_init(&it);
            s = lp_structure_get_item(st, i, k, &it);
            if (s != LP_OK) break;
            pack_int(&p, it.kind);
            pack_int(&p, it.element);
            pack_int(&p, it.page);
            pack_int(&p, it.mcid);
            pack_int(&p, it.in_form != 0);
            pack_long(&p, (int64_t)it.object);
        }
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_structure_close(st);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_structure_close(st);
    return r;
}

JNIEXPORT jobject FN(documentSignatures)(JNIEnv* env, jclass cls, jlong h) {
    lp_signatures* sg = NULL;
    lp_status s = lp_document_signatures(PTR(lp_document, h), &sg);
    pack p;
    int i, k, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    pack_int(&p, lp_signatures_revision_count(sg));
    n = lp_signatures_count(sg);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_signature x;
        lp_signature_init(&x);
        s = lp_signatures_get(sg, i, &x);
        if (s != LP_OK) break;
        pack_int(&p, x.kind);
        pack_int(&p, x.source);
        pack_string(&p, x.field_name);
        pack_int(&p, x.is_signed != 0);
        pack_string(&p, x.signer);
        pack_string(&p, x.time);
        pack_string(&p, x.reason);
        pack_string(&p, x.location);
        pack_string(&p, x.contact);
        pack_string(&p, x.filter);
        pack_string(&p, x.sub_filter);
        pack_int(&p, x.mdp_level);
        pack_int(&p, x.revision);
        pack_int(&p, x.byte_range_ok != 0);
        pack_int(&p, x.covers_revision != 0);
        pack_int(&p, (int32_t)x.changes);
        pack_int(&p, x.verdict);
        pack_int(&p, x.widget_count);
        for (k = 0; k < x.widget_count; ++k) {
            lp_signature_widget w;
            lp_signature_widget_init(&w);
            if (lp_signatures_widget(sg, i, k, &w) != LP_OK) {
                lp_signature_widget_init(&w);
                w.page = -1;
            }
            pack_int(&p, w.page);
            pack_int(&p, w.visible != 0);
            pack_double(&p, w.x0);
            pack_double(&p, w.y0);
            pack_double(&p, w.x1);
            pack_double(&p, w.y1);
        }
        pack_int(&p, x.timestamped != 0);
        pack_int(&p, x.digest);
        pack_int(&p, x.value);
        pack_int(&p, x.signing_certificate);
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_signatures_close(sg);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_signatures_close(sg);
    return r;
}

/* ---- revisions ---------------------------------------------------------------------------------------- */

JNIEXPORT jobject FN(documentRevisions)(JNIEnv* env, jclass cls, jlong h) {
    lp_revisions* rv = NULL;
    lp_status s = lp_document_revisions(PTR(lp_document, h), &rv);
    pack p;
    int i, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_revisions_count(rv);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_revision x;
        lp_revision_init(&x);
        s = lp_revisions_get(rv, i, &x);
        if (s != LP_OK) break;
        pack_long(&p, (int64_t)x.length);
        pack_int(&p, x.objects);
        pack_int(&p, x.freed);
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_revisions_close(rv);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_revisions_close(rv);
    return r;
}

JNIEXPORT jlong FN(documentOpenRevision)(JNIEnv* env, jclass cls, jlong h, jint index, jbyteArray password) {
    lp_document* doc = NULL;
    lp_status s;
    int failed = 0;
    char* pw = cstring(env, password, &failed);
    (void)cls;
    if (failed) return 0;
    s = lp_document_open_revision(PTR(lp_document, h), (int)index, pw, &doc);
    free(pw);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(doc);
}

/* ---- editing ------------------------------------------------------------------------------------------ */

/* style: r, g, b, width, opacity. */
static void ink_style_in(JNIEnv* env, jfloatArray style, jint blend, lp_ink_style* st) {
    jfloat v[5];
    (*env)->GetFloatArrayRegion(env, style, 0, 5, v);
    lp_ink_style_init(st);
    st->color[0] = v[0];
    st->color[1] = v[1];
    st->color[2] = v[2];
    st->width = v[3];
    st->opacity = v[4];
    st->blend = (int)blend;
}

/* The strokes' arrays copied into one buffer, which the strokes point into. points[i] holds x, y pairs;
   widths[i] is null or holds one width per point. Returns the buffer (free it), or NULL with an exception
   pending. */
static float* ink_strokes_in(JNIEnv* env, jobjectArray points, jobjectArray widths, lp_ink_stroke* strokes,
                             jsize n) {
    size_t total = 0, at = 0;
    float* data;
    jsize i;
    for (i = 0; i < n; ++i) {
        jfloatArray p = (jfloatArray)(*env)->GetObjectArrayElement(env, points, i);
        jfloatArray w = p ? (jfloatArray)(*env)->GetObjectArrayElement(env, widths, i) : NULL;
        const jsize np = p ? (*env)->GetArrayLength(env, p) : 0;
        const jsize nw = w ? (*env)->GetArrayLength(env, w) : 0;
        if (p) (*env)->DeleteLocalRef(env, p);
        if (w) (*env)->DeleteLocalRef(env, w);
        if ((*env)->ExceptionCheck(env)) return NULL;
        if (np < 2 || np % 2 != 0 || (w && nw != np / 2)) {
            throw_message(env, LP_ERR_ARGUMENT, "a stroke needs x, y pairs and one width per point");
            return NULL;
        }
        if ((size_t)np + (size_t)nw > (size_t)INT_MAX - total) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return NULL;
        }
        total += (size_t)np + (size_t)nw;
    }
    data = (float*)malloc(total * sizeof(float));
    if (!data) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    for (i = 0; i < n; ++i) {
        jfloatArray p = (jfloatArray)(*env)->GetObjectArrayElement(env, points, i);
        jfloatArray w = p ? (jfloatArray)(*env)->GetObjectArrayElement(env, widths, i) : NULL;
        const jsize np = p ? (*env)->GetArrayLength(env, p) : 0;
        const jsize nw = w ? (*env)->GetArrayLength(env, w) : 0;
        /* Checked again: the arrays may have been replaced since the first pass. */
        const int ok = p && np >= 2 && np % 2 == 0 && (!w || nw == np / 2) && (size_t)np + (size_t)nw <= total - at;
        if (ok) {
            (*env)->GetFloatArrayRegion(env, p, 0, np, (jfloat*)(data + at));
            strokes[i].points = data + at;
            strokes[i].count = np / 2;
            at += (size_t)np;
            if (w) {
                (*env)->GetFloatArrayRegion(env, w, 0, nw, (jfloat*)(data + at));
                strokes[i].widths = data + at;
                at += (size_t)nw;
            } else {
                strokes[i].widths = NULL;
            }
        }
        if (p) (*env)->DeleteLocalRef(env, p);
        if (w) (*env)->DeleteLocalRef(env, w);
        if (!ok || (*env)->ExceptionCheck(env)) {
            free(data);
            throw_message(env, LP_ERR_ARGUMENT, "a stroke needs x, y pairs and one width per point");
            return NULL;
        }
    }
    return data;
}

JNIEXPORT jbyteArray FN(documentAddInk)(JNIEnv* env, jclass cls, jlong h, jint page, jobjectArray points,
                                        jobjectArray widths, jfloatArray style, jint blend) {
    const jsize n = (*env)->GetArrayLength(env, points);
    lp_ink_stroke* strokes;
    lp_ink_style st;
    char id[LP_ANNOT_ID_MAX];
    float* data;
    lp_status s;
    (void)cls;
    if (n <= 0 || (*env)->GetArrayLength(env, widths) != n) {
        throw_message(env, LP_ERR_ARGUMENT, "no strokes");
        return NULL;
    }
    strokes = (lp_ink_stroke*)calloc((size_t)n, sizeof *strokes);
    if (!strokes) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    data = ink_strokes_in(env, points, widths, strokes, n);
    if (!data) {
        free(strokes);
        return NULL;
    }
    ink_style_in(env, style, blend, &st);
    id[0] = 0;
    s = lp_document_add_ink(PTR(lp_document, h), (int)page, strokes, (int)n, &st, id, sizeof id);
    free(data);
    free(strokes);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, id);
}

JNIEXPORT void FN(documentSetInkStyle)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id,
                                       jfloatArray style, jint blend) {
    lp_ink_style st;
    lp_status s;
    int failed = 0;
    char* i = cstring(env, id, &failed);
    (void)cls;
    if (failed) return;
    ink_style_in(env, style, blend, &st);
    s = lp_document_set_ink_style(PTR(lp_document, h), (int)page, i, &st);
    free(i);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentDeleteAnnot)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id) {
    lp_status s;
    int failed = 0;
    char* i = cstring(env, id, &failed);
    (void)cls;
    if (failed) return;
    s = lp_document_delete_annot(PTR(lp_document, h), (int)page, i);
    free(i);
    if (s != LP_OK) throw_status(env, s);
}

/* C copies of an array of UTF-8 byte arrays (free with free_cstrings); NULL with *failed set and an exception
   thrown when out of memory. */
static char** cstrings(JNIEnv* env, jobjectArray a, jsize* count, int* failed) {
    jsize n = a ? (*env)->GetArrayLength(env, a) : 0, i;
    char** v = (char**)calloc(n > 0 ? (size_t)n : 1, sizeof(char*));
    *count = 0;
    if (!v) {
        *failed = 1;
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    for (i = 0; i < n; ++i) {
        jbyteArray s = (jbyteArray)(*env)->GetObjectArrayElement(env, a, i);
        v[i] = cstring(env, s, failed);
        if (s) (*env)->DeleteLocalRef(env, s);
        if (*failed) break;
        *count = i + 1;
    }
    return v;
}

static void free_cstrings(char** v, jsize count) {
    jsize i;
    if (!v) return;
    for (i = 0; i < count; ++i) free(v[i]);
    free(v);
}

JNIEXPORT void FN(documentTransformAnnots)(JNIEnv* env, jclass cls, jlong h, jint page, jobjectArray ids,
                                           jdoubleArray matrix) {
    lp_status s;
    int failed = 0;
    jsize n = 0;
    double m[6];
    char** v;
    (void)cls;
    if ((*env)->GetArrayLength(env, matrix) != 6) {
        throw_message(env, LP_ERR_ARGUMENT, "matrix needs 6 values");
        return;
    }
    (*env)->GetDoubleArrayRegion(env, matrix, 0, 6, m);
    v = cstrings(env, ids, &n, &failed);
    if (!failed) {
        s = lp_document_transform_annots(PTR(lp_document, h), (int)page, (const char* const*)v, (int)n, m);
        if (s != LP_OK) throw_status(env, s);
    }
    free_cstrings(v, n);
}

/* ints: kind, first, count; quads: 8 corners each, at most 16. */
JNIEXPORT jbyteArray FN(documentSnapInk)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray ink_id,
                                         jintArray ints, jdoubleArray quads, jdouble margin) {
    lp_ink_snap sn;
    jint iv[3];
    char id[LP_ANNOT_ID_MAX];
    const jsize nq = (*env)->GetArrayLength(env, quads);
    lp_status s;
    int failed = 0;
    char* ink;
    (void)cls;
    if ((*env)->GetArrayLength(env, ints) != 3 || nq % 8 || nq > 16 * 8) {
        throw_message(env, LP_ERR_ARGUMENT, "at most 16 quads");
        return NULL;
    }
    ink = cstring(env, ink_id, &failed);
    if (failed) return NULL;
    (*env)->GetIntArrayRegion(env, ints, 0, 3, iv);
    lp_ink_snap_init(&sn);
    sn.kind = iv[0], sn.first = iv[1], sn.count = iv[2];
    (*env)->GetDoubleArrayRegion(env, quads, 0, nq, (jdouble*)sn.quads);
    sn.quad_count = nq / 8;
    sn.margin = margin;
    id[0] = 0;
    s = lp_document_snap_ink(PTR(lp_document, h), (int)page, ink, &sn, id, sizeof id);
    free(ink);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, id);
}

JNIEXPORT jbyteArray FN(documentUnsnapInk)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id) {
    char ink[LP_ANNOT_ID_MAX];
    lp_status s;
    int failed = 0;
    char* i = cstring(env, id, &failed);
    (void)cls;
    if (failed) return NULL;
    ink[0] = 0;
    s = lp_document_unsnap_ink(PTR(lp_document, h), (int)page, i, ink, sizeof ink);
    free(i);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, ink);
}

/* quads: 8 corners per word. */
JNIEXPORT void FN(documentSetInkText)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id,
                                      jobjectArray texts, jdoubleArray quads) {
    lp_ink_word* w = NULL;
    double* d = NULL;
    lp_status s;
    int failed = 0;
    jsize n = 0, k;
    char** v;
    char* i = cstring(env, id, &failed);
    (void)cls;
    if (failed) return;
    v = cstrings(env, texts, &n, &failed);
    if (!failed && (*env)->GetArrayLength(env, quads) != 8 * n) {
        throw_message(env, LP_ERR_ARGUMENT, "one quad per word");
        failed = 1;
    }
    if (!failed && n > 0) {
        w = (lp_ink_word*)malloc((size_t)n * sizeof *w);
        d = (double*)malloc((size_t)n * 8 * sizeof *d);
        if (!w || !d) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            failed = 1;
        } else {
            (*env)->GetDoubleArrayRegion(env, quads, 0, 8 * n, d);
            for (k = 0; k < n; ++k) {
                lp_ink_word_init(&w[k]);
                w[k].text = v[k];
                memcpy(&w[k].quad, d + 8 * k, 8 * sizeof(double));
            }
        }
    }
    if (!failed) {
        s = lp_document_set_ink_text(PTR(lp_document, h), (int)page, i, w, (int)n);
        if (s != LP_OK) throw_status(env, s);
    }
    free(w);
    free(d);
    free_cstrings(v, n);
    free(i);
}

/* what: LP_RESTYLE_* bits; color: 3 floats. */
JNIEXPORT void FN(documentRestyleAnnots)(JNIEnv* env, jclass cls, jlong h, jint page, jobjectArray ids, jint what,
                                         jfloatArray color, jfloat width, jfloat opacity) {
    lp_restyle r;
    lp_status s;
    int failed = 0;
    jsize n = 0;
    char** v;
    (void)cls;
    lp_restyle_init(&r);
    r.what = (uint32_t)what;
    (*env)->GetFloatArrayRegion(env, color, 0, 3, r.color);
    r.width = width;
    r.opacity = opacity;
    v = cstrings(env, ids, &n, &failed);
    if (!failed) {
        s = lp_document_restyle_annots(PTR(lp_document, h), (int)page, (const char* const*)v, (int)n, &r);
        if (s != LP_OK) throw_status(env, s);
    }
    free_cstrings(v, n);
}

/* path: x, y pairs; flags: LP_ERASE_* bits. */
JNIEXPORT jint FN(documentErase)(JNIEnv* env, jclass cls, jlong h, jint page, jfloatArray path, jint mode,
                                 jdouble radius, jint flags) {
    const jsize n = (*env)->GetArrayLength(env, path);
    lp_eraser e;
    lp_status s;
    int changed = 0;
    float* p = (float*)malloc(n > 0 ? (size_t)n * sizeof(float) : 1);
    (void)cls;
    if (!p) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    if (n > 0) (*env)->GetFloatArrayRegion(env, path, 0, n, p);
    lp_eraser_init(&e);
    e.mode = mode;
    e.radius = radius;
    e.flags = (uint32_t)flags;
    s = lp_document_erase(PTR(lp_document, h), (int)page, p, (int)(n / 2), &e, &changed);
    free(p);
    if (s != LP_OK) throw_status(env, s);
    return changed;
}

/* out: x, y pairs (64 floats); returns kind, point count, level, arrow start, arrow end, x0, y0, x1, y1, error. */
JNIEXPORT jdoubleArray FN(fitShape)(JNIEnv* env, jclass cls, jobjectArray points, jobjectArray widths,
                                    jdouble tolerance, jfloatArray out) {
    const jsize n = (*env)->GetArrayLength(env, points);
    lp_ink_stroke* strokes;
    lp_shape sh;
    float* data;
    jdouble r[10];
    jdoubleArray result;
    lp_status s;
    (void)cls;
    if (n <= 0 || (*env)->GetArrayLength(env, widths) != n || (*env)->GetArrayLength(env, out) < 64) {
        throw_message(env, LP_ERR_ARGUMENT, "no strokes");
        return NULL;
    }
    strokes = (lp_ink_stroke*)calloc((size_t)n, sizeof *strokes);
    if (!strokes) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    data = ink_strokes_in(env, points, widths, strokes, n);
    if (!data) {
        free(strokes);
        return NULL;
    }
    lp_shape_init(&sh);
    s = lp_fit_shape(strokes, (int)n, tolerance, &sh);
    free(data);
    free(strokes);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    (*env)->SetFloatArrayRegion(env, out, 0, 64, sh.points);
    r[0] = sh.kind, r[1] = sh.point_count, r[2] = sh.level, r[3] = sh.arrow_start, r[4] = sh.arrow_end;
    r[5] = sh.x0, r[6] = sh.y0, r[7] = sh.x1, r[8] = sh.y1, r[9] = sh.error;
    result = (*env)->NewDoubleArray(env, 10);
    if (result) (*env)->SetDoubleArrayRegion(env, result, 0, 10, r);
    return result;
}

/* ints: kind, point count, level, arrow start, arrow end; box: x0, y0, x1, y1, error; style: r, g, b, width,
   opacity. */
JNIEXPORT jbyteArray FN(documentAddShape)(JNIEnv* env, jclass cls, jlong h, jint page, jintArray ints,
                                          jfloatArray points, jdoubleArray box, jfloatArray style) {
    lp_shape sh;
    lp_markup m;
    jint iv[5];
    jdouble b[5];
    jfloat st[5];
    char id[LP_ANNOT_ID_MAX];
    const jsize np = (*env)->GetArrayLength(env, points);
    lp_status s;
    (void)cls;
    if ((*env)->GetArrayLength(env, ints) < 5 || (*env)->GetArrayLength(env, box) < 5 ||
        (*env)->GetArrayLength(env, style) < 5 || np > 64 || np % 2) {
        throw_message(env, LP_ERR_ARGUMENT, "bad shape");
        return NULL;
    }
    (*env)->GetIntArrayRegion(env, ints, 0, 5, iv);
    (*env)->GetDoubleArrayRegion(env, box, 0, 5, b);
    (*env)->GetFloatArrayRegion(env, style, 0, 5, st);
    lp_shape_init(&sh);
    (*env)->GetFloatArrayRegion(env, points, 0, np, sh.points);
    sh.kind = iv[0];
    sh.point_count = iv[1] < np / 2 ? iv[1] : np / 2;
    sh.level = iv[2], sh.arrow_start = iv[3], sh.arrow_end = iv[4];
    sh.x0 = b[0], sh.y0 = b[1], sh.x1 = b[2], sh.y1 = b[3], sh.error = b[4];
    lp_markup_init(&m, LP_MARKUP_LINE);
    m.color[0] = st[0], m.color[1] = st[1], m.color[2] = st[2], m.width = st[3], m.opacity = st[4];
    s = lp_shape_markup(&sh, &m);
    id[0] = 0;
    if (s == LP_OK) s = lp_document_add_markup(PTR(lp_document, h), (int)page, &m, id, sizeof id);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, id);
}

JNIEXPORT jboolean FN(strokeIsScribble)(JNIEnv* env, jclass cls, jfloatArray points) {
    const jsize n = (*env)->GetArrayLength(env, points);
    float* p;
    int r;
    (void)cls;
    if (n < 2) return JNI_FALSE;
    p = (float*)malloc((size_t)n * sizeof(float));
    if (!p) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return JNI_FALSE;
    }
    (*env)->GetFloatArrayRegion(env, points, 0, n, p);
    r = lp_stroke_is_scribble(p, (int)(n / 2));
    free(p);
    return r ? JNI_TRUE : JNI_FALSE;
}

/* A markup and the copies it points into (free with markup_free). */
typedef struct markup_in {
    lp_markup m;
    lp_quad* quads;
    float* points;
    char* text;
    char* contents;
    char* author;
} markup_in;

static void markup_free(markup_in* in) {
    free(in->quads);
    free(in->points);
    free(in->text);
    free(in->contents);
    free(in->author);
}

/* A markup from its flat form: ints (kind, has fill, line start, line end), quads (8 values each), points (x, y
   pairs), rect (x0, y0, x1, y1), floats (colour, opacity, width, fill, font size) and UTF-8 texts or null.
   Returns 0 with an exception pending on failure; free with markup_free either way. */
static int markup_read(JNIEnv* env, jintArray ints, jdoubleArray quads, jfloatArray points, jdoubleArray rect,
                       jfloatArray floats, jbyteArray text, jbyteArray contents, jbyteArray author, markup_in* in) {
    jint iv[6];
    jdouble rv[4];
    jfloat fv[9];
    jsize nq, np, i;
    int failed = 0;
    memset(in, 0, sizeof *in);
    if ((*env)->GetArrayLength(env, ints) != 6 || (*env)->GetArrayLength(env, rect) != 4 ||
        (*env)->GetArrayLength(env, floats) != 9) {
        throw_message(env, LP_ERR_ARGUMENT, "bad markup");
        return 0;
    }
    (*env)->GetIntArrayRegion(env, ints, 0, 6, iv);
    (*env)->GetDoubleArrayRegion(env, rect, 0, 4, rv);
    (*env)->GetFloatArrayRegion(env, floats, 0, 9, fv);
    lp_markup_init(&in->m, (int)iv[0]);
    in->m.has_fill = iv[1] != 0;
    in->m.line_start = (int)iv[2];
    in->m.line_end = (int)iv[3];
    in->m.intent = (int)iv[4];
    in->m.align = (int)iv[5];
    in->m.x0 = rv[0];
    in->m.y0 = rv[1];
    in->m.x1 = rv[2];
    in->m.y1 = rv[3];
    in->m.color[0] = fv[0];
    in->m.color[1] = fv[1];
    in->m.color[2] = fv[2];
    in->m.opacity = fv[3];
    in->m.width = fv[4];
    in->m.fill[0] = fv[5];
    in->m.fill[1] = fv[6];
    in->m.fill[2] = fv[7];
    in->m.font_size = fv[8];
    nq = (*env)->GetArrayLength(env, quads);
    np = (*env)->GetArrayLength(env, points);
    if (nq % 8 != 0 || np % 2 != 0) {
        throw_message(env, LP_ERR_ARGUMENT, "quads need 8 values each and points x, y pairs");
        return 0;
    }
    if (nq > 0) {
        in->quads = (lp_quad*)malloc((size_t)(nq / 8) * sizeof(lp_quad));
        if (!in->quads) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return 0;
        }
        for (i = 0; i < nq / 8; ++i) {
            jdouble q[8];
            (*env)->GetDoubleArrayRegion(env, quads, i * 8, 8, q);
            in->quads[i].x0 = q[0], in->quads[i].y0 = q[1], in->quads[i].x1 = q[2], in->quads[i].y1 = q[3];
            in->quads[i].x2 = q[4], in->quads[i].y2 = q[5], in->quads[i].x3 = q[6], in->quads[i].y3 = q[7];
        }
        in->m.quads = in->quads;
        in->m.quad_count = (int)(nq / 8);
    }
    if (np > 0) {
        in->points = (float*)malloc((size_t)np * sizeof(float));
        if (!in->points) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return 0;
        }
        (*env)->GetFloatArrayRegion(env, points, 0, np, (jfloat*)in->points);
        in->m.points = in->points;
        in->m.point_count = (int)(np / 2);
    }
    in->text = cstring(env, text, &failed);
    if (!failed) in->contents = cstring(env, contents, &failed);
    if (!failed) in->author = cstring(env, author, &failed);
    if (failed || (*env)->ExceptionCheck(env)) return 0;
    if (text) in->m.text = in->text;
    in->m.contents = in->contents;
    in->m.author = in->author;
    return 1;
}

JNIEXPORT jbyteArray FN(documentAddMarkup)(JNIEnv* env, jclass cls, jlong h, jint page, jintArray ints,
                                           jdoubleArray quads, jfloatArray points, jdoubleArray rect,
                                           jfloatArray floats, jbyteArray text, jbyteArray contents,
                                           jbyteArray author) {
    markup_in in;
    char id[LP_ANNOT_ID_MAX];
    lp_status s;
    (void)cls;
    if (!markup_read(env, ints, quads, points, rect, floats, text, contents, author, &in)) {
        markup_free(&in);
        return NULL;
    }
    id[0] = 0;
    s = lp_document_add_markup(PTR(lp_document, h), (int)page, &in.m, id, sizeof id);
    markup_free(&in);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, id);
}

JNIEXPORT void FN(documentSetMarkup)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id, jintArray ints,
                                     jdoubleArray quads, jfloatArray points, jdoubleArray rect, jfloatArray floats,
                                     jbyteArray text, jbyteArray contents, jbyteArray author) {
    markup_in in;
    lp_status s;
    int failed = 0;
    char* i;
    (void)cls;
    if (!markup_read(env, ints, quads, points, rect, floats, text, contents, author, &in)) {
        markup_free(&in);
        return;
    }
    i = cstring(env, id, &failed);
    if (failed) {
        markup_free(&in);
        return;
    }
    s = lp_document_set_markup(PTR(lp_document, h), (int)page, i, &in.m);
    free(i);
    markup_free(&in);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSetAnnotContents)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id,
                                            jbyteArray contents) {
    lp_status s;
    int failed = 0;
    char* i = cstring(env, id, &failed);
    char* c;
    (void)cls;
    if (failed) return;
    c = cstring(env, contents, &failed);
    if (failed) {
        free(i);
        return;
    }
    s = lp_document_set_annot_contents(PTR(lp_document, h), (int)page, i, c);
    free(i);
    free(c);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSetField)(JNIEnv* env, jclass cls, jlong h, jbyteArray name, jbyteArray value) {
    lp_status s;
    int failed = 0;
    char* n = cstring(env, name, &failed);
    char* v;
    (void)cls;
    if (failed) return;
    v = cstring(env, value, &failed);
    if (failed) {
        free(n);
        return;
    }
    s = lp_document_set_field(PTR(lp_document, h), n, v);
    free(n);
    free(v);
    if (s != LP_OK) throw_status(env, s);
}

/* values holds one UTF-8 byte array per value. */
JNIEXPORT void FN(documentSetFieldValues)(JNIEnv* env, jclass cls, jlong h, jbyteArray name,
                                          jobjectArray values) {
    lp_status s = LP_OK;
    int failed = 0;
    char* n;
    char** v = NULL;
    jsize count = values ? (*env)->GetArrayLength(env, values) : 0;
    jsize i, made = 0;
    (void)cls;
    n = cstring(env, name, &failed);
    if (failed) return;
    if (count > 0) {
        v = (char**)calloc((size_t)count, sizeof(char*));
        if (!v) {
            free(n);
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return;
        }
    }
    for (i = 0; i < count && !failed; ++i) {
        jbyteArray a = (jbyteArray)(*env)->GetObjectArrayElement(env, values, i);
        if ((*env)->ExceptionCheck(env)) {
            failed = 1;
            break;
        }
        v[i] = cstring(env, a, &failed);
        if (a) (*env)->DeleteLocalRef(env, a);
        if (!failed) made = i + 1;
    }
    if (!failed) s = lp_document_set_field_values(PTR(lp_document, h), n, (const char* const*)v, (int)count);
    for (i = 0; i < made; ++i) free(v[i]);
    free(v);
    free(n);
    if (!failed && s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSave)(JNIEnv* env, jclass cls, jlong h, jbyteArray path) {
    lp_status s;
    int failed = 0;
    char* p = cstring(env, path, &failed);
    (void)cls;
    if (failed) return;
    s = lp_document_save(PTR(lp_document, h), p);
    free(p);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSaveFd)(JNIEnv* env, jclass cls, jlong h, jint fd, jboolean append) {
    lp_status s = lp_document_save_fd(PTR(lp_document, h), (int)fd, append ? LP_SAVE_APPEND : 0u);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

/* Signing in two steps. */
JNIEXPORT jlong FN(signPrepare)(JNIEnv* env, jclass cls, jlong h, jbyteArray certificate, jobjectArray chain,
                                jint key_type, jint digest, jbyteArray field, jint page, jfloatArray rect,
                                jbyteArray reason, jbyteArray location, jbyteArray contact, jlong time, jlong reserve,
                                jint policy, jint certify, jbyteArray text, jfloatArray look, jbyteArray font,
                                jbyteArray image_rgba, jintArray image_dims, jbyteArray image_jpeg, jintArray ints,
                                jintArray pages, jbyteArray tsa_policy) {
    /* look: font size, red, green, blue; ints: rotation, UTC offset, mask tax ids, new page, page count
       (-1: every page; otherwise the length of pages); image_dims: width, height, stride */
    lp_sign_options o;
    lp_image_stamp st;
    float lk[4] = {0, 0, 0, 0};
    jint in[5] = {0, 0, 0, 0, 0};
    jint dm[3] = {0, 0, 0};
    void *fontBytes = NULL, *img = NULL;
    jint* pg = NULL;
    jsize fontLen = font ? (*env)->GetArrayLength(env, font) : 0;
    jbyteArray imgData = image_jpeg ? image_jpeg : image_rgba;
    jsize imgLen = imgData ? (*env)->GetArrayLength(env, imgData) : 0;
    jsize pageLen = pages ? (*env)->GetArrayLength(env, pages) : 0;
    char* t = NULL;
    char* tp = NULL;
    lp_sign_session* out = NULL;
    lp_status s = LP_ERR_MEMORY;
    int failed = 0;
    jsize i, n = chain ? (*env)->GetArrayLength(env, chain) : 0;
    jsize cn = (*env)->GetArrayLength(env, certificate);
    void* cert = malloc((size_t)cn + 1);
    void** certs = (void**)calloc((size_t)n + 1, sizeof(void*));
    size_t* sizes = (size_t*)calloc((size_t)n + 1, sizeof(size_t));
    char* f = cstring(env, field, &failed);
    char* r = failed ? NULL : cstring(env, reason, &failed);
    char* l = failed ? NULL : cstring(env, location, &failed);
    char* c = failed ? NULL : cstring(env, contact, &failed);
    (void)cls;
    if (!failed) t = cstring(env, text, &failed);
    if (!failed) tp = cstring(env, tsa_policy, &failed);
    if (failed || !cert || !certs || !sizes) goto done;
    if (look && (*env)->GetArrayLength(env, look) == 4) (*env)->GetFloatArrayRegion(env, look, 0, 4, lk);
    if (ints && (*env)->GetArrayLength(env, ints) == 5) (*env)->GetIntArrayRegion(env, ints, 0, 5, in);
    if (image_dims && (*env)->GetArrayLength(env, image_dims) == 3) (*env)->GetIntArrayRegion(env, image_dims, 0, 3, dm);
    if (font) {
        if (!(fontBytes = malloc((size_t)fontLen + 1))) goto done;
        (*env)->GetByteArrayRegion(env, font, 0, fontLen, (jbyte*)fontBytes);
    }
    if (imgData) {
        if (!image_jpeg && (dm[0] < 1 || dm[1] < 1 || dm[2] < 0 ||
                            (jlong)dm[2] * (dm[1] - 1) + (jlong)dm[0] * 4 > (jlong)imgLen)) {
            s = LP_ERR_ARGUMENT;
            goto done;
        }
        if (!(img = malloc((size_t)imgLen + 1))) goto done;
        (*env)->GetByteArrayRegion(env, imgData, 0, imgLen, (jbyte*)img);
    }
    if (pages) {
        if (!(pg = (jint*)malloc(((size_t)pageLen + 1) * sizeof(jint)))) goto done;
        (*env)->GetIntArrayRegion(env, pages, 0, pageLen, pg);
    }
    (*env)->GetByteArrayRegion(env, certificate, 0, cn, (jbyte*)cert);
    for (i = 0; i < n; ++i) {
        jbyteArray a = (jbyteArray)(*env)->GetObjectArrayElement(env, chain, i);
        jsize an = a ? (*env)->GetArrayLength(env, a) : 0;
        certs[i] = malloc((size_t)an + 1);
        if (!certs[i]) goto done;
        if (a) (*env)->GetByteArrayRegion(env, a, 0, an, (jbyte*)certs[i]);
        sizes[i] = (size_t)an;
        if (a) (*env)->DeleteLocalRef(env, a);
    }
    lp_sign_options_init(&o);
    o.certificate = cert;
    o.certificate_size = (size_t)cn;
    o.chain = (const void* const*)certs;
    o.chain_sizes = sizes;
    o.chain_count = (int)n;
    o.key_type = key_type;
    o.digest = digest;
    o.field = f;
    o.page = page;
    if (rect && (*env)->GetArrayLength(env, rect) == 4) (*env)->GetFloatArrayRegion(env, rect, 0, 4, o.rect);
    o.reason = r;
    o.location = l;
    o.contact_info = c;
    o.time = (int64_t)time;
    o.reserve = reserve > 0 ? (size_t)reserve : 0;
    o.policy = policy;
    o.certify = certify;
    o.text = t;
    o.font_size = lk[0];
    o.text_color[0] = lk[1], o.text_color[1] = lk[2], o.text_color[2] = lk[3];
    o.font = fontBytes;
    o.font_bytes = (size_t)fontLen;
    if (img) {
        lp_image_stamp_init(&st);
        if (image_jpeg) {
            st.jpeg = img, st.jpeg_size = (size_t)imgLen;
        } else {
            st.rgba = (const uint8_t*)img, st.width = dm[0], st.height = dm[1], st.stride = (size_t)dm[2];
        }
        o.image = &st;
    }
    o.rotation = in[0];
    o.utc_offset = in[1];
    o.mask_tax_ids = in[2];
    o.new_page = in[3];
    o.page_count = in[4] < 0 ? -1 : (pg ? (int)pageLen : 0);
    o.pages = (const int*)pg;
    o.tsa_policy = tp;
    s = lp_document_sign_prepare(PTR(lp_document, h), &o, &out);
done:
    free(t);
    free(tp);
    free(fontBytes);
    free(img);
    free(pg);
    if (certs)
        for (i = 0; i < n; ++i) free(certs[i]);
    free(certs);
    free(sizes);
    free(cert);
    free(f);
    free(r);
    free(l);
    free(c);
    if (failed) return 0;
    if (s == LP_ERR_MEMORY && !out) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT jbyteArray FN(signSessionData)(JNIEnv* env, jclass cls, jlong h, jint what) {
    int64_t n = lp_sign_session_data(PTR(lp_sign_session, h), what, NULL, 0);
    char* b;
    jbyteArray a;
    (void)cls;
    if (n < 0) return NULL;
    b = (char*)malloc((size_t)n + 1);
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    lp_sign_session_data(PTR(lp_sign_session, h), what, b, (size_t)n);
    a = bytes_of(env, b, (size_t)n);
    free(b);
    return a;
}

JNIEXPORT jlong FN(signSessionLoad)(JNIEnv* env, jclass cls, jbyteArray data) {
    jsize n = (*env)->GetArrayLength(env, data);
    lp_sign_session* out = NULL;
    lp_status s;
    void* b = malloc((size_t)n + 1);
    (void)cls;
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    (*env)->GetByteArrayRegion(env, data, 0, n, (jbyte*)b);
    s = lp_sign_session_load(b, (size_t)n, &out);
    free(b);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT void FN(signSessionSetSignature)(JNIEnv* env, jclass cls, jlong h, jbyteArray value, jboolean raw) {
    jsize n = (*env)->GetArrayLength(env, value);
    lp_status s;
    void* b = malloc((size_t)n + 1);
    (void)cls;
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return;
    }
    (*env)->GetByteArrayRegion(env, value, 0, n, (jbyte*)b);
    s = lp_sign_session_set_signature(PTR(lp_sign_session, h), b, (size_t)n, raw ? LP_SIGN_ECDSA_RAW : 0u);
    free(b);
    if (s != LP_OK) throw_status(env, s);
}

/* Copies a Java byte array into a new buffer (one byte more); NULL after an exception. */
static void* copy_bytes(JNIEnv* env, jbyteArray a, jsize* n) {
    void* b;
    *n = (*env)->GetArrayLength(env, a);
    b = malloc((size_t)*n + 1);
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    (*env)->GetByteArrayRegion(env, a, 0, *n, (jbyte*)b);
    return b;
}

JNIEXPORT void FN(signSessionSetTimestamp)(JNIEnv* env, jclass cls, jlong h, jbyteArray reply) {
    jsize n;
    lp_status s;
    void* b = copy_bytes(env, reply, &n);
    (void)cls;
    if (!b) return;
    s = lp_sign_session_set_timestamp(PTR(lp_sign_session, h), b, (size_t)n);
    free(b);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jlong FN(timestampPrepare)(JNIEnv* env, jclass cls, jlong doc, jbyteArray field, jint digest, jlong reserve,
                                     jbyteArray policy) {
    lp_timestamp_options o;
    lp_sign_session* out = NULL;
    lp_status s = LP_ERR_MEMORY;
    int failed = 0;
    char* f = cstring(env, field, &failed);
    char* p = failed ? NULL : cstring(env, policy, &failed);
    (void)cls;
    if (!failed) {
        lp_timestamp_options_init(&o);
        o.field = f;
        o.digest = digest;
        o.reserve = reserve > 0 ? (size_t)reserve : 0;
        o.policy = p;
        s = lp_document_timestamp_prepare(PTR(lp_document, doc), &o, &out);
    }
    free(f);
    free(p);
    if (failed) return 0;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

/* ---- validation data ---------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(validationBegin)(JNIEnv* env, jclass cls, jlong doc) {
    lp_validation* out = NULL;
    lp_status s = lp_document_validation_begin(PTR(lp_document, doc), &out);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT void FN(validationClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_validation_close(PTR(lp_validation, h));
}

JNIEXPORT jobjectArray FN(validationCertificates)(JNIEnv* env, jclass cls, jlong h) {
    const lp_validation* v = PTR(lp_validation, h);
    int i, n = lp_validation_certificate_count(v);
    jclass bc = (*env)->FindClass(env, "[B");
    jobjectArray out;
    (void)cls;
    if (!bc) return NULL;
    out = (*env)->NewObjectArray(env, n, bc, NULL);
    for (i = 0; out && i < n; ++i) {
        int64_t len = lp_validation_certificate(v, i, NULL, 0);
        size_t m = (size_t)(len > 0 ? len : 0);
        char* b = (char*)malloc(m + 1);
        jbyteArray a;
        if (!b) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return NULL;
        }
        lp_validation_certificate(v, i, b, m);
        a = bytes_of(env, b, m);
        free(b);
        if (!a) return NULL;
        (*env)->SetObjectArrayElement(env, out, i, a);
        (*env)->DeleteLocalRef(env, a);
    }
    return out;
}

JNIEXPORT jint FN(validationNeedCount)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return lp_validation_need_count(PTR(lp_validation, h));
}

/* kind, certificate, then subject, OCSP URL, CRL URL and issuer URL. */
JNIEXPORT jobject FN(validationNeed)(JNIEnv* env, jclass cls, jlong h, jint i) {
    lp_validation_need n;
    pack p;
    lp_status s;
    (void)cls;
    lp_validation_need_init(&n);
    s = lp_validation_get_need(PTR(lp_validation, h), i, &n);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    pack_int(&p, n.kind);
    pack_int(&p, n.certificate);
    pack_string(&p, n.subject);
    pack_string(&p, n.ocsp_url);
    pack_string(&p, n.crl_url);
    pack_string(&p, n.issuer_url);
    return pack_finish(env, &p);
}

JNIEXPORT jbyteArray FN(validationRequest)(JNIEnv* env, jclass cls, jlong h, jint i) {
    int64_t n = lp_validation_request(PTR(lp_validation, h), i, NULL, 0);
    char* b;
    jbyteArray a;
    (void)cls;
    if (n < 0) return NULL;
    b = (char*)malloc((size_t)n + 1);
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    lp_validation_request(PTR(lp_validation, h), i, b, (size_t)n);
    a = bytes_of(env, b, (size_t)n);
    free(b);
    return a;
}

JNIEXPORT void FN(validationAdd)(JNIEnv* env, jclass cls, jlong h, jbyteArray data) {
    jsize n;
    lp_status s;
    void* b = copy_bytes(env, data, &n);
    (void)cls;
    if (!b) return;
    s = lp_validation_add(PTR(lp_validation, h), b, (size_t)n);
    free(b);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(validationApply)(JNIEnv* env, jclass cls, jlong h, jlong doc) {
    lp_status s = lp_validation_apply(PTR(lp_validation, h), PTR(lp_document, doc));
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(signSessionWrite)(JNIEnv* env, jclass cls, jlong h, jlong doc, jbyteArray path) {
    lp_status s;
    int failed = 0;
    char* p = cstring(env, path, &failed);
    (void)cls;
    if (failed) return;
    s = lp_sign_session_write(PTR(lp_sign_session, h), PTR(lp_document, doc), p);
    free(p);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(signSessionClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_sign_session_close(PTR(lp_sign_session, h));
}

/* The certificates of each signature, in the order of lp_signatures_get, each signature's list ended by a null. */
JNIEXPORT jobjectArray FN(documentSignatureCertificates)(JNIEnv* env, jclass cls, jlong h) {
    lp_signatures* sg = NULL;
    lp_status s = lp_document_signatures(PTR(lp_document, h), &sg);
    jclass bytes;
    jobjectArray out;
    int i, k, n, total = 0, at = 0;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    n = lp_signatures_count(sg);
    for (i = 0; i < n; ++i, ++total)
        for (k = 0; lp_signatures_certificate(sg, i, k, NULL, 0) >= 0; ++k) ++total;
    bytes = (*env)->FindClass(env, "[B");
    out = bytes ? (*env)->NewObjectArray(env, total, bytes, NULL) : NULL;
    for (i = 0; out && i < n; ++i, ++at) {
        int64_t len;
        for (k = 0; (len = lp_signatures_certificate(sg, i, k, NULL, 0)) >= 0; ++k) {
            char* b = (char*)malloc((size_t)len + 1);
            jbyteArray a;
            if (!b) {
                throw_message(env, LP_ERR_MEMORY, "out of memory");
                lp_signatures_close(sg);
                return NULL;
            }
            lp_signatures_certificate(sg, i, k, b, (size_t)len);
            a = bytes_of(env, b, (size_t)len);
            free(b);
            (*env)->SetObjectArrayElement(env, out, at++, a);
            (*env)->DeleteLocalRef(env, a);
        }
    }
    lp_signatures_close(sg);
    return out;
}

JNIEXPORT jintArray FN(signCheck)(JNIEnv* env, jclass cls, jlong h) {
    lp_sign_check c;
    jint v[16];
    jintArray a;
    lp_status s;
    (void)cls;
    lp_sign_check_init(&c);
    s = lp_document_sign_check(PTR(lp_document, h), &c);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    v[0] = c.certified;
    v[1] = c.may_sign;
    v[2] = c.may_certify;
    v[3] = c.signed_count;
    v[4] = c.digest_mismatches;
    v[5] = c.first_digest_mismatch;
    v[6] = c.unchecked;
    v[7] = c.not_allowed;
    v[8] = c.first_not_allowed;
    v[9] = c.content_changed;
    v[10] = c.first_content_changed;
    v[11] = c.uncovered;
    v[12] = c.first_uncovered;
    v[13] = c.value_failures;
    v[14] = c.first_value_failure;
    v[15] = c.values_unchecked;
    a = (*env)->NewIntArray(env, 16);
    if (a) (*env)->SetIntArrayRegion(env, a, 0, 16, v);
    return a;
}

/* ---- signature containers ----------------------------------------------------------------------------- */

JNIEXPORT jlong FN(asicOpen)(JNIEnv* env, jclass cls, jlong ctx, jbyteArray data, jbyteArray nameHint) {
    lp_asic* a = NULL;
    lp_status s;
    int failed = 0;
    const jsize n = (*env)->GetArrayLength(env, data);
    void* b = malloc(n > 0 ? (size_t)n : 1);
    char* hint;
    (void)cls;
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    (*env)->GetByteArrayRegion(env, data, 0, n, (jbyte*)b);
    hint = cstring(env, nameHint, &failed);
    if (failed) {
        free(b);
        return 0;
    }
    s = lp_asic_open_memory(PTR(lp_context, ctx), b, (size_t)n, hint, &a);
    free(hint);
    free(b);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)a;
}

JNIEXPORT void FN(asicClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_asic_close(PTR(lp_asic, h));
}

/* The container, its data objects, signatures, manifests and their references, without bytes. */
JNIEXPORT jobject FN(asicInfo)(JNIEnv* env, jclass cls, jlong h) {
    const lp_asic* a = PTR(lp_asic, h);
    lp_asic_info info;
    lp_status s;
    pack p;
    int i, k;
    (void)cls;
    lp_asic_info_init(&info);
    s = lp_asic_get_info(a, &info);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    pack_int(&p, info.kind);
    pack_string(&p, info.mime_type);
    pack_int(&p, info.main_object);
    pack_string(&p, info.problems);
    pack_int(&p, info.object_count);
    for (i = 0; s == LP_OK && i < info.object_count; ++i) {
        lp_asic_object o;
        lp_asic_object_init(&o);
        s = lp_asic_object_get(a, i, &o);
        if (s != LP_OK) break;
        pack_string(&p, o.name);
        pack_string(&p, o.mime_type);
        pack_int(&p, o.signature_count);
    }
    pack_int(&p, info.signature_count);
    for (i = 0; s == LP_OK && i < info.signature_count; ++i) {
        lp_asic_signature x;
        lp_asic_signature_init(&x);
        s = lp_asic_signature_get(a, i, &x);
        if (s != LP_OK) break;
        pack_string(&p, x.name);
        pack_int(&p, x.format);
        pack_int(&p, x.manifest);
        pack_int(&p, x.counter_signature_of);
        pack_string(&p, x.signer);
        pack_int(&p, x.has_signing_time != 0);
        pack_long(&p, x.signing_time);
        pack_string(&p, x.digest_algorithm);
        pack_int(&p, x.level);
        pack_int(&p, x.timestamped != 0);
        pack_long(&p, x.timestamp_time);
        pack_int(&p, x.timestamp);
        pack_int(&p, x.digest);
        pack_int(&p, x.value);
        pack_int(&p, x.signing_certificate);
        pack_int(&p, x.references);
        pack_string(&p, x.problems);
        pack_int(&p, x.cover_count);
        for (k = 0; k < x.cover_count; ++k) pack_int(&p, lp_asic_signature_covers(a, i, k));
    }
    pack_int(&p, info.manifest_count);
    for (i = 0; s == LP_OK && i < info.manifest_count; ++i) {
        lp_asic_manifest m;
        lp_asic_manifest_init(&m);
        s = lp_asic_manifest_get(a, i, &m);
        if (s != LP_OK) break;
        pack_string(&p, m.name);
        pack_int(&p, m.is_archive != 0);
        pack_int(&p, m.is_evidence_record != 0);
        pack_string(&p, m.signature_name);
        pack_int(&p, m.signature);
        pack_int(&p, m.references);
        pack_string(&p, m.problems);
        pack_int(&p, m.reference_count);
        for (k = 0; s == LP_OK && k < m.reference_count; ++k) {
            lp_asic_reference r;
            lp_asic_reference_init(&r);
            s = lp_asic_manifest_reference(a, i, k, &r);
            if (s != LP_OK) break;
            pack_string(&p, r.uri);
            pack_string(&p, r.mime_type);
            pack_int(&p, r.object);
            pack_int(&p, r.found != 0);
            pack_int(&p, r.rootfile != 0);
            pack_int(&p, r.digest);
        }
    }
    if (s != LP_OK) {
        pack_free(&p);
        throw_status(env, s);
        return NULL;
    }
    return pack_finish(env, &p);
}

/* The bytes of each data object, then the certificates of each signature, each signature's list ended by a
   null. */
JNIEXPORT jobjectArray FN(asicBlobs)(JNIEnv* env, jclass cls, jlong h) {
    const lp_asic* a = PTR(lp_asic, h);
    const int objects = lp_asic_object_count(a), sigs = lp_asic_signature_count(a);
    jclass bytes;
    jobjectArray out;
    int i, k, total = objects + sigs, at = 0;
    (void)cls;
    for (i = 0; i < sigs; ++i)
        for (k = 0; lp_asic_signature_certificate(a, i, k, NULL, 0) >= 0; ++k) ++total;
    bytes = (*env)->FindClass(env, "[B");
    out = bytes ? (*env)->NewObjectArray(env, total, bytes, NULL) : NULL;
    for (i = 0; out && i < objects + sigs; ++i) {
        int64_t len;
        for (k = 0; (len = i < objects ? (k ? -1 : lp_asic_object_data(a, i, NULL, 0))
                                       : lp_asic_signature_certificate(a, i - objects, k, NULL, 0)) >= 0;
             ++k) {
            char* b = (char*)malloc((size_t)len + 1);
            jbyteArray arr;
            if (!b || (uint64_t)len > (uint64_t)INT_MAX) {
                free(b);
                throw_message(env, LP_ERR_MEMORY, "out of memory");
                return NULL;
            }
            if (i < objects)
                lp_asic_object_data(a, i, b, (size_t)len);
            else
                lp_asic_signature_certificate(a, i - objects, k, b, (size_t)len);
            arr = bytes_of(env, b, (size_t)len);
            free(b);
            if (!arr) return NULL;
            (*env)->SetObjectArrayElement(env, out, at++, arr);
            (*env)->DeleteLocalRef(env, arr);
        }
        if (i >= objects) ++at; /* the null after a signature's certificates */
    }
    return out;
}

/* Writing containers. */

/* The bytes of a container; NULL after an exception. */
static jbyteArray asic_bytes(JNIEnv* env, const lp_asic* a) {
    int64_t n = lp_asic_data(a, NULL, 0);
    char* b;
    jbyteArray r;
    if (n < 0 || (uint64_t)n > (uint64_t)INT_MAX || !(b = (char*)malloc((size_t)n + 1))) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    lp_asic_data(a, b, (size_t)n);
    r = bytes_of(env, b, (size_t)n);
    free(b);
    return r;
}

/* An array of byte arrays copied into buffers; 0 after an exception. Free with free_byte_arrays. */
static int byte_arrays(JNIEnv* env, jobjectArray list, void*** out, size_t** sizes, jsize* count) {
    jsize i, n = list ? (*env)->GetArrayLength(env, list) : 0;
    *count = n;
    *out = (void**)calloc((size_t)n + 1, sizeof(void*));
    *sizes = (size_t*)calloc((size_t)n + 1, sizeof(size_t));
    if (!*out || !*sizes) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    for (i = 0; i < n; ++i) {
        jbyteArray a = (jbyteArray)(*env)->GetObjectArrayElement(env, list, i);
        jsize an = a ? (*env)->GetArrayLength(env, a) : 0;
        (*out)[i] = malloc((size_t)an + 1);
        if (!(*out)[i]) {
            if (a) (*env)->DeleteLocalRef(env, a);
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return 0;
        }
        if (a) {
            (*env)->GetByteArrayRegion(env, a, 0, an, (jbyte*)(*out)[i]);
            ((char*)(*out)[i])[an] = 0;
            (*env)->DeleteLocalRef(env, a);
        }
        (*sizes)[i] = (size_t)an;
    }
    return 1;
}

static void free_byte_arrays(void** list, size_t* sizes, jsize n) {
    jsize i;
    if (list)
        for (i = 0; i < n; ++i) free(list[i]);
    free(list);
    free(sizes);
}

JNIEXPORT jlong FN(asicCreate)(JNIEnv* env, jclass cls, jlong ctx, jint kind, jobjectArray names, jobjectArray data,
                               jlong time) {
    void **nm = NULL, **dt = NULL;
    size_t *nms = NULL, *dts = NULL;
    jsize n = 0, dn = 0, i;
    lp_asic_file* files = NULL;
    lp_asic* out = NULL;
    lp_status s = LP_ERR_MEMORY;
    (void)cls;
    if (!byte_arrays(env, names, &nm, &nms, &n) || !byte_arrays(env, data, &dt, &dts, &dn)) goto done;
    if (n != dn) {
        s = LP_ERR_ARGUMENT;
        goto done;
    }
    files = (lp_asic_file*)calloc((size_t)n + 1, sizeof(lp_asic_file));
    if (!files) goto done;
    for (i = 0; i < n; ++i) {
        lp_asic_file_init(&files[i]);
        files[i].name = (const char*)nm[i];
        files[i].data = dt[i];
        files[i].length = dts[i];
    }
    s = lp_asic_create(PTR(lp_context, ctx), (int)kind, files, (int)n, (int64_t)time, &out);
done:
    free(files);
    free_byte_arrays(nm, nms, n);
    free_byte_arrays(dt, dts, dn);
    if ((*env)->ExceptionCheck(env)) return 0;
    if (s != LP_OK) {
        if (s == LP_ERR_MEMORY && !out) throw_message(env, s, "out of memory");
        else throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT jbyteArray FN(asicData)(JNIEnv* env, jclass cls, jlong h) {
    (void)cls;
    return asic_bytes(env, PTR(lp_asic, h));
}

JNIEXPORT jlong FN(asicSignPrepare)(JNIEnv* env, jclass cls, jlong h, jbyteArray certificate, jobjectArray chain,
                                    jint key_type, jint digest, jobjectArray objects, jbyteArray rootfile, jlong time,
                                    jint policy, jint commitment, jbyteArray country, jbyteArray locality,
                                    jbyteArray tsa_policy) {
    lp_asic_sign_options o;
    void **certs = NULL, **objs = NULL;
    size_t *sizes = NULL, *objSizes = NULL;
    jsize n = 0, on = 0, cn = 0;
    void* cert = NULL;
    char *root = NULL, *co = NULL, *lo = NULL, *tp = NULL;
    int failed = 0;
    lp_asic_sign_session* out = NULL;
    lp_status s = LP_ERR_MEMORY;
    (void)cls;
    if (!(cert = copy_bytes(env, certificate, &cn))) goto done;
    if (!byte_arrays(env, chain, &certs, &sizes, &n) || !byte_arrays(env, objects, &objs, &objSizes, &on)) goto done;
    root = cstring(env, rootfile, &failed);
    if (!failed) co = cstring(env, country, &failed);
    if (!failed) lo = cstring(env, locality, &failed);
    if (!failed) tp = cstring(env, tsa_policy, &failed);
    if (failed) goto done;
    lp_asic_sign_options_init(&o);
    o.certificate = cert;
    o.certificate_size = (size_t)cn;
    o.chain = (const void* const*)certs;
    o.chain_sizes = sizes;
    o.chain_count = (int)n;
    o.key_type = key_type;
    o.digest = digest;
    o.objects = objects ? (const char* const*)objs : NULL;
    o.object_count = objects ? (int)on : 0;
    o.rootfile = root;
    o.time = (int64_t)time;
    o.policy = policy;
    o.commitment = commitment;
    o.country = co;
    o.locality = lo;
    o.tsa_policy = tp;
    s = lp_asic_sign_prepare(PTR(lp_asic, h), &o, &out);
done:
    free(cert);
    free_byte_arrays(certs, sizes, n);
    free_byte_arrays(objs, objSizes, on);
    free(root);
    free(co);
    free(lo);
    free(tp);
    if ((*env)->ExceptionCheck(env)) return 0;
    if (s != LP_OK) {
        if (s == LP_ERR_MEMORY && !out) throw_message(env, s, "out of memory");
        else throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT jlong FN(asicTimestampPrepare)(JNIEnv* env, jclass cls, jlong h, jint digest, jbyteArray policy) {
    lp_asic_timestamp_options o;
    lp_asic_sign_session* out = NULL;
    lp_status s;
    int failed = 0;
    char* p = cstring(env, policy, &failed);
    (void)cls;
    if (failed) return 0;
    lp_asic_timestamp_options_init(&o);
    o.digest = digest;
    o.policy = p;
    s = lp_asic_timestamp_prepare(PTR(lp_asic, h), &o, &out);
    free(p);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT jbyteArray FN(asicSessionData)(JNIEnv* env, jclass cls, jlong h, jint what) {
    int64_t n = lp_asic_sign_session_data(PTR(lp_asic_sign_session, h), what, NULL, 0);
    char* b;
    jbyteArray a;
    (void)cls;
    if (n < 0) return NULL;
    if ((uint64_t)n > (uint64_t)INT_MAX || !(b = (char*)malloc((size_t)n + 1))) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    lp_asic_sign_session_data(PTR(lp_asic_sign_session, h), what, b, (size_t)n);
    a = bytes_of(env, b, (size_t)n);
    free(b);
    return a;
}

JNIEXPORT jlong FN(asicSessionLoad)(JNIEnv* env, jclass cls, jbyteArray data) {
    jsize n;
    lp_asic_sign_session* out = NULL;
    lp_status s;
    void* b = copy_bytes(env, data, &n);
    (void)cls;
    if (!b) return 0;
    s = lp_asic_sign_session_load(b, (size_t)n, &out);
    free(b);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT void FN(asicSessionSetSignature)(JNIEnv* env, jclass cls, jlong h, jbyteArray value, jboolean raw) {
    jsize n;
    lp_status s;
    void* b = copy_bytes(env, value, &n);
    (void)cls;
    if (!b) return;
    s = lp_asic_sign_session_set_signature(PTR(lp_asic_sign_session, h), b, (size_t)n, raw ? LP_SIGN_ECDSA_RAW : 0u);
    free(b);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(asicSessionSetTimestamp)(JNIEnv* env, jclass cls, jlong h, jbyteArray reply) {
    jsize n;
    lp_status s;
    void* b = copy_bytes(env, reply, &n);
    (void)cls;
    if (!b) return;
    s = lp_asic_sign_session_set_timestamp(PTR(lp_asic_sign_session, h), b, (size_t)n);
    free(b);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jlong FN(asicSessionWrite)(JNIEnv* env, jclass cls, jlong h, jlong asic) {
    lp_asic* out = NULL;
    lp_status s = lp_asic_sign_session_write(PTR(lp_asic_sign_session, h), PTR(lp_asic, asic), &out);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT void FN(asicSessionClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_asic_sign_session_close(PTR(lp_asic_sign_session, h));
}

JNIEXPORT jlong FN(asicValidationBegin)(JNIEnv* env, jclass cls, jlong asic) {
    lp_validation* out = NULL;
    lp_status s = lp_asic_validation_begin(PTR(lp_asic, asic), &out);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT jlong FN(asicValidationApply)(JNIEnv* env, jclass cls, jlong v, jlong asic, jint signature) {
    lp_asic* out = NULL;
    lp_status s = lp_asic_validation_apply(PTR(lp_validation, v), PTR(lp_asic, asic), signature, &out);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)out;
}

JNIEXPORT jobject FN(certificateInfo)(JNIEnv* env, jclass cls, jbyteArray data) {
    jsize n = (*env)->GetArrayLength(env, data);
    lp_certificate* c = NULL;
    lp_certificate_info i;
    lp_status s;
    pack p;
    jobject r;
    void* b = malloc((size_t)n + 1);
    (void)cls;
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    (*env)->GetByteArrayRegion(env, data, 0, n, (jbyte*)b);
    s = lp_certificate_open(b, (size_t)n, &c);
    free(b);
    lp_certificate_info_init(&i);
    if (s == LP_OK) s = lp_certificate_get_info(c, &i);
    if (s != LP_OK) {
        lp_certificate_close(c);
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    pack_string(&p, i.subject);
    pack_string(&p, i.issuer);
    pack_string(&p, i.common_name);
    pack_string(&p, i.issuer_common_name);
    pack_string(&p, i.given_name);
    pack_string(&p, i.surnames);
    pack_string(&p, i.tax_id);
    pack_string(&p, i.organization);
    pack_string(&p, i.organization_id);
    pack_string(&p, i.email);
    pack_string(&p, i.serial);
    pack_long(&p, i.not_before);
    pack_long(&p, i.not_after);
    pack_int(&p, i.has_key_usage != 0);
    pack_int(&p, (int32_t)i.key_usage);
    pack_int(&p, i.is_ca != 0);
    pack_int(&p, i.self_signed != 0);
    pack_int(&p, i.key_type);
    pack_int(&p, i.key_bits);
    pack_int(&p, i.qualified != 0);
    pack_int(&p, i.qscd != 0);
    pack_int(&p, (int32_t)i.qc_types);
    pack_int(&p, i.profile);
    r = pack_finish(env, &p);
    lp_certificate_close(c);
    return r;
}

JNIEXPORT void FN(documentSaveCopy)(JNIEnv* env, jclass cls, jlong h, jbyteArray path, jboolean decrypt) {
    lp_status s;
    int failed = 0;
    char* p = cstring(env, path, &failed);
    (void)cls;
    if (failed) return;
    s = lp_document_save_copy(PTR(lp_document, h), p, decrypt ? LP_SAVE_DECRYPT : 0u);
    free(p);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSaveCleanScans)(JNIEnv* env, jclass cls, jlong h, jbyteArray path, jdouble resolution,
                                          jlong cancel) {
    lp_clean_scan_options o;
    lp_status s;
    int failed = 0;
    char* p = cstring(env, path, &failed);
    (void)cls;
    if (failed) return;
    lp_clean_scan_options_init(&o);
    o.resolution = resolution;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_document_save_clean_scans(PTR(lp_document, h), p, &o);
    free(p);
    if (s != LP_OK) throw_status(env, s);
}

/* ---- OCR ---------------------------------------------------------------------------------------------- */

/* An OcrSink called on the calling thread. What it throws is kept and is what the call throws when it returns. */
typedef struct ocr_sink {
    JNIEnv* env;
    jobject sink;
    jthrowable error; /* global reference */
} ocr_sink;

/* The words of one page's OcrSink result: Object[] { byte[][] texts, double[] quads, float[] confidences }. */
static lp_status ocr_words(JNIEnv* env, jobjectArray result, lp_ocr_sink* sink) {
    jobjectArray texts;
    jdoubleArray quads;
    jfloatArray confidences;
    jsize n, k;
    if (!result || (*env)->GetArrayLength(env, result) != 3) return LP_ERR_ARGUMENT;
    texts = (jobjectArray)(*env)->GetObjectArrayElement(env, result, 0);
    quads = (jdoubleArray)(*env)->GetObjectArrayElement(env, result, 1);
    confidences = (jfloatArray)(*env)->GetObjectArrayElement(env, result, 2);
    if (!texts || !quads || !confidences) return LP_ERR_ARGUMENT;
    n = (*env)->GetArrayLength(env, texts);
    if ((*env)->GetArrayLength(env, quads) != 8 * n || (*env)->GetArrayLength(env, confidences) != n)
        return LP_ERR_ARGUMENT;
    for (k = 0; k < n; ++k) {
        lp_ocr_word w;
        lp_status s;
        int failed = 0;
        jbyteArray t = (jbyteArray)(*env)->GetObjectArrayElement(env, texts, k);
        char* text = t ? cstring(env, t, &failed) : NULL;
        if (t) (*env)->DeleteLocalRef(env, t);
        if (failed) return LP_ERR_MEMORY;
        lp_ocr_word_init(&w);
        w.text = text;
        (*env)->GetDoubleArrayRegion(env, quads, 8 * k, 8, w.quad);
        (*env)->GetFloatArrayRegion(env, confidences, k, 1, &w.confidence);
        s = lp_ocr_sink_add_word(sink, &w);
        free(text);
        if (s != LP_OK) return s;
    }
    return LP_OK;
}

static lp_status ocr_recognise(void* user, const lp_bitmap* image, const char* languages, lp_ocr_sink* sink,
                               lp_cancel* cancel) {
    ocr_sink* o = (ocr_sink*)user;
    JNIEnv* env = o->env;
    const jsize row = image->width * 4;
    jbyteArray pixels;
    jobjectArray result;
    lp_status s;
    int y;
    (void)languages;
    (void)cancel;
    if (o->error || (*env)->ExceptionCheck(env)) return LP_ERR_ARGUMENT;
    if ((jlong)row * image->height > INT_MAX) return LP_ERR_MEMORY;
    if ((*env)->PushLocalFrame(env, 16) != 0) {
        (*env)->ExceptionClear(env);
        return LP_ERR_MEMORY;
    }
    pixels = (*env)->NewByteArray(env, row * image->height);
    if (!pixels) {
        (*env)->ExceptionClear(env);
        (*env)->PopLocalFrame(env, NULL);
        return LP_ERR_MEMORY;
    }
    for (y = 0; y < image->height; ++y)
        (*env)->SetByteArrayRegion(env, pixels, y * row, row,
                                   (const jbyte*)((const char*)image->pixels + (size_t)y * image->stride));
    result = (jobjectArray)(*env)->CallObjectMethod(env, o->sink, g.ocr_recognize, pixels, (jint)image->width,
                                                    (jint)image->height);
    if ((*env)->ExceptionCheck(env)) {
        jthrowable e = (*env)->ExceptionOccurred(env);
        (*env)->ExceptionClear(env);
        o->error = (jthrowable)(*env)->NewGlobalRef(env, e);
        (*env)->PopLocalFrame(env, NULL);
        return LP_ERR_IO;
    }
    s = ocr_words(env, result, sink);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return s;
}

JNIEXPORT jint FN(documentOcr)(JNIEnv* env, jclass cls, jlong h, jint first, jint count, jobject sink,
                               jbyteArray name, jbyteArray version, jboolean deterministic, jdouble resolution,
                               jbyteArray languages, jint pages, jboolean clean, jfloat min_confidence,
                               jlong cancel) {
    lp_ocr_provider p;
    lp_ocr_options o;
    ocr_sink os;
    lp_status s;
    int failed = 0, done = 0;
    char* nm = cstring(env, name, &failed);
    char* ver = failed ? NULL : cstring(env, version, &failed);
    char* langs = failed ? NULL : cstring(env, languages, &failed);
    (void)cls;
    if (!failed) {
        os.env = env;
        os.sink = sink;
        os.error = NULL;
        lp_ocr_provider_init(&p);
        p.name = nm;
        p.version = ver;
        p.deterministic = deterministic ? 1 : 0;
        p.recognise = ocr_recognise;
        p.user = &os;
        lp_ocr_options_init(&o);
        o.resolution = resolution;
        o.languages = langs;
        o.pages = pages;
        o.clean = clean ? 1 : 0;
        o.min_confidence = min_confidence;
        o.cancel = PTR(lp_cancel, cancel);
        s = lp_document_ocr(PTR(lp_document, h), first, count, &p, &o, &done);
        if (os.error) {
            (*env)->Throw(env, os.error);
            (*env)->DeleteGlobalRef(env, os.error);
        } else if (s != LP_OK) {
            throw_status(env, s);
        }
    }
    free(nm);
    free(ver);
    free(langs);
    return done;
}

/* ints: deterministic, words; the strings provider, version, languages, date; NULL when the page has no layer. */
JNIEXPORT jobjectArray FN(documentOcrInfo)(JNIEnv* env, jclass cls, jlong h, jint page, jintArray ints) {
    lp_ocr_info i;
    lp_status s;
    jobjectArray out;
    jint v[2];
    (void)cls;
    lp_ocr_info_init(&i);
    s = lp_document_ocr_info(PTR(lp_document, h), page, &i);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    if (!i.present) return NULL;
    v[0] = i.deterministic;
    v[1] = i.words;
    (*env)->SetIntArrayRegion(env, ints, 0, 2, v);
    out = (*env)->NewObjectArray(env, 4, g.byte_array, NULL);
    if (!out) return NULL;
    (*env)->SetObjectArrayElement(env, out, 0, string_of(env, i.provider));
    (*env)->SetObjectArrayElement(env, out, 1, string_of(env, i.version));
    (*env)->SetObjectArrayElement(env, out, 2, string_of(env, i.languages));
    (*env)->SetObjectArrayElement(env, out, 3, string_of(env, i.date));
    return out;
}

JNIEXPORT void FN(documentRemoveOcr)(JNIEnv* env, jclass cls, jlong h, jint page) {
    lp_status s = lp_document_remove_ocr(PTR(lp_document, h), page);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

/* ---- organising pages --------------------------------------------------------------------------------- */

JNIEXPORT void FN(documentArrangePages)(JNIEnv* env, jclass cls, jlong h, jintArray order) {
    const jsize n = (*env)->GetArrayLength(env, order);
    jint* o = (*env)->GetIntArrayElements(env, order, NULL);
    lp_status s;
    (void)cls;
    if (!o) return;
    s = lp_document_arrange_pages(PTR(lp_document, h), (const int*)o, (int)n);
    (*env)->ReleaseIntArrayElements(env, order, o, JNI_ABORT);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentRotatePages)(JNIEnv* env, jclass cls, jlong h, jintArray pages, jint degrees) {
    const jsize n = (*env)->GetArrayLength(env, pages);
    jint* p = (*env)->GetIntArrayElements(env, pages, NULL);
    lp_status s;
    (void)cls;
    if (!p) return;
    s = lp_document_rotate_pages(PTR(lp_document, h), (const int*)p, (int)n, degrees);
    (*env)->ReleaseIntArrayElements(env, pages, p, JNI_ABORT);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentExtractPages)(JNIEnv* env, jclass cls, jlong h, jintArray order, jbyteArray path,
                                        jboolean decrypt) {
    const jsize n = (*env)->GetArrayLength(env, order);
    int failed = 0;
    char* p = cstring(env, path, &failed);
    jint* o;
    lp_status s;
    (void)cls;
    if (failed) return;
    o = (*env)->GetIntArrayElements(env, order, NULL);
    if (!o) {
        free(p);
        return;
    }
    s = lp_document_extract_pages(PTR(lp_document, h), (const int*)o, (int)n, p, decrypt ? LP_SAVE_DECRYPT : 0u);
    (*env)->ReleaseIntArrayElements(env, order, o, JNI_ABORT);
    free(p);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentInsertBlankPages)(JNIEnv* env, jclass cls, jlong h, jint at, jint count, jdouble width,
                                            jdouble height, jint kind, jdouble spacing) {
    lp_new_page p;
    lp_status s;
    (void)cls;
    lp_new_page_init(&p);
    p.width = width;
    p.height = height;
    p.template_kind = kind;
    p.spacing = spacing;
    s = lp_document_insert_blank_pages(PTR(lp_document, h), at, count, &p);
    if (s != LP_OK) throw_status(env, s);
}

/* pages NULL: all of them. */
JNIEXPORT void FN(documentInsertPages)(JNIEnv* env, jclass cls, jlong h, jint at, jlong src, jintArray pages) {
    jint* p = NULL;
    jsize n = 0;
    lp_status s;
    (void)cls;
    if (pages) {
        n = (*env)->GetArrayLength(env, pages);
        p = (*env)->GetIntArrayElements(env, pages, NULL);
        if (!p) return;
    }
    s = lp_document_insert_pages(PTR(lp_document, h), at, PTR(lp_document, src), (const int*)p, (int)n);
    if (p) (*env)->ReleaseIntArrayElements(env, pages, p, JNI_ABORT);
    if (s != LP_OK) throw_status(env, s);
}

/* margins: left, top, right, bottom */
JNIEXPORT void FN(documentSetPageMargins)(JNIEnv* env, jclass cls, jlong h, jint page, jdoubleArray margins) {
    double m[4] = {0, 0, 0, 0};
    lp_status s;
    (void)cls;
    if ((*env)->GetArrayLength(env, margins) != 4) {
        throw_status(env, LP_ERR_ARGUMENT);
        return;
    }
    (*env)->GetDoubleArrayRegion(env, margins, 0, 4, m);
    s = lp_document_set_page_margins(PTR(lp_document, h), page, m);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentPageMargins)(JNIEnv* env, jclass cls, jlong h, jint page, jdoubleArray out) {
    double m[4] = {0, 0, 0, 0};
    lp_status s;
    (void)cls;
    s = lp_document_page_margins(PTR(lp_document, h), page, m);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    (*env)->SetDoubleArrayRegion(env, out, 0, 4, m);
}

JNIEXPORT jbyteArray FN(standardStamp)(JNIEnv* env, jclass cls, jint index) {
    (void)cls;
    return string_of(env, lp_standard_stamp((int)index));
}

/* A stamp's label for a name, its colour written to 'rgb'; NULL for a name that is not standard. */
JNIEXPORT jbyteArray FN(stampLabel)(JNIEnv* env, jclass cls, jbyteArray name, jfloatArray rgb) {
    lp_markup m;
    int failed = 0, standard;
    char* n;
    (void)cls;
    n = cstring(env, name, &failed);
    if (failed) return NULL;
    standard = lp_markup_init_stamp(&m, n);
    if (standard) (*env)->SetFloatArrayRegion(env, rgb, 0, 3, m.color);
    free(n);
    return standard ? string_of(env, m.text) : NULL;
}

/* rect: x0 y0 x1 y1; dims: width, height, stride (RGBA). */
JNIEXPORT jbyteArray FN(documentAddImageStamp)(JNIEnv* env, jclass cls, jlong h, jint page, jdoubleArray rect,
                                               jbyteArray rgba, jintArray dims, jbyteArray jpeg, jfloat opacity,
                                               jbyteArray name, jbyteArray contents, jbyteArray author) {
    lp_image_stamp st;
    double r[4] = {0, 0, 0, 0};
    jint dm[3] = {0, 0, 0};
    char id[LP_ANNOT_ID_MAX];
    char *nm = NULL, *ct = NULL, *au = NULL;
    jbyte* px = NULL;
    jbyteArray data = jpeg ? jpeg : rgba;
    int failed = 0;
    lp_status s = LP_ERR_ARGUMENT;
    (void)cls;
    if (!data || (*env)->GetArrayLength(env, rect) != 4 || (*env)->GetArrayLength(env, dims) != 3) {
        throw_status(env, LP_ERR_ARGUMENT);
        return NULL;
    }
    (*env)->GetDoubleArrayRegion(env, rect, 0, 4, r);
    (*env)->GetIntArrayRegion(env, dims, 0, 3, dm);
    lp_image_stamp_init(&st);
    st.x0 = r[0], st.y0 = r[1], st.x1 = r[2], st.y1 = r[3];
    st.opacity = opacity;
    nm = cstring(env, name, &failed);
    if (!failed) ct = cstring(env, contents, &failed);
    if (!failed) au = cstring(env, author, &failed);
    if (!failed) {
        const jsize len = (*env)->GetArrayLength(env, data);
        st.name = nm, st.contents = ct, st.author = au;
        if (!jpeg && (dm[0] < 1 || dm[1] < 1 || dm[2] < 0 ||
                      (jlong)dm[2] * (dm[1] - 1) + (jlong)dm[0] * 4 > (jlong)len)) {
            throw_message(env, LP_ERR_ARGUMENT, "the pixels are fewer than width, height and stride say");
            failed = 1;
        } else {
            px = (*env)->GetByteArrayElements(env, data, NULL);
            if (!px) failed = 1;
        }
        if (!failed) {
            if (jpeg) {
                st.jpeg = px, st.jpeg_size = (size_t)len;
            } else {
                st.rgba = (const uint8_t*)px, st.width = dm[0], st.height = dm[1], st.stride = (size_t)dm[2];
            }
            id[0] = 0;
            s = lp_document_add_image_stamp(PTR(lp_document, h), (int)page, &st, id, sizeof id);
            (*env)->ReleaseByteArrayElements(env, data, px, JNI_ABORT);
        }
    }
    free(nm), free(ct), free(au);
    if (failed) return NULL;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, id);
}

/* An outline edit from its parts: ints = page, has_top, open, bold, italic; color may be NULL (black). */
static int outline_edit(JNIEnv* env, lp_outline_edit* e, jbyteArray title, jintArray ints, jdouble top,
                        jfloatArray color, char** t) {
    jint v[5] = {-1, 0, 0, 0, 0};
    int failed = 0;
    if ((*env)->GetArrayLength(env, ints) != 5 || (color && (*env)->GetArrayLength(env, color) != 3)) {
        throw_status(env, LP_ERR_ARGUMENT);
        return 0;
    }
    lp_outline_edit_init(e);
    (*env)->GetIntArrayRegion(env, ints, 0, 5, v);
    e->page = v[0], e->has_top = v[1], e->open = v[2], e->bold = v[3], e->italic = v[4];
    e->top = top;
    if (color) (*env)->GetFloatArrayRegion(env, color, 0, 3, e->color);
    *t = cstring(env, title, &failed);
    if (failed) return 0;
    e->title = *t;
    return 1;
}

JNIEXPORT jint FN(documentAddOutlineItem)(JNIEnv* env, jclass cls, jlong h, jint parent, jint before,
                                          jbyteArray title, jintArray ints, jdouble top, jfloatArray color) {
    lp_outline_edit e;
    char* t = NULL;
    int index = -1;
    lp_status s;
    (void)cls;
    if (!outline_edit(env, &e, title, ints, top, color, &t)) return -1;
    s = lp_document_add_outline_item(PTR(lp_document, h), (int)parent, (int)before, &e, &index);
    free(t);
    if (s != LP_OK) throw_status(env, s);
    return index;
}

JNIEXPORT void FN(documentSetOutlineItem)(JNIEnv* env, jclass cls, jlong h, jint index, jbyteArray title,
                                          jintArray ints, jdouble top, jfloatArray color) {
    lp_outline_edit e;
    char* t = NULL;
    lp_status s;
    (void)cls;
    if (!outline_edit(env, &e, title, ints, top, color, &t)) return;
    s = lp_document_set_outline_item(PTR(lp_document, h), (int)index, &e);
    free(t);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentMoveOutlineItem)(JNIEnv* env, jclass cls, jlong h, jint index, jint parent, jint before) {
    const lp_status s = lp_document_move_outline_item(PTR(lp_document, h), (int)index, (int)parent, (int)before);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentDeleteOutlineItem)(JNIEnv* env, jclass cls, jlong h, jint index) {
    const lp_status s = lp_document_delete_outline_item(PTR(lp_document, h), (int)index);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSetAnnotHidden)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id,
                                          jboolean hidden) {
    int failed = 0;
    char* i = cstring(env, id, &failed);
    lp_status s;
    (void)cls;
    if (failed) return;
    s = lp_document_set_annot_hidden(PTR(lp_document, h), (int)page, i, hidden ? 1 : 0);
    free(i);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(documentSetAnnotLayer)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id,
                                         jbyteArray layer) {
    int failed = 0;
    char* i = cstring(env, id, &failed);
    char* l;
    lp_status s;
    (void)cls;
    if (failed) return;
    l = cstring(env, layer, &failed);
    if (failed) {
        free(i);
        return;
    }
    s = lp_document_set_annot_layer(PTR(lp_document, h), (int)page, i, l);
    free(i);
    free(l);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jbyteArray FN(documentAddFileAnnot)(JNIEnv* env, jclass cls, jlong h, jint page, jdouble x, jdouble y,
                                              jbyteArray data, jbyteArray fileName, jbyteArray mimeType,
                                              jbyteArray description, jint icon, jfloatArray color,
                                              jbyteArray contents, jbyteArray author) {
    lp_file_annot f;
    char id[LP_ANNOT_ID_MAX];
    char *fn = NULL, *mt = NULL, *de = NULL, *ct = NULL, *au = NULL;
    jbyte* bytes = NULL;
    int failed = 0;
    lp_status s = LP_ERR_ARGUMENT;
    (void)cls;
    lp_file_annot_init(&f);
    f.x = x, f.y = y;
    f.icon = (int)icon;
    if (color) {
        if ((*env)->GetArrayLength(env, color) != 3) {
            throw_status(env, LP_ERR_ARGUMENT);
            return NULL;
        }
        (*env)->GetFloatArrayRegion(env, color, 0, 3, f.color);
    }
    fn = cstring(env, fileName, &failed);
    if (!failed) mt = cstring(env, mimeType, &failed);
    if (!failed) de = cstring(env, description, &failed);
    if (!failed) ct = cstring(env, contents, &failed);
    if (!failed) au = cstring(env, author, &failed);
    if (!failed) {
        const jsize len = (*env)->GetArrayLength(env, data);
        bytes = (*env)->GetByteArrayElements(env, data, NULL);
        if (!bytes) {
            failed = 1;
        } else {
            f.data = bytes, f.data_size = (size_t)len;
            f.file_name = fn, f.mime_type = mt, f.description = de, f.contents = ct, f.author = au;
            id[0] = 0;
            s = lp_document_add_file_annot(PTR(lp_document, h), (int)page, &f, id, sizeof id);
            (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
        }
    }
    free(fn), free(mt), free(de), free(ct), free(au);
    if (failed) return NULL;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return string_of(env, id);
}

JNIEXPORT jbyteArray FN(documentExportXfdf)(JNIEnv* env, jclass cls, jlong h, jint what, jbyteArray fileName) {
    int failed = 0;
    char* fn = cstring(env, fileName, &failed);
    lp_xfdf* x = NULL;
    lp_status s;
    size_t n = 0;
    const char* p;
    jbyteArray out;
    (void)cls;
    if (failed) return NULL;
    s = lp_document_export_xfdf(PTR(lp_document, h), (uint32_t)what, fn, &x);
    free(fn);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    p = lp_xfdf_data(x, &n);
    out = bytes_of(env, p, n);
    lp_xfdf_close(x);
    return out;
}

/* The report: added, replaced, skipped annotations; fields set, skipped; same document (1, 0, -1). */
JNIEXPORT jintArray FN(documentImportXfdf)(JNIEnv* env, jclass cls, jlong h, jbyteArray data, jint what) {
    lp_xfdf_report r;
    lp_status s;
    jbyte* bytes;
    jintArray out;
    jint v[6];
    const jsize len = (*env)->GetArrayLength(env, data);
    (void)cls;
    bytes = (*env)->GetByteArrayElements(env, data, NULL);
    if (!bytes) return NULL;
    lp_xfdf_report_init(&r);
    s = lp_document_import_xfdf(PTR(lp_document, h), bytes, (size_t)len, (uint32_t)what, &r);
    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    v[0] = r.annots_added, v[1] = r.annots_replaced, v[2] = r.annots_skipped;
    v[3] = r.fields_set, v[4] = r.fields_skipped, v[5] = r.same_document;
    out = (*env)->NewIntArray(env, 6);
    if (out) (*env)->SetIntArrayRegion(env, out, 0, 6, v);
    return out;
}

JNIEXPORT void FN(documentSetAnnotRect)(JNIEnv* env, jclass cls, jlong h, jint page, jbyteArray id,
                                        jdoubleArray rect) {
    double r[4] = {0, 0, 0, 0};
    int failed = 0;
    char* i;
    lp_status s;
    (void)cls;
    if ((*env)->GetArrayLength(env, rect) != 4) {
        throw_status(env, LP_ERR_ARGUMENT);
        return;
    }
    (*env)->GetDoubleArrayRegion(env, rect, 0, 4, r);
    i = cstring(env, id, &failed);
    if (failed) return;
    s = lp_document_set_annot_rect(PTR(lp_document, h), (int)page, i, r[0], r[1], r[2], r[3]);
    free(i);
    if (s != LP_OK) throw_status(env, s);
}

/* ---- layers ------------------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(documentLayers)(JNIEnv* env, jclass cls, jlong h) {
    lp_layers* l = NULL;
    lp_status s = lp_document_layers(PTR(lp_document, h), &l);
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(l);
}

JNIEXPORT void FN(layersClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_layers_close(PTR(lp_layers, h));
}

/* The layers with their current state, the panel rows and the configuration names. */
JNIEXPORT jobject FN(layersState)(JNIEnv* env, jclass cls, jlong h) {
    const lp_layers* l = PTR(lp_layers, h);
    lp_status s = LP_OK;
    pack p;
    int i, n;
    (void)cls;
    memset(&p, 0, sizeof p);
    n = lp_layers_count(l);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_layer x;
        lp_layer_init(&x);
        s = lp_layers_get(l, i, &x);
        if (s != LP_OK) break;
        pack_string(&p, x.name ? x.name : "");
        pack_int(&p, x.visible != 0);
        pack_int(&p, x.locked != 0);
    }
    n = s == LP_OK ? lp_layers_row_count(l) : 0;
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_layer_row row;
        lp_layer_row_init(&row);
        s = lp_layers_get_row(l, i, &row);
        if (s != LP_OK) break;
        pack_int(&p, row.layer);
        pack_int(&p, row.depth);
        pack_string(&p, row.label);
    }
    n = s == LP_OK ? lp_layers_config_count(l) : 0;
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        const char* name = lp_layers_config_name(l, i);
        pack_string(&p, name ? name : "");
    }
    if (s != LP_OK) {
        pack_free(&p);
        throw_status(env, s);
        return NULL;
    }
    return pack_finish(env, &p);
}

JNIEXPORT void FN(layersSetVisible)(JNIEnv* env, jclass cls, jlong h, jint index, jboolean visible) {
    lp_status s = lp_layers_set_visible(PTR(lp_layers, h), index, visible ? 1 : 0);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(layersApplyConfig)(JNIEnv* env, jclass cls, jlong h, jint config) {
    lp_status s = lp_layers_apply_config(PTR(lp_layers, h), config);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(layersApplyIntent)(JNIEnv* env, jclass cls, jlong h, jint intent) {
    lp_status s = lp_layers_apply_intent(PTR(lp_layers, h), intent);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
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

JNIEXPORT jlong FN(pageLoad)(JNIEnv* env, jclass cls, jlong doc, jint index, jint annotations, jboolean text,
                             jint intent, jlong cancel, jobject progress) {
    lp_load_options o;
    progress_sink ps;
    lp_page* page = NULL;
    lp_status s;
    (void)cls;
    lp_load_options_init(&o);
    o.annotations = annotations;
    o.text = text ? 1 : 0;
    o.intent = intent;
    o.cancel = PTR(lp_cancel, cancel);
    progress_init(&ps, env, progress);
    if (progress) {
        o.progress = progress_call;
        o.progress_user = &ps;
    }
    s = lp_page_load(PTR(lp_document, doc), index, &o, &page);
    if (ps.error) {
        if (s == LP_OK) lp_page_close(page);
        (*env)->Throw(env, ps.error);
        return 0;
    }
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

static jstring jstr(JNIEnv* env, const char* s) { return (*env)->NewStringUTF(env, s ? s : ""); }

JNIEXPORT jint FN(pageViewportCount)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return lp_page_viewport_count(PTR(lp_page, h));
}

JNIEXPORT jint FN(pageViewportGet)(JNIEnv* env, jclass cls, jlong h, jint i, jdoubleArray box, jobjectArray strings) {
    lp_page_viewport v;
    lp_status s;
    jdouble b[4];
    (void)cls;
    lp_page_viewport_init(&v);
    s = lp_page_viewport_get(PTR(lp_page, h), i, &v);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    b[0] = v.x0;
    b[1] = v.y0;
    b[2] = v.x1;
    b[3] = v.y1;
    (*env)->SetDoubleArrayRegion(env, box, 0, 4, b);
    (*env)->SetObjectArrayElement(env, strings, 0, jstr(env, v.name));
    (*env)->SetObjectArrayElement(env, strings, 1, jstr(env, v.ratio));
    (*env)->SetObjectArrayElement(env, strings, 2, jstr(env, v.units));
    (*env)->SetObjectArrayElement(env, strings, 3, jstr(env, v.length_units));
    (*env)->SetObjectArrayElement(env, strings, 4, jstr(env, v.area_units));
    (*env)->SetObjectArrayElement(env, strings, 5, jstr(env, v.crs));
    return v.kind;
}

JNIEXPORT jint FN(pageViewportAt)(JNIEnv* env, jclass cls, jlong h, jdouble x, jdouble y) {
    (void)env;
    (void)cls;
    return lp_page_viewport_at(PTR(lp_page, h), x, y);
}

JNIEXPORT jint FN(pageMeasurePoint)(JNIEnv* env, jclass cls, jlong h, jdouble x, jdouble y, jdoubleArray out) {
    lp_measure_point p;
    lp_status s;
    jdouble v[5];
    (void)cls;
    lp_measure_point_init(&p);
    s = lp_page_measure_point(PTR(lp_page, h), x, y, &p);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    v[0] = p.x;
    v[1] = p.y;
    v[2] = p.lat;
    v[3] = p.lon;
    v[4] = p.viewport;
    (*env)->SetDoubleArrayRegion(env, out, 0, 5, v);
    return p.kind;
}

JNIEXPORT void FN(pageGeoToPoint)(JNIEnv* env, jclass cls, jlong h, jint viewport, jdouble lat, jdouble lon,
                                  jdoubleArray out) {
    jdouble v[2] = {0, 0};
    lp_status s;
    (void)cls;
    s = lp_page_geo_to_point(PTR(lp_page, h), viewport, lat, lon, &v[0], &v[1]);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    (*env)->SetDoubleArrayRegion(env, out, 0, 2, v);
}

JNIEXPORT jstring FN(pageMeasure)(JNIEnv* env, jclass cls, jlong h, jdoubleArray xy, jboolean area, jdoubleArray out) {
    lp_measure m;
    lp_status s;
    jdouble v[3];
    const jsize n = (*env)->GetArrayLength(env, xy);
    jdouble* p = (*env)->GetDoubleArrayElements(env, xy, NULL);
    (void)cls;
    if (!p) return NULL;
    lp_measure_init(&m);
    s = area ? lp_page_measure_area(PTR(lp_page, h), p, n / 2, &m) : lp_page_measure_length(PTR(lp_page, h), p, n / 2, &m);
    (*env)->ReleaseDoubleArrayElements(env, xy, p, JNI_ABORT);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    v[0] = m.value;
    v[1] = m.viewport;
    v[2] = m.kind;
    (*env)->SetDoubleArrayRegion(env, out, 0, 3, v);
    return jstr(env, m.units);
}

JNIEXPORT jint FN(pageSnap)(JNIEnv* env, jclass cls, jlong h, jdouble x, jdouble y, jdouble radius, jint kinds,
                           jdoubleArray out) {
    lp_snap sn;
    lp_status s;
    jdouble v[3];
    (void)cls;
    lp_snap_init(&sn);
    s = lp_page_snap(PTR(lp_page, h), x, y, radius, (unsigned)kinds, &sn);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    v[0] = sn.x;
    v[1] = sn.y;
    v[2] = sn.distance;
    (*env)->SetDoubleArrayRegion(env, out, 0, 3, v);
    return sn.kind;
}

/* options: doubles resolution, merge, max_shift; ints threshold, antialias, min_pixels. */
JNIEXPORT jlong FN(pageDiff)(JNIEnv* env, jclass cls, jlong a, jlong b, jdoubleArray doubles, jintArray ints,
                             jlong cancel) {
    lp_diff_options o;
    lp_diff* d = NULL;
    lp_status s;
    jdouble dv[3];
    jint iv[3];
    (void)cls;
    (*env)->GetDoubleArrayRegion(env, doubles, 0, 3, dv);
    (*env)->GetIntArrayRegion(env, ints, 0, 3, iv);
    lp_diff_options_init(&o);
    o.resolution = dv[0];
    o.merge = dv[1];
    o.max_shift = dv[2];
    o.threshold = iv[0];
    o.antialias = iv[1];
    o.min_pixels = iv[2];
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_page_diff(PTR(const lp_page, a), PTR(const lp_page, b), &o, &d);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)d;
}

/* width, height, resolution, x0, y1, dx, dy, pixels, then x0, y0, x1, y1, kind, pixels per region. */
JNIEXPORT jdoubleArray FN(diffData)(JNIEnv* env, jclass cls, jlong h) {
    const lp_diff* d = PTR(const lp_diff, h);
    lp_diff_info i;
    const int n = lp_diff_count(d);
    jdoubleArray out;
    int k;
    (void)cls;
    lp_diff_info_init(&i);
    lp_diff_get_info(d, &i);
    out = (*env)->NewDoubleArray(env, 8 + 6 * n);
    if (!out) return NULL;
    {
        const jdouble v[8] = {i.width, i.height, i.resolution, i.x0, i.y1, i.dx, i.dy, (jdouble)i.pixels};
        (*env)->SetDoubleArrayRegion(env, out, 0, 8, v);
    }
    for (k = 0; k < n; ++k) {
        lp_diff_region r;
        jdouble v[6];
        lp_diff_region_init(&r);
        lp_diff_get(d, k, &r);
        v[0] = r.x0, v[1] = r.y0, v[2] = r.x1, v[3] = r.y1, v[4] = r.kind, v[5] = r.pixels;
        (*env)->SetDoubleArrayRegion(env, out, 8 + 6 * k, 6, v);
    }
    return out;
}

JNIEXPORT void FN(diffMask)(JNIEnv* env, jclass cls, jlong h, jbyteArray out) {
    jbyte* b = (*env)->GetByteArrayElements(env, out, NULL);
    lp_diff_info i;
    (void)cls;
    if (!b) return;
    lp_diff_info_init(&i);
    lp_diff_get_info(PTR(const lp_diff, h), &i);
    lp_diff_mask(PTR(const lp_diff, h), (uint8_t*)b, (size_t)i.width);
    (*env)->ReleaseByteArrayElements(env, out, b, 0);
}

JNIEXPORT void FN(diffClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_diff_close(PTR(lp_diff, h));
}

JNIEXPORT void FN(pageObjectAt)(JNIEnv* env, jclass cls, jlong h, jdouble x, jdouble y, jdouble tolerance,
                                jintArray ints, jdoubleArray doubles, jobjectArray strings) {
    lp_object_info o;
    lp_status s;
    jint iv[6];
    jdouble dv[5];
    (void)cls;
    lp_object_info_init(&o);
    s = lp_page_object_at(PTR(lp_page, h), x, y, tolerance, &o);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    iv[0] = o.kind;
    iv[1] = o.filled;
    iv[2] = o.stroked;
    iv[3] = (jint)o.fill_color;
    iv[4] = (jint)o.stroke_color;
    iv[5] = o.mcid;
    dv[0] = o.line_width;
    dv[1] = o.x0;
    dv[2] = o.y0;
    dv[3] = o.x1;
    dv[4] = o.y1;
    (*env)->SetIntArrayRegion(env, ints, 0, 6, iv);
    (*env)->SetDoubleArrayRegion(env, doubles, 0, 5, dv);
    (*env)->SetObjectArrayElement(env, strings, 0, o.layer ? (*env)->NewStringUTF(env, o.layer) : NULL);
    (*env)->SetObjectArrayElement(env, strings, 1, o.font ? (*env)->NewStringUTF(env, o.font) : NULL);
}

JNIEXPORT void FN(pageContentBox)(JNIEnv* env, jclass cls, jlong h, jdouble resolution, jint threshold,
                                  jdouble min_size, jlong cancel, jdoubleArray out) {
    lp_content_box_options o;
    double r[4];
    lp_status s;
    (void)cls;
    lp_content_box_options_init(&o);
    o.resolution = resolution;
    o.threshold = threshold;
    o.min_size = min_size;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_page_content_box(PTR(lp_page, h), &o, r);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    (*env)->SetDoubleArrayRegion(env, out, 0, 4, r);
}

/* region: x0, y0, x1, y1 (all 0: the crop box). */
JNIEXPORT jlong FN(pageLines)(JNIEnv* env, jclass cls, jlong h, jdoubleArray region, jdouble resolution,
                              jlong cancel) {
    lp_lines_options o;
    lp_lines* l = NULL;
    lp_status s;
    jdouble r[4];
    (void)cls;
    if ((*env)->GetArrayLength(env, region) != 4) {
        throw_status(env, LP_ERR_ARGUMENT);
        return 0;
    }
    (*env)->GetDoubleArrayRegion(env, region, 0, 4, r);
    lp_lines_options_init(&o);
    o.x0 = r[0], o.y0 = r[1], o.x1 = r[2], o.y1 = r[3];
    o.resolution = resolution;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_page_lines(PTR(const lp_page, h), &o, &l);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)l;
}

/* Per region: x0, y0, x1, y1, handwritten, confidence. */
JNIEXPORT jdoubleArray FN(pageHandwriting)(JNIEnv* env, jclass cls, jlong h, jdouble resolution, jboolean all_pages,
                                           jlong cancel) {
    lp_handwriting_options o;
    lp_handwriting* w = NULL;
    lp_writing_region r;
    jdoubleArray out = NULL;
    jdouble* v;
    lp_status s;
    int n, k;
    (void)cls;
    lp_handwriting_options_init(&o);
    o.resolution = resolution;
    o.all_pages = all_pages ? 1 : 0;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_page_handwriting(PTR(const lp_page, h), &o, &w);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    n = lp_handwriting_count(w);
    if (n < 0) n = 0;
    v = (jdouble*)malloc(n > 0 ? (size_t)n * 6 * sizeof *v : 1);
    if (!v) {
        lp_handwriting_close(w);
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    for (k = 0; k < n && s == LP_OK; ++k) {
        lp_writing_region_init(&r);
        s = lp_handwriting_get(w, k, &r);
        v[6 * k] = r.x0, v[6 * k + 1] = r.y0, v[6 * k + 2] = r.x1, v[6 * k + 3] = r.y1;
        v[6 * k + 4] = r.handwritten, v[6 * k + 5] = r.confidence;
    }
    lp_handwriting_close(w);
    if (s != LP_OK) {
        throw_status(env, s);
    } else {
        out = (*env)->NewDoubleArray(env, n * 6);
        if (out && n > 0) (*env)->SetDoubleArrayRegion(env, out, 0, n * 6, v);
    }
    free(v);
    return out;
}

JNIEXPORT jlong FN(greyLines)(JNIEnv* env, jclass cls, jbyteArray grey, jint width, jint height, jint stride) {
    lp_lines* l = NULL;
    lp_status s;
    jbyte* px;
    (void)cls;
    if (width < 1 || height < 1 || stride < width ||
        (jlong)stride * (height - 1) + width > (jlong)(*env)->GetArrayLength(env, grey)) {
        throw_message(env, LP_ERR_ARGUMENT, "the pixels are fewer than width, height and stride say");
        return 0;
    }
    px = (*env)->GetByteArrayElements(env, grey, NULL);
    if (!px) return 0;
    s = lp_grey_lines((const uint8_t*)px, width, height, (size_t)stride, &l);
    (*env)->ReleaseByteArrayElements(env, grey, px, JNI_ABORT);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)l;
}

/* line count, word count; per line quad (8), x0, y0, x1, y1, bx0, by0, bx1, by1, x_height, first_word, words;
   per word quad (8), x0, y0, x1, y1, line. */
JNIEXPORT jdoubleArray FN(linesData)(JNIEnv* env, jclass cls, jlong h) {
    const lp_lines* l = PTR(const lp_lines, h);
    const int n = lp_lines_count(l), m = lp_lines_word_count(l);
    jdoubleArray out;
    jsize at = 2;
    int k;
    (void)cls;
    out = (*env)->NewDoubleArray(env, 2 + 19 * n + 13 * m);
    if (!out) return NULL;
    {
        const jdouble v[2] = {n, m};
        (*env)->SetDoubleArrayRegion(env, out, 0, 2, v);
    }
    for (k = 0; k < n; ++k, at += 19) {
        lp_line r;
        lp_line_init(&r);
        lp_lines_get(l, k, &r);
        {
            const jdouble v[19] = {r.quad.x0, r.quad.y0, r.quad.x1, r.quad.y1, r.quad.x2, r.quad.y2,
                                   r.quad.x3, r.quad.y3, r.x0, r.y0, r.x1, r.y1, r.bx0, r.by0, r.bx1, r.by1,
                                   r.x_height, r.first_word, r.words};
            (*env)->SetDoubleArrayRegion(env, out, at, 19, v);
        }
    }
    for (k = 0; k < m; ++k, at += 13) {
        lp_line_word w;
        lp_line_word_init(&w);
        lp_lines_get_word(l, k, &w);
        {
            const jdouble v[13] = {w.quad.x0, w.quad.y0, w.quad.x1, w.quad.y1, w.quad.x2, w.quad.y2,
                                   w.quad.x3, w.quad.y3, w.x0, w.y0, w.x1, w.y1, w.line};
            (*env)->SetDoubleArrayRegion(env, out, at, 13, v);
        }
    }
    return out;
}

JNIEXPORT void FN(linesClose)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_lines_close(PTR(lp_lines, h));
}

JNIEXPORT jdouble FN(pageScanSkew)(JNIEnv* env, jclass cls, jlong h) {
    double r = 0;
    lp_status s = lp_page_scan_skew(PTR(const lp_page, h), &r);
    (void)cls;
    if (s != LP_OK) throw_status(env, s);
    return r;
}

JNIEXPORT void FN(pageScanCrop)(JNIEnv* env, jclass cls, jlong h, jdouble resolution, jdouble min_size,
                                jdouble margin, jlong cancel, jdoubleArray out) {
    lp_scan_crop_options o;
    double r[4];
    lp_status s;
    (void)cls;
    lp_scan_crop_options_init(&o);
    o.resolution = resolution;
    o.min_size = min_size;
    o.margin = margin;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_page_scan_crop(PTR(const lp_page, h), &o, r);
    if (s != LP_OK) {
        throw_status(env, s);
        return;
    }
    (*env)->SetDoubleArrayRegion(env, out, 0, 4, r);
}

JNIEXPORT jdoubleArray FN(documentScanCrops)(JNIEnv* env, jclass cls, jlong h, jint first, jint count,
                                             jdouble resolution, jdouble min_size, jdouble margin, jlong cancel) {
    lp_scan_crop_options o;
    double* r;
    jdoubleArray out = NULL;
    lp_status s;
    (void)cls;
    if (count <= 0 || count > (1 << 28)) {
        throw_message(env, LP_ERR_ARGUMENT, "count out of range");
        return NULL;
    }
    r = (double*)malloc((size_t)count * 4 * sizeof(double));
    if (!r) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    lp_scan_crop_options_init(&o);
    o.resolution = resolution;
    o.min_size = min_size;
    o.margin = margin;
    o.cancel = PTR(lp_cancel, cancel);
    s = lp_document_scan_crops(PTR(lp_document, h), first, count, &o, r);
    if (s != LP_OK) {
        throw_status(env, s);
    } else {
        out = (*env)->NewDoubleArray(env, count * 4);
        if (out) (*env)->SetDoubleArrayRegion(env, out, 0, count * 4, r);
    }
    free(r);
    return out;
}

JNIEXPORT jlong FN(pageGeneration)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jlong)lp_page_generation(PTR(lp_page, h));
}

JNIEXPORT jint FN(pageDropped)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jint)lp_page_dropped(PTR(lp_page, h));
}

JNIEXPORT jint FN(pageProblems)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jint)lp_page_problems(PTR(lp_page, h));
}

/* Quadrilaterals of item index of a list: fn(list, index, quads, cap) returns how many there are. */
typedef int (*quads_fn)(const void* list, int index, lp_quad* quads, int cap);

static void pack_list_quads(pack* p, quads_fn fn, const void* list, int index) {
    lp_quad local[4];
    lp_quad* q = local;
    int n = fn(list, index, local, 4), m = n;
    if (n > 4) {
        q = (lp_quad*)malloc((size_t)n * sizeof *q);
        if (!q) {
            p->failed = 1;
            return;
        }
        m = fn(list, index, q, n);
        if (m > n) m = n;
    }
    if (m < 0) m = 0;
    pack_int(p, m);
    pack_quads(p, q, m);
    if (q != local) free(q);
}

static int link_quads(const void* list, int index, lp_quad* quads, int cap) {
    return lp_links_quads((const lp_links*)list, index, quads, cap);
}

static int annot_quads(const void* list, int index, lp_quad* quads, int cap) {
    return lp_annots_quads((const lp_annots*)list, index, quads, cap);
}

JNIEXPORT jobject FN(pageLinks)(JNIEnv* env, jclass cls, jlong h) {
    lp_links* l = NULL;
    lp_status s = lp_page_links(PTR(lp_page, h), &l);
    pack p;
    int i, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_links_count(l);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_link k;
        lp_action a;
        lp_link_init(&k);
        lp_action_init(&a);
        s = lp_links_get(l, i, &k);
        if (s != LP_OK) break;
        if (lp_links_action(l, i, &a) != LP_OK) lp_action_init(&a);
        pack_double(&p, k.x0);
        pack_double(&p, k.y0);
        pack_double(&p, k.x1);
        pack_double(&p, k.y1);
        pack_list_quads(&p, link_quads, l, i);
        pack_action(&p, &a);
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_links_close(l);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_links_close(l);
    return r;
}

/* The polygon's x, y pairs as a C array (free it); NULL with an exception thrown when out of memory. */
static double* polygon_of(JNIEnv* env, jdoubleArray polygon, int* points) {
    const jsize n = (*env)->GetArrayLength(env, polygon);
    double* p = (double*)malloc(n > 0 ? (size_t)n * sizeof(double) : 1);
    *points = (int)(n / 2);
    if (!p) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    if (n > 0) (*env)->GetDoubleArrayRegion(env, polygon, 0, n, p);
    return p;
}

/* An int array of the first n values of v. */
static jintArray ints_of(JNIEnv* env, const int* v, int n) {
    jintArray a = (*env)->NewIntArray(env, n);
    if (a && n > 0) (*env)->SetIntArrayRegion(env, a, 0, n, (const jint*)v);
    return a;
}

JNIEXPORT jintArray FN(pageAnnotsLasso)(JNIEnv* env, jclass cls, jlong h, jdoubleArray polygon, jdouble fraction) {
    lp_annots* a = NULL;
    lp_status s = lp_page_annots(PTR(lp_page, h), &a);
    int points, n, m;
    int* out;
    double* p;
    jintArray r = NULL;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    p = polygon_of(env, polygon, &points);
    if (p) {
        n = lp_annots_lasso(a, p, points, fraction, NULL, 0);
        out = (int*)malloc(n > 0 ? (size_t)n * sizeof(int) : 1);
        if (!out) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
        } else {
            m = n > 0 ? lp_annots_lasso(a, p, points, fraction, out, n) : 0;
            r = ints_of(env, out, m > n ? n : (m > 0 ? m : 0));
            free(out);
        }
        free(p);
    }
    lp_annots_close(a);
    return r;
}

/* The ink words of annotation index: their count, then text and quad each (texts valid while the list is open). */
static void pack_ink_words(pack* p, const lp_annots* a, int index) {
    lp_ink_word* w;
    int n = lp_annots_ink_words(a, index, NULL, 0), m, k;
    if (n <= 0) {
        pack_int(p, 0);
        return;
    }
    w = (lp_ink_word*)malloc((size_t)n * sizeof *w);
    if (!w) {
        p->failed = 1;
        return;
    }
    for (k = 0; k < n; ++k) lp_ink_word_init(&w[k]);
    m = lp_annots_ink_words(a, index, w, n);
    if (m > n) m = n;
    pack_int(p, m);
    for (k = 0; k < m; ++k) {
        pack_string(p, w[k].text);
        pack_quads(p, &w[k].quad, 1);
    }
    free(w);
}

/* Matches in the page's handwritten notes: annotation, first word, word count and quad corners, 11 values each. */
JNIEXPORT jdoubleArray FN(pageAnnotsFind)(JNIEnv* env, jclass cls, jlong h, jbyteArray query, jboolean match_case,
                                          jboolean diacritics, jboolean whole_word) {
    lp_annots* a = NULL;
    lp_search_options o;
    lp_ink_match* m = NULL;
    double* v = NULL;
    jdoubleArray r = NULL;
    int failed = 0, n, got = 0, k;
    char* q = cstring(env, query, &failed);
    lp_status s;
    (void)cls;
    if (failed) return NULL;
    s = lp_page_annots(PTR(lp_page, h), &a);
    if (s != LP_OK) {
        free(q);
        throw_status(env, s);
        return NULL;
    }
    search_options(&o, match_case, diacritics, whole_word);
    n = lp_annots_find(a, q ? q : "", &o, NULL, 0);
    if (n > 0) {
        m = (lp_ink_match*)malloc((size_t)n * sizeof *m);
        v = (double*)malloc((size_t)n * 11 * sizeof *v);
        if (m && v) {
            for (k = 0; k < n; ++k) lp_ink_match_init(&m[k]);
            got = lp_annots_find(a, q ? q : "", &o, m, n);
            if (got > n) got = n;
            for (k = 0; k < got; ++k) {
                double* d = v + 11 * k;
                d[0] = m[k].annot, d[1] = m[k].first_word, d[2] = m[k].word_count;
                memcpy(d + 3, &m[k].quad, 8 * sizeof(double));
            }
        }
    }
    if (n > 0 && (!m || !v)) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
    } else {
        r = (*env)->NewDoubleArray(env, got * 11);
        if (r && got > 0) (*env)->SetDoubleArrayRegion(env, r, 0, got * 11, v);
    }
    free(m);
    free(v);
    free(q);
    lp_annots_close(a);
    return r;
}

JNIEXPORT jobject FN(pageAnnots)(JNIEnv* env, jclass cls, jlong h) {
    lp_annots* a = NULL;
    lp_status s = lp_page_annots(PTR(lp_page, h), &a);
    pack p;
    int i, n;
    jobject r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    n = lp_annots_count(a);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_annot x;
        lp_annot_init(&x);
        s = lp_annots_get(a, i, &x);
        if (s != LP_OK) break;
        pack_string(&p, x.type);
        pack_string(&p, x.contents);
        pack_string(&p, x.author);
        pack_string(&p, x.subject);
        pack_string(&p, x.name);
        pack_string(&p, x.modified);
        pack_string(&p, x.created);
        pack_string(&p, x.state);
        pack_string(&p, x.state_model);
        pack_string(&p, x.file_name);
        pack_double(&p, x.x0);
        pack_double(&p, x.y0);
        pack_double(&p, x.x1);
        pack_double(&p, x.y1);
        pack_int(&p, x.in_reply_to);
        pack_int(&p, x.reply_is_group != 0);
        pack_int(&p, x.popup);
        pack_int(&p, x.parent);
        pack_int(&p, (int32_t)x.flags);
        pack_int(&p, x.has_color != 0);
        pack_double(&p, x.color[0]);
        pack_double(&p, x.color[1]);
        pack_double(&p, x.color[2]);
        pack_double(&p, x.opacity);
        pack_int(&p, x.has_file != 0);
        pack_long(&p, x.file_size);
        pack_list_quads(&p, annot_quads, a, i);
        pack_string(&p, lp_annots_layer(a, i));
        pack_int(&p, lp_annots_markup_kind(a, i));
        pack_ink_words(&p, a, i);
        pack_int(&p, lp_annots_snapped(a, i) != 0);
    }
    if (s != LP_OK) {
        pack_free(&p);
        lp_annots_close(a);
        throw_status(env, s);
        return NULL;
    }
    r = pack_finish(env, &p);
    lp_annots_close(a);
    return r;
}

static int64_t annot_file(const void* list, int index, void* buf, size_t cap) {
    return lp_annots_file((const lp_annots*)list, index, buf, cap);
}

/* The file attached to annotation index; NULL when there is none or it cannot be read. */
JNIEXPORT jbyteArray FN(pageAnnotFile)(JNIEnv* env, jclass cls, jlong h, jint index) {
    lp_annots* a = NULL;
    lp_status s = lp_page_annots(PTR(lp_page, h), &a);
    jbyteArray r;
    (void)cls;
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    r = file_bytes(env, annot_file, a, index);
    lp_annots_close(a);
    return r;
}

JNIEXPORT jobject FN(pageImages)(JNIEnv* env, jclass cls, jlong h) {
    const lp_page* page = PTR(lp_page, h);
    pack p;
    int i, k, n = lp_page_image_count(page);
    lp_status s = LP_OK;
    (void)cls;
    memset(&p, 0, sizeof p);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_page_image im;
        lp_page_image_init(&im);
        s = lp_page_get_image(page, i, &im);
        if (s != LP_OK) break;
        pack_double(&p, im.x0);
        pack_double(&p, im.y0);
        pack_double(&p, im.x1);
        pack_double(&p, im.y1);
        for (k = 0; k < 6; ++k) pack_double(&p, im.matrix[k]);
        pack_int(&p, im.width);
        pack_int(&p, im.height);
        pack_int(&p, im.stencil != 0);
        pack_int(&p, im.mcid);
    }
    if (s != LP_OK) {
        pack_free(&p);
        throw_status(env, s);
        return NULL;
    }
    return pack_finish(env, &p);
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

/* Render parameters from RenderOptions: look holds look, paper, text_darken, contrast, levels, dither, dither_x,
   dither_y, night_images, scan_bold, overprint and glyphs. */
static void params_in(JNIEnv* env, lp_render_params* p, jint background, jint thin_lines, jintArray look,
                      jlong layers, jlong display) {
    jint v[12];
    lp_render_params_init(p);
    p->background = (uint32_t)background;
    p->thin_lines = thin_lines;
    (*env)->GetIntArrayRegion(env, look, 0, 12, v);
    p->look = (uint32_t)v[0];
    p->paper = (uint32_t)v[1];
    p->text_darken = v[2];
    p->contrast = v[3];
    p->levels = v[4];
    p->dither = v[5];
    p->dither_x = v[6];
    p->dither_y = v[7];
    p->night_images = v[8];
    p->scan_bold = v[9];
    p->overprint = v[10];
    p->glyphs = v[11];
    p->layers = PTR(const lp_layers, layers);
    p->display = PTR(const lp_display_profile, display);
}

static lp_status render(JNIEnv* env, jlong h, void* pixels, jint width, jint height, jint stride, jint format,
                        jdoubleArray matrix, jint background, jint threads, jint thin_lines, jintArray look,
                        jlong cancel, jlong layers, jlong display) {
    lp_render_params p;
    lp_bitmap b;
    params_in(env, &p, background, thin_lines, look, layers, display);
    (*env)->GetDoubleArrayRegion(env, matrix, 0, 6, p.matrix);
    p.threads = threads;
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

/* ---- loading in pieces -------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(loaderCreate)(JNIEnv* env, jclass cls, jlong ctx, jlong length) {
    lp_loader* l = NULL;
    lp_status s;
    (void)cls;
    if (length < 0) {
        throw_message(env, LP_ERR_ARGUMENT, "negative length");
        return 0;
    }
    s = lp_loader_create(PTR(lp_context, ctx), (uint64_t)length, &l);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(l);
}

JNIEXPORT void FN(loaderDestroy)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_loader_destroy(PTR(lp_loader, h));
}

JNIEXPORT void FN(loaderAdd)(JNIEnv* env, jclass cls, jlong h, jlong offset, jbyteArray data, jint from, jint count) {
    jbyte* b;
    lp_status s;
    (void)cls;
    if (offset < 0 || from < 0 || count < 0 || from > (*env)->GetArrayLength(env, data) - count) {
        throw_message(env, LP_ERR_ARGUMENT, "offset or count out of range");
        return;
    }
    b = (*env)->GetPrimitiveArrayCritical(env, data, NULL);
    if (!b) return;
    s = lp_loader_add(PTR(lp_loader, h), (uint64_t)offset, b + from, (size_t)count);
    (*env)->ReleasePrimitiveArrayCritical(env, data, b, JNI_ABORT);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT jlongArray FN(loaderNeeded)(JNIEnv* env, jclass cls, jlong h) {
    lp_loader* l = PTR(lp_loader, h);
    size_t n = lp_loader_needed(l, NULL, 0), i;
    lp_byte_range* r = (lp_byte_range*)malloc((n ? n : 1) * sizeof *r);
    jlong* v;
    jlongArray out;
    (void)cls;
    if (!r) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    n = lp_loader_needed(l, r, n);  /* fewer if bytes arrived in between */
    v = (jlong*)malloc((n ? 2 * n : 1) * sizeof *v);
    if (!v) {
        free(r);
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    for (i = 0; i < n; ++i) {
        v[2 * i] = (jlong)r[i].offset;
        v[2 * i + 1] = (jlong)r[i].length;
    }
    out = (*env)->NewLongArray(env, (jsize)(2 * n));
    if (out) (*env)->SetLongArrayRegion(env, out, 0, (jsize)(2 * n), v);
    free(v);
    free(r);
    return out;
}

JNIEXPORT jlong FN(loaderReceived)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return (jlong)lp_loader_received(PTR(lp_loader, h));
}

/* 0 while bytes are missing. */
JNIEXPORT jlong FN(loaderOpen)(JNIEnv* env, jclass cls, jlong h, jbyteArray password) {
    lp_document* doc = NULL;
    lp_status s;
    int failed = 0;
    char* pw = cstring(env, password, &failed);
    (void)cls;
    if (failed) return 0;
    s = lp_loader_open(PTR(lp_loader, h), pw, &doc);
    free(pw);
    if (s == LP_ERR_PENDING) return 0;
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return HANDLE(doc);
}

JNIEXPORT jboolean FN(documentPageReady)(JNIEnv* env, jclass cls, jlong h, jint index) {
    const lp_status s = lp_document_page_ready(PTR(lp_document, h), index);
    (void)cls;
    if (s == LP_ERR_PENDING) return JNI_FALSE;
    if (s != LP_OK) throw_status(env, s);
    return s == LP_OK ? JNI_TRUE : JNI_FALSE;
}

/* ---- display profile ---------------------------------------------------------------------------------- */

JNIEXPORT jlong FN(displayProfileCreate)(JNIEnv* env, jclass cls, jbyteArray icc) {
    lp_display_profile* p = NULL;
    lp_status s;
    const jsize n = (*env)->GetArrayLength(env, icc);
    jbyte* b = (*env)->GetByteArrayElements(env, icc, NULL);
    (void)cls;
    if (!b) return 0;
    s = lp_display_profile_create(b, (size_t)n, &p);
    (*env)->ReleaseByteArrayElements(env, icc, b, JNI_ABORT);
    if (s != LP_OK) {
        throw_status(env, s);
        return 0;
    }
    return (jlong)(intptr_t)p;
}

JNIEXPORT void FN(displayProfileDestroy)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    lp_display_profile_destroy(PTR(lp_display_profile, h));
}

JNIEXPORT jstring FN(displayProfileName)(JNIEnv* env, jclass cls, jlong h) {
    (void)cls;
    return (*env)->NewStringUTF(env, lp_display_profile_name(PTR(const lp_display_profile, h)));
}

JNIEXPORT jboolean FN(displayProfileIsSrgb)(JNIEnv* env, jclass cls, jlong h) {
    (void)env;
    (void)cls;
    return lp_display_profile_is_srgb(PTR(const lp_display_profile, h)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint FN(displayColor)(JNIEnv* env, jclass cls, jlong h, jint rgb) {
    (void)env;
    (void)cls;
    return (jint)lp_display_color(PTR(const lp_display_profile, h), (uint32_t)rgb);
}

JNIEXPORT void FN(pageRender)(JNIEnv* env, jclass cls, jlong h, jbyteArray pixels, jint width, jint height,
                              jint stride, jint format, jdoubleArray matrix, jint background, jint threads,
                              jint thin_lines, jintArray look, jlong cancel, jlong layers, jlong display) {
    jbyte* px;
    lp_status s;
    (void)cls;
    if (!bitmap_fits(width, height, stride, (*env)->GetArrayLength(env, pixels))) {
        throw_message(env, LP_ERR_ARGUMENT, "bitmap size, stride or buffer capacity out of range");
        return;
    }
    px = (*env)->GetByteArrayElements(env, pixels, NULL);
    if (!px) return;
    s = render(env, h, px, width, height, stride, format, matrix, background, threads, thin_lines, look, cancel,
               layers, display);
    (*env)->ReleaseByteArrayElements(env, pixels, px, 0);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(pageRenderBuffer)(JNIEnv* env, jclass cls, jlong h, jobject buffer, jint width, jint height,
                                    jint stride, jint format, jdoubleArray matrix, jint background, jint threads,
                                    jint thin_lines, jintArray look, jlong cancel, jlong layers,
                                    jlong display) {
    void* px = (*env)->GetDirectBufferAddress(env, buffer);
    const jlong capacity = (*env)->GetDirectBufferCapacity(env, buffer);
    lp_status s;
    (void)cls;
    if (!px || !bitmap_fits(width, height, stride, capacity)) {
        throw_message(env, LP_ERR_ARGUMENT, "bitmap size, stride or buffer capacity out of range");
        return;
    }
    s = render(env, h, px, width, height, stride, format, matrix, background, threads, thin_lines, look, cancel,
               layers, display);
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

/* Characters [index, index + count), clipped to the text. */
JNIEXPORT jobject FN(textChars)(JNIEnv* env, jclass cls, jlong h, jint index, jint count) {
    const lp_text* t = PTR(lp_text, h);
    const int n = lp_text_count(t);
    int i, end;
    pack p;
    (void)cls;
    if (index < 0) {
        count += index;
        index = 0;
    }
    end = count <= 0 || index >= n ? index : (count > n - index ? n : index + count);
    memset(&p, 0, sizeof p);
    pack_int(&p, end - index);
    for (i = index; i < end; ++i) {
        lp_text_char c;
        lp_status s;
        lp_text_char_init(&c);
        s = lp_text_get_char(t, i, &c);
        if (s != LP_OK) {
            pack_free(&p);
            throw_status(env, s);
            return NULL;
        }
        pack_int(&p, (int32_t)c.code_point);
        pack_int(&p, c.line);
        pack_int(&p, c.block);
        pack_int(&p, (int32_t)c.flags);
        pack_int(&p, c.font);
        pack_int(&p, c.mcid);
        pack_double(&p, c.font_size);
        pack_quads(&p, &c.quad, 1);
    }
    return pack_finish(env, &p);
}

JNIEXPORT jobject FN(textBlocks)(JNIEnv* env, jclass cls, jlong h) {
    const lp_text* t = PTR(lp_text, h);
    const int n = lp_text_block_count(t);
    int i;
    pack p;
    (void)cls;
    memset(&p, 0, sizeof p);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        lp_text_block b;
        lp_status s;
        lp_text_block_init(&b);
        s = lp_text_get_block(t, i, &b);
        if (s != LP_OK) {
            pack_free(&p);
            throw_status(env, s);
            return NULL;
        }
        pack_int(&p, b.kind);
        pack_int(&p, b.level);
        pack_int(&p, b.first);
        pack_int(&p, b.count);
        pack_int(&p, b.bold != 0);
        pack_int(&p, b.italic != 0);
        pack_int(&p, b.table);
        pack_int(&p, b.row);
        pack_int(&p, b.col);
        pack_int(&p, b.element);
        pack_int(&p, b.rtl != 0);
        pack_double(&p, b.x0);
        pack_double(&p, b.y0);
        pack_double(&p, b.x1);
        pack_double(&p, b.y1);
        pack_double(&p, b.font_size);
    }
    return pack_finish(env, &p);
}

/* The font's name, and its LP_FONT_* style in style[0]; NULL when font is out of range. */
JNIEXPORT jbyteArray FN(textFont)(JNIEnv* env, jclass cls, jlong h, jint font, jintArray style) {
    uint32_t st = 0;
    const char* name = lp_text_font(PTR(lp_text, h), font, &st);
    jint v = (jint)st;
    (void)cls;
    if (!name) return NULL;
    (*env)->SetIntArrayRegion(env, style, 0, 1, &v);
    return string_of(env, name);
}

JNIEXPORT jint FN(textHit)(JNIEnv* env, jclass cls, jlong h, jdouble x, jdouble y, jdouble tolerance) {
    (void)env;
    (void)cls;
    return lp_text_hit(PTR(lp_text, h), x, y, tolerance);
}

/* The length of the word around index; out[0] receives its first character. */
JNIEXPORT jint FN(textWord)(JNIEnv* env, jclass cls, jlong h, jint index, jintArray out) {
    int first = -1;
    const int n = lp_text_word(PTR(lp_text, h), index, &first);
    jint v = first;
    (void)cls;
    (*env)->SetIntArrayRegion(env, out, 0, 1, &v);
    return n;
}

/* 8 values per quadrilateral. */
/* Runs as start, count pairs. */
/* options: tool, width, max angle, by char. */
static int ink_snap_options_in(JNIEnv* env, jdoubleArray options, lp_ink_snap_options* o) {
    jdouble v[4];
    if ((*env)->GetArrayLength(env, options) != 4) {
        throw_message(env, LP_ERR_ARGUMENT, "snap options need 4 values");
        return 0;
    }
    (*env)->GetDoubleArrayRegion(env, options, 0, 4, v);
    lp_ink_snap_options_init(o);
    o->tool = (int)v[0], o->width = v[1], o->max_angle = v[2], o->by_char = v[3] != 0;
    return 1;
}

/* kind, first, count, quad count, margin, then 8 corners per quad. */
static jdoubleArray ink_snap_out(JNIEnv* env, const lp_ink_snap* s) {
    const int n = s->quad_count < 0 ? 0 : (s->quad_count > 16 ? 16 : s->quad_count);
    jdouble v[5 + 16 * 8];
    jdoubleArray r;
    v[0] = s->kind, v[1] = s->first, v[2] = s->count, v[3] = n, v[4] = s->margin;
    memcpy(v + 5, s->quads, (size_t)n * sizeof(lp_quad));
    r = (*env)->NewDoubleArray(env, 5 + 8 * n);
    if (r) (*env)->SetDoubleArrayRegion(env, r, 0, 5 + 8 * n, v);
    return r;
}

/* A stroke as C floats (free it); NULL with an exception thrown when it is not x, y pairs. */
static float* stroke_of(JNIEnv* env, jfloatArray points, int* count) {
    const jsize n = (*env)->GetArrayLength(env, points);
    float* p;
    if (n < 2 || n % 2) {
        throw_message(env, LP_ERR_ARGUMENT, "a stroke needs x, y pairs");
        return NULL;
    }
    p = (float*)malloc((size_t)n * sizeof *p);
    if (!p) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    (*env)->GetFloatArrayRegion(env, points, 0, n, p);
    *count = (int)(n / 2);
    return p;
}

JNIEXPORT jdoubleArray FN(textSnapInk)(JNIEnv* env, jclass cls, jlong h, jfloatArray points, jdoubleArray options) {
    lp_ink_snap_options o;
    lp_ink_snap out;
    lp_status s;
    int n = 0;
    float* p;
    (void)cls;
    if (!ink_snap_options_in(env, options, &o)) return NULL;
    p = stroke_of(env, points, &n);
    if (!p) return NULL;
    lp_ink_snap_init(&out);
    s = lp_snap_ink_text(PTR(const lp_text, h), p, n, &o, &out);
    free(p);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return ink_snap_out(env, &out);
}

JNIEXPORT jdoubleArray FN(pageSnapInkLines)(JNIEnv* env, jclass cls, jlong h, jfloatArray points,
                                            jdoubleArray options, jdouble resolution, jlong cancel) {
    lp_ink_snap_options o;
    lp_lines_options lo;
    lp_lines* l = NULL;
    lp_ink_snap out;
    lp_status s;
    int n = 0;
    float* p;
    (void)cls;
    if (!ink_snap_options_in(env, options, &o)) return NULL;
    p = stroke_of(env, points, &n);
    if (!p) return NULL;
    lp_lines_options_init(&lo);
    lo.resolution = resolution;
    lo.cancel = PTR(lp_cancel, cancel);
    s = lp_page_lines(PTR(const lp_page, h), &lo, &l);
    lp_ink_snap_init(&out);
    if (s == LP_OK) s = lp_snap_ink_lines(l, p, n, &o, &out);
    lp_lines_close(l);
    free(p);
    if (s != LP_OK) {
        throw_status(env, s);
        return NULL;
    }
    return ink_snap_out(env, &out);
}

JNIEXPORT jintArray FN(textLasso)(JNIEnv* env, jclass cls, jlong h, jdoubleArray polygon) {
    const lp_text* t = PTR(const lp_text, h);
    int points, n, m;
    int* runs;
    jintArray a;
    double* p = polygon_of(env, polygon, &points);
    (void)cls;
    if (!p) return NULL;
    n = lp_text_lasso(t, p, points, NULL, 0);
    runs = (int*)malloc(n > 0 ? (size_t)n * 2 * sizeof(int) : 1);
    if (!runs) {
        free(p);
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    m = n > 0 ? lp_text_lasso(t, p, points, runs, n) : 0;
    if (m > n) m = n;
    a = ints_of(env, runs, 2 * (m > 0 ? m : 0));
    free(runs);
    free(p);
    return a;
}

JNIEXPORT jdoubleArray FN(textSelection)(JNIEnv* env, jclass cls, jlong h, jint index, jint count) {
    const lp_text* t = PTR(lp_text, h);
    lp_quad local[8];
    lp_quad* q = local;
    int n = lp_text_selection(t, index, count, local, 8), m = n;
    pack p;
    jdoubleArray a;
    (void)cls;
    if (n > 8) {
        q = (lp_quad*)malloc((size_t)n * sizeof *q);
        if (!q) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return NULL;
        }
        m = lp_text_selection(t, index, count, q, n);
        if (m > n) m = n;
    }
    if (m < 0) m = 0;
    memset(&p, 0, sizeof p);
    pack_quads(&p, q, m);
    if (q != local) free(q);
    if (p.failed) {
        pack_free(&p);
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return NULL;
    }
    a = (*env)->NewDoubleArray(env, (jsize)p.nd);
    if (a && p.nd) (*env)->SetDoubleArrayRegion(env, a, 0, (jsize)p.nd, p.dbl);
    pack_free(&p);
    return a;
}

/* The next run of characters with marked-content id mcid at or after start, in out[0] and out[1]. */
JNIEXPORT jboolean FN(textFindMcid)(JNIEnv* env, jclass cls, jlong h, jint mcid, jint start, jintArray out) {
    int first = 0, count = 0;
    jint v[2];
    (void)cls;
    if (!lp_text_find_mcid(PTR(lp_text, h), mcid, start, &first, &count)) return JNI_FALSE;
    v[0] = first;
    v[1] = count;
    (*env)->SetIntArrayRegion(env, out, 0, 2, v);
    return JNI_TRUE;
}

/* ---- view --------------------------------------------------------------------------------------------- */

/* A view and the listener its render threads call. */
typedef struct view_handle {
    lp_view* view;
    jobject listener; /* global reference, or NULL */
} view_handle;

#define VIEW(h) (PTR(view_handle, h)->view)

/* Calls the listener from a render thread. A thread that is not attached yet is attached as a daemon thread until
   it ends (on Windows, for the call only). */
static void view_wake(void* user) {
    view_handle* v = (view_handle*)user;
    JNIEnv* env = NULL;
    int detach = 0;
    if ((*g.vm)->GetEnv(g.vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) {
#ifdef __ANDROID__
        if ((*g.vm)->AttachCurrentThreadAsDaemon(g.vm, &env, NULL) != JNI_OK) return;
#else
        if ((*g.vm)->AttachCurrentThreadAsDaemon(g.vm, (void**)&env, NULL) != JNI_OK) return;
#endif
#ifdef _WIN32
        detach = 1;
#else
        detach = !g.detach_key_ok || pthread_setspecific(g.detach_key, &g) != 0;
#endif
    }
    (*env)->CallVoidMethod(env, v->listener, g.wake);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env); /* exceptions from the listener are ignored */
    if (detach) (*g.vm)->DetachCurrentThread(g.vm);
}

/* settings: threads, tile_size, preview_size, format, annotations, intent, disk_cache, exact_scale. */
JNIEXPORT jlong FN(viewCreate)(JNIEnv* env, jclass cls, jlong doc, jintArray settings, jlong memory_budget,
                               jobject listener) {
    lp_view_options o;
    jint v[8];
    lp_status s;
    view_handle* vh = (view_handle*)calloc(1, sizeof *vh);
    (void)cls;
    if (!vh) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    if (listener) {
        vh->listener = (*env)->NewGlobalRef(env, listener);
        if (!vh->listener) {
            free(vh);
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return 0;
        }
    }
    (*env)->GetIntArrayRegion(env, settings, 0, 8, v);
    lp_view_options_init(&o);
    o.threads = v[0];
    o.tile_size = v[1];
    o.preview_size = v[2];
    o.format = (lp_pixel_format)v[3];
    o.annotations = v[4];
    o.intent = v[5];
    o.disk_cache = v[6];
    o.exact_scale = v[7];
    o.memory_budget = memory_budget > 0 ? (size_t)memory_budget : 0;
    if (vh->listener) {
        o.wake = view_wake;
        o.user = vh;
    }
    s = lp_view_create(PTR(lp_document, doc), &o, &vh->view);
    if (s != LP_OK) {
        if (vh->listener) (*env)->DeleteGlobalRef(env, vh->listener);
        free(vh);
        throw_status(env, s);
        return 0;
    }
    return HANDLE(vh);
}

/* Stops the render threads, then deletes the listener's reference. */
JNIEXPORT void FN(viewDestroy)(JNIEnv* env, jclass cls, jlong h) {
    view_handle* vh = PTR(view_handle, h);
    (void)cls;
    if (!vh) return;
    lp_view_destroy(vh->view);
    if (vh->listener) (*env)->DeleteGlobalRef(env, vh->listener);
    free(vh);
}

JNIEXPORT void FN(viewSetLayout)(JNIEnv* env, jclass cls, jlong h, jdoubleArray rects) {
    const jsize n = (*env)->GetArrayLength(env, rects);
    double* r = (double*)malloc(n > 0 ? (size_t)n * sizeof(double) : 1);
    lp_status s;
    (void)cls;
    if (!r) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return;
    }
    if (n > 0) (*env)->GetDoubleArrayRegion(env, rects, 0, n, r);
    s = lp_view_set_layout(VIEW(h), r, (int)(n / 4));
    free(r);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(viewSetCrops)(JNIEnv* env, jclass cls, jlong h, jdoubleArray boxes) {
    const jsize n = (*env)->GetArrayLength(env, boxes);
    double* b = (double*)malloc(n > 0 ? (size_t)n * sizeof(double) : 1);
    lp_status s;
    (void)cls;
    if (!b) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return;
    }
    if (n > 0) (*env)->GetDoubleArrayRegion(env, boxes, 0, n, b);
    s = lp_view_set_crops(VIEW(h), b, (int)(n / 4));
    free(b);
    if (s != LP_OK) throw_status(env, s);
}

JNIEXPORT void FN(viewSetRender)(JNIEnv* env, jclass cls, jlong h, jint background, jint thin_lines,
                                 jintArray look, jlong layers, jlong display) {
    lp_render_params p;
    lp_status s;
    (void)cls;
    params_in(env, &p, background, thin_lines, look, layers, display);
    s = lp_view_set_render(VIEW(h), &p);
    if (s != LP_OK) throw_status(env, s);
}

/* area: x, y, width, height, scale, vx, vy, target_x, target_y, target_scale. */
JNIEXPORT void FN(viewUpdate)(JNIEnv* env, jclass cls, jlong h, jdoubleArray area, jint flags) {
    jdouble v[10];
    lp_viewport vp;
    lp_status s;
    (void)cls;
    (*env)->GetDoubleArrayRegion(env, area, 0, 10, v);
    lp_viewport_init(&vp);
    vp.x = v[0];
    vp.y = v[1];
    vp.width = v[2];
    vp.height = v[3];
    vp.scale = v[4];
    vp.vx = v[5];
    vp.vy = v[6];
    vp.target_x = v[7];
    vp.target_y = v[8];
    vp.target_scale = v[9];
    vp.flags = (uint32_t)flags;
    s = lp_view_update(VIEW(h), &vp);
    if (s != LP_OK) throw_status(env, s);
}

/* Up to cap tiles: count, then per tile id, page, level, tx, ty, pixel_width, pixel_height, stride, format and
   the pixels' address; x, y, width, height. */
JNIEXPORT jobject FN(viewTakeReady)(JNIEnv* env, jclass cls, jlong h, jint cap) {
    lp_view_tile local[16];
    lp_view_tile* t = local;
    pack p;
    int i, n;
    (void)cls;
    if (cap <= 0) cap = 1;
    if (cap > 16) {
        t = (lp_view_tile*)malloc((size_t)cap * sizeof *t);
        if (!t) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return NULL;
        }
    }
    n = lp_view_take_ready(VIEW(h), t, cap);
    memset(&p, 0, sizeof p);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        pack_long(&p, (int64_t)t[i].id);
        pack_int(&p, t[i].page);
        pack_int(&p, t[i].level);
        pack_int(&p, t[i].tx);
        pack_int(&p, t[i].ty);
        pack_int(&p, t[i].pixel_width);
        pack_int(&p, t[i].pixel_height);
        pack_long(&p, (int64_t)t[i].stride);
        pack_int(&p, t[i].format);
        pack_long(&p, (int64_t)(intptr_t)t[i].pixels);
        pack_double(&p, t[i].x);
        pack_double(&p, t[i].y);
        pack_double(&p, t[i].width);
        pack_double(&p, t[i].height);
    }
    if (p.failed) /* the tiles cannot be handed out: their pixels are freed */
        for (i = 0; i < n; ++i) lp_view_free_pixels(VIEW(h), t[i].id);
    if (t != local) free(t);
    return pack_finish(env, &p);
}

JNIEXPORT void FN(viewFreePixels)(JNIEnv* env, jclass cls, jlong h, jlong id) {
    (void)env;
    (void)cls;
    lp_view_free_pixels(VIEW(h), (uint64_t)id);
}

/* Copies height rows of width pixels from a taken tile's pixels into a direct buffer, rows dst_stride bytes
   apart from its start. */
JNIEXPORT void FN(viewCopyPixels)(JNIEnv* env, jclass cls, jlong pixels, jlong src_stride, jint width, jint height,
                                  jobject buffer, jint dst_stride) {
    uint8_t* dst = (uint8_t*)(*env)->GetDirectBufferAddress(env, buffer);
    const jlong capacity = (*env)->GetDirectBufferCapacity(env, buffer);
    const uint8_t* src = (const uint8_t*)(intptr_t)pixels;
    jint y;
    (void)cls;
    if (!dst || !src || src_stride < (jlong)width * 4 || !bitmap_fits(width, height, dst_stride, capacity)) {
        throw_message(env, LP_ERR_ARGUMENT, "tile size, stride or buffer capacity out of range");
        return;
    }
    for (y = 0; y < height; ++y)
        memcpy(dst + (size_t)y * (size_t)dst_stride, src + (size_t)y * (size_t)src_stride, (size_t)width * 4);
}

JNIEXPORT jlongArray FN(viewTakeEvicted)(JNIEnv* env, jclass cls, jlong h, jint cap) {
    uint64_t local[64];
    uint64_t* ids = local;
    jlong out[64];
    jlongArray a;
    int i, n, done = 0;
    (void)cls;
    if (cap <= 0) cap = 1;
    if (cap > 64) {
        ids = (uint64_t*)malloc((size_t)cap * sizeof *ids);
        if (!ids) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return NULL;
        }
    }
    n = lp_view_take_evicted(VIEW(h), ids, cap);
    a = (*env)->NewLongArray(env, n);
    while (a && done < n) {
        const int m = n - done < 64 ? n - done : 64;
        for (i = 0; i < m; ++i) out[i] = (jlong)ids[done + i];
        (*env)->SetLongArrayRegion(env, a, done, m, out);
        done += m;
    }
    if (ids != local) free(ids);
    return a;
}

/* Writes up to ids.length entries (rects: x, y, width, height each) and the LP_VIEW_* state to state[0]; returns
   the number of entries there are. */
JNIEXPORT jint FN(viewDrawList)(JNIEnv* env, jclass cls, jlong h, jlongArray ids, jdoubleArray rects,
                                jintArray state) {
    const jsize cap = (*env)->GetArrayLength(env, ids);
    lp_view_draw* d = (lp_view_draw*)malloc(cap > 0 ? (size_t)cap * sizeof *d : 1);
    jlong* id;
    jdouble* r;
    uint32_t st = 0;
    jint s;
    int i, n;
    (void)cls;
    if (!d) {
        throw_message(env, LP_ERR_MEMORY, "out of memory");
        return 0;
    }
    n = lp_view_draw_list(VIEW(h), d, cap, &st);
    s = (jint)st;
    (*env)->SetIntArrayRegion(env, state, 0, 1, &s);
    if (n > 0 && cap > 0) {
        const int m = n < cap ? n : cap;
        id = (*env)->GetLongArrayElements(env, ids, NULL);
        r = id ? (*env)->GetDoubleArrayElements(env, rects, NULL) : NULL;
        if (r) {
            for (i = 0; i < m; ++i) {
                id[i] = (jlong)d[i].id;
                r[4 * i] = d[i].x;
                r[4 * i + 1] = d[i].y;
                r[4 * i + 2] = d[i].width;
                r[4 * i + 3] = d[i].height;
            }
            (*env)->ReleaseDoubleArrayElements(env, rects, r, 0);
        }
        if (id) (*env)->ReleaseLongArrayElements(env, ids, id, 0);
    }
    free(d);
    return n;
}

/* counts: queued, rendering, tiles, previews, bytes, rendered, cancelled, level, from_disk, queued_by_priority[4],
   held_back, budget, pixel_bytes, page_loads, screen_wanted, screen_present, disk_misses, disk_usage,
   disk_pending, updates. times: render_ms, render_ms_p95, render_ms_max, preview_ms, page_load_ms,
   disk_read_ms. */
JNIEXPORT void FN(viewStats)(JNIEnv* env, jclass cls, jlong h, jlongArray counts, jdoubleArray times) {
    lp_view_stats st;
    jlong c[23];
    jdouble t[6];
    int i;
    (void)cls;
    lp_view_stats_init(&st);
    lp_view_get_stats(VIEW(h), &st);
    c[0] = st.queued;
    c[1] = st.rendering;
    c[2] = st.tiles;
    c[3] = st.previews;
    c[4] = (jlong)st.bytes;
    c[5] = st.rendered;
    c[6] = st.cancelled;
    c[7] = st.level;
    c[8] = st.from_disk;
    for (i = 0; i < 4; ++i) c[9 + i] = st.queued_by_priority[i];
    c[13] = st.held_back;
    c[14] = (jlong)st.budget;
    c[15] = (jlong)st.pixel_bytes;
    c[16] = st.page_loads;
    c[17] = st.screen_wanted;
    c[18] = st.screen_present;
    c[19] = st.disk_misses;
    c[20] = st.disk_usage > (uint64_t)INT64_MAX ? (jlong)INT64_MAX : (jlong)st.disk_usage;
    c[21] = (jlong)st.disk_pending;
    c[22] = st.updates;
    t[0] = st.render_ms;
    t[1] = st.render_ms_p95;
    t[2] = st.render_ms_max;
    t[3] = st.preview_ms;
    t[4] = st.page_load_ms;
    t[5] = st.disk_read_ms;
    (*env)->SetLongArrayRegion(env, counts, 0, 23, c);
    (*env)->SetDoubleArrayRegion(env, times, 0, 6, t);
}

/* count, then per tile page, level, tx, ty, state, priority, from_disk; x, y, width, height, ms. */
JNIEXPORT jobject FN(viewTileInfos)(JNIEnv* env, jclass cls, jlong h) {
    lp_view_tile_info* t = NULL;
    pack p;
    int i, n = 0, cap = 0;
    (void)cls;
    for (;;) { /* until every entry fits */
        n = lp_view_tile_infos(VIEW(h), t, cap);
        if (n <= cap) break;
        free(t);
        cap = n + 16;
        t = (lp_view_tile_info*)malloc((size_t)cap * sizeof *t);
        if (!t) {
            throw_message(env, LP_ERR_MEMORY, "out of memory");
            return NULL;
        }
    }
    memset(&p, 0, sizeof p);
    pack_int(&p, n);
    for (i = 0; i < n; ++i) {
        pack_int(&p, t[i].page);
        pack_int(&p, t[i].level);
        pack_int(&p, t[i].tx);
        pack_int(&p, t[i].ty);
        pack_int(&p, t[i].state);
        pack_int(&p, t[i].priority);
        pack_int(&p, t[i].from_disk);
        pack_double(&p, t[i].x);
        pack_double(&p, t[i].y);
        pack_double(&p, t[i].width);
        pack_double(&p, t[i].height);
        pack_double(&p, t[i].ms);
    }
    free(t);
    return pack_finish(env, &p);
}
