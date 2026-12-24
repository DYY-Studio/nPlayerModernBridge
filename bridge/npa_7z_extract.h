#ifndef NPA_7Z_EXTRACT_H
#define NPA_7Z_EXTRACT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum npa_7z_status {
    NPA_7Z_OK = 0,
    NPA_7Z_CANCELED = 1,
    NPA_7Z_ERR_NO_PASSWORD = 2,
    NPA_7Z_ERR_WRONG_PASSWORD = 3,
    NPA_7Z_ERR_UNSUPPORTED = 4,
    NPA_7Z_ERR_PATH_TRAVERSAL = 5,
    NPA_7Z_ERR_CORRUPT = 6,
    NPA_7Z_ERR_IO = 7
} npa_7z_status_t;

/*
 * Abstract seekable input stream.
 * - read_fn: returns >0 bytes read, 0 on EOF, <0 on I/O error (sets errno).
 * - seek_fn: returns new byte offset >=0 for SEEK_SET/SEEK_CUR/SEEK_END, or <0 on error.
 * - size_fn: optional; returns total archive size >=0, or <0 on error.
 */
typedef int64_t (*npa_7z_read_fn)(void *ctx, void *buf, size_t size);
typedef int64_t (*npa_7z_seek_fn)(void *ctx, int64_t offset, int whence);
typedef int64_t (*npa_7z_size_fn)(void *ctx);

typedef struct npa_7z_stream {
    void *ctx;
    npa_7z_read_fn read_fn;
    npa_7z_seek_fn seek_fn;
    npa_7z_size_fn size_fn;
} npa_7z_stream_t;

typedef struct npa_7z_callbacks {
    void *ctx;
    bool (*on_entry)(void *ctx, const char *rel_path_utf8);
    void (*on_progress)(void *ctx, double ratio);
    bool (*is_canceled)(void *ctx);
} npa_7z_callbacks_t;

typedef struct npa_7z_result {
    npa_7z_status_t status;
    int io_errno;
    char message[256];
} npa_7z_result_t;

npa_7z_status_t npa_7z_extract(
    const npa_7z_stream_t *stream,
    const char *dest_dir,
    const char *password_utf8,
    const npa_7z_callbacks_t *callbacks,
    npa_7z_result_t *out_result);

const char *npa_7z_status_name(npa_7z_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* NPA_7Z_EXTRACT_H */
