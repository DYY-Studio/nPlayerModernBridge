#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "npa_7z_extract.h"

typedef struct file_stream_ctx {
    FILE *fp;
    int fail_after_reads;
    int read_calls;
} file_stream_ctx_t;

static int64_t fs_read(void *ctx, void *buf, size_t size) {
    file_stream_ctx_t *fs = (file_stream_ctx_t *)ctx;
    if (fs->fail_after_reads > 0 && fs->read_calls >= fs->fail_after_reads) {
        errno = EIO;
        return -1;
    }
    fs->read_calls++;
    size_t n = fread(buf, 1, size, fs->fp);
    if (n == 0 && ferror(fs->fp)) {
        errno = EIO;
        return -1;
    }
    return (int64_t)n;
}

static int64_t fs_seek(void *ctx, int64_t offset, int whence) {
    file_stream_ctx_t *fs = (file_stream_ctx_t *)ctx;
    if (fseeko(fs->fp, (off_t)offset, whence) != 0) {
        return -1;
    }
    off_t pos = ftello(fs->fp);
    return (pos < 0) ? -1 : (int64_t)pos;
}

static int64_t fs_size(void *ctx) {
    file_stream_ctx_t *fs = (file_stream_ctx_t *)ctx;
    off_t cur = ftello(fs->fp);
    if (cur < 0) return -1;
    if (fseeko(fs->fp, 0, SEEK_END) != 0) return -1;
    off_t end = ftello(fs->fp);
    if (fseeko(fs->fp, cur, SEEK_SET) != 0) return -1;
    return (end < 0) ? -1 : (int64_t)end;
}

typedef struct probe_cb_ctx {
    int cancel_mode;
    int entry_count;
    int canceled_flag;
    int progress_regressed;
    double last_progress;
} probe_cb_ctx_t;

static bool probe_on_entry(void *vctx, const char *rel_path_utf8) {
    probe_cb_ctx_t *cb = (probe_cb_ctx_t *)vctx;
    (void)rel_path_utf8;
    cb->entry_count++;
    if (cb->cancel_mode == 1 && cb->entry_count == 1) {
        return false;
    }
    if (cb->cancel_mode == 2 && cb->entry_count >= 1) {
        cb->canceled_flag = 1;
    }
    if (cb->cancel_mode == 3 && cb->entry_count == 2) {
        return false;
    }
    return true;
}

static void probe_on_progress(void *vctx, double ratio) {
    probe_cb_ctx_t *cb = (probe_cb_ctx_t *)vctx;
    if (ratio + 1e-9 < cb->last_progress) {
        cb->progress_regressed = 1;
    }
    cb->last_progress = ratio;
}

static bool probe_is_canceled(void *vctx) {
    probe_cb_ctx_t *cb = (probe_cb_ctx_t *)vctx;
    return cb->canceled_flag != 0;
}

__attribute__((visibility("default")))
int npa_probe_extract_7z(
    const char *archive_path,
    const char *dest_dir,
    const char *password_utf8,
    int cancel_mode,
    int *out_status,
    int *out_entry_count,
    double *out_last_progress,
    char *err_buf,
    size_t err_buf_cap) {
    if (err_buf != NULL && err_buf_cap > 0) {
        err_buf[0] = '\0';
    }
    if (archive_path == NULL || dest_dir == NULL || out_status == NULL) {
        return 2;
    }
    FILE *fp = fopen(archive_path, "rb");
    if (fp == NULL) {
        if (err_buf != NULL && err_buf_cap > 0) {
            snprintf(err_buf, err_buf_cap, "fopen failed: %s", strerror(errno));
        }
        return 2;
    }

    /* cancel_mode >= 100 injects read I/O failure after (cancel_mode - 100) reads. */
    int fail_after_reads = (cancel_mode >= 100) ? (cancel_mode - 100) : 0;
    if (cancel_mode >= 100) cancel_mode = 0;
    file_stream_ctx_t fctx = { fp, fail_after_reads, 0 };
    npa_7z_stream_t stream = { &fctx, fs_read, fs_seek, fs_size };

    probe_cb_ctx_t cb_ctx;
    memset(&cb_ctx, 0, sizeof(cb_ctx));
    cb_ctx.cancel_mode = cancel_mode;
    npa_7z_callbacks_t cbs = { &cb_ctx, probe_on_entry, probe_on_progress, probe_is_canceled };

    npa_7z_result_t res;
    npa_7z_status_t st = npa_7z_extract(&stream, dest_dir, password_utf8, &cbs, &res);
    fclose(fp);

    *out_status = (int)st;
    if (out_entry_count != NULL) *out_entry_count = cb_ctx.entry_count;
    if (out_last_progress != NULL) *out_last_progress = cb_ctx.last_progress;
    if (err_buf != NULL && err_buf_cap > 0) {
        snprintf(err_buf, err_buf_cap, "%s: %s (errno=%d)",
                 npa_7z_status_name(st), res.message, res.io_errno);
    }
    if (cb_ctx.progress_regressed) {
        return 3;
    }
    return 0;
}
