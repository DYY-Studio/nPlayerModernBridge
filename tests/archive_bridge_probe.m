#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "archive-bindings.h"

struct npa_archive_binding npa_archive_bindings[1];

extern int npa_archive_is_extension(const void *cxx_std_string);
extern BOOL npa_archive_url_can_extract(id url);
extern void npa_archive_extract_invoke(
    void *fn_desc, void **client_ptr, void *src_url, void *dst_url, void **cb_ptr, void **task_ptr);

typedef struct mock_cxx_str {
    uint64_t w[3];
} mock_cxx_str_t;

static mock_cxx_str_t make_cxx_str(const char *s) {
    mock_cxx_str_t out;
    memset(&out, 0, sizeof(out));
    size_t len = strlen(s);
    if (len <= 22) {
        memcpy(&out, s, len);
        ((uint8_t *)&out)[23] = (uint8_t)len;
    } else {
        char *heap = (char *)malloc(len + 1);
        memcpy(heap, s, len + 1);
        out.w[0] = (uint64_t)(uintptr_t)heap;
        out.w[1] = (uint64_t)len;
        out.w[2] = ((uint64_t)(len + 1)) | (1ULL << 63);
    }
    return out;
}

static void free_cxx_str(mock_cxx_str_t *s) {
    if ((int8_t)((uint8_t *)s)[23] < 0) {
        free((void *)(uintptr_t)s->w[0]);
    }
    memset(s, 0, sizeof(*s));
}

static void get_cxx_view(const mock_cxx_str_t *s, const char **ptr, size_t *len) {
    if ((int8_t)((const uint8_t *)s)[23] < 0) {
        *ptr = (const char *)(uintptr_t)s->w[0];
        *len = (size_t)s->w[1];
    } else {
        *ptr = (const char *)s;
        *len = ((const uint8_t *)s)[23];
    }
}

/* Mock net::URL: path_ at +0x30 (matches all 4 hosts). */
typedef struct mock_url {
    uint8_t pad_00[0x30];
    mock_cxx_str_t path;
    mock_cxx_str_t archive_name;
    mock_cxx_str_t archive_pass;
    int removed_name;
    int removed_pass;
} mock_url_t;

static void mock_url_copy(void *dst, const void *src) {
    mock_url_t *d = (mock_url_t *)dst;
    const mock_url_t *s = (const mock_url_t *)src;
    memset(d, 0, sizeof(*d));
    const char *p; size_t l;
    get_cxx_view(&s->path, &p, &l); d->path = make_cxx_str(p);
    get_cxx_view(&s->archive_name, &p, &l); d->archive_name = make_cxx_str(p);
    get_cxx_view(&s->archive_pass, &p, &l); d->archive_pass = make_cxx_str(p);
}

static void mock_url_destroy(void *u) {
    mock_url_t *m = (mock_url_t *)u;
    free_cxx_str(&m->path);
    free_cxx_str(&m->archive_name);
    free_cxx_str(&m->archive_pass);
}

__attribute__((used))
void mock_url_get_query_impl(void *url, const mock_cxx_str_t *key, mock_cxx_str_t *out) {
    mock_url_t *m = (mock_url_t *)url;
    const char *kp; size_t kl;
    get_cxx_view(key, &kp, &kl);
    if (kl == 14 && memcmp(kp, "_ARCHIVE_NAME_", 14) == 0) {
        const char *vp; size_t vl;
        get_cxx_view(&m->archive_name, &vp, &vl);
        *out = make_cxx_str(vp);
    } else if (kl == 18 && memcmp(kp, "_ARCHIVE_PASSWORD_", 18) == 0) {
        const char *vp; size_t vl;
        get_cxx_view(&m->archive_pass, &vp, &vl);
        *out = make_cxx_str(vp);
    } else {
        *out = make_cxx_str("");
    }
}

__attribute__((naked))
static void mock_url_get_query_sret(void *url, const mock_cxx_str_t *key) {
    __asm__ volatile(
        "mov x2, x8\n"
        "b _mock_url_get_query_impl\n");
}

static void mock_url_remove_query(void *url, const mock_cxx_str_t *key) {
    mock_url_t *m = (mock_url_t *)url;
    const char *kp; size_t kl;
    get_cxx_view(key, &kp, &kl);
    if (kl == 14 && memcmp(kp, "_ARCHIVE_NAME_", 14) == 0) {
        free_cxx_str(&m->archive_name);
        m->archive_name = make_cxx_str("");
        m->removed_name = 1;
    } else if (kl == 18 && memcmp(kp, "_ARCHIVE_PASSWORD_", 18) == 0) {
        free_cxx_str(&m->archive_pass);
        m->archive_pass = make_cxx_str("");
        m->removed_pass = 1;
    }
}

/* Mock stream & BufferedStream matching host vtable offsets. */
typedef struct mock_stream {
    const void *const *vptr;
    FILE *fp;
    int64_t size;
    int refs;
} mock_stream_t;

static int g_open_stream_calls = 0;
static int g_orig_invoke_calls = 0;
static int g_orig_saw_name = 0;
static int g_orig_saw_pass = 0;
static int g_cancel_flag = 0;
static const char *g_orig_inject_entry = NULL;

static void ms_add_ref(void *self) { ((mock_stream_t *)self)->refs++; }
static void ms_release(void *self) {
    mock_stream_t *s = (mock_stream_t *)self;
    if (--s->refs == 0) {
        if (s->fp) fclose(s->fp);
        free(s);
    }
}
static int64_t ms_get_size(void *self) { return ((mock_stream_t *)self)->size; }
static int64_t ms_tell(void *self) { return (int64_t)ftello(((mock_stream_t *)self)->fp); }
static int ms_read(void *self, void *buf, int len) {
    size_t n = fread(buf, 1, (size_t)len, ((mock_stream_t *)self)->fp);
    if (n == 0 && ferror(((mock_stream_t *)self)->fp)) return -1;
    return (int)n;
}
static int64_t ms_seek(void *self, int64_t off, int whence) {
    if (fseeko(((mock_stream_t *)self)->fp, (off_t)off, whence) != 0) return -1;
    return (int64_t)ftello(((mock_stream_t *)self)->fp);
}

static const void *const g_ms_vtable[12] = {
    (const void *)ms_add_ref,
    (const void *)ms_release,
    NULL, NULL, NULL, NULL, NULL,
    (const void *)ms_get_size,
    (const void *)ms_tell,
    (const void *)ms_read,
    NULL,
    (const void *)ms_seek,
};

__attribute__((used))
void mock_client_open_stream_impl(void *url, void **out_err, void **out) {
    g_open_stream_calls++;
    mock_url_t *m = (mock_url_t *)url;
    const char *p; size_t l;
    get_cxx_view(&m->path, &p, &l);
    FILE *fp = fopen(p, "rb");
    if (!fp) {
        fprintf(stderr, "mock fopen failed for '%s': %s\n", p, strerror(errno));
        *out = NULL;
        if (out_err) *out_err = NULL;
        return;
    }
    fseeko(fp, 0, SEEK_END);
    int64_t sz = (int64_t)ftello(fp);
    fseeko(fp, 0, SEEK_SET);
    mock_stream_t *s = (mock_stream_t *)calloc(1, sizeof(*s));
    s->vptr = g_ms_vtable;
    s->fp = fp;
    s->size = sz;
    s->refs = 1;
    *out = s;
}

__attribute__((naked))
static void mock_client_open_stream_sret(void *url, void **out_err) {
    __asm__ volatile(
        "mov x2, x8\n"
        "b _mock_client_open_stream_impl\n");
}

static void mock_bstream_init(void *self, void *inner, size_t buf_size) {
    (void)buf_size;
    mock_stream_t *dst = (mock_stream_t *)self;
    mock_stream_t *src = (mock_stream_t *)inner;
    memset(dst, 0, 0x90);
    dst->vptr = g_ms_vtable;
    dst->fp = src->fp;
    dst->size = src->size;
    dst->refs = 1;
    src->fp = NULL; /* ownership transferred for mock */
}

static uint8_t mock_is_canceled(void) { return (uint8_t)g_cancel_flag; }

/* Mock ExtractCallback verifying Itanium vbase_offset + lifecycle + events. */
typedef struct mock_cb {
    const void *const *vptr;
    int starts;
    int ends;
    int entries;
    int completions;
    int failures;
    int fail_code;
    char fail_domain[32];
    char fail_msg[128];
    char last_entry[512];
    double last_progress;
} mock_cb_t;

static void mcb_start(void *cb, void *c, void *t) { (void)c; (void)t; ((mock_cb_t *)cb)->starts++; }
static void mcb_end(void *cb, void *c, void *t) { (void)c; (void)t; ((mock_cb_t *)cb)->ends++; }
static uint8_t mcb_entry(void *cb, void *c, const char *u, void *t) {
    (void)c; (void)t;
    mock_cb_t *mc = (mock_cb_t *)cb;
    mc->entries++;
    snprintf(mc->last_entry, sizeof(mc->last_entry), "%s", u ? u : "");
    return 1;
}
static void mcb_prog(void *cb, void *c, void *t, double r) {
    (void)c; (void)t;
    ((mock_cb_t *)cb)->last_progress = r;
}
static void mcb_comp(void *cb, void *c, void *t) { (void)c; (void)t; ((mock_cb_t *)cb)->completions++; }
static void mcb_fail(void *cb, void *c, const char *d, int code, const char *m, void *t) {
    (void)c; (void)t;
    mock_cb_t *mc = (mock_cb_t *)cb;
    mc->failures++;
    mc->fail_code = code;
    snprintf(mc->fail_domain, sizeof(mc->fail_domain), "%s", d ? d : "");
    snprintf(mc->fail_msg, sizeof(mc->fail_msg), "%s", m ? m : "");
}

static const void *const g_mcb_vtable[6] = {
    (const void *)mcb_start,
    (const void *)mcb_end,
    (const void *)mcb_entry,
    (const void *)mcb_prog,
    (const void *)mcb_comp,
    (const void *)mcb_fail,
};

static int g_ref_add_calls = 0;
static int g_ref_rel_calls = 0;

/* Simulates sub_100AD7FCC reading vtable[-3] (vbase_offset) and calling AddRef/Release. */
static void mock_original_invoke(
    void *fn_desc, void **client_ptr, void *src_url, void *dst_url, void **cb_ptr, void **task_ptr) {
    (void)fn_desc; (void)dst_url;
    g_orig_invoke_calls++;
    mock_url_t *s = (mock_url_t *)src_url;
    const char *p; size_t l;
    get_cxx_view(&s->archive_name, &p, &l);
    g_orig_saw_name = (l > 0);
    get_cxx_view(&s->archive_pass, &p, &l);
    g_orig_saw_pass = (l > 0);

    char *cb = (char *)*cb_ptr;
    int64_t vbase_off = *(int64_t *)(*(uintptr_t *)cb - 24);
    char *ref_sub = cb + vbase_off;
    void (**ref_vt)(void *) = *(void (***)(void *))ref_sub;
    ref_vt[0](ref_sub);
    g_ref_add_calls++;

    void (**cb_vt)(void) = *(void (***)(void))cb;
    ((void (*)(void *, void *, void *))cb_vt[0])(cb, *client_ptr, *task_ptr);
    if (g_orig_inject_entry != NULL) {
        uint8_t cont = ((uint8_t (*)(void *, void *, const char *, void *))cb_vt[2])(
            cb, *client_ptr, g_orig_inject_entry, *task_ptr);
        if (cont) {
            ((void (*)(void *, void *, void *))cb_vt[4])(cb, *client_ptr, *task_ptr);
        } else {
            /* Mirror native host bug: blindly call OnCompletion after abort! */
            ((void (*)(void *, void *, void *))cb_vt[4])(cb, *client_ptr, *task_ptr);
        }
    } else {
        ((void (*)(void *, void *, void *))cb_vt[4])(cb, *client_ptr, *task_ptr);
    }
    ((void (*)(void *, void *, void *))cb_vt[1])(cb, *client_ptr, *task_ptr);

    ref_vt[1](ref_sub);
    g_ref_rel_calls++;
}

__attribute__((noinline))
static void invoke_through_site(
    void *fn_desc, void **client_ptr, void *src_url, void *dst_url, void **cb_ptr, void **task_ptr) {
    npa_archive_extract_invoke(fn_desc, client_ptr, src_url, dst_url, cb_ptr, task_ptr);
    __asm__ volatile("" ::: "memory");
}

static BOOL call_can_extract_clobber_x1(id url) {
    register id r0 __asm__("x0") = url;
    register uintptr_t r1 __asm__("x1") = 0xDEADBEEF12345678ULL;
    __asm__ volatile(
        "bl _npa_archive_url_can_extract"
        : "+r"(r0), "+r"(r1)
        :
        : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory");
    return (BOOL)(uintptr_t)r0;
}

static int bind_self_caller(void) {
    Dl_info info;
    if (!dladdr((void *)invoke_through_site, &info) || !info.dli_fbase) return -1;
    uintptr_t base = (uintptr_t)info.dli_fbase;
    /* Find the return address right after BL _npa_archive_extract_invoke inside invoke_through_site. */
    uint32_t *insns = (uint32_t *)invoke_through_site;
    uint64_t ret_rel = 0;
    for (int i = 0; i < 16; i++) {
        if ((insns[i] & 0xFC000000u) == 0x94000000u) {
            ret_rel = (uint64_t)((uintptr_t)&insns[i + 1] - base);
            break;
        }
    }
    if (ret_rel == 0) return -1;
    memset(npa_archive_bindings, 0, sizeof(npa_archive_bindings));
    npa_archive_bindings[0].caller = ret_rel;
    npa_archive_bindings[0].original_invoke = (uint64_t)((uintptr_t)mock_original_invoke - base);
    npa_archive_bindings[0].url_copy = (uint64_t)((uintptr_t)mock_url_copy - base);
    npa_archive_bindings[0].url_destroy = (uint64_t)((uintptr_t)mock_url_destroy - base);
    npa_archive_bindings[0].url_get_query = (uint64_t)((uintptr_t)mock_url_get_query_sret - base);
    npa_archive_bindings[0].url_remove_query = (uint64_t)((uintptr_t)mock_url_remove_query - base);
    npa_archive_bindings[0].client_open_stream = (uint64_t)((uintptr_t)mock_client_open_stream_sret - base);
    npa_archive_bindings[0].buffered_stream_init = (uint64_t)((uintptr_t)mock_bstream_init - base);
    npa_archive_bindings[0].task_is_canceled = (uint64_t)((uintptr_t)mock_is_canceled - base);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) return 2;
        if (strcmp(argv[1], "ext") == 0) {
            mock_cxx_str_t s_zip = make_cxx_str("zip");
            mock_cxx_str_t s_rar = make_cxx_str("RAR");
            mock_cxx_str_t s_7z = make_cxx_str("7Z");
            mock_cxx_str_t s_iso = make_cxx_str("iso");
            mock_cxx_str_t s_empty = make_cxx_str("");
            mock_cxx_str_t s_long = make_cxx_str("this-is-a-long-heap-extension-string");
            int ok = npa_archive_is_extension(&s_zip) == 1 &&
                     npa_archive_is_extension(&s_rar) == 1 &&
                     npa_archive_is_extension(&s_7z) == 1 &&
                     npa_archive_is_extension(&s_iso) == 0 &&
                     npa_archive_is_extension(&s_empty) == 0 &&
                     npa_archive_is_extension(&s_long) == 0 &&
                     npa_archive_is_extension(NULL) == 0;
            free_cxx_str(&s_long);
            return ok ? 0 : 1;
        }
        if (strcmp(argv[1], "can_extract") == 0) {
            int ok = call_can_extract_clobber_x1(nil) == NO &&
                     call_can_extract_clobber_x1([NSURL fileURLWithPath:@"/a/b.zip"]) == YES &&
                     call_can_extract_clobber_x1([NSURL fileURLWithPath:@"/a/b.RAR"]) == YES &&
                     call_can_extract_clobber_x1([NSURL fileURLWithPath:@"/a/b.7z"]) == YES &&
                     call_can_extract_clobber_x1([NSURL fileURLWithPath:@"/a/b.7Z"]) == YES &&
                     call_can_extract_clobber_x1([NSURL fileURLWithPath:@"/a/b.iso"]) == NO &&
                     call_can_extract_clobber_x1([NSURL fileURLWithPath:@"/a/noext"]) == NO;
            return ok ? 0 : 1;
        }
        if (strcmp(argv[1], "invoke") == 0 && argc == 7) {
            /* argv: invoke <src_path> <dst_dir> <arc_name> <password> <inject_entry_or_empty> */
            if (bind_self_caller() != 0) {
                fprintf(stderr, "bind_self_caller failed\n");
                return 2;
            }
            mock_url_t src, dst;
            memset(&src, 0, sizeof(src));
            memset(&dst, 0, sizeof(dst));
            src.path = make_cxx_str(argv[2]);
            src.archive_name = make_cxx_str(argv[4]);
            src.archive_pass = make_cxx_str(argv[5]);
            dst.path = make_cxx_str(argv[3]);
            dst.archive_name = make_cxx_str("");
            dst.archive_pass = make_cxx_str("");
            if (argv[6][0] != '\0') g_orig_inject_entry = argv[6];

            mock_cb_t cb;
            memset(&cb, 0, sizeof(cb));
            cb.vptr = g_mcb_vtable;
            void *client = NULL;
            void *cb_ptr = &cb;
            void *task = NULL;
            invoke_through_site(NULL, &client, &src, &dst, &cb_ptr, &task);

            printf("open=%d orig=%d saw_name=%d saw_pass=%d ref_add=%d ref_rel=%d "
                   "starts=%d ends=%d entries=%d comp=%d fail=%d code=%d dom=%s prog=%.2f entry=%s\n",
                   g_open_stream_calls, g_orig_invoke_calls, g_orig_saw_name, g_orig_saw_pass,
                   g_ref_add_calls, g_ref_rel_calls, cb.starts, cb.ends, cb.entries,
                   cb.completions, cb.failures, cb.fail_code, cb.fail_domain, cb.last_progress,
                   cb.last_entry[0] ? cb.last_entry : "-");

            mock_url_destroy(&src);
            mock_url_destroy(&dst);
            return 0;
        }
        return 2;
    }
}
