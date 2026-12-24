#include "npa_7z_extract.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "archive-bindings.h"

#define NPA_EXPORT __attribute__((visibility("default")))
#define NPA_NET_URL_BUF_WORDS 32u /* 256 bytes (hosts use 0xE0 = 224 bytes) */
#define NPA_BSTREAM_SIZE      0x90u
#define NPA_BSTREAM_BUF_SIZE  0x400000u /* 4 MiB */

/* ---------- Darwin ARM64 libc++ std::string (24 bytes) ---------- */

typedef struct npa_cxx_string {
    uint64_t w[3];
} npa_cxx_string_t;

_Static_assert(sizeof(npa_cxx_string_t) == 24, "Darwin arm64 libc++ std::string layout");

typedef void *(*npa_op_new_fn)(size_t);
typedef void (*npa_op_delete_fn)(void *);
typedef void (*npa_url_copy_fn)(void *dst, const void *src);
typedef void (*npa_url_destroy_fn)(void *url);
typedef void (*npa_url_remove_query_fn)(void *url, const npa_cxx_string_t *key);
typedef void (*npa_bstream_init_fn)(void *self, void *inner_stream, size_t buf_size);
typedef uint8_t (*npa_task_is_canceled_fn)(void);
typedef void (*npa_orig_invoke_fn)(
    void *fn_desc, void **client_ptr, void *src_url, void *dst_url, void **cb_ptr, void **task_ptr);

typedef struct npa_ref_vtable {
    void (*add_ref)(void *self);
    void (*release)(void *self);
} npa_ref_vtable_t;

typedef struct npa_stream_vtable {
    void (*add_ref)(void *self);
    void (*release)(void *self);
    void *pad[5];
    int64_t (*get_size)(void *self); /* +0x38 */
    int64_t (*tell)(void *self);     /* +0x40 */
    int (*read)(void *self, void *buf, int len); /* +0x48 */
    void *pad2;
    int64_t (*seek)(void *self, int64_t offset, int whence); /* +0x58 */
} npa_stream_vtable_t;

typedef struct npa_cb_vtable {
    void (*on_start)(void *cb, void *client, void *task);
    void (*on_end)(void *cb, void *client, void *task);
    uint8_t (*on_entry)(void *cb, void *client, const char *entry_url_utf8, void *task);
    void (*on_progress)(void *cb, void *client, void *task, double ratio);
    void (*on_completion)(void *cb, void *client, void *task);
    void (*on_failure)(void *cb, void *client, const char *domain, int code, const char *msg, void *task);
} npa_cb_vtable_t;

static npa_cxx_string_t npa_cxx_sso(const char *s, size_t len) {
    npa_cxx_string_t out;
    memset(&out, 0, sizeof(out));
    if (len <= 22) {
        uint8_t *b = (uint8_t *)&out;
        if (len > 0) memcpy(b, s, len);
        b[23] = (uint8_t)len;
    }
    return out;
}

static void npa_cxx_view(const void *cxx_str, const char **out_ptr, size_t *out_len) {
    *out_ptr = "";
    *out_len = 0;
    if (cxx_str == NULL) return;
    const uint8_t *b = (const uint8_t *)cxx_str;
    if ((int8_t)b[23] < 0) {
        const uint64_t *w = (const uint64_t *)cxx_str;
        *out_ptr = (const char *)(uintptr_t)w[0];
        *out_len = (size_t)w[1];
        if (*out_ptr == NULL) {
            *out_ptr = "";
            *out_len = 0;
        }
    } else {
        *out_ptr = (const char *)b;
        *out_len = (size_t)b[23];
    }
}

static void npa_cxx_destroy(npa_cxx_string_t *s, npa_op_delete_fn op_del) {
    const uint8_t *b = (const uint8_t *)s;
    if ((int8_t)b[23] < 0 && s->w[0] != 0 && op_del != NULL) {
        op_del((void *)(uintptr_t)s->w[0]);
    }
    memset(s, 0, sizeof(*s));
}

static char *npa_dup_slice(const char *s, size_t len) {
    char *out = (char *)malloc(len + 1);
    if (out == NULL) return NULL;
    if (len > 0) memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

/* ---------- ARM64 X8 indirect-return call thunk ---------- */

static void npa_call_sret2(void *fn, void *x0, void *x1, void *x8_out) {
#if defined(__aarch64__)
    register void *r_x0 __asm__("x0") = x0;
    register void *r_x1 __asm__("x1") = x1;
    register void *r_x8 __asm__("x8") = x8_out;
    __asm__ volatile(
        "blr %3"
        : "+r"(r_x0), "+r"(r_x1), "+r"(r_x8)
        : "r"(fn)
        : "x2", "x3", "x4", "x5", "x6", "x7", "x9", "x10", "x11", "x12",
          "x13", "x14", "x15", "x16", "x17", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory");
#else
    (void)fn;
    (void)x0;
    (void)x1;
    (void)x8_out;
#endif
}

/* ---------- Extension, URL coding, and path safety helpers ---------- */

static int npa_ascii_eq_ci(const char *a, size_t a_len, const char *lit) {
    size_t lit_len = strlen(lit);
    if (a_len != lit_len) return 0;
    for (size_t i = 0; i < lit_len; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)lit[i])) return 0;
    }
    return 1;
}

static int npa_ext_slice_is_archive(const char *ext, size_t len) {
    return npa_ascii_eq_ci(ext, len, "zip") ||
           npa_ascii_eq_ci(ext, len, "rar") ||
           npa_ascii_eq_ci(ext, len, "7z");
}

static int npa_path_is_zip_or_rar(const char *path) {
    if (path == NULL) return 0;
    const char *slash = strrchr(path, '/');
    const char *base = (slash != NULL) ? (slash + 1) : path;
    const char *dot = strrchr(base, '.');
    if (dot == NULL || dot == base) return 0;
    const char *ext = dot + 1;
    size_t len = strlen(ext);
    return npa_ascii_eq_ci(ext, len, "zip") || npa_ascii_eq_ci(ext, len, "rar");
}

static int npa_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *npa_percent_decode(const char *src, size_t len) {
    char *out = (char *)malloc(len + 1);
    if (out == NULL) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = npa_hex_val(src[i + 1]);
            int lo = npa_hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char val = (unsigned char)((hi << 4) | lo);
                if (val == 0) {
                    free(out);
                    return NULL;
                }
                out[o++] = (char)val;
                i += 2;
                continue;
            }
        }
        out[o++] = src[i];
    }
    out[o] = '\0';
    return out;
}

static char *npa_percent_encode_url_path(const char *path) {
    static const char hex[] = "0123456789ABCDEF";
    size_t len = strlen(path);
    char *out = (char *)malloc(7 + len * 3 + 1);
    if (out == NULL) return NULL;
    memcpy(out, "file://", 7);
    size_t o = 7;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        int safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '/';
        if (safe) {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0Fu];
        }
    }
    out[o] = '\0';
    return out;
}

static char *npa_strip_ext(const char *name) {
    size_t len = strlen(name);
    const char *dot = strrchr(name, '.');
    if (dot != NULL) len = (size_t)(dot - name);
    return npa_dup_slice(name, len);
}

static int npa_is_safe_archive_stem(const char *stem) {
    if (stem == NULL || stem[0] == '\0') return 0;
    if (strcmp(stem, ".") == 0 || strcmp(stem, "..") == 0) return 0;
    if (strchr(stem, '/') != NULL || strchr(stem, '\\') != NULL) return 0;
    return 1;
}

static char *npa_join_paths(const char *a, const char *b) {
    size_t alen = strlen(a);
    size_t blen = strlen(b);
    while (alen > 1 && a[alen - 1] == '/') alen--;
    while (blen > 0 && b[0] == '/') { b++; blen--; }
    if (blen == 0) return npa_dup_slice(a, alen);
    int need_sep = !(alen == 1 && a[0] == '/');
    char *out = (char *)malloc(alen + (size_t)need_sep + blen + 1);
    if (out == NULL) return NULL;
    memcpy(out, a, alen);
    size_t o = alen;
    if (need_sep) out[o++] = '/';
    memcpy(out + o, b, blen);
    out[o + blen] = '\0';
    return out;
}

static char *npa_normalize_abs_slash(const char *p) {
    size_t len = strlen(p);
    char *out = (char *)malloc(len + 2);
    if (out == NULL) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        char c = (p[i] == '\\') ? '/' : p[i];
        if (c == '/' && o > 0 && out[o - 1] == '/') continue;
        out[o++] = c;
    }
    while (o > 1 && out[o - 1] == '/') o--;
    out[o] = '\0';
    return out;
}

static int npa_validate_entry_inside_root(const char *root_norm, const char *entry_url_utf8) {
    if (root_norm == NULL || root_norm[0] == '\0' || entry_url_utf8 == NULL) return 0;
    const char *p = entry_url_utf8;
    if (strncmp(p, "file://", 7) == 0) p += 7;
    size_t raw_len = 0;
    while (p[raw_len] != '\0' && p[raw_len] != '?' && p[raw_len] != '#') raw_len++;
    char *decoded_raw = npa_percent_decode(p, raw_len);
    if (decoded_raw == NULL) return 0;
    char *decoded = npa_normalize_abs_slash(decoded_raw);
    free(decoded_raw);
    if (decoded == NULL) return 0;

    size_t rlen = strlen(root_norm);
    int ok = 0;
    if (strncmp(decoded, root_norm, rlen) == 0 && (decoded[rlen] == '/' || decoded[rlen] == '\0')) {
        ok = 1;
        const char *rel = decoded + rlen;
        while (*rel != '\0') {
            while (*rel == '/') rel++;
            if (*rel == '\0') break;
            const char *seg = rel;
            while (*rel != '\0' && *rel != '/') rel++;
            size_t slen = (size_t)(rel - seg);
            if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
                ok = 0;
                break;
            }
        }
        /* Reject pre-existing symlinks on components below root_norm. */
        if (ok && decoded[rlen] == '/') {
            size_t cur_len = strlen(decoded);
            char *probe = npa_dup_slice(decoded, cur_len);
            if (probe == NULL) {
                ok = 0;
            } else {
                for (size_t i = rlen + 1; i <= cur_len; i++) {
                    if (probe[i] == '/' || probe[i] == '\0') {
                        char saved = probe[i];
                        probe[i] = '\0';
                        struct stat st;
                        if (lstat(probe, &st) == 0 && S_ISLNK(st.st_mode)) {
                            ok = 0;
                            break;
                        }
                        probe[i] = saved;
                    }
                }
                free(probe);
            }
        }
    }
    free(decoded);
    return ok;
}

/* ---------- Host binding lookup ---------- */

static const struct npa_archive_binding *npa_find_binding(const void *caller_addr, uintptr_t *out_base) {
    Dl_info info;
    if (out_base != NULL) *out_base = 0;
    if (!dladdr(caller_addr, &info) || info.dli_fbase == NULL) return NULL;
    uintptr_t base = (uintptr_t)info.dli_fbase;
    uint64_t rel = (uint64_t)((uintptr_t)caller_addr - base);
    size_t count = sizeof(npa_archive_bindings) / sizeof(npa_archive_bindings[0]);
    for (size_t i = 0; i < count; i++) {
        if (npa_archive_bindings[i].caller == rel) {
            if (out_base != NULL) *out_base = base;
            return &npa_archive_bindings[i];
        }
    }
    return NULL;
}

/* ---------- Itanium C++ virtual-base ExtractCallback wrapper ---------- */

typedef struct npa_cb_ref_subobj {
    const void *const *vptr;
} npa_cb_ref_subobj_t;

typedef struct npa_extract_cb_wrapper {
    const intptr_t *vptr;
    void *inner_cb;
    const char *dest_root_norm;
    int failed;
    int ref_count;
    npa_cb_ref_subobj_t ref_base;
} npa_extract_cb_wrapper_t;

static void npa_cb_ref_addref(void *self) {
    npa_cb_ref_subobj_t *sub = (npa_cb_ref_subobj_t *)self;
    npa_extract_cb_wrapper_t *w =
        (npa_extract_cb_wrapper_t *)((char *)sub - offsetof(npa_extract_cb_wrapper_t, ref_base));
    (void)__atomic_fetch_add(&w->ref_count, 1, __ATOMIC_RELAXED);
}

static void npa_cb_ref_release(void *self) {
    npa_cb_ref_subobj_t *sub = (npa_cb_ref_subobj_t *)self;
    npa_extract_cb_wrapper_t *w =
        (npa_extract_cb_wrapper_t *)((char *)sub - offsetof(npa_extract_cb_wrapper_t, ref_base));
    (void)__atomic_fetch_sub(&w->ref_count, 1, __ATOMIC_RELAXED);
}

static const void *const g_npa_cb_ref_vtable[2] = {
    (const void *)npa_cb_ref_addref,
    (const void *)npa_cb_ref_release,
};

static const npa_cb_vtable_t *npa_inner_vt(void *inner_cb) {
    return (inner_cb != NULL) ? *(const npa_cb_vtable_t *const *)inner_cb : NULL;
}

static void npa_cb_wrap_start(void *cb, void *client, void *task) {
    npa_extract_cb_wrapper_t *w = (npa_extract_cb_wrapper_t *)cb;
    const npa_cb_vtable_t *vt = npa_inner_vt(w->inner_cb);
    if (vt != NULL && vt->on_start != NULL) vt->on_start(w->inner_cb, client, task);
}

static void npa_cb_wrap_end(void *cb, void *client, void *task) {
    npa_extract_cb_wrapper_t *w = (npa_extract_cb_wrapper_t *)cb;
    const npa_cb_vtable_t *vt = npa_inner_vt(w->inner_cb);
    if (vt != NULL && vt->on_end != NULL) vt->on_end(w->inner_cb, client, task);
}

static uint8_t npa_cb_wrap_on_entry(void *cb, void *client, const char *entry_url_utf8, void *task) {
    npa_extract_cb_wrapper_t *w = (npa_extract_cb_wrapper_t *)cb;
    const npa_cb_vtable_t *vt = npa_inner_vt(w->inner_cb);
    if (!npa_validate_entry_inside_root(w->dest_root_norm, entry_url_utf8)) {
        w->failed = 1;
        if (vt != NULL && vt->on_failure != NULL) {
            vt->on_failure(w->inner_cb, client, "ZipError", 18, "Unsafe path in archive", task);
        }
        return 0;
    }
    if (vt != NULL && vt->on_entry != NULL) {
        return vt->on_entry(w->inner_cb, client, entry_url_utf8, task);
    }
    return 1;
}

static void npa_cb_wrap_on_progress(void *cb, void *client, void *task, double ratio) {
    npa_extract_cb_wrapper_t *w = (npa_extract_cb_wrapper_t *)cb;
    const npa_cb_vtable_t *vt = npa_inner_vt(w->inner_cb);
    if (vt != NULL && vt->on_progress != NULL) vt->on_progress(w->inner_cb, client, task, ratio);
}

static void npa_cb_wrap_on_completion(void *cb, void *client, void *task) {
    npa_extract_cb_wrapper_t *w = (npa_extract_cb_wrapper_t *)cb;
    if (w->failed != 0) return;
    const npa_cb_vtable_t *vt = npa_inner_vt(w->inner_cb);
    if (vt != NULL && vt->on_completion != NULL) vt->on_completion(w->inner_cb, client, task);
}

static void npa_cb_wrap_on_failure(void *cb, void *client, const char *domain, int code, const char *msg, void *task) {
    npa_extract_cb_wrapper_t *w = (npa_extract_cb_wrapper_t *)cb;
    w->failed = 1;
    const npa_cb_vtable_t *vt = npa_inner_vt(w->inner_cb);
    if (vt != NULL && vt->on_failure != NULL) vt->on_failure(w->inner_cb, client, domain, code, msg, task);
}

static const intptr_t g_npa_cb_raw_vtable[9] = {
    (intptr_t)offsetof(npa_extract_cb_wrapper_t, ref_base),
    0,
    0,
    (intptr_t)npa_cb_wrap_start,
    (intptr_t)npa_cb_wrap_end,
    (intptr_t)npa_cb_wrap_on_entry,
    (intptr_t)npa_cb_wrap_on_progress,
    (intptr_t)npa_cb_wrap_on_completion,
    (intptr_t)npa_cb_wrap_on_failure,
};

static void npa_cb_wrapper_init(npa_extract_cb_wrapper_t *w, void *inner_cb, const char *dest_root_norm) {
    w->vptr = &g_npa_cb_raw_vtable[3];
    w->inner_cb = inner_cb;
    w->dest_root_norm = dest_root_norm;
    w->failed = 0;
    w->ref_count = 1;
    w->ref_base.vptr = g_npa_cb_ref_vtable;
}

/* ---------- BufferedStream -> npa_7z_stream adapter ---------- */

typedef struct npa_bstream_adapter {
    void *bstream;
    const npa_stream_vtable_t *vt;
    void *cb;
    void *client;
    void *task;
    const char *dest_root;
    npa_task_is_canceled_fn is_canceled;
} npa_bstream_adapter_t;

static int64_t npa_bs_read(void *vctx, void *buf, size_t size) {
    npa_bstream_adapter_t *a = (npa_bstream_adapter_t *)vctx;
    int chunk = (size > (size_t)INT_MAX) ? INT_MAX : (int)size;
    int n = a->vt->read(a->bstream, buf, chunk);
    if (n < 0) {
        errno = EIO;
        return -1;
    }
    return (int64_t)n;
}

static int64_t npa_bs_seek(void *vctx, int64_t offset, int whence) {
    npa_bstream_adapter_t *a = (npa_bstream_adapter_t *)vctx;
    return a->vt->seek(a->bstream, offset, whence);
}

static int64_t npa_bs_size(void *vctx) {
    npa_bstream_adapter_t *a = (npa_bstream_adapter_t *)vctx;
    return a->vt->get_size(a->bstream);
}

static bool npa_7z_cb_on_entry(void *vctx, const char *rel_path_utf8) {
    npa_bstream_adapter_t *a = (npa_bstream_adapter_t *)vctx;
    const npa_cb_vtable_t *vt = npa_inner_vt(a->cb);
    if (vt == NULL || vt->on_entry == NULL) return true;
    char *full = npa_join_paths(a->dest_root, rel_path_utf8);
    if (full == NULL) return false;
    char *url_str = npa_percent_encode_url_path(full);
    free(full);
    if (url_str == NULL) return false;
    uint8_t keep = vt->on_entry(a->cb, a->client, url_str, a->task);
    free(url_str);
    return keep != 0;
}

static void npa_7z_cb_on_progress(void *vctx, double ratio) {
    npa_bstream_adapter_t *a = (npa_bstream_adapter_t *)vctx;
    const npa_cb_vtable_t *vt = npa_inner_vt(a->cb);
    if (vt != NULL && vt->on_progress != NULL) {
        vt->on_progress(a->cb, a->client, a->task, ratio);
    }
}

static bool npa_7z_cb_is_canceled(void *vctx) {
    npa_bstream_adapter_t *a = (npa_bstream_adapter_t *)vctx;
    return (a->is_canceled != NULL && (a->is_canceled() & 1u) != 0);
}

static void npa_release_obj(void *obj) {
    if (obj != NULL) {
        const npa_ref_vtable_t *vt = *(const npa_ref_vtable_t *const *)obj;
        if (vt != NULL && vt->release != NULL) vt->release(obj);
    }
}

static void npa_emit_failure(void *cb, void *client, const char *domain, int code, const char *msg, void *task) {
    const npa_cb_vtable_t *vt = npa_inner_vt(cb);
    if (vt != NULL && vt->on_failure != NULL) {
        vt->on_failure(cb, client, domain, code, (msg != NULL) ? msg : "", task);
    }
}

static void npa_report_7z_status(
    npa_7z_status_t st,
    const npa_7z_result_t *res,
    void *cb,
    void *client,
    void *task,
    npa_task_is_canceled_fn is_canceled) {
    const npa_cb_vtable_t *vt = npa_inner_vt(cb);
    switch (st) {
    case NPA_7Z_OK:
        if ((is_canceled == NULL || (is_canceled() & 1u) == 0) && vt != NULL && vt->on_completion != NULL) {
            vt->on_completion(cb, client, task);
        }
        break;
    case NPA_7Z_CANCELED:
        break;
    case NPA_7Z_ERR_NO_PASSWORD:
        npa_emit_failure(cb, client, "ZipError", 26, "No password provided", task);
        break;
    case NPA_7Z_ERR_WRONG_PASSWORD:
        npa_emit_failure(cb, client, "ZipError", 27, "Wrong password provided", task);
        break;
    case NPA_7Z_ERR_UNSUPPORTED:
        npa_emit_failure(cb, client, "ZipError", 16, "Compression or encryption parameters not supported", task);
        break;
    case NPA_7Z_ERR_PATH_TRAVERSAL:
        npa_emit_failure(cb, client, "ZipError", 18, "Unsafe path in archive", task);
        break;
    case NPA_7Z_ERR_IO: {
        int err_no = (res != NULL && res->io_errno != 0) ? res->io_errno : EIO;
        npa_emit_failure(cb, client, "SysError", err_no, strerror(err_no), task);
        break;
    }
    case NPA_7Z_ERR_CORRUPT:
    default:
        npa_emit_failure(cb, client, "ZipError", 19, "Corrupt or unsupported archive", task);
        break;
    }
}

/* ---------- Exported bridge entry points ---------- */

NPA_EXPORT int npa_archive_is_extension(const void *cxx_std_string) {
    const char *ptr = NULL;
    size_t len = 0;
    npa_cxx_view(cxx_std_string, &ptr, &len);
    return npa_ext_slice_is_archive(ptr, len);
}

/* Single-argument ABI: host calls __objc_stubs without loading X1 (SEL). */
NPA_EXPORT BOOL npa_archive_url_can_extract(id url) {
    if (url == nil) return NO;
    SEL sel_ext = sel_registerName("pathExtension");
    SEL sel_utf8 = sel_registerName("UTF8String");
    id ext_obj = ((id (*)(id, SEL))objc_msgSend)(url, sel_ext);
    if (ext_obj == nil) return NO;
    const char *ext = ((const char *(*)(id, SEL))objc_msgSend)(ext_obj, sel_utf8);
    if (ext == NULL) return NO;
    return npa_ext_slice_is_archive(ext, strlen(ext)) ? YES : NO;
}

NPA_EXPORT void npa_archive_extract_invoke(
    void *fn_desc,
    void **client_ptr,
    void *src_url,
    void *dst_url,
    void **cb_ptr,
    void **task_ptr) {
    void *client = (client_ptr != NULL) ? *client_ptr : NULL;
    void *cb = (cb_ptr != NULL) ? *cb_ptr : NULL;
    void *task = (task_ptr != NULL) ? *task_ptr : NULL;

    uintptr_t base = 0;
    const struct npa_archive_binding *binding = npa_find_binding(__builtin_return_address(0), &base);
    if (binding == NULL) {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_emit_failure(cb, client, "ZipError", 19, "Archive bridge host binding not found", task);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
        return;
    }

    npa_orig_invoke_fn orig_invoke = (npa_orig_invoke_fn)(base + binding->original_invoke);
    npa_url_copy_fn url_copy = (npa_url_copy_fn)(base + binding->url_copy);
    npa_url_destroy_fn url_destroy = (npa_url_destroy_fn)(base + binding->url_destroy);
    void *url_get_query_fn = (void *)(base + binding->url_get_query);
    npa_url_remove_query_fn url_remove_query = (npa_url_remove_query_fn)(base + binding->url_remove_query);
    void *client_open_stream_fn = (void *)(base + binding->client_open_stream);
    npa_bstream_init_fn bstream_init = (npa_bstream_init_fn)(base + binding->buffered_stream_init);
    npa_task_is_canceled_fn is_canceled = (npa_task_is_canceled_fn)(base + binding->task_is_canceled);
    npa_op_new_fn op_new = (npa_op_new_fn)dlsym(RTLD_DEFAULT, "_Znwm");
    npa_op_delete_fn op_del = (npa_op_delete_fn)dlsym(RTLD_DEFAULT, "_ZdlPv");

    uint64_t src_copy[NPA_NET_URL_BUF_WORDS];
    memset(src_copy, 0, sizeof(src_copy));
    url_copy(src_copy, src_url);

    npa_cxx_string_t k_name = npa_cxx_sso("_ARCHIVE_NAME_", 14);
    npa_cxx_string_t k_pass = npa_cxx_sso("_ARCHIVE_PASSWORD_", 18);
    npa_cxx_string_t v_name;
    npa_cxx_string_t v_pass;
    memset(&v_name, 0, sizeof(v_name));
    memset(&v_pass, 0, sizeof(v_pass));

    npa_call_sret2(url_get_query_fn, src_copy, &k_name, &v_name);
    url_remove_query(src_copy, &k_name);
    npa_call_sret2(url_get_query_fn, src_copy, &k_pass, &v_pass);
    url_remove_query(src_copy, &k_pass);

    const char *name_p = NULL;
    size_t name_len = 0;
    npa_cxx_view(&v_name, &name_p, &name_len);
    const char *pass_p = NULL;
    size_t pass_len = 0;
    npa_cxx_view(&v_pass, &pass_p, &pass_len);

    char *archive_name = npa_percent_decode(name_p, name_len);
    char *password = npa_dup_slice(pass_p, pass_len);
    void *net_err = NULL;
    const char *src_path_raw = NULL;
    size_t src_path_raw_len = 0;
    npa_cxx_view((const char *)src_copy + 0x30, &src_path_raw, &src_path_raw_len);
    char *src_path = npa_percent_decode(src_path_raw, src_path_raw_len);

    const char *dst_path_raw = NULL;
    size_t dst_path_raw_len = 0;
    npa_cxx_view((const char *)dst_url + 0x30, &dst_path_raw, &dst_path_raw_len);
    char *dst_base_raw = npa_percent_decode(dst_path_raw, dst_path_raw_len);
    char *dst_base_norm = (dst_base_raw != NULL) ? npa_normalize_abs_slash(dst_base_raw) : NULL;
    free(dst_base_raw);

    char *archive_stem = (archive_name != NULL && archive_name[0] != '\0') ? npa_strip_ext(archive_name) : NULL;
    char *dest_root = NULL;
    if (archive_stem != NULL && archive_stem[0] != '\0') {
        if (!npa_is_safe_archive_stem(archive_stem)) {
            const npa_cb_vtable_t *vt = npa_inner_vt(cb);
            if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
            npa_emit_failure(cb, client, "ZipError", 18, "Unsafe path in archive", task);
            if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
            goto cleanup;
        }
        dest_root = (dst_base_norm != NULL) ? npa_join_paths(dst_base_norm, archive_stem) : NULL;
    } else if (dst_base_norm != NULL) {
        dest_root = npa_dup_slice(dst_base_norm, strlen(dst_base_norm));
    }

    if (archive_name == NULL || password == NULL || src_path == NULL || dst_base_norm == NULL || dest_root == NULL) {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_emit_failure(cb, client, "SysError", ENOMEM, strerror(ENOMEM), task);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
        goto cleanup;
    }

    /* Fast path for explicit .zip/.rar: avoid double-opening remote SMB/HTTP streams. */
    const char *ext_hint = (archive_name[0] != '\0') ? archive_name : src_path;
    if (npa_path_is_zip_or_rar(ext_hint)) {
        npa_extract_cb_wrapper_t wrapper;
        npa_cb_wrapper_init(&wrapper, cb, dst_base_norm);
        void *wrapped_cb = &wrapper;
        orig_invoke(fn_desc, client_ptr, src_url, dst_url, &wrapped_cb, task_ptr);
        goto cleanup;
    }

    if (op_new == NULL) {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_emit_failure(cb, client, "SysError", ENOSYS, strerror(ENOSYS), task);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
        goto cleanup;
    }

    void *stream_sret = NULL;
    npa_call_sret2(client_open_stream_fn, src_copy, &net_err, &stream_sret);
    if (stream_sret == NULL) {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        if (net_err != NULL) {
            const char *dom_p = NULL;
            size_t dom_len = 0;
            const char *msg_p = NULL;
            size_t msg_len = 0;
            int code = *(const int *)((const char *)net_err + 0x10);
            npa_cxx_view((const char *)net_err + 0x18, &dom_p, &dom_len);
            npa_cxx_view((const char *)net_err + 0x30, &msg_p, &msg_len);
            char *dom = npa_dup_slice(dom_p, dom_len);
            char *msg = npa_dup_slice(msg_p, msg_len);
            npa_emit_failure(cb, client, (dom != NULL) ? dom : "SysError", code, (msg != NULL) ? msg : "", task);
            free(dom);
            free(msg);
            npa_release_obj(net_err);
            net_err = NULL;
        } else {
            npa_emit_failure(cb, client, "SysError", EIO, strerror(EIO), task);
        }
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
        goto cleanup;
    }

    void *bstream = op_new(NPA_BSTREAM_SIZE);
    if (bstream == NULL) {
        npa_release_obj(stream_sret);
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_emit_failure(cb, client, "SysError", ENOMEM, strerror(ENOMEM), task);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
        goto cleanup;
    }
    bstream_init(bstream, stream_sret, NPA_BSTREAM_BUF_SIZE);
    const npa_ref_vtable_t *bs_ref = *(const npa_ref_vtable_t *const *)bstream;
    if (bs_ref != NULL && bs_ref->add_ref != NULL) bs_ref->add_ref(bstream);
    npa_release_obj(stream_sret);

    const npa_stream_vtable_t *bs_vt = *(const npa_stream_vtable_t *const *)bstream;
    uint8_t magic[10];
    memset(magic, 0, sizeof(magic));
    int got = bs_vt->read(bstream, magic, 10);
    (void)bs_vt->seek(bstream, 0, SEEK_SET);

    if (got < 0) {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_release_obj(bstream);
        npa_emit_failure(cb, client, "SysError", EIO, strerror(EIO), task);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
        goto cleanup;
    }

    int is_7z = (got >= 6 && memcmp(magic, "\x37\x7A\xBC\xAF\x27\x1C", 6) == 0);
    int is_pk = (got >= 4 && magic[0] == 'P' && magic[1] == 'K' &&
                 ((magic[2] == 3 && magic[3] == 4) ||
                  (magic[2] == 5 && magic[3] == 6) ||
                  (magic[2] == 7 && magic[3] == 8)));
    int is_rar = (got >= 6 && memcmp(magic, "Rar!\x1A\x07", 6) == 0);

    if (is_7z) {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_bstream_adapter_t adapter = {
            .bstream = bstream,
            .vt = bs_vt,
            .cb = cb,
            .client = client,
            .task = task,
            .dest_root = dest_root,
            .is_canceled = is_canceled,
        };
        npa_7z_stream_t zstream = { &adapter, npa_bs_read, npa_bs_seek, npa_bs_size };
        npa_7z_callbacks_t zcbs = { &adapter, npa_7z_cb_on_entry, npa_7z_cb_on_progress, npa_7z_cb_is_canceled };
        npa_7z_result_t zres;
        const char *pw_arg = (password[0] != '\0') ? password : NULL;
        npa_7z_status_t st = npa_7z_extract(&zstream, dest_root, pw_arg, &zcbs, &zres);
        npa_release_obj(bstream);
        npa_report_7z_status(st, &zres, cb, client, task, is_canceled);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
    } else if (is_pk || is_rar) {
        npa_release_obj(bstream);
        npa_extract_cb_wrapper_t wrapper;
        npa_cb_wrapper_init(&wrapper, cb, dst_base_norm);
        void *wrapped_cb = &wrapper;
        orig_invoke(fn_desc, client_ptr, src_url, dst_url, &wrapped_cb, task_ptr);
    } else {
        const npa_cb_vtable_t *vt = npa_inner_vt(cb);
        if (vt != NULL && vt->on_start != NULL) vt->on_start(cb, client, task);
        npa_release_obj(bstream);
        npa_emit_failure(cb, client, "ZipError", 19, "Unsupported archive format", task);
        if (vt != NULL && vt->on_end != NULL) vt->on_end(cb, client, task);
    }

cleanup:
    if (net_err != NULL) {
        npa_release_obj(net_err);
        net_err = NULL;
    }
    if (password != NULL) {
        npa_7z_secure_zero(password, pass_len);
        free(password);
    }
    free(archive_name);
    free(archive_stem);
    free(src_path);
    free(dst_base_norm);
    free(dest_root);
    if ((int8_t)((const uint8_t *)&v_pass)[23] < 0) {
        if (v_pass.w[0] != 0) npa_7z_secure_zero((void *)(uintptr_t)v_pass.w[0], (size_t)v_pass.w[1]);
    } else {
        npa_7z_secure_zero(&v_pass, sizeof(v_pass));
    }
    npa_cxx_destroy(&v_pass, op_del);
    npa_cxx_destroy(&v_name, op_del);
    url_destroy(src_copy);
}
