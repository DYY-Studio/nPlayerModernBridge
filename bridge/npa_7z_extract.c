#include "npa_7z_extract.h"

#include <bzlib.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
#include "Aes.h"
#include "Bcj2.h"
#include "Bra.h"
#include "CpuArch.h"
#include "Delta.h"
#include "Lzma2Dec.h"
#include "LzmaDec.h"
#include "Ppmd7.h"
#include "Sha256.h"

/* Limits tailored for iOS Jetsam headroom while covering real-world archives. */
#define NPA_7Z_LOOK_BUF_SIZE           ((size_t)128 * 1024)
#define NPA_7Z_IO_CHUNK_SIZE           ((size_t)128 * 1024)
#define NPA_7Z_FILTER_CARRY_CAP        ((size_t)32)
#define NPA_7Z_MAX_HEADER_UNPACK_SIZE  ((size_t)64 * 1024 * 1024)
#define NPA_7Z_MAX_BCJ2_MEMORY         ((size_t)128 * 1024 * 1024)
#define NPA_7Z_MAX_DICT_SIZE           ((UInt32)128 * 1024 * 1024)
#define NPA_7Z_SMALL_DIC_THRESHOLD     ((UInt64)4 * 1024 * 1024)
#define NPA_7Z_PROGRESS_STEP_BYTES     ((UInt64)256 * 1024)

#define NPA_7Z_MAX_CODERS              8u
#define NPA_7Z_MAX_IN_STREAMS          16u
#define NPA_7Z_MAX_AES_CYCLES_POWER    24u
#define NPA_7Z_AES_NO_HASH_POWER       0x3Fu

/* 7z method IDs */
#define NPA_7Z_ID_COPY                 0x00u
#define NPA_7Z_ID_DELTA                0x03u
#define NPA_7Z_ID_ARM64                0x0Au
#define NPA_7Z_ID_RISCV                0x0Bu
#define NPA_7Z_ID_LZMA2                0x21u
#define NPA_7Z_ID_LZMA                 0x030101u
#define NPA_7Z_ID_BCJ                  0x03030103u
#define NPA_7Z_ID_BCJ2                 0x0303011Bu
#define NPA_7Z_ID_PPC                  0x03030205u
#define NPA_7Z_ID_IA64                 0x03030401u
#define NPA_7Z_ID_ARM                  0x03030501u
#define NPA_7Z_ID_ARMT                 0x03030701u
#define NPA_7Z_ID_SPARC                0x03030805u
#define NPA_7Z_ID_PPMD                 0x030401u
#define NPA_7Z_ID_BZIP2                0x040202u
#define NPA_7Z_ID_AES                  0x06F10701u

/* ---------- One-time initialization (no constructors) ---------- */

static pthread_once_t g_npa_7z_init_once = PTHREAD_ONCE_INIT;
static const ISzAlloc g_Alloc = { SzAlloc, SzFree };

static void npa_7z_global_init(void) {
    CrcGenerateTable();
    AesGenTables();
    Sha256Prepare();
}

static void npa_7z_secure_zero(void *ptr, size_t len) {
    volatile Byte *p = (volatile Byte *)ptr;
    while (len-- != 0) {
        *p++ = 0;
    }
}

const char *npa_7z_status_name(npa_7z_status_t status) {
    switch (status) {
    case NPA_7Z_OK:                 return "NPA_7Z_OK";
    case NPA_7Z_CANCELED:           return "NPA_7Z_CANCELED";
    case NPA_7Z_ERR_NO_PASSWORD:    return "NPA_7Z_ERR_NO_PASSWORD";
    case NPA_7Z_ERR_WRONG_PASSWORD: return "NPA_7Z_ERR_WRONG_PASSWORD";
    case NPA_7Z_ERR_UNSUPPORTED:    return "NPA_7Z_ERR_UNSUPPORTED";
    case NPA_7Z_ERR_PATH_TRAVERSAL: return "NPA_7Z_ERR_PATH_TRAVERSAL";
    case NPA_7Z_ERR_CORRUPT:        return "NPA_7Z_ERR_CORRUPT";
    case NPA_7Z_ERR_IO:             return "NPA_7Z_ERR_IO";
    default:                        return "NPA_7Z_ERR_UNKNOWN";
    }
}

static npa_7z_status_t npa_7z_set_result(
    npa_7z_result_t *res,
    npa_7z_status_t status,
    int io_errno,
    const char *fmt,
    ...) {
    if (res != NULL) {
        res->status = status;
        res->io_errno = io_errno;
        res->message[0] = '\0';
        if (fmt != NULL) {
            va_list ap;
            va_start(ap, fmt);
            (void)vsnprintf(res->message, sizeof(res->message), fmt, ap);
            va_end(ap);
        }
    }
    return status;
}

static bool npa_7z_is_canceled(const npa_7z_callbacks_t *cb) {
    return (cb != NULL && cb->is_canceled != NULL && cb->is_canceled(cb->ctx));
}

static void npa_7z_report_progress(const npa_7z_callbacks_t *cb, double ratio) {
    if (cb != NULL && cb->on_progress != NULL) {
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        cb->on_progress(cb->ctx, ratio);
    }
}

/* ---------- Seekable stream adapter ---------- */

typedef struct npa_7z_in_stream {
    ISeekInStream vt;
    const npa_7z_stream_t *stream;
    bool io_failed;
    int io_errno;
} npa_7z_in_stream_t;

static SRes npa_7z_in_read(ISeekInStreamPtr pp, void *buf, size_t *size) {
    npa_7z_in_stream_t *p = (npa_7z_in_stream_t *)pp;
    size_t want = *size;
    if (want == 0) {
        return SZ_OK;
    }
    errno = 0;
    int64_t got = p->stream->read_fn(p->stream->ctx, buf, want);
    if (got < 0 || (uint64_t)got > (uint64_t)want) {
        p->io_failed = true;
        p->io_errno = (got < 0 && errno != 0) ? errno : EIO;
        *size = 0;
        return SZ_ERROR_READ;
    }
    *size = (size_t)got;
    return SZ_OK;
}

static SRes npa_7z_in_seek(ISeekInStreamPtr pp, Int64 *pos, ESzSeek origin) {
    npa_7z_in_stream_t *p = (npa_7z_in_stream_t *)pp;
    int64_t new_pos;
    errno = 0;
    if (origin == SZ_SEEK_END && p->stream->size_fn != NULL) {
        int64_t total = p->stream->size_fn(p->stream->ctx);
        if (total < 0) {
            p->io_failed = true;
            p->io_errno = (errno != 0) ? errno : EIO;
            return SZ_ERROR_READ;
        }
        if ((*pos > 0 && total > INT64_MAX - *pos) ||
            (*pos < 0 && (uint64_t)total < (uint64_t)0 - (uint64_t)*pos)) {
            p->io_failed = true;
            p->io_errno = EINVAL;
            return SZ_ERROR_READ;
        }
        new_pos = p->stream->seek_fn(p->stream->ctx, total + *pos, SEEK_SET);
    } else {
        int whence;
        switch (origin) {
        case SZ_SEEK_SET: whence = SEEK_SET; break;
        case SZ_SEEK_CUR: whence = SEEK_CUR; break;
        case SZ_SEEK_END: whence = SEEK_END; break;
        default:          return SZ_ERROR_PARAM;
        }
        new_pos = p->stream->seek_fn(p->stream->ctx, (int64_t)*pos, whence);
    }
    if (new_pos < 0) {
        p->io_failed = true;
        p->io_errno = (errno != 0) ? errno : EIO;
        return SZ_ERROR_READ;
    }
    *pos = (Int64)new_pos;
    return SZ_OK;
}

/* ---------- UTF-8 <-> UTF-16LE helpers ---------- */

static npa_7z_status_t npa_7z_utf8_to_utf16le(
    const char *src,
    Byte **out_bytes,
    size_t *out_len,
    npa_7z_result_t *res) {
    *out_bytes = NULL;
    *out_len = 0;
    if (src == NULL || src[0] == '\0') {
        return NPA_7Z_OK;
    }
    size_t src_len = strlen(src);
    if (src_len > (SIZE_MAX / 2) - 4) {
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "password too long");
    }
    size_t cap = src_len * 2;
    Byte *buf = (Byte *)malloc(cap);
    if (buf == NULL) {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory for password buffer");
    }

    size_t i = 0;
    size_t o = 0;
    while (i < src_len) {
        uint32_t cp = 0;
        Byte c0 = (Byte)src[i];
        if (c0 < 0x80u) {
            cp = c0;
            i += 1;
        } else if ((c0 & 0xE0u) == 0xC0u) {
            if (i + 1 >= src_len || ((Byte)src[i + 1] & 0xC0u) != 0x80u) goto invalid;
            cp = ((uint32_t)(c0 & 0x1Fu) << 6) | (uint32_t)((Byte)src[i + 1] & 0x3Fu);
            if (cp < 0x80u) goto invalid;
            i += 2;
        } else if ((c0 & 0xF0u) == 0xE0u) {
            if (i + 2 >= src_len || ((Byte)src[i + 1] & 0xC0u) != 0x80u || ((Byte)src[i + 2] & 0xC0u) != 0x80u) {
                goto invalid;
            }
            cp = ((uint32_t)(c0 & 0x0Fu) << 12) | ((uint32_t)((Byte)src[i + 1] & 0x3Fu) << 6) |
                 (uint32_t)((Byte)src[i + 2] & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) goto invalid;
            i += 3;
        } else if ((c0 & 0xF8u) == 0xF0u) {
            if (i + 3 >= src_len || ((Byte)src[i + 1] & 0xC0u) != 0x80u ||
                ((Byte)src[i + 2] & 0xC0u) != 0x80u || ((Byte)src[i + 3] & 0xC0u) != 0x80u) {
                goto invalid;
            }
            cp = ((uint32_t)(c0 & 0x07u) << 18) | ((uint32_t)((Byte)src[i + 1] & 0x3Fu) << 12) |
                 ((uint32_t)((Byte)src[i + 2] & 0x3Fu) << 6) | (uint32_t)((Byte)src[i + 3] & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) goto invalid;
            i += 4;
        } else {
            goto invalid;
        }

        if (cp <= 0xFFFFu) {
            buf[o++] = (Byte)(cp & 0xFFu);
            buf[o++] = (Byte)((cp >> 8) & 0xFFu);
        } else {
            uint32_t u = cp - 0x10000u;
            uint16_t hi = (uint16_t)(0xD800u + (u >> 10));
            uint16_t lo = (uint16_t)(0xDC00u + (u & 0x3FFu));
            buf[o++] = (Byte)(hi & 0xFFu);
            buf[o++] = (Byte)((hi >> 8) & 0xFFu);
            buf[o++] = (Byte)(lo & 0xFFu);
            buf[o++] = (Byte)((lo >> 8) & 0xFFu);
        }
    }

    *out_bytes = buf;
    *out_len = o;
    return NPA_7Z_OK;

invalid:
    npa_7z_secure_zero(buf, cap);
    free(buf);
    return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid UTF-8 password");
}

static npa_7z_status_t npa_7z_utf16_to_utf8(
    const UInt16 *src,
    size_t unit_count_incl_nul,
    char **out_utf8,
    npa_7z_result_t *res) {
    *out_utf8 = NULL;
    if (unit_count_incl_nul == 0) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "empty archive entry name record");
    }
    size_t units = unit_count_incl_nul - 1;
    if (units > (SIZE_MAX / 3) - 1) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "archive entry name too long");
    }
    char *buf = (char *)malloc(units * 3 + 1);
    if (buf == NULL) {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory for entry name");
    }

    size_t i = 0;
    size_t o = 0;
    while (i < units) {
        uint32_t u = src[i++];
        uint32_t cp;
        if (u == 0) {
            free(buf);
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "embedded NUL in entry name");
        }
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i >= units || src[i] < 0xDC00u || src[i] > 0xDFFFu) {
                free(buf);
                return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid UTF-16 surrogate pair in entry name");
            }
            cp = 0x10000u + (((u - 0xD800u) << 10) | ((uint32_t)src[i++] - 0xDC00u));
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            free(buf);
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "unexpected UTF-16 low surrogate in entry name");
        } else {
            cp = u;
        }

        if (cp < 0x80u) {
            buf[o++] = (char)cp;
        } else if (cp < 0x800u) {
            buf[o++] = (char)(0xC0u | (cp >> 6));
            buf[o++] = (char)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            buf[o++] = (char)(0xE0u | (cp >> 12));
            buf[o++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            buf[o++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            buf[o++] = (char)(0xF0u | (cp >> 18));
            buf[o++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            buf[o++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            buf[o++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    buf[o] = '\0';
    *out_utf8 = buf;
    return NPA_7Z_OK;
}

/* ---------- Path normalization and safe filesystem creation ---------- */

static npa_7z_status_t npa_7z_normalize_rel_path(
    const char *raw_utf8,
    char **out_norm,
    npa_7z_result_t *res) {
    *out_norm = NULL;
    if (raw_utf8 == NULL || raw_utf8[0] == '\0') {
        return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "empty archive entry path");
    }
    size_t len = strlen(raw_utf8);
    char *tmp = (char *)malloc(len + 1);
    char *norm = (char *)malloc(len + 1);
    if (tmp == NULL || norm == NULL) {
        free(tmp);
        free(norm);
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory normalizing path");
    }
    for (size_t i = 0; i < len; i++) {
        tmp[i] = (raw_utf8[i] == '\\') ? '/' : raw_utf8[i];
    }
    tmp[len] = '\0';

    if (tmp[0] == '/') {
        free(tmp);
        free(norm);
        return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "absolute archive entry path rejected");
    }

    size_t norm_len = 0;
    size_t i = 0;
    while (i < len) {
        while (i < len && tmp[i] == '/') i++;
        if (i >= len) break;
        size_t start = i;
        while (i < len && tmp[i] != '/') i++;
        size_t seg_len = i - start;
        if (seg_len == 2 && tmp[start] == '.' && tmp[start + 1] == '.') {
            free(tmp);
            free(norm);
            return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "parent traversal segment rejected");
        }
        if (seg_len == 1 && tmp[start] == '.') {
            continue;
        }
        if (norm_len != 0) {
            norm[norm_len++] = '/';
        }
        memcpy(norm + norm_len, tmp + start, seg_len);
        norm_len += seg_len;
    }
    norm[norm_len] = '\0';
    free(tmp);

    if (norm_len == 0) {
        free(norm);
        return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "relative archive entry path resolves to empty");
    }
    *out_norm = norm;
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_ensure_root_dir(const char *dest_dir, bool *root_created, npa_7z_result_t *res) {
    if (*root_created) {
        return NPA_7Z_OK;
    }
    if (dest_dir == NULL || dest_dir[0] == '\0') {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, EINVAL, "destination directory is empty");
    }
    size_t len = strlen(dest_dir);
    char *buf = (char *)malloc(len + 1);
    if (buf == NULL) {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory creating destination dir");
    }
    memcpy(buf, dest_dir, len + 1);
    while (len > 1 && buf[len - 1] == '/') {
        buf[--len] = '\0';
    }
    for (size_t i = 1; i <= len; i++) {
        if (buf[i] == '/' || buf[i] == '\0') {
            char saved = buf[i];
            buf[i] = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                int err = errno;
                free(buf);
                return npa_7z_set_result(res, NPA_7Z_ERR_IO, err, "mkdir destination failed: %s", strerror(err));
            }
            buf[i] = saved;
        }
    }
    struct stat st;
    if (lstat(buf, &st) != 0) {
        int err = errno;
        free(buf);
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, err, "lstat destination failed: %s", strerror(err));
    }
    if (S_ISLNK(st.st_mode)) {
        free(buf);
        return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "symlink destination directory rejected");
    }
    if (!S_ISDIR(st.st_mode)) {
        free(buf);
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOTDIR, "destination path is not a directory");
    }
    free(buf);
    *root_created = true;
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_ensure_rel_dirs(
    const char *dest_dir,
    bool *root_created,
    const char *rel_norm,
    bool include_leaf,
    char **out_full_path,
    npa_7z_result_t *res) {
    if (out_full_path != NULL) {
        *out_full_path = NULL;
    }
    npa_7z_status_t rst = npa_7z_ensure_root_dir(dest_dir, root_created, res);
    if (rst != NPA_7Z_OK) {
        return rst;
    }
    size_t root_len = strlen(dest_dir);
    size_t rel_len = strlen(rel_norm);
    bool need_sep = (root_len > 0 && dest_dir[root_len - 1] != '/');
    size_t full_len = root_len + (need_sep ? 1u : 0u) + rel_len;
    char *full = (char *)malloc(full_len + 1);
    if (full == NULL) {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory joining destination path");
    }
    memcpy(full, dest_dir, root_len);
    size_t rel_start = root_len;
    if (need_sep) {
        full[rel_start++] = '/';
    }
    memcpy(full + rel_start, rel_norm, rel_len + 1);

    for (size_t i = rel_start; i <= full_len; i++) {
        if (full[i] == '/' || (include_leaf && full[i] == '\0')) {
            char saved = full[i];
            struct stat st;
            full[i] = '\0';
            if (mkdir(full, 0755) != 0) {
                if (errno != EEXIST) {
                    int err = errno;
                    free(full);
                    return npa_7z_set_result(res, NPA_7Z_ERR_IO, err, "mkdir failed: %s", strerror(err));
                }
                if (lstat(full, &st) != 0) {
                    int err = errno;
                    free(full);
                    return npa_7z_set_result(res, NPA_7Z_ERR_IO, err, "lstat failed: %s", strerror(err));
                }
                if (S_ISLNK(st.st_mode)) {
                    free(full);
                    return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "symlink component inside destination rejected");
                }
                if (!S_ISDIR(st.st_mode)) {
                    free(full);
                    return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOTDIR, "path component is not a directory");
                }
            }
            full[i] = saved;
        }
    }

    if (out_full_path != NULL) {
        *out_full_path = full;
    } else {
        free(full);
    }
    return NPA_7Z_OK;
}

/* ---------- Extraction context & 7zAES key cache ---------- */

typedef struct npa_7z_key_cache {
    bool valid;
    unsigned num_cycles_power;
    unsigned salt_size;
    Byte salt[16];
    Byte key[32];
} npa_7z_key_cache_t;

typedef struct npa_7z_ctx {
    npa_7z_in_stream_t *in_stream;
    CLookToRead2 look;
    const char *dest_dir;
    bool root_created;
    Byte *pass_utf16;
    size_t pass_utf16_len;
    bool has_password;
    const npa_7z_callbacks_t *callbacks;
    npa_7z_result_t *result;
    npa_7z_key_cache_t key_cache;

    /* Progress tracking */
    UInt64 total_bytes;
    UInt64 done_bytes;
    UInt64 last_progress_bytes;

    /* Encoded header error tracking */
    bool encoded_header_was_raw_aes;
    npa_7z_status_t header_error;
} npa_7z_ctx_t;

typedef struct npa_7z_aes_params {
    unsigned num_cycles_power;
    unsigned salt_size;
    Byte salt[16];
    Byte iv[16];
} npa_7z_aes_params_t;

static npa_7z_status_t npa_7z_parse_aes_props(
    const Byte *props,
    size_t props_size,
    npa_7z_aes_params_t *out,
    npa_7z_result_t *res) {
    memset(out, 0, sizeof(*out));
    if (props_size == 0) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "empty 7zAES coder properties");
    }
    unsigned b0 = props[0];
    unsigned power = b0 & 0x3Fu;
    if (power > NPA_7Z_MAX_AES_CYCLES_POWER && power != NPA_7Z_AES_NO_HASH_POWER) {
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported 7zAES NumCyclesPower=%u", power);
    }
    out->num_cycles_power = power;
    if ((b0 & 0xC0u) == 0) {
        if (props_size != 1) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid 7zAES property size");
        }
        return NPA_7Z_OK;
    }
    if (props_size < 2) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "truncated 7zAES property header");
    }
    unsigned b1 = props[1];
    unsigned salt_size = ((b0 >> 7) & 1u) + (b1 >> 4);
    unsigned iv_size = ((b0 >> 6) & 1u) + (b1 & 0x0Fu);
    if (props_size != 2u + salt_size + iv_size) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "mismatched 7zAES salt/iv lengths");
    }
    out->salt_size = salt_size;
    if (salt_size > 0) memcpy(out->salt, props + 2, salt_size);
    if (iv_size > 0) memcpy(out->iv, props + 2 + salt_size, iv_size);
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_derive_aes_key(
    npa_7z_ctx_t *ctx,
    const npa_7z_aes_params_t *params,
    Byte out_key[32]) {
    if (ctx->key_cache.valid &&
        ctx->key_cache.num_cycles_power == params->num_cycles_power &&
        ctx->key_cache.salt_size == params->salt_size &&
        (params->salt_size == 0 || memcmp(ctx->key_cache.salt, params->salt, params->salt_size) == 0)) {
        memcpy(out_key, ctx->key_cache.key, 32);
        return NPA_7Z_OK;
    }

    Byte derived[32];
    if (params->num_cycles_power == NPA_7Z_AES_NO_HASH_POWER) {
        size_t pos = 0;
        for (size_t i = 0; i < params->salt_size && pos < 32; i++) derived[pos++] = params->salt[i];
        for (size_t i = 0; i < ctx->pass_utf16_len && pos < 32; i++) derived[pos++] = ctx->pass_utf16[i];
        while (pos < 32) derived[pos++] = 0;
    } else {
        const UInt32 total_rounds = (UInt32)1u << params->num_cycles_power;
        const UInt32 unroll = (params->num_cycles_power <= 6u) ? total_rounds : 64u;
        const size_t round_len = params->salt_size + ctx->pass_utf16_len + 8u;
        if (round_len > SIZE_MAX / unroll) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "7zAES KDF buffer overflow");
        }
        const size_t batch_len = round_len * unroll;
        Byte *batch = (Byte *)malloc(batch_len);
        if (batch == NULL) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory in 7zAES KDF");
        }
        if (params->salt_size > 0) memcpy(batch, params->salt, params->salt_size);
        if (ctx->pass_utf16_len > 0) memcpy(batch + params->salt_size, ctx->pass_utf16, ctx->pass_utf16_len);
        memset(batch + round_len - 8u, 0, 8u);
        for (UInt32 u = 1; u < unroll; u++) {
            memcpy(batch + (size_t)u * round_len, batch, round_len);
        }

        CSha256 sha;
        Sha256_Init(&sha);
        for (UInt32 r = 0; r < total_rounds; r += unroll) {
            if (npa_7z_is_canceled(ctx->callbacks)) {
                npa_7z_secure_zero(batch, batch_len);
                free(batch);
                npa_7z_secure_zero(&sha, sizeof(sha));
                return npa_7z_set_result(ctx->result, NPA_7Z_CANCELED, 0, "canceled during key derivation");
            }
            Byte *ctr_ptr = batch + round_len - 8u;
            for (UInt32 u = 0; u < unroll; u++) {
                UInt32 val = r + u;
                ctr_ptr[0] = (Byte)(val & 0xFFu);
                ctr_ptr[1] = (Byte)((val >> 8) & 0xFFu);
                ctr_ptr[2] = (Byte)((val >> 16) & 0xFFu);
                ctr_ptr[3] = (Byte)((val >> 24) & 0xFFu);
                ctr_ptr += round_len;
            }
            Sha256_Update(&sha, batch, batch_len);
        }
        Sha256_Final(&sha, derived);
        npa_7z_secure_zero(batch, batch_len);
        free(batch);
        npa_7z_secure_zero(&sha, sizeof(sha));
    }

    ctx->key_cache.valid = true;
    ctx->key_cache.num_cycles_power = params->num_cycles_power;
    ctx->key_cache.salt_size = params->salt_size;
    memset(ctx->key_cache.salt, 0, sizeof(ctx->key_cache.salt));
    if (params->salt_size > 0) memcpy(ctx->key_cache.salt, params->salt, params->salt_size);
    memcpy(ctx->key_cache.key, derived, 32);
    memcpy(out_key, derived, 32);
    npa_7z_secure_zero(derived, sizeof(derived));
    return NPA_7Z_OK;
}

/* ---------- Raw folder parser & classifier ---------- */

typedef struct npa_7z_coder {
    UInt32 method_id;
    UInt32 num_in;
    UInt32 first_in;
    const Byte *props;
    size_t props_size;
    UInt64 unpack_size;
} npa_7z_coder_t;

typedef struct npa_7z_folder_plan {
    UInt32 num_coders;
    UInt32 num_in_streams;
    UInt32 num_pack_streams;
    UInt32 main_coder_idx;
    int in_from_coder[NPA_7Z_MAX_IN_STREAMS];
    int in_from_pack[NPA_7Z_MAX_IN_STREAMS];
    npa_7z_coder_t coders[NPA_7Z_MAX_CODERS];
} npa_7z_folder_plan_t;

typedef struct npa_7z_chain {
    const npa_7z_coder_t *filter;
    const npa_7z_coder_t *main;
    const npa_7z_coder_t *aes;
    UInt32 pack_idx_in_folder;
} npa_7z_chain_t;

typedef struct npa_7z_classified_folder {
    bool valid;
    bool uses_aes;
    bool is_bcj2;
    npa_7z_folder_plan_t plan;
    npa_7z_chain_t single;
    npa_7z_chain_t bcj2[BCJ2_NUM_STREAMS];
} npa_7z_classified_folder_t;

static bool npa_7z_read_varnum(const Byte **ptr, const Byte *end, UInt64 *out) {
    if (*ptr >= end) return false;
    Byte first = *(*ptr)++;
    Byte mask = 0x80u;
    UInt64 val = 0;
    for (unsigned i = 0; i < 8; i++) {
        if ((first & mask) == 0) {
            *out = val + ((UInt64)(first & (mask - 1u)) << (i * 8));
            return true;
        }
        if (*ptr >= end) return false;
        val |= (UInt64)(*(*ptr)++) << (i * 8);
        mask >>= 1;
    }
    *out = val;
    return true;
}

static npa_7z_status_t npa_7z_parse_folder(
    const CSzAr *ar,
    UInt32 fo,
    npa_7z_folder_plan_t *plan,
    npa_7z_result_t *res) {
    memset(plan, 0, sizeof(*plan));
    if (fo >= ar->NumFolders) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "folder index out of bounds");
    }
    const Byte *p = ar->CodersData + ar->FoCodersOffsets[fo];
    const Byte *end = ar->CodersData + ar->FoCodersOffsets[fo + 1];
    const UInt64 *unpack_sizes = ar->CoderUnpackSizes + ar->FoToCoderUnpackSizes[fo];
    UInt64 num_coders64;
    if (!npa_7z_read_varnum(&p, end, &num_coders64) || num_coders64 == 0) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid folder coder count");
    }
    if (num_coders64 > NPA_7Z_MAX_CODERS) {
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "folder has too many coders: %llu", (unsigned long long)num_coders64);
    }
    UInt32 num_coders = (UInt32)num_coders64;
    plan->num_coders = num_coders;
    plan->main_coder_idx = ar->FoToMainUnpackSizeIndex[fo];
    if (plan->main_coder_idx >= num_coders) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid folder main coder index");
    }

    UInt32 num_in = 0;
    for (UInt32 ci = 0; ci < num_coders; ci++) {
        if (p >= end) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "truncated coder descriptor");
        }
        Byte flags = *p++;
        if ((flags & 0xC0u) != 0) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported coder attribute flags");
        }
        unsigned id_size = (unsigned)(flags & 0x0Fu);
        if (id_size > 8u || (size_t)(end - p) < id_size) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid coder method id length");
        }
        UInt64 mid = 0;
        for (unsigned j = 0; j < id_size; j++) {
            mid = (mid << 8) | (UInt64)(*p++);
        }
        if (mid > 0xFFFFFFFFu) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported 64-bit coder method id");
        }

        UInt32 cin = 1;
        if ((flags & 0x10u) != 0) {
            UInt64 cin64, cout64;
            if (!npa_7z_read_varnum(&p, end, &cin64) || !npa_7z_read_varnum(&p, end, &cout64)) {
                return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "truncated coder stream counts");
            }
            if (cin64 == 0 || cout64 != 1 || cin64 > NPA_7Z_MAX_IN_STREAMS) {
                return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported coder stream arity");
            }
            cin = (UInt32)cin64;
        }
        if (num_in + cin > NPA_7Z_MAX_IN_STREAMS) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "too many folder input streams");
        }

        const Byte *props = NULL;
        size_t props_size = 0;
        if ((flags & 0x20u) != 0) {
            UInt64 psz64;
            if (!npa_7z_read_varnum(&p, end, &psz64) || psz64 > (UInt64)(end - p)) {
                return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "truncated coder properties");
            }
            props = p;
            props_size = (size_t)psz64;
            p += props_size;
        }

        plan->coders[ci].method_id = (UInt32)mid;
        plan->coders[ci].num_in = cin;
        plan->coders[ci].first_in = num_in;
        plan->coders[ci].props = props;
        plan->coders[ci].props_size = props_size;
        plan->coders[ci].unpack_size = unpack_sizes[ci];
        num_in += cin;
    }

    plan->num_in_streams = num_in;
    for (UInt32 i = 0; i < num_in; i++) {
        plan->in_from_coder[i] = -1;
        plan->in_from_pack[i] = -1;
    }

    UInt32 num_bonds = num_coders - 1;
    if (num_in < num_bonds) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "folder input count smaller than bonds");
    }
    for (UInt32 bi = 0; bi < num_bonds; bi++) {
        UInt64 in_idx64, out_idx64;
        if (!npa_7z_read_varnum(&p, end, &in_idx64) || !npa_7z_read_varnum(&p, end, &out_idx64)) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "truncated folder bond");
        }
        if (in_idx64 >= num_in || out_idx64 >= num_coders || plan->in_from_coder[in_idx64] >= 0) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid or duplicate folder bond");
        }
        plan->in_from_coder[in_idx64] = (int)out_idx64;
    }

    UInt32 num_pack = num_in - num_bonds;
    plan->num_pack_streams = num_pack;
    if (num_pack != ar->FoStartPackStreamIndex[fo + 1] - ar->FoStartPackStreamIndex[fo]) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "folder pack stream count mismatch");
    }
    if (num_pack == 1) {
        bool found = false;
        for (UInt32 i = 0; i < num_in; i++) {
            if (plan->in_from_coder[i] < 0) {
                plan->in_from_pack[i] = 0;
                found = true;
                break;
            }
        }
        if (!found) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "missing unbound pack stream");
        }
    } else {
        for (UInt32 pi = 0; pi < num_pack; pi++) {
            UInt64 idx64;
            if (!npa_7z_read_varnum(&p, end, &idx64) || idx64 >= num_in ||
                plan->in_from_coder[idx64] >= 0 || plan->in_from_pack[idx64] >= 0) {
                return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "invalid or duplicate folder pack stream index");
            }
            plan->in_from_pack[idx64] = (int)pi;
        }
    }
    if (p != end) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "trailing bytes in folder coder descriptor");
    }
    return NPA_7Z_OK;
}

static bool npa_7z_is_main_method(UInt32 method_id) {
    switch (method_id) {
    case NPA_7Z_ID_COPY:
    case NPA_7Z_ID_LZMA:
    case NPA_7Z_ID_LZMA2:
    case NPA_7Z_ID_PPMD:
    case NPA_7Z_ID_BZIP2:
        return true;
    default:
        return false;
    }
}

static bool npa_7z_is_filter_method(UInt32 method_id) {
    switch (method_id) {
    case NPA_7Z_ID_DELTA:
    case NPA_7Z_ID_BCJ:
    case NPA_7Z_ID_ARM64:
    case NPA_7Z_ID_RISCV:
    case NPA_7Z_ID_PPC:
    case NPA_7Z_ID_IA64:
    case NPA_7Z_ID_ARM:
    case NPA_7Z_ID_ARMT:
    case NPA_7Z_ID_SPARC:
        return true;
    default:
        return false;
    }
}

static npa_7z_status_t npa_7z_trace_stream_chain(
    const npa_7z_folder_plan_t *plan,
    int global_in_idx,
    npa_7z_chain_t *out,
    bool allow_raw_stream,
    npa_7z_result_t *res) {
    int cur_in = global_in_idx;
    while (plan->in_from_coder[cur_in] >= 0) {
        const npa_7z_coder_t *c = &plan->coders[plan->in_from_coder[cur_in]];
        if (c->num_in != 1) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "nested multi-stream coder unsupported");
        }
        if (out->main == NULL && out->aes == NULL && npa_7z_is_main_method(c->method_id)) {
            out->main = c;
        } else if (c->method_id == NPA_7Z_ID_AES && out->aes == NULL) {
            out->aes = c;
        } else {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported coder chain method 0x%x", c->method_id);
        }
        cur_in = (int)c->first_in;
    }
    if (plan->in_from_pack[cur_in] < 0) {
        return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "broken coder graph");
    }
    if (out->main == NULL && !allow_raw_stream) {
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "missing main decompressor in coder chain");
    }
    out->pack_idx_in_folder = (UInt32)plan->in_from_pack[cur_in];
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_classify_folder(
    const CSzAr *ar,
    UInt32 fo,
    npa_7z_classified_folder_t *out,
    npa_7z_result_t *res) {
    memset(out, 0, sizeof(*out));
    npa_7z_status_t st = npa_7z_parse_folder(ar, fo, &out->plan, res);
    if (st != NPA_7Z_OK) {
        return st;
    }
    const npa_7z_coder_t *top = &out->plan.coders[out->plan.main_coder_idx];
    if (top->method_id == NPA_7Z_ID_BCJ2 && top->num_in == BCJ2_NUM_STREAMS) {
        if (top->props_size != 0) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported non-empty BCJ2 properties");
        }
        out->is_bcj2 = true;
        for (UInt32 si = 0; si < BCJ2_NUM_STREAMS; si++) {
            st = npa_7z_trace_stream_chain(&out->plan, (int)(top->first_in + si), &out->bcj2[si], true, res);
            if (st != NPA_7Z_OK) return st;
            if (out->bcj2[si].aes != NULL) out->uses_aes = true;
        }
        out->valid = true;
        return NPA_7Z_OK;
    }

    int start_in;
    if (npa_7z_is_filter_method(top->method_id)) {
        if (top->num_in != 1) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid filter stream arity");
        }
        out->single.filter = top;
        start_in = (int)top->first_in;
        st = npa_7z_trace_stream_chain(&out->plan, start_in, &out->single, true, res);
        if (st != NPA_7Z_OK) return st;
        if (out->single.main == NULL && out->single.aes == NULL) {
            return npa_7z_set_result(res, NPA_7Z_ERR_CORRUPT, 0, "filter has no upstream coder");
        }
    } else if (npa_7z_is_main_method(top->method_id) && top->num_in == 1) {
        out->single.main = top;
        st = npa_7z_trace_stream_chain(&out->plan, (int)top->first_in, &out->single, true, res);
        if (st != NPA_7Z_OK) return st;
    } else if (top->method_id == NPA_7Z_ID_AES && top->num_in == 1) {
        out->single.aes = top;
        st = npa_7z_trace_stream_chain(&out->plan, (int)top->first_in, &out->single, true, res);
        if (st != NPA_7Z_OK) return st;
    } else {
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported top coder method 0x%x", top->method_id);
    }

    out->uses_aes = (out->single.aes != NULL);
    out->valid = true;
    return NPA_7Z_OK;
}

/* ---------- Pull reader: raw pack stream + optional 7zAES CBC decryptor ---------- */

typedef struct npa_7z_pull_reader {
    npa_7z_ctx_t *ctx;
    UInt64 raw_remaining;
    bool use_aes;
    UInt64 plain_remaining;
    UInt32 MY_ALIGN_IN_STRUCT(16) iv_aes[AES_NUM_IVMRK_WORDS];
    Byte *buf;
    size_t buf_cap;
    size_t buf_pos;
    size_t buf_len;
    bool eof;
} npa_7z_pull_reader_t;

static void npa_7z_pull_destroy(npa_7z_pull_reader_t *r) {
    npa_7z_secure_zero(r->iv_aes, sizeof(r->iv_aes));
    if (r->buf != NULL) {
        npa_7z_secure_zero(r->buf, r->buf_cap);
        free(r->buf);
        r->buf = NULL;
    }
}

static npa_7z_status_t npa_7z_pull_init(
    npa_7z_pull_reader_t *r,
    npa_7z_ctx_t *ctx,
    const CSzAr *ar,
    UInt32 fo,
    UInt64 start_pos,
    UInt32 pack_idx_in_folder,
    const npa_7z_coder_t *aes_coder) {
    UInt32 global_pack_idx = ar->FoStartPackStreamIndex[fo] + pack_idx_in_folder;
    UInt64 offset = ar->PackPositions[global_pack_idx];
    UInt64 pack_size = ar->PackPositions[global_pack_idx + 1] - offset;

    memset(r, 0, sizeof(*r));
    r->ctx = ctx;
    r->raw_remaining = pack_size;
    r->buf_cap = NPA_7Z_IO_CHUNK_SIZE;

    if (posix_memalign((void **)&r->buf, 16, r->buf_cap) != 0 || r->buf == NULL) {
        return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating stream buffer");
    }

    if (aes_coder != NULL) {
        npa_7z_aes_params_t params;
        Byte key[32];
        if (!ctx->has_password) {
            npa_7z_pull_destroy(r);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_NO_PASSWORD, 0, "password required for 7zAES stream");
        }
        /* Structural header invariants are always CORRUPT, never WRONG_PASSWORD. */
        if ((pack_size & 15u) != 0) {
            npa_7z_pull_destroy(r);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_CORRUPT, 0, "7zAES packed stream is not 16-byte aligned");
        }
        if (aes_coder->unpack_size > pack_size) {
            npa_7z_pull_destroy(r);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_CORRUPT, 0, "7zAES unpack size exceeds packed size");
        }
        npa_7z_status_t st = npa_7z_parse_aes_props(aes_coder->props, aes_coder->props_size, &params, ctx->result);
        if (st != NPA_7Z_OK) {
            npa_7z_pull_destroy(r);
            return st;
        }
        st = npa_7z_derive_aes_key(ctx, &params, key);
        if (st != NPA_7Z_OK) {
            npa_7z_secure_zero(key, sizeof(key));
            npa_7z_pull_destroy(r);
            return st;
        }
        Aes_SetKey_Dec(r->iv_aes + 4, key, 32);
        AesCbc_Init(r->iv_aes, params.iv);
        npa_7z_secure_zero(key, sizeof(key));
        r->use_aes = true;
        r->plain_remaining = aes_coder->unpack_size;
    } else {
        r->plain_remaining = pack_size;
    }

    SRes seek_res = LookInStream_SeekTo(&ctx->look.vt, start_pos + offset);
    if (seek_res != SZ_OK) {
        npa_7z_pull_destroy(r);
        if (ctx->in_stream->io_failed) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ctx->in_stream->io_errno, "stream seek failed");
        }
        return npa_7z_set_result(ctx->result, NPA_7Z_ERR_CORRUPT, 0, "stream seek error (%d)", seek_res);
    }
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_pull_refill(npa_7z_pull_reader_t *r) {
    if (npa_7z_is_canceled(r->ctx->callbacks)) {
        return npa_7z_set_result(r->ctx->result, NPA_7Z_CANCELED, 0, "canceled during extraction");
    }
    if (r->plain_remaining == 0) {
        r->buf_pos = 0;
        r->buf_len = 0;
        r->eof = true;
        return NPA_7Z_OK;
    }
    size_t want = (r->raw_remaining < r->buf_cap) ? (size_t)r->raw_remaining : r->buf_cap;
    if (want == 0) {
        return npa_7z_set_result(r->ctx->result, NPA_7Z_ERR_CORRUPT, 0, "unexpected EOF in packed stream");
    }
    size_t got_total = 0;
    while (got_total < want) {
        size_t chunk = want - got_total;
        SRes res = LookInStream_Read(&r->ctx->look.vt, r->buf + got_total, chunk);
        if (res != SZ_OK) {
            if (r->ctx->in_stream->io_failed) {
                return npa_7z_set_result(r->ctx->result, NPA_7Z_ERR_IO, r->ctx->in_stream->io_errno, "stream read failed");
            }
            return npa_7z_set_result(r->ctx->result, NPA_7Z_ERR_CORRUPT, 0, "truncated packed stream");
        }
        got_total += chunk;
    }
    r->raw_remaining -= want;
    if (r->use_aes) {
        g_AesCbc_Decode(r->iv_aes, r->buf, want / AES_BLOCK_SIZE);
    }
    size_t plain_len = (want > r->plain_remaining) ? (size_t)r->plain_remaining : want;
    r->plain_remaining -= plain_len;
    r->buf_pos = 0;
    r->buf_len = plain_len;
    if (r->plain_remaining == 0) {
        r->eof = true;
    }
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_pull_slice(
    npa_7z_pull_reader_t *r,
    const Byte **out_ptr,
    size_t *out_len) {
    if (r->buf_pos >= r->buf_len) {
        if (r->eof) {
            *out_ptr = NULL;
            *out_len = 0;
            return NPA_7Z_OK;
        }
        npa_7z_status_t st = npa_7z_pull_refill(r);
        if (st != NPA_7Z_OK) return st;
    }
    *out_ptr = r->buf + r->buf_pos;
    *out_len = r->buf_len - r->buf_pos;
    return NPA_7Z_OK;
}

static void npa_7z_pull_consume(npa_7z_pull_reader_t *r, size_t count) {
    r->buf_pos += count;
}

/* ---------- Byte sink & branch/delta post-filter ---------- */

typedef npa_7z_status_t (*npa_7z_sink_fn)(void *ctx, const Byte *data, size_t len, bool is_eof);

typedef struct npa_7z_sink {
    void *ctx;
    npa_7z_sink_fn write;
} npa_7z_sink_t;

typedef struct npa_7z_filter_sink {
    npa_7z_sink_t downstream;
    npa_7z_result_t *result;
    UInt32 method_id;
    UInt32 pc;
    UInt32 x86_state;
    unsigned delta;
    Byte delta_state[DELTA_STATE_SIZE];
    Byte *buf;
    size_t buf_cap;
    size_t buf_len;
} npa_7z_filter_sink_t;

static npa_7z_status_t npa_7z_filter_init(
    npa_7z_filter_sink_t *fs,
    const npa_7z_coder_t *coder,
    npa_7z_sink_t downstream,
    npa_7z_result_t *res) {
    memset(fs, 0, sizeof(*fs));
    fs->downstream = downstream;
    fs->result = res;
    fs->method_id = coder->method_id;
    fs->x86_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;

    switch (coder->method_id) {
    case NPA_7Z_ID_DELTA:
        if (coder->props_size != 1) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid Delta coder properties");
        }
        fs->delta = (unsigned)coder->props[0] + 1u;
        Delta_Init(fs->delta_state);
        return NPA_7Z_OK;
    case NPA_7Z_ID_ARM64:
        if (coder->props_size == 4) {
            fs->pc = GetUi32(coder->props);
            if (fs->pc & 3u) {
                return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "misaligned ARM64 filter offset");
            }
        } else if (coder->props_size != 0) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid ARM64 coder properties");
        }
        break;
    case NPA_7Z_ID_RISCV:
        if (coder->props_size == 4) {
            fs->pc = GetUi32(coder->props);
            if (fs->pc & 1u) {
                return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "misaligned RISCV filter offset");
            }
        } else if (coder->props_size != 0) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid RISCV coder properties");
        }
        break;
    case NPA_7Z_ID_BCJ:
    case NPA_7Z_ID_PPC:
    case NPA_7Z_ID_IA64:
    case NPA_7Z_ID_ARM:
    case NPA_7Z_ID_ARMT:
    case NPA_7Z_ID_SPARC:
        if (coder->props_size != 0) {
            return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unexpected branch filter properties");
        }
        break;
    default:
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported filter method 0x%x", coder->method_id);
    }

    fs->buf_cap = NPA_7Z_IO_CHUNK_SIZE + NPA_7Z_FILTER_CARRY_CAP;
    if (posix_memalign((void **)&fs->buf, 16, fs->buf_cap) != 0 || fs->buf == NULL) {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating filter buffer");
    }
    return NPA_7Z_OK;
}

static size_t npa_7z_apply_branch(npa_7z_filter_sink_t *fs, Byte *data, size_t size) {
    Byte *end;
    switch (fs->method_id) {
    case NPA_7Z_ID_BCJ:   end = Z7_BRANCH_CONV_ST_DEC(X86)(data, size, fs->pc, &fs->x86_state); break;
    case NPA_7Z_ID_ARM64: end = Z7_BRANCH_CONV_DEC(ARM64)(data, size, fs->pc); break;
    case NPA_7Z_ID_RISCV: end = Z7_BRANCH_CONV_DEC(RISCV)(data, size, fs->pc); break;
    case NPA_7Z_ID_ARM:   end = Z7_BRANCH_CONV_DEC(ARM)(data, size, fs->pc); break;
    case NPA_7Z_ID_ARMT:  end = Z7_BRANCH_CONV_DEC(ARMT)(data, size, fs->pc); break;
    case NPA_7Z_ID_PPC:   end = Z7_BRANCH_CONV_DEC(PPC)(data, size, fs->pc); break;
    case NPA_7Z_ID_SPARC: end = Z7_BRANCH_CONV_DEC(SPARC)(data, size, fs->pc); break;
    case NPA_7Z_ID_IA64:  end = Z7_BRANCH_CONV_DEC(IA64)(data, size, fs->pc); break;
    default:              return 0;
    }
    return (size_t)(end - data);
}

static npa_7z_status_t npa_7z_filter_write(void *vctx, const Byte *data, size_t len, bool is_eof) {
    npa_7z_filter_sink_t *fs = (npa_7z_filter_sink_t *)vctx;
    if (fs->method_id == NPA_7Z_ID_DELTA) {
        if (len == 0) {
            return is_eof ? fs->downstream.write(fs->downstream.ctx, NULL, 0, true) : NPA_7Z_OK;
        }
        Byte scratch[4096];
        size_t off = 0;
        while (off < len) {
            size_t chunk = (len - off < sizeof(scratch)) ? (len - off) : sizeof(scratch);
            memcpy(scratch, data + off, chunk);
            Delta_Decode(fs->delta_state, fs->delta, scratch, chunk);
            off += chunk;
            npa_7z_status_t st = fs->downstream.write(fs->downstream.ctx, scratch, chunk, is_eof && off == len);
            if (st != NPA_7Z_OK) return st;
        }
        return NPA_7Z_OK;
    }

    size_t off = 0;
    while (off < len || is_eof) {
        size_t space = fs->buf_cap - fs->buf_len;
        size_t copy = (len - off < space) ? (len - off) : space;
        if (copy > 0) {
            memcpy(fs->buf + fs->buf_len, data + off, copy);
            fs->buf_len += copy;
            off += copy;
        }
        bool final_chunk = (is_eof && off == len);
        if (fs->buf_len > 0) {
            size_t processed = npa_7z_apply_branch(fs, fs->buf, fs->buf_len);
            if (final_chunk) {
                npa_7z_status_t st = fs->downstream.write(fs->downstream.ctx, fs->buf, fs->buf_len, true);
                fs->pc += (UInt32)fs->buf_len;
                fs->buf_len = 0;
                return st;
            }
            if (processed > 0) {
                npa_7z_status_t st = fs->downstream.write(fs->downstream.ctx, fs->buf, processed, false);
                if (st != NPA_7Z_OK) return st;
                fs->pc += (UInt32)processed;
                fs->buf_len -= processed;
                if (fs->buf_len > 0) memmove(fs->buf, fs->buf + processed, fs->buf_len);
            } else if (off < len && fs->buf_len == fs->buf_cap) {
                return npa_7z_set_result(fs->result, NPA_7Z_ERR_CORRUPT, 0, "branch filter stalled without consuming input");
            }
        } else if (final_chunk) {
            return fs->downstream.write(fs->downstream.ctx, NULL, 0, true);
        }
        if (off >= len && !final_chunk) break;
    }
    return NPA_7Z_OK;
}

/* ---------- Buffer sink ---------- */

typedef struct npa_7z_buf_sink {
    Byte *dst;
    size_t cap;
    size_t pos;
    npa_7z_result_t *result;
    npa_7z_status_t fail_status;
} npa_7z_buf_sink_t;

static npa_7z_status_t npa_7z_buf_sink_write(void *vctx, const Byte *data, size_t len, bool is_eof) {
    npa_7z_buf_sink_t *bs = (npa_7z_buf_sink_t *)vctx;
    (void)is_eof;
    if (len > bs->cap - bs->pos) {
        return npa_7z_set_result(bs->result, bs->fail_status, 0, "decompressed output exceeded expected size");
    }
    if (len > 0) {
        memcpy(bs->dst + bs->pos, data, len);
        bs->pos += len;
    }
    return NPA_7Z_OK;
}

/* ---------- Single-stream decompressors ---------- */

static npa_7z_status_t npa_7z_map_alloc_res(SRes ares, const char *label, npa_7z_result_t *res) {
    if (ares == SZ_ERROR_UNSUPPORTED) {
        return npa_7z_set_result(res, NPA_7Z_ERR_UNSUPPORTED, 0, "%s: unsupported codec properties", label);
    }
    return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "%s: out of memory", label);
}

static npa_7z_status_t npa_7z_decompress_lzma_common(
    npa_7z_ctx_t *ctx,
    bool is_lzma2,
    const npa_7z_coder_t *main_coder,
    npa_7z_pull_reader_t *reader,
    npa_7z_sink_t sink,
    npa_7z_status_t fail_status) {
    const UInt64 unpack_size = main_coder->unpack_size;
    const char *label = is_lzma2 ? "LZMA2" : "LZMA";
    UInt64 dict_size = 0;

    if (is_lzma2) {
        if (main_coder->props_size != 1 || main_coder->props[0] > 40u) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid LZMA2 props");
        }
        Byte prop = main_coder->props[0];
        dict_size = (prop == 40u) ? 0xFFFFFFFFull : (((UInt64)2u | (prop & 1u)) << (prop / 2u + 11u));
    } else {
        if (main_coder->props_size != LZMA_PROPS_SIZE) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid LZMA props size");
        }
        dict_size = GetUi32(main_coder->props + 1);
    }
    if (dict_size > NPA_7Z_MAX_DICT_SIZE) {
        return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "%s dictionary exceeds 128 MiB limit", label);
    }

    CLzmaDec dec1;
    CLzma2Dec dec2;
    LzmaDec_CONSTRUCT(&dec1);
    Lzma2Dec_CONSTRUCT(&dec2);
    CLzmaDec *raw_dec = is_lzma2 ? &dec2.decoder : &dec1;

    bool use_exact_dic = (unpack_size > 0 && unpack_size <= NPA_7Z_SMALL_DIC_THRESHOLD && unpack_size < dict_size);
    Byte *out_buf = NULL;
    SRes ares = use_exact_dic
        ? (is_lzma2 ? Lzma2Dec_AllocateProbs(&dec2, main_coder->props[0], &g_Alloc)
                    : LzmaDec_AllocateProbs(&dec1, main_coder->props, (unsigned)main_coder->props_size, &g_Alloc))
        : (is_lzma2 ? Lzma2Dec_Allocate(&dec2, main_coder->props[0], &g_Alloc)
                    : LzmaDec_Allocate(&dec1, main_coder->props, (unsigned)main_coder->props_size, &g_Alloc));
    if (ares != SZ_OK) {
        return npa_7z_map_alloc_res(ares, label, ctx->result);
    }

    if (use_exact_dic) {
        raw_dec->dic = (Byte *)malloc((size_t)unpack_size);
        if (raw_dec->dic == NULL) {
            if (is_lzma2) Lzma2Dec_FreeProbs(&dec2, &g_Alloc);
            else LzmaDec_FreeProbs(&dec1, &g_Alloc);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "%s small dict alloc failed", label);
        }
        raw_dec->dicBufSize = (size_t)unpack_size;
    } else {
        out_buf = (Byte *)malloc(NPA_7Z_IO_CHUNK_SIZE);
        if (out_buf == NULL) {
            if (is_lzma2) Lzma2Dec_Free(&dec2, &g_Alloc);
            else LzmaDec_Free(&dec1, &g_Alloc);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating %s output buffer", label);
        }
    }
    if (is_lzma2) Lzma2Dec_Init(&dec2);
    else LzmaDec_Init(&dec1);

    npa_7z_status_t st = NPA_7Z_OK;
    UInt64 out_done = 0;
    for (;;) {
        if (npa_7z_is_canceled(ctx->callbacks)) {
            st = npa_7z_set_result(ctx->result, NPA_7Z_CANCELED, 0, "canceled during %s decode", label);
            break;
        }
        const Byte *in_ptr = NULL;
        size_t in_avail = 0;
        st = npa_7z_pull_slice(reader, &in_ptr, &in_avail);
        if (st != NPA_7Z_OK) break;

        SizeT in_proc = in_avail;
        SizeT emitted = 0;
        const Byte *emit_ptr = NULL;
        ELzmaStatus lstatus = LZMA_STATUS_NOT_SPECIFIED;
        SRes lres;

        if (use_exact_dic) {
            SizeT prev_pos = raw_dec->dicPos;
            lres = is_lzma2
                ? Lzma2Dec_DecodeToDic(&dec2, (SizeT)unpack_size, in_ptr, &in_proc, LZMA_FINISH_END, &lstatus)
                : LzmaDec_DecodeToDic(&dec1, (SizeT)unpack_size, in_ptr, &in_proc, LZMA_FINISH_END, &lstatus);
            emitted = raw_dec->dicPos - prev_pos;
            emit_ptr = raw_dec->dic + prev_pos;
        } else {
            UInt64 out_rem = unpack_size - out_done;
            SizeT out_proc = (out_rem < NPA_7Z_IO_CHUNK_SIZE) ? (SizeT)out_rem : NPA_7Z_IO_CHUNK_SIZE;
            ELzmaFinishMode fmode = (out_proc == out_rem) ? LZMA_FINISH_END : LZMA_FINISH_ANY;
            lres = is_lzma2
                ? Lzma2Dec_DecodeToBuf(&dec2, out_buf, &out_proc, in_ptr, &in_proc, fmode, &lstatus)
                : LzmaDec_DecodeToBuf(&dec1, out_buf, &out_proc, in_ptr, &in_proc, fmode, &lstatus);
            emitted = out_proc;
            emit_ptr = out_buf;
        }
        npa_7z_pull_consume(reader, in_proc);
        if (lres != SZ_OK) {
            st = npa_7z_set_result(ctx->result, fail_status, 0, "%s decode error", label);
            break;
        }
        out_done += emitted;
        bool stream_eof = reader->eof && reader->buf_pos == reader->buf_len;
        bool done = (lstatus == LZMA_STATUS_FINISHED_WITH_MARK) ||
                    (!is_lzma2 && out_done == unpack_size && stream_eof &&
                     lstatus == LZMA_STATUS_MAYBE_FINISHED_WITHOUT_MARK);
        if (emitted > 0) {
            st = sink.write(sink.ctx, emit_ptr, emitted, done);
            if (st != NPA_7Z_OK) break;
        } else if (done) {
            st = sink.write(sink.ctx, NULL, 0, true);
            if (st != NPA_7Z_OK) break;
        }
        if (done) {
            if (out_done != unpack_size || !stream_eof) {
                st = npa_7z_set_result(ctx->result, fail_status, 0, "%s trailing data or size mismatch", label);
            }
            break;
        }
        if (in_proc == 0 && emitted == 0) {
            st = npa_7z_set_result(ctx->result, fail_status, 0, "%s stalled on corrupt input", label);
            break;
        }
    }

    if (use_exact_dic) {
        free(raw_dec->dic);
        raw_dec->dic = NULL;
        if (is_lzma2) Lzma2Dec_FreeProbs(&dec2, &g_Alloc);
        else LzmaDec_FreeProbs(&dec1, &g_Alloc);
    } else {
        free(out_buf);
        if (is_lzma2) Lzma2Dec_Free(&dec2, &g_Alloc);
        else LzmaDec_Free(&dec1, &g_Alloc);
    }
    return st;
}

typedef struct npa_7z_ppmd_byte_in {
    IByteIn vt;
    npa_7z_pull_reader_t *reader;
    const Byte *cur;
    const Byte *end;
    bool extra;
    npa_7z_status_t status;
} npa_7z_ppmd_byte_in_t;

static Byte npa_7z_ppmd_read_byte(IByteInPtr pp) {
    npa_7z_ppmd_byte_in_t *p = (npa_7z_ppmd_byte_in_t *)pp;
    if (p->cur != p->end) return *p->cur++;
    if (p->status == NPA_7Z_OK) {
        const Byte *slice = NULL;
        size_t len = 0;
        p->status = npa_7z_pull_slice(p->reader, &slice, &len);
        if (p->status == NPA_7Z_OK && len > 0) {
            npa_7z_pull_consume(p->reader, len);
            p->cur = slice;
            p->end = slice + len;
            return *p->cur++;
        }
    }
    p->extra = true;
    return 0;
}

static npa_7z_status_t npa_7z_decompress_stream(
    npa_7z_ctx_t *ctx,
    const npa_7z_coder_t *main_coder,
    npa_7z_pull_reader_t *reader,
    npa_7z_sink_t sink,
    npa_7z_status_t fail_status) {
    const UInt64 unpack_size = main_coder->unpack_size;
    if (main_coder->method_id == NPA_7Z_ID_COPY) {
        if (reader->plain_remaining != unpack_size) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_CORRUPT, 0, "Copy stream size mismatch");
        }
        UInt64 rem = unpack_size;
        while (rem > 0) {
            const Byte *in_ptr = NULL;
            size_t in_len = 0;
            npa_7z_status_t st = npa_7z_pull_slice(reader, &in_ptr, &in_len);
            if (st != NPA_7Z_OK) return st;
            if (in_len == 0) {
                return npa_7z_set_result(ctx->result, NPA_7Z_ERR_CORRUPT, 0, "unexpected EOF in Copy stream");
            }
            if (in_len > rem) in_len = (size_t)rem;
            npa_7z_pull_consume(reader, in_len);
            rem -= in_len;
            st = sink.write(sink.ctx, in_ptr, in_len, rem == 0);
            if (st != NPA_7Z_OK) return st;
        }
        return (unpack_size == 0) ? sink.write(sink.ctx, NULL, 0, true) : NPA_7Z_OK;
    }

    if (main_coder->method_id == NPA_7Z_ID_LZMA || main_coder->method_id == NPA_7Z_ID_LZMA2) {
        return npa_7z_decompress_lzma_common(
            ctx, main_coder->method_id == NPA_7Z_ID_LZMA2, main_coder, reader, sink, fail_status);
    }

    if (main_coder->method_id == NPA_7Z_ID_PPMD) {
        if (main_coder->props_size != 5) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "invalid PPMd props size");
        }
        unsigned order = main_coder->props[0];
        UInt32 mem_size = GetUi32(main_coder->props + 1);
        if (order < PPMD7_MIN_ORDER || order > PPMD7_MAX_ORDER ||
            mem_size < PPMD7_MIN_MEM_SIZE || mem_size > NPA_7Z_MAX_DICT_SIZE) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported PPMd order/memory parameters");
        }
        CPpmd7 *ppmd = (CPpmd7 *)malloc(sizeof(CPpmd7));
        Byte *out_buf = (Byte *)malloc(NPA_7Z_IO_CHUNK_SIZE);
        if (ppmd == NULL || out_buf == NULL) {
            free(ppmd);
            free(out_buf);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating PPMd decoder");
        }
        Ppmd7_Construct(ppmd);
        if (!Ppmd7_Alloc(ppmd, mem_size, &g_Alloc)) {
            free(ppmd);
            free(out_buf);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "PPMd memory allocation failed");
        }
        npa_7z_ppmd_byte_in_t bin = { { npa_7z_ppmd_read_byte }, reader, NULL, NULL, false, NPA_7Z_OK };
        Ppmd7_Init(ppmd, order);
        ppmd->rc.dec.Stream = &bin.vt;
        npa_7z_status_t st = NPA_7Z_OK;
        if (!Ppmd7z_RangeDec_Init(&ppmd->rc.dec) || bin.extra) {
            st = (bin.status != NPA_7Z_OK) ? bin.status
                 : npa_7z_set_result(ctx->result, fail_status, 0, "PPMd range decoder init failed");
        } else {
            UInt64 rem = unpack_size;
            size_t buffered = 0;
            while (rem > 0) {
                if ((buffered & 0x3FFFu) == 0 && npa_7z_is_canceled(ctx->callbacks)) {
                    st = npa_7z_set_result(ctx->result, NPA_7Z_CANCELED, 0, "canceled during PPMd decode");
                    break;
                }
                int sym = Ppmd7z_DecodeSymbol(ppmd);
                if (bin.extra || sym < 0) {
                    st = (bin.status != NPA_7Z_OK) ? bin.status
                         : npa_7z_set_result(ctx->result, fail_status, 0, "PPMd decode error");
                    break;
                }
                out_buf[buffered++] = (Byte)sym;
                rem--;
                if (buffered == NPA_7Z_IO_CHUNK_SIZE || rem == 0) {
                    st = sink.write(sink.ctx, out_buf, buffered, rem == 0);
                    buffered = 0;
                    if (st != NPA_7Z_OK) break;
                }
            }
            if (st == NPA_7Z_OK && unpack_size == 0) st = sink.write(sink.ctx, NULL, 0, true);
            if (st == NPA_7Z_OK &&
                (!Ppmd7z_RangeDec_IsFinishedOK(&ppmd->rc.dec) ||
                 bin.cur != bin.end || !reader->eof || reader->buf_pos != reader->buf_len)) {
                st = npa_7z_set_result(ctx->result, fail_status, 0, "PPMd trailing data or range coder error");
            }
        }
        Ppmd7_Free(ppmd, &g_Alloc);
        free(ppmd);
        free(out_buf);
        return st;
    }

    if (main_coder->method_id == NPA_7Z_ID_BZIP2) {
        if (main_coder->props_size != 0) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "unexpected BZip2 properties");
        }
        Byte *out_buf = (Byte *)malloc(NPA_7Z_IO_CHUNK_SIZE);
        if (out_buf == NULL) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating BZip2 buffer");
        }
        bz_stream bzs;
        memset(&bzs, 0, sizeof(bzs));
        int bzret = BZ2_bzDecompressInit(&bzs, 0, 0);
        if (bzret != BZ_OK) {
            free(out_buf);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "BZ2_bzDecompressInit failed (%d)", bzret);
        }
        npa_7z_status_t st = NPA_7Z_OK;
        UInt64 out_done = 0;
        for (;;) {
            if (npa_7z_is_canceled(ctx->callbacks)) {
                st = npa_7z_set_result(ctx->result, NPA_7Z_CANCELED, 0, "canceled during BZip2 decode");
                break;
            }
            const Byte *in_ptr = NULL;
            size_t in_avail = 0;
            st = npa_7z_pull_slice(reader, &in_ptr, &in_avail);
            if (st != NPA_7Z_OK) break;

            unsigned int in_chunk = (in_avail > UINT_MAX) ? UINT_MAX : (unsigned int)in_avail;
            bzs.next_in = (char *)(uintptr_t)in_ptr;
            bzs.avail_in = in_chunk;
            bzs.next_out = (char *)out_buf;
            bzs.avail_out = (unsigned int)NPA_7Z_IO_CHUNK_SIZE;

            bzret = BZ2_bzDecompress(&bzs);
            size_t in_used = (size_t)(in_chunk - bzs.avail_in);
            size_t out_used = NPA_7Z_IO_CHUNK_SIZE - (size_t)bzs.avail_out;
            npa_7z_pull_consume(reader, in_used);

            if (out_used > unpack_size - out_done) {
                st = npa_7z_set_result(ctx->result, fail_status, 0, "BZip2 output exceeded expected size");
                break;
            }
            out_done += out_used;

            if (bzret == BZ_STREAM_END) {
                st = sink.write(sink.ctx, out_buf, out_used, true);
                if (st == NPA_7Z_OK && (out_done != unpack_size || !reader->eof || reader->buf_pos != reader->buf_len)) {
                    st = npa_7z_set_result(ctx->result, fail_status, 0, "BZip2 trailing data or size mismatch");
                }
                break;
            }
            if (bzret == BZ_MEM_ERROR) {
                st = npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "BZip2 out of memory");
                break;
            }
            if (bzret != BZ_OK) {
                st = npa_7z_set_result(ctx->result, fail_status, 0, "BZip2 decode error (%d)", bzret);
                break;
            }
            if (out_used > 0) {
                st = sink.write(sink.ctx, out_buf, out_used, false);
                if (st != NPA_7Z_OK) break;
            }
            if (in_used == 0 && out_used == 0) {
                st = npa_7z_set_result(ctx->result, fail_status, 0, "BZip2 stalled on corrupt input");
                break;
            }
        }
        BZ2_bzDecompressEnd(&bzs);
        free(out_buf);
        return st;
    }

    return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported coder method 0x%x", main_coder->method_id);
}

/* ---------- Folder decoder ---------- */

static npa_7z_status_t npa_7z_decode_folder_to_sink(
    npa_7z_ctx_t *ctx,
    const CSzAr *ar,
    UInt32 fo,
    const npa_7z_classified_folder_t *cf,
    UInt64 start_pos,
    npa_7z_sink_t sink) {
    if (cf->uses_aes && !ctx->has_password) {
        return npa_7z_set_result(ctx->result, NPA_7Z_ERR_NO_PASSWORD, 0, "password required for encrypted 7z data");
    }
    npa_7z_status_t folder_fail = (cf->uses_aes && ctx->has_password) ? NPA_7Z_ERR_WRONG_PASSWORD : NPA_7Z_ERR_CORRUPT;

    if (!cf->is_bcj2) {
        npa_7z_pull_reader_t reader;
        npa_7z_status_t st = npa_7z_pull_init(&reader, ctx, ar, fo, start_pos, cf->single.pack_idx_in_folder, cf->single.aes);
        if (st != NPA_7Z_OK) return st;

        npa_7z_coder_t raw_copy;
        const npa_7z_coder_t *decoder = cf->single.main;
        if (decoder == NULL) {
            memset(&raw_copy, 0, sizeof(raw_copy));
            raw_copy.method_id = NPA_7Z_ID_COPY;
            raw_copy.unpack_size = cf->single.aes->unpack_size;
            decoder = &raw_copy;
        }
        if (cf->single.filter != NULL) {
            npa_7z_filter_sink_t fs;
            st = npa_7z_filter_init(&fs, cf->single.filter, sink, ctx->result);
            if (st != NPA_7Z_OK) {
                npa_7z_pull_destroy(&reader);
                return st;
            }
            npa_7z_sink_t fsink = { &fs, npa_7z_filter_write };
            st = npa_7z_decompress_stream(ctx, decoder, &reader, fsink, folder_fail);
            free(fs.buf);
        } else {
            st = npa_7z_decompress_stream(ctx, decoder, &reader, sink, folder_fail);
        }
        npa_7z_pull_destroy(&reader);
        return st;
    }

    /* BCJ2 4-stream folder: strictly bounded by NPA_7Z_MAX_BCJ2_MEMORY. */
    UInt64 out_size = cf->plan.coders[cf->plan.main_coder_idx].unpack_size;
    UInt64 s_sizes[BCJ2_NUM_STREAMS];
    UInt64 total_mem = out_size;
    for (UInt32 si = 0; si < BCJ2_NUM_STREAMS; si++) {
        if (cf->bcj2[si].main != NULL) {
            s_sizes[si] = cf->bcj2[si].main->unpack_size;
        } else if (cf->bcj2[si].aes != NULL) {
            s_sizes[si] = cf->bcj2[si].aes->unpack_size;
        } else {
            UInt32 gpi = ar->FoStartPackStreamIndex[fo] + cf->bcj2[si].pack_idx_in_folder;
            s_sizes[si] = ar->PackPositions[gpi + 1] - ar->PackPositions[gpi];
        }
        if (total_mem > UINT64_MAX - s_sizes[si]) {
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "BCJ2 stream sizes overflow");
        }
        total_mem += s_sizes[si];
    }
    if (total_mem > NPA_7Z_MAX_BCJ2_MEMORY) {
        return npa_7z_set_result(ctx->result, NPA_7Z_ERR_UNSUPPORTED, 0, "BCJ2 folder exceeds 128 MiB memory limit");
    }
    if ((s_sizes[BCJ2_STREAM_CALL] & 3u) != 0 ||
        (s_sizes[BCJ2_STREAM_JUMP] & 3u) != 0 ||
        s_sizes[BCJ2_STREAM_MAIN] + s_sizes[BCJ2_STREAM_CALL] + s_sizes[BCJ2_STREAM_JUMP] != out_size) {
        return npa_7z_set_result(ctx->result, NPA_7Z_ERR_CORRUPT, 0, "BCJ2 stream size invariant violated");
    }

    npa_7z_status_t st = NPA_7Z_OK;
    Byte *s_bufs[BCJ2_NUM_STREAMS] = { NULL, NULL, NULL, NULL };
    Byte *out_buf = NULL;
    for (UInt32 si = 0; si < BCJ2_NUM_STREAMS; si++) {
        npa_7z_status_t s_fail = (cf->bcj2[si].aes != NULL && ctx->has_password)
            ? NPA_7Z_ERR_WRONG_PASSWORD : NPA_7Z_ERR_CORRUPT;
        if (s_sizes[si] > 0) {
            s_bufs[si] = (Byte *)malloc((size_t)s_sizes[si]);
            if (s_bufs[si] == NULL) {
                st = npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating BCJ2 stream");
                goto bcj2_cleanup;
            }
        }
        npa_7z_pull_reader_t reader;
        st = npa_7z_pull_init(&reader, ctx, ar, fo, start_pos, cf->bcj2[si].pack_idx_in_folder, cf->bcj2[si].aes);
        if (st != NPA_7Z_OK) goto bcj2_cleanup;

        npa_7z_coder_t raw_copy;
        const npa_7z_coder_t *decoder = cf->bcj2[si].main;
        if (decoder == NULL) {
            memset(&raw_copy, 0, sizeof(raw_copy));
            raw_copy.method_id = NPA_7Z_ID_COPY;
            raw_copy.unpack_size = s_sizes[si];
            decoder = &raw_copy;
        }
        npa_7z_buf_sink_t bs = { s_bufs[si], (size_t)s_sizes[si], 0, ctx->result, s_fail };
        npa_7z_sink_t bsink = { &bs, npa_7z_buf_sink_write };
        st = npa_7z_decompress_stream(ctx, decoder, &reader, bsink, s_fail);
        npa_7z_pull_destroy(&reader);
        if (st != NPA_7Z_OK) goto bcj2_cleanup;
        if (bs.pos != (size_t)s_sizes[si]) {
            st = npa_7z_set_result(ctx->result, s_fail, 0, "BCJ2 input stream size mismatch");
            goto bcj2_cleanup;
        }
    }

    if (out_size > 0) {
        out_buf = (Byte *)malloc((size_t)out_size);
        if (out_buf == NULL) {
            st = npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating BCJ2 output");
            goto bcj2_cleanup;
        }
    }

    {
        CBcj2Dec dec;
        for (UInt32 si = 0; si < BCJ2_NUM_STREAMS; si++) {
            dec.bufs[si] = s_bufs[si];
            dec.lims[si] = (s_bufs[si] != NULL) ? (s_bufs[si] + (size_t)s_sizes[si]) : NULL;
        }
        dec.dest = out_buf;
        dec.destLim = (out_buf != NULL) ? (out_buf + (size_t)out_size) : NULL;
        Bcj2Dec_Init(&dec);
        if (Bcj2Dec_Decode(&dec) != SZ_OK || dec.dest != dec.destLim || !Bcj2Dec_IsMaybeFinished(&dec)) {
            st = npa_7z_set_result(ctx->result, folder_fail, 0, "BCJ2 decode failed");
            goto bcj2_cleanup;
        }
        for (UInt32 si = 0; si < BCJ2_NUM_STREAMS; si++) {
            if (dec.bufs[si] != dec.lims[si]) {
                st = npa_7z_set_result(ctx->result, folder_fail, 0, "BCJ2 unconsumed input bytes");
                goto bcj2_cleanup;
            }
        }
    }

    if (out_size == 0) {
        st = sink.write(sink.ctx, NULL, 0, true);
    } else {
        size_t off = 0;
        while (off < (size_t)out_size) {
            size_t chunk = (size_t)out_size - off;
            if (chunk > NPA_7Z_IO_CHUNK_SIZE) chunk = NPA_7Z_IO_CHUNK_SIZE;
            st = sink.write(sink.ctx, out_buf + off, chunk, off + chunk == (size_t)out_size);
            if (st != NPA_7Z_OK) break;
            off += chunk;
        }
    }

bcj2_cleanup:
    for (UInt32 si = 0; si < BCJ2_NUM_STREAMS; si++) {
        free(s_bufs[si]);
    }
    free(out_buf);
    return st;
}

/* ---------- Callback passed into SzArEx_OpenEx for encoded headers ---------- */

static SRes npa_7z_decode_header_folder(
    void *vctx,
    const CSzAr *ar,
    UInt32 fo,
    int is_encoded_header,
    ILookInStreamPtr stream,
    UInt64 start_pos,
    Byte *out_buf,
    size_t out_size,
    ISzAllocPtr alloc_main) {
    npa_7z_ctx_t *ctx = (npa_7z_ctx_t *)vctx;
    (void)stream;
    (void)alloc_main;

    npa_7z_classified_folder_t cf;
    npa_7z_status_t st = npa_7z_classify_folder(ar, fo, &cf, ctx->result);
    if (st != NPA_7Z_OK) {
        ctx->header_error = st;
        return SZ_ERROR_FAIL;
    }

    npa_7z_status_t folder_fail = (cf.uses_aes && ctx->has_password) ? NPA_7Z_ERR_WRONG_PASSWORD : NPA_7Z_ERR_CORRUPT;
    npa_7z_buf_sink_t bs = { out_buf, out_size, 0, ctx->result, folder_fail };
    npa_7z_sink_t bsink = { &bs, npa_7z_buf_sink_write };
    st = npa_7z_decode_folder_to_sink(ctx, ar, fo, &cf, start_pos, bsink);
    if (st != NPA_7Z_OK) {
        ctx->header_error = st;
        return SZ_ERROR_FAIL;
    }
    if (bs.pos != out_size) {
        ctx->header_error = folder_fail;
        npa_7z_set_result(ctx->result, folder_fail, 0, "encoded header size mismatch");
        return SZ_ERROR_FAIL;
    }

    bool has_folder_crc = SzBitWithVals_Check(&ar->FolderCRCs, fo) != 0;
    if (has_folder_crc) {
        const Byte *crc_ptr = (out_size > 0) ? out_buf : (const Byte *)"";
        if (CrcCalc(crc_ptr, out_size) != ar->FolderCRCs.Vals[fo]) {
            ctx->header_error = folder_fail;
            npa_7z_set_result(ctx->result, folder_fail, 0, "encoded header FolderCRC mismatch");
            return SZ_ERROR_FAIL;
        }
    }

    if (is_encoded_header && !cf.is_bcj2 && cf.uses_aes && !has_folder_crc &&
        (cf.single.main == NULL || cf.single.main->method_id == NPA_7Z_ID_COPY)) {
        ctx->encoded_header_was_raw_aes = true;
    }
    return SZ_OK;
}

/* ---------- Solid-folder multi-file splitting sink ---------- */

typedef struct npa_7z_file_span {
    UInt64 rel_start;
    UInt64 rel_end;
    const char *rel_norm;
    bool has_crc;
    UInt32 expected_crc;
} npa_7z_file_span_t;

typedef struct npa_7z_folder_sink {
    npa_7z_ctx_t *ctx;
    const npa_7z_file_span_t *spans;
    size_t span_count;
    size_t span_idx;
    UInt64 folder_pos;
    int fd;
    char *final_path;
    char *tmp_path;
    UInt32 file_crc;
    bool folder_used_aes;
} npa_7z_folder_sink_t;

static _Atomic uint64_t g_npa_7z_tmp_seq = 0;

static void npa_7z_folder_sink_abort_open(npa_7z_folder_sink_t *fs) {
    if (fs->fd >= 0) {
        (void)close(fs->fd);
        fs->fd = -1;
    }
    if (fs->tmp_path != NULL) {
        (void)unlink(fs->tmp_path);
        free(fs->tmp_path);
        fs->tmp_path = NULL;
    }
    if (fs->final_path != NULL) {
        free(fs->final_path);
        fs->final_path = NULL;
    }
}

static npa_7z_status_t npa_7z_open_temp_file(
    const char *final_path,
    int *out_fd,
    char **out_tmp_path,
    npa_7z_result_t *res) {
    *out_fd = -1;
    *out_tmp_path = NULL;

    struct stat st;
    if (lstat(final_path, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "refused to overwrite symlink");
        }
        if (S_ISDIR(st.st_mode)) {
            return npa_7z_set_result(res, NPA_7Z_ERR_IO, EISDIR, "output path is a directory");
        }
    } else if (errno != ENOENT) {
        int err = errno;
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, err, "lstat output file failed: %s", strerror(err));
    }

    const char *slash = strrchr(final_path, '/');
    size_t dir_len = (slash != NULL) ? (size_t)(slash - final_path + 1) : 0u;
    size_t cap = dir_len + 64u;
    char *tmp = (char *)malloc(cap);
    if (tmp == NULL) {
        return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating temp path");
    }
    if (dir_len > 0) {
        memcpy(tmp, final_path, dir_len);
    }

    unsigned long pid = (unsigned long)getpid();
    for (int attempt = 0; attempt < 32; attempt++) {
        unsigned long long seq = (unsigned long long)atomic_fetch_add_explicit(
            &g_npa_7z_tmp_seq, 1, memory_order_relaxed);
        int n = snprintf(tmp + dir_len, cap - dir_len, ".npa7z_tmp_%lu_%llu", pid, seq);
        if (n < 0 || (size_t)n >= cap - dir_len) {
            free(tmp);
            return npa_7z_set_result(res, NPA_7Z_ERR_IO, ENAMETOOLONG, "temp file path overflow");
        }
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (fd >= 0) {
            *out_fd = fd;
            *out_tmp_path = tmp;
            return NPA_7Z_OK;
        }
        if (errno != EEXIST) {
            int err = errno;
            free(tmp);
            if (err == ELOOP) {
                return npa_7z_set_result(res, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "refused to follow symlink on temp open");
            }
            return npa_7z_set_result(res, NPA_7Z_ERR_IO, err, "open temp file failed: %s", strerror(err));
        }
    }
    free(tmp);
    return npa_7z_set_result(res, NPA_7Z_ERR_IO, EEXIST, "failed to allocate unique temp file");
}

static npa_7z_status_t npa_7z_write_all(int fd, const Byte *buf, size_t len, int *out_errno) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            *out_errno = errno;
            return NPA_7Z_ERR_IO;
        }
        off += (size_t)n;
    }
    return NPA_7Z_OK;
}

static npa_7z_status_t npa_7z_folder_sink_write(void *vctx, const Byte *data, size_t len, bool is_eof) {
    npa_7z_folder_sink_t *fs = (npa_7z_folder_sink_t *)vctx;
    npa_7z_ctx_t *ctx = fs->ctx;
    size_t off = 0;

    while (off < len) {
        if (npa_7z_is_canceled(ctx->callbacks)) {
            npa_7z_folder_sink_abort_open(fs);
            return npa_7z_set_result(ctx->result, NPA_7Z_CANCELED, 0, "canceled during extraction");
        }
        while (fs->span_idx < fs->span_count && fs->folder_pos >= fs->spans[fs->span_idx].rel_end) {
            fs->span_idx++;
        }
        if (fs->span_idx >= fs->span_count) {
            fs->folder_pos += (len - off);
            break;
        }
        const npa_7z_file_span_t *sp = &fs->spans[fs->span_idx];
        if (fs->folder_pos < sp->rel_start) {
            UInt64 skip = sp->rel_start - fs->folder_pos;
            size_t avail = len - off;
            if (skip < avail) {
                fs->folder_pos += skip;
                off += (size_t)skip;
                continue;
            }
            fs->folder_pos += avail;
            off = len;
            break;
        }
        if (fs->fd < 0) {
            if (ctx->callbacks != NULL && ctx->callbacks->on_entry != NULL &&
                !ctx->callbacks->on_entry(ctx->callbacks->ctx, sp->rel_norm)) {
                return npa_7z_set_result(ctx->result, NPA_7Z_CANCELED, 0, "canceled by on_entry");
            }
            npa_7z_status_t st = npa_7z_ensure_rel_dirs(
                ctx->dest_dir, &ctx->root_created, sp->rel_norm, false, &fs->final_path, ctx->result);
            if (st != NPA_7Z_OK) return st;
            st = npa_7z_open_temp_file(fs->final_path, &fs->fd, &fs->tmp_path, ctx->result);
            if (st != NPA_7Z_OK) {
                free(fs->final_path);
                fs->final_path = NULL;
                return st;
            }
            fs->file_crc = CRC_INIT_VAL;
        }

        UInt64 span_rem = sp->rel_end - fs->folder_pos;
        size_t chunk = (span_rem < (len - off)) ? (size_t)span_rem : (len - off);
        int werr = 0;
        if (npa_7z_write_all(fs->fd, data + off, chunk, &werr) != NPA_7Z_OK) {
            npa_7z_folder_sink_abort_open(fs);
            return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, werr, "write output file failed: %s", strerror(werr));
        }
        if (sp->has_crc) fs->file_crc = CrcUpdate(fs->file_crc, data + off, chunk);
        off += chunk;
        fs->folder_pos += chunk;
        ctx->done_bytes += chunk;

        if (ctx->total_bytes > 0 &&
            (ctx->done_bytes - ctx->last_progress_bytes >= NPA_7Z_PROGRESS_STEP_BYTES || fs->folder_pos == sp->rel_end)) {
            ctx->last_progress_bytes = ctx->done_bytes;
            npa_7z_report_progress(ctx->callbacks, (double)ctx->done_bytes / (double)ctx->total_bytes);
        }

        if (fs->folder_pos == sp->rel_end) {
            int close_res = close(fs->fd);
            int close_err = errno;
            fs->fd = -1;
            if (close_res != 0) {
                npa_7z_folder_sink_abort_open(fs);
                return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, close_err, "close output file failed: %s", strerror(close_err));
            }
            if (sp->has_crc && CRC_GET_DIGEST(fs->file_crc) != sp->expected_crc) {
                npa_7z_folder_sink_abort_open(fs);
                npa_7z_status_t crc_st = (fs->folder_used_aes && ctx->has_password)
                    ? NPA_7Z_ERR_WRONG_PASSWORD : NPA_7Z_ERR_CORRUPT;
                return npa_7z_set_result(ctx->result, crc_st, 0, "CRC32 mismatch on extracted entry");
            }
            if (rename(fs->tmp_path, fs->final_path) != 0) {
                int ren_err = errno;
                npa_7z_folder_sink_abort_open(fs);
                return npa_7z_set_result(ctx->result, NPA_7Z_ERR_IO, ren_err, "rename output file failed: %s", strerror(ren_err));
            }
            free(fs->tmp_path);
            fs->tmp_path = NULL;
            free(fs->final_path);
            fs->final_path = NULL;
            fs->span_idx++;
        }
    }

    if (is_eof && fs->fd >= 0) {
        npa_7z_folder_sink_abort_open(fs);
        npa_7z_status_t eof_st = (fs->folder_used_aes && ctx->has_password)
            ? NPA_7Z_ERR_WRONG_PASSWORD : NPA_7Z_ERR_CORRUPT;
        return npa_7z_set_result(ctx->result, eof_st, 0, "solid folder ended before entry completed");
    }
    return NPA_7Z_OK;
}

/* ---------- Public entry point ---------- */

npa_7z_status_t npa_7z_extract(
    const npa_7z_stream_t *stream,
    const char *dest_dir,
    const char *password_utf8,
    const npa_7z_callbacks_t *callbacks,
    npa_7z_result_t *out_result) {
    if (out_result != NULL) {
        out_result->status = NPA_7Z_OK;
        out_result->io_errno = 0;
        out_result->message[0] = '\0';
    }
    if (stream == NULL || stream->read_fn == NULL || stream->seek_fn == NULL) {
        return npa_7z_set_result(out_result, NPA_7Z_ERR_IO, EINVAL, "invalid input stream");
    }
    if (dest_dir == NULL || dest_dir[0] == '\0') {
        return npa_7z_set_result(out_result, NPA_7Z_ERR_IO, EINVAL, "invalid destination directory");
    }

    (void)pthread_once(&g_npa_7z_init_once, npa_7z_global_init);

    npa_7z_status_t status = NPA_7Z_OK;
    npa_7z_in_stream_t in_stream;
    memset(&in_stream, 0, sizeof(in_stream));
    in_stream.vt.Read = npa_7z_in_read;
    in_stream.vt.Seek = npa_7z_in_seek;
    in_stream.stream = stream;

    npa_7z_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.in_stream = &in_stream;
    ctx.dest_dir = dest_dir;
    ctx.callbacks = callbacks;
    ctx.result = out_result;
    ctx.header_error = NPA_7Z_OK;

    Byte *look_buf = (Byte *)malloc(NPA_7Z_LOOK_BUF_SIZE);
    if (look_buf == NULL) {
        return npa_7z_set_result(out_result, NPA_7Z_ERR_IO, ENOMEM, "out of memory allocating lookahead buffer");
    }
    LookToRead2_CreateVTable(&ctx.look, False);
    ctx.look.buf = look_buf;
    ctx.look.bufSize = NPA_7Z_LOOK_BUF_SIZE;
    ctx.look.realStream = &in_stream.vt;
    LookToRead2_INIT(&ctx.look);

    CSzArEx db;
    SzArEx_Init(&db);
    char **norm_paths = NULL;
    npa_7z_classified_folder_t *folders = NULL;
    npa_7z_file_span_t *spans = NULL;
    UInt16 *name16 = NULL;
    size_t name16_cap = 0;
    int header_limit_exceeded = 0;

    if (password_utf8 != NULL && password_utf8[0] != '\0') {
        status = npa_7z_utf8_to_utf16le(password_utf8, &ctx.pass_utf16, &ctx.pass_utf16_len, out_result);
        if (status != NPA_7Z_OK) goto cleanup;
        ctx.has_password = true;
    }

    SRes open_res = SzArEx_OpenEx(
        &db,
        &ctx.look.vt,
        npa_7z_decode_header_folder,
        &ctx,
        NPA_7Z_MAX_HEADER_UNPACK_SIZE,
        &header_limit_exceeded,
        &g_Alloc,
        &g_Alloc);
    if (open_res != SZ_OK) {
        if (in_stream.io_failed) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_IO, in_stream.io_errno, "I/O error while reading archive header");
        } else if (ctx.header_error != NPA_7Z_OK) {
            status = ctx.header_error;
        } else if (header_limit_exceeded) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_UNSUPPORTED, 0, "archive header exceeds 64 MiB limit");
        } else if (open_res == SZ_ERROR_MEM) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_IO, ENOMEM, "out of memory opening archive header");
        } else if (ctx.encoded_header_was_raw_aes) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_WRONG_PASSWORD, 0, "wrong password for encrypted archive header");
        } else if (open_res == SZ_ERROR_UNSUPPORTED) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_UNSUPPORTED, 0, "unsupported 7z archive header");
        } else {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_CORRUPT, 0, "corrupt or invalid 7z archive header (%d)", open_res);
        }
        goto cleanup;
    }

    /* Pass 1: validate all entry paths and classify every non-empty folder before touching disk. */
    if (db.NumFiles > 0) {
        norm_paths = (char **)calloc(db.NumFiles, sizeof(char *));
        spans = (npa_7z_file_span_t *)malloc(db.NumFiles * sizeof(npa_7z_file_span_t));
        if (norm_paths == NULL || spans == NULL) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_IO, ENOMEM, "out of memory for archive metadata");
            goto cleanup;
        }
    }
    for (UInt32 i = 0; i < db.NumFiles; i++) {
        size_t len16 = SzArEx_GetFileNameUtf16(&db, i, NULL);
        if (len16 > name16_cap) {
            UInt16 *next = (UInt16 *)realloc(name16, len16 * sizeof(UInt16));
            if (next == NULL) {
                status = npa_7z_set_result(out_result, NPA_7Z_ERR_IO, ENOMEM, "out of memory for UTF-16 entry name");
                goto cleanup;
            }
            name16 = next;
            name16_cap = len16;
        }
        (void)SzArEx_GetFileNameUtf16(&db, i, name16);
        char *raw_utf8 = NULL;
        status = npa_7z_utf16_to_utf8(name16, len16, &raw_utf8, out_result);
        if (status != NPA_7Z_OK) goto cleanup;
        status = npa_7z_normalize_rel_path(raw_utf8, &norm_paths[i], out_result);
        free(raw_utf8);
        if (status != NPA_7Z_OK) goto cleanup;
        if (!SzArEx_IsDir(&db, i)) {
            UInt64 fsize = SzArEx_GetFileSize(&db, i);
            if (ctx.total_bytes <= UINT64_MAX - fsize) ctx.total_bytes += fsize;
        }
    }

    if (db.NumFiles > 0 && db.FolderToFile != NULL && db.db.NumFolders > 0) {
        folders = (npa_7z_classified_folder_t *)calloc(db.db.NumFolders, sizeof(npa_7z_classified_folder_t));
        if (folders == NULL) {
            status = npa_7z_set_result(out_result, NPA_7Z_ERR_IO, ENOMEM, "out of memory for folder plans");
            goto cleanup;
        }
        for (UInt32 fo = 0; fo < db.db.NumFolders; fo++) {
            bool has_non_empty = false;
            for (UInt32 i = db.FolderToFile[fo]; i < db.FolderToFile[fo + 1]; i++) {
                if (db.FileToFolder[i] == fo && !SzArEx_IsDir(&db, i) && SzArEx_GetFileSize(&db, i) > 0) {
                    has_non_empty = true;
                    break;
                }
            }
            if (!has_non_empty) continue;
            status = npa_7z_classify_folder(&db.db, fo, &folders[fo], out_result);
            if (status != NPA_7Z_OK) goto cleanup;
            if (folders[fo].uses_aes && !ctx.has_password) {
                status = npa_7z_set_result(out_result, NPA_7Z_ERR_NO_PASSWORD, 0, "password required for encrypted 7z archive");
                goto cleanup;
            }
        }
    }

    /* Pass 2: decode each solid folder at most once BEFORE creating empty dirs/0-byte files,
     * so a wrong password on `-mhe=off` archives leaves no stray empty entries on disk. */
    if (folders != NULL) {
        for (UInt32 fo = 0; fo < db.db.NumFolders; fo++) {
            if (!folders[fo].valid) continue;
            UInt32 f_start = db.FolderToFile[fo];
            UInt32 f_end = db.FolderToFile[fo + 1];
            UInt64 folder_base = db.UnpackPositions[f_start];
            UInt64 folder_unpack = SzAr_GetFolderUnpackSize(&db.db, fo);
            size_t span_count = 0;

            for (UInt32 i = f_start; i < f_end; i++) {
                if (db.FileToFolder[i] != fo || SzArEx_IsDir(&db, i)) continue;
                UInt64 fsize = SzArEx_GetFileSize(&db, i);
                if (fsize == 0) continue;
                if (db.UnpackPositions[i] < folder_base) {
                    status = npa_7z_set_result(out_result, NPA_7Z_ERR_CORRUPT, 0, "entry unpack offset before folder start");
                    goto cleanup;
                }
                UInt64 rel_start = db.UnpackPositions[i] - folder_base;
                UInt64 rel_end = rel_start + fsize;
                if (rel_end < rel_start || rel_end > folder_unpack) {
                    status = npa_7z_set_result(out_result, NPA_7Z_ERR_CORRUPT, 0, "entry unpack range outside solid folder");
                    goto cleanup;
                }
                spans[span_count].rel_start = rel_start;
                spans[span_count].rel_end = rel_end;
                spans[span_count].rel_norm = norm_paths[i];
                spans[span_count].has_crc = SzBitWithVals_Check(&db.CRCs, i) != 0;
                spans[span_count].expected_crc = spans[span_count].has_crc ? db.CRCs.Vals[i] : 0;
                span_count++;
            }
            if (span_count == 0) continue;

            npa_7z_folder_sink_t fs;
            memset(&fs, 0, sizeof(fs));
            fs.ctx = &ctx;
            fs.spans = spans;
            fs.span_count = span_count;
            fs.fd = -1;
            fs.folder_used_aes = folders[fo].uses_aes;

            npa_7z_sink_t sink = { &fs, npa_7z_folder_sink_write };
            status = npa_7z_decode_folder_to_sink(&ctx, &db.db, fo, &folders[fo], db.dataPos, sink);
            if (status != NPA_7Z_OK) {
                npa_7z_folder_sink_abort_open(&fs);
                goto cleanup;
            }
            if (fs.fd >= 0 || fs.span_idx < fs.span_count) {
                npa_7z_folder_sink_abort_open(&fs);
                npa_7z_status_t end_st = (folders[fo].uses_aes && ctx.has_password)
                    ? NPA_7Z_ERR_WRONG_PASSWORD : NPA_7Z_ERR_CORRUPT;
                status = npa_7z_set_result(out_result, end_st, 0, "incomplete entry after solid folder decode");
                goto cleanup;
            }
        }
    }

    /* Pass 3: create directories and 0-byte files (and dest_dir for empty archives). */
    if (db.NumFiles == 0) {
        status = npa_7z_ensure_root_dir(dest_dir, &ctx.root_created, out_result);
        if (status != NPA_7Z_OK) goto cleanup;
    }
    for (UInt32 i = 0; i < db.NumFiles; i++) {
        bool is_dir = SzArEx_IsDir(&db, i) != 0;
        UInt64 fsize = is_dir ? 0 : SzArEx_GetFileSize(&db, i);
        if (!is_dir && fsize > 0) continue;
        if (npa_7z_is_canceled(callbacks)) {
            status = npa_7z_set_result(out_result, NPA_7Z_CANCELED, 0, "canceled during extraction");
            goto cleanup;
        }
        if (callbacks != NULL && callbacks->on_entry != NULL && !callbacks->on_entry(callbacks->ctx, norm_paths[i])) {
            status = npa_7z_set_result(out_result, NPA_7Z_CANCELED, 0, "canceled by on_entry");
            goto cleanup;
        }
        if (is_dir) {
            status = npa_7z_ensure_rel_dirs(dest_dir, &ctx.root_created, norm_paths[i], true, NULL, out_result);
            if (status != NPA_7Z_OK) goto cleanup;
        } else {
            char *full_path = NULL;
            status = npa_7z_ensure_rel_dirs(dest_dir, &ctx.root_created, norm_paths[i], false, &full_path, out_result);
            if (status != NPA_7Z_OK) goto cleanup;
            int fd = open(full_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
            if (fd < 0) {
                int err = errno;
                free(full_path);
                status = (err == ELOOP)
                    ? npa_7z_set_result(out_result, NPA_7Z_ERR_PATH_TRAVERSAL, 0, "refused to follow symlink on open")
                    : npa_7z_set_result(out_result, NPA_7Z_ERR_IO, err, "create empty file failed: %s", strerror(err));
                goto cleanup;
            }
            if (close(fd) != 0) {
                int err = errno;
                (void)unlink(full_path);
                free(full_path);
                status = npa_7z_set_result(out_result, NPA_7Z_ERR_IO, err, "close empty file failed: %s", strerror(err));
                goto cleanup;
            }
            if (SzBitWithVals_Check(&db.CRCs, i) && db.CRCs.Vals[i] != 0) {
                (void)unlink(full_path);
                free(full_path);
                status = npa_7z_set_result(out_result, NPA_7Z_ERR_CORRUPT, 0, "unexpected non-zero CRC32 on empty file");
                goto cleanup;
            }
            free(full_path);
        }
    }

    npa_7z_report_progress(callbacks, 1.0);
    status = NPA_7Z_OK;

cleanup:
    if (norm_paths != NULL) {
        for (UInt32 i = 0; i < db.NumFiles; i++) free(norm_paths[i]);
        free(norm_paths);
    }
    free(folders);
    free(spans);
    free(name16);
    SzArEx_Free(&db, &g_Alloc);
    free(look_buf);
    if (ctx.pass_utf16 != NULL) {
        npa_7z_secure_zero(ctx.pass_utf16, ctx.pass_utf16_len);
        free(ctx.pass_utf16);
    }
    npa_7z_secure_zero(&ctx.key_cache, sizeof(ctx.key_cache));
    return status;
}
