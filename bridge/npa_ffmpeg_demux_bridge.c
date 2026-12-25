/*
 * Demux-boundary shim for the ffmpeg-demux unit.
 *
 * The unit carries FFmpeg 9.0.2 libavformat. The app was built against 4.4.5
 * and reads AVFormatContext/AVStream/AVCodecParameters by offset, so each
 * entry point here hands the app a legacy-shaped "shadow" and translates at
 * the boundary:
 *
 *   - before a modern call, the fields the app wrote (pb, interrupt callback,
 *     error_recognition, flags, per-stream discard) are copied to the modern
 *     context;
 *   - after a call that can change the graph, a shadow AVStream[]/codecpar[]
 *     is rebuilt and the fields the app reads are copied back.
 *
 * The app's own FFmpeg (avcodec/avutil, bitstream filters) stays 4.4.5, so the
 * shadow is the single ABI the app and the legacy libraries agree on.
 *
 * av_read_frame's packets are returned as legacy-owned buffers, and a stream's
 * attached_pic is materialised the same way.
 *
 * The frozen call-site table is recorded in the manifest.
 */

#include "ffmpeg-demux-abi.h"
#include "ffmpeg-demux-enum-map.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include <libavutil/buffer.h>
#include <libavutil/display.h>
#include <libavutil/mem.h>

#define NPA_EXPORT __attribute__((visibility("default")))

/* Retired index snapshots stay alive until shadow_destroy() because
 * sub_100AECDE0 reads st+0x1D0 and st+0x1C8 without holding g_lock. */
typedef struct npa_index_buf {
    struct npa_index_buf *next;
    int alloc_cap;
    _Atomic int32_t valid_count;
    AVIndexEntry entries[];
} npa_index_buf;

NPA_ABI_ASSERT((offsetof(npa_index_buf, entries) % _Alignof(AVIndexEntry)) == 0,
               "npa_index_buf.entries misaligned");

typedef struct npa_stream_index_state {
    npa_index_buf *current;
    const AVIndexEntry *last_modern_ptr;
    int max_published_count;
    int last_count;
    int64_t first_ts;
    int64_t last_ts;
    int64_t first_pos;
    int64_t last_pos;
    int host_cleared;
} npa_stream_index_state;

typedef struct npa_shadow {
    AVFormatContext *modern;
    void *shadow;
    _Atomic(AVIOContext *) last_pb;
    unsigned nb_streams;
    void **streams;
    npa_stream_index_state *stream_idx_state;
    npa_index_buf *retired_index_bufs;
    unsigned nb_chapters;
    void **chapters;
    struct npa_shadow *next;
} npa_shadow;

#define NPA_AVIO_WRAP_SLOTS 256

typedef struct npa_avio_wrap {
    uint64_t seq; /* 0 = free; >0 with pb == NULL = in-flight allocation */
    unsigned pin_count;
    AVIOContext *pb;
    void *orig_opaque;
    int (*orig_read)(void *opaque, uint8_t *buf, int buf_size);
    int (*orig_write)(void *opaque, const uint8_t *buf, int buf_size);
    int64_t (*orig_seek)(void *opaque, int64_t offset, int whence);
} npa_avio_wrap;

static npa_shadow *g_shadows;
static npa_avio_wrap g_avio_wraps[NPA_AVIO_WRAP_SLOTS];
static uint64_t g_avio_wrap_seq;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static npa_shadow *shadow_lookup(void *shadow)
{
    npa_shadow *s;
    if (!shadow)
        return NULL;
    pthread_mutex_lock(&g_lock);
    for (s = g_shadows; s; s = s->next)
        if (s->shadow == shadow)
            break;
    pthread_mutex_unlock(&g_lock);
    return s;
}

static npa_shadow *shadow_of_stream(void *stream, unsigned *index)
{
    npa_shadow *s, *found = NULL;
    unsigned i;

    if (!stream)
        return NULL;
    pthread_mutex_lock(&g_lock);
    for (s = g_shadows; s && !found; s = s->next)
        for (i = 0; i < s->nb_streams; i++)
            if (s->streams[i] == stream) {
                found = s;
                *index = i;
                break;
            }
    pthread_mutex_unlock(&g_lock);
    return found;
}

static void shadow_register(npa_shadow *s)
{
    pthread_mutex_lock(&g_lock);
    s->next = g_shadows;
    g_shadows = s;
    pthread_mutex_unlock(&g_lock);
}

static void shadow_unregister(npa_shadow *s)
{
    npa_shadow **p;

    pthread_mutex_lock(&g_lock);
    for (p = &g_shadows; *p; p = &(*p)->next)
        if (*p == s) {
            *p = s->next;
            break;
        }
    pthread_mutex_unlock(&g_lock);
}

static void packet_buffer_free(void *opaque, uint8_t *data)
{
    if (opaque) {
        AVBufferRef *retained = (AVBufferRef *)opaque;
        av_buffer_unref(&retained);
    } else {
        av_free(data);
    }
}

/*
 * Release one legacy AVBufferRef the way the app's 4.4 av_buffer_unref does:
 * drop the ref, and when it was the last one run the buffer's free callback
 * and release the buffer. The buffer shell is freed by whoever performs the
 * last unref, so this must not run ahead of an outstanding legacy reference.
 */
static void legacy_ref_release(struct npa_legacy_avbuffer_ref **pref)
{
    struct npa_legacy_avbuffer_ref *ref = *pref;
    struct npa_legacy_avbuffer *buf;

    if (!ref)
        return;
    *pref = NULL;
    buf = ref->buffer;
    free(ref);
    if (buf && atomic_fetch_sub_explicit(&buf->refcount, 1, memory_order_acq_rel) == 1) {
        if (buf->free)
            buf->free(buf->opaque, buf->data);
        free(buf);
    }
}

static void legacy_packet_release(void *pkt)
{
    legacy_ref_release((struct npa_legacy_avbuffer_ref **)((char *)pkt + NPA_LEGACY_PACKET_BUF));
}

/*
 * FFmpeg 4.4.5 AVDictionary shell (16 bytes; modern 9.0.3 appends int
 * duplicate_keys at +0x10). Read only count and elems before freeing so a
 * legacy dictionary passed from the app never triggers a 4-byte over-read.
 */
struct npa_legacy_avdict {
    int count;
    AVDictionaryEntry *elems;
};

NPA_ABI_ASSERT(offsetof(struct npa_legacy_avdict, elems) == 0x08, "legacy AVDictionary.elems moved");
NPA_ABI_ASSERT(sizeof(struct npa_legacy_avdict) == 0x10, "legacy AVDictionary size moved");

static AVDictionary *npa_legacy_dict_take(void *legacy_ptr)
{
    struct npa_legacy_avdict *d = (struct npa_legacy_avdict *)legacy_ptr;
    AVDictionary *modern = NULL;
    int i;

    if (!d)
        return NULL;
    if (d->count < 0 || (d->count > 0 && !d->elems))
        abort();
    for (i = 0; i < d->count; i++) {
        AVDictionaryEntry *e = &d->elems[i];
        if (e->key && av_dict_set(&modern, e->key, e->value, AV_DICT_MULTIKEY) < 0)
            abort();
        free(e->key);
        free(e->value);
    }
    free(d->elems);
    free(d);
    return modern;
}

/*
 * Fill the app's 0x58 AVPacket from a modern packet, wrapping the payload in a
 * hand-built legacy AVBufferRef so the app's 4.4 av_packet_unref frees it.
 * The modern buffer is retained (zero copy); a buf-less source is copied.
 */
static int legacy_packet_from(void *dst, const AVPacket *src, int force_readonly)
{
    struct npa_legacy_avbuffer *buf = calloc(1, sizeof(*buf));
    struct npa_legacy_avbuffer_ref *ref = calloc(1, sizeof(*ref));
    uint8_t *data = src->data;
    void *opaque = NULL;
    int readonly = 0;

    if (!buf || !ref) {
        free(buf);
        free(ref);
        return -1;
    }
    if (src->buf) {
        /* Inspect writability before av_buffer_ref() bumps the refcount. */
        readonly = force_readonly || !av_buffer_is_writable(src->buf);
        opaque = av_buffer_ref(src->buf);
        if (!opaque) {
            free(buf);
            free(ref);
            return -1;
        }
    } else if (src->data && src->size > 0) {
        data = av_mallocz((size_t)src->size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!data) {
            free(buf);
            free(ref);
            return -1;
        }
        memcpy(data, src->data, (size_t)src->size);
    } else if (src->size <= 0) {
        data = NULL;
    }

    buf->data = data;
    buf->size = src->size;
    atomic_init(&buf->refcount, 1);
    buf->free = packet_buffer_free;
    buf->opaque = opaque;
    buf->flags = readonly ? AV_BUFFER_FLAG_READONLY : 0;
    ref->buffer = buf;
    ref->data = data;
    ref->size = src->size;

    npa_st_ptr(dst, NPA_LEGACY_PACKET_BUF, ref);
    npa_st_u64(dst, NPA_LEGACY_PACKET_PTS, (uint64_t)src->pts);
    npa_st_u64(dst, NPA_LEGACY_PACKET_DTS, (uint64_t)src->dts);
    npa_st_ptr(dst, NPA_LEGACY_PACKET_DATA, data);
    npa_st_u32(dst, NPA_LEGACY_PACKET_SIZE_FIELD, (uint32_t)src->size);
    npa_st_u32(dst, NPA_LEGACY_PACKET_STREAM_INDEX, (uint32_t)src->stream_index);
    npa_st_u32(dst, NPA_LEGACY_PACKET_FLAGS, (uint32_t)src->flags);
    npa_st_ptr(dst, NPA_LEGACY_PACKET_SIDE_DATA, NULL);
    npa_st_u32(dst, NPA_LEGACY_PACKET_SIDE_DATA_ELEMS, 0);
    npa_st_u64(dst, NPA_LEGACY_PACKET_DURATION, (uint64_t)src->duration);
    npa_st_u64(dst, NPA_LEGACY_PACKET_POS, (uint64_t)src->pos);
    npa_st_u64(dst, NPA_LEGACY_PACKET_CONVERGENCE_DURATION, 0);
    return 0;
}

static void shadow_retire_index_bufs_locked(npa_shadow *s, npa_stream_index_state *states, unsigned count)
{
    unsigned i;

    if (!states)
        return;
    for (i = 0; i < count; i++) {
        if (states[i].current) {
            states[i].current->next = s->retired_index_bufs;
            s->retired_index_bufs = states[i].current;
            states[i].current = NULL;
        }
    }
}

static void shadow_free_streams_array(void **streams, unsigned nb_streams,
                                      npa_stream_index_state *states)
{
    unsigned i;

    for (i = 0; i < nb_streams; i++) {
        void *codecpar;

        if (!streams || !streams[i])
            continue;
        legacy_packet_release((char *)streams[i] + NPA_LEGACY_STREAM_ATTACHED_PIC);
        codecpar = npa_ld_ptr(streams[i], NPA_LEGACY_STREAM_CODECPAR);
        if (codecpar) {
            av_free(npa_ld_ptr(codecpar, NPA_LEGACY_CODECPAR_EXTRADATA));
            free(codecpar);
        }
        free(streams[i]);
    }
    free(streams);
    free(states);
}

static void shadow_free_streams(npa_shadow *s)
{
    void **old_streams;
    unsigned old_nb;
    npa_stream_index_state *old_states;

    pthread_mutex_lock(&g_lock);
    old_streams = s->streams;
    old_nb = s->nb_streams;
    old_states = s->stream_idx_state;
    shadow_retire_index_bufs_locked(s, old_states, old_nb);
    s->streams = NULL;
    s->nb_streams = 0;
    s->stream_idx_state = NULL;
    pthread_mutex_unlock(&g_lock);

    shadow_free_streams_array(old_streams, old_nb, old_states);
}

static void shadow_free_retired_index_bufs(npa_shadow *s)
{
    npa_index_buf *buf = s->retired_index_bufs;

    s->retired_index_bufs = NULL;
    while (buf) {
        npa_index_buf *next = buf->next;
        free(buf);
        buf = next;
    }
}

static void avio_wrap_clear(npa_avio_wrap *w)
{
    w->seq = 0;
    w->pin_count = 0;
    w->pb = NULL;
    w->orig_opaque = NULL;
    w->orig_read = NULL;
    w->orig_write = NULL;
    w->orig_seek = NULL;
}

static void avio_wrap_pin(const AVIOContext *pb, int delta)
{
    unsigned i;

    if (!pb || !delta)
        return;
    pthread_mutex_lock(&g_lock);
    for (i = 0; i < NPA_AVIO_WRAP_SLOTS; i++) {
        if (g_avio_wraps[i].seq != 0 && g_avio_wraps[i].pb == pb) {
            if (delta > 0) {
                g_avio_wraps[i].pin_count++;
                g_avio_wraps[i].seq = ++g_avio_wrap_seq;
            } else if (g_avio_wraps[i].pin_count > 0) {
                g_avio_wraps[i].pin_count--;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static void shadow_free_chapters(npa_shadow *s)
{
    unsigned i;

    for (i = 0; i < s->nb_chapters; i++)
        free(s->chapters[i]);
    free(s->chapters);
    s->chapters = NULL;
    s->nb_chapters = 0;
}

static void shadow_destroy(npa_shadow *s)
{
    /* Do not clear g_avio_wraps here: the host may seek or retry open_input
     * on the same AVIOContext after a failed open_input; unregistering makes
     * the slot eligible for LRU reuse once no active shadow references pb. */
    shadow_unregister(s);
    shadow_free_streams(s);
    shadow_free_retired_index_bufs(s);
    shadow_free_chapters(s);
    free(s->shadow);
    free(s);
}

static void store_rational(void *dst, size_t offset, AVRational r)
{
    npa_st_u32(dst, offset, (uint32_t)r.num);
    npa_st_u32(dst, offset + 4, (uint32_t)r.den);
}

static void stream_update_codec_info_nb_frames(void *ls, const AVStream *ms, int idx_count)
{
    const AVCodecParameters *mp;

    if (npa_ld_u32(ls, NPA_LEGACY_STREAM_CODEC_INFO_NB_FRAMES) != 0)
        return;
    mp = ms->codecpar;
    if (idx_count > 0 || ms->nb_frames > 0 ||
        (mp && mp->codec_type == AVMEDIA_TYPE_VIDEO && mp->width > 0) ||
        (mp && mp->codec_type == AVMEDIA_TYPE_AUDIO && mp->sample_rate > 0)) {
        npa_st_u32(ls, NPA_LEGACY_STREAM_CODEC_INFO_NB_FRAMES, 1);
    }
}

static void shadow_sync_stream_indices(npa_shadow *s, int verify_contents)
{
    unsigned i;

    if (!s || !s->modern || !s->streams || !s->stream_idx_state)
        return;
    for (i = 0; i < s->nb_streams && i < s->modern->nb_streams; i++) {
        AVStream *ms = s->modern->streams[i];
        void *ls = s->streams[i];
        npa_stream_index_state *st = &s->stream_idx_state[i];
        int count;
        const AVIndexEntry *e0 = NULL;
        const AVIndexEntry *eN = NULL;
        int contiguous;
        int min_cap, new_cap;
        npa_index_buf *nbuf;
        int k;

        if (!ms || !ls)
            continue;
        count = avformat_index_get_entries_count(ms);
        if (count < 0)
            count = 0;
        stream_update_codec_info_nb_frames(ls, ms, count);
        if (st->host_cleared) {
            if (npa_ld_i32_acquire(ls, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES) != 0)
                npa_st_i32_release(ls, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, 0);
            continue;
        }
        if (count > 0) {
            e0 = avformat_index_get_entry(ms, 0);
            eN = (count == 1) ? e0 : avformat_index_get_entry(ms, count - 1);
            if (!e0 || !eN) {
                count = 0;
                e0 = NULL;
                eN = NULL;
            }
        }
        contiguous = (count <= 1) || (e0 && eN && eN == e0 + (count - 1));

        /* O(1) fast path when the index table has not changed. */
        if (count == st->last_count) {
            if (count == 0)
                continue;
            if (st->current && e0 == st->last_modern_ptr &&
                e0->timestamp == st->first_ts && eN->timestamp == st->last_ts &&
                e0->pos == st->first_pos && eN->pos == st->last_pos) {
                if (!verify_contents)
                    continue;
                if (contiguous &&
                    memcmp(st->current->entries, e0, (size_t)count * sizeof(AVIndexEntry)) == 0)
                    continue;
            }
        }

        /* In-place append is only allowed while count has never shrunk below
         * max_published_count, keeping every previously published buffer range
         * strictly immutable. FFStream.index_entries is strictly ordered by
         * timestamp, so any mid-table insert shifts index last_count - 1. */
        if (st->current && st->last_count > 0 &&
            st->last_count == st->max_published_count &&
            count > st->last_count &&
            count <= st->current->alloc_cap && contiguous &&
            e0[0].timestamp == st->first_ts && e0[0].pos == st->first_pos &&
            e0[st->last_count - 1].timestamp == st->last_ts &&
            e0[st->last_count - 1].pos == st->last_pos &&
            (!verify_contents ||
             memcmp(st->current->entries, e0,
                    (size_t)st->last_count * sizeof(AVIndexEntry)) == 0)) {
            memcpy(st->current->entries + st->last_count,
                   e0 + st->last_count,
                   (size_t)(count - st->last_count) * sizeof(AVIndexEntry));
            atomic_store_explicit(&st->current->valid_count, count, memory_order_release);
            npa_st_i32_release(ls, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, count);
            st->last_count = count;
            if (count > st->max_published_count)
                st->max_published_count = count;
            st->last_modern_ptr = e0;
            st->first_ts = e0->timestamp;
            st->last_ts = eN->timestamp;
            st->first_pos = e0->pos;
            st->last_pos = eN->pos;
            continue;
        }

        /* Throttle per-packet rebuilds after a shrink (e.g. ff_reduce_index)
         * so av_read_frame does not allocate max_published_count entries on
         * every packet; seek/rebuild (verify_contents == 1) always syncs. */
        if (!verify_contents && st->current &&
            count > st->last_count && count < st->max_published_count) {
            int step = st->max_published_count / 16;
            if (step < 64)
                step = 64;
            if (count - st->last_count < step)
                continue;
        }

        /* Reallocate with monotonic capacity so concurrent readers holding an
         * older nb_index_entries never read past the new buffer end. */
        min_cap = count > st->max_published_count ? count : st->max_published_count;
        if (min_cap == 0) {
            npa_st_ptr_release(ls, NPA_LEGACY_STREAM_INDEX_ENTRIES, NULL);
            npa_st_i32_release(ls, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, 0);
            st->last_count = 0;
            st->last_modern_ptr = NULL;
            continue;
        }
        new_cap = st->current ? st->current->alloc_cap : 64;
        while (new_cap < min_cap) {
            if (new_cap > INT32_MAX / 2) {
                new_cap = min_cap;
                break;
            }
            new_cap *= 2;
        }
        nbuf = calloc(1, sizeof(*nbuf) + (size_t)new_cap * sizeof(AVIndexEntry));
        if (!nbuf)
            abort();
        nbuf->alloc_cap = new_cap;
        atomic_init(&nbuf->valid_count, count);
        if (count > 0) {
            if (contiguous) {
                memcpy(nbuf->entries, e0, (size_t)count * sizeof(AVIndexEntry));
            } else {
                for (k = 0; k < count; k++) {
                    const AVIndexEntry *ek = avformat_index_get_entry(ms, k);
                    if (!ek)
                        abort();
                    nbuf->entries[k] = *ek;
                }
            }
        }
        if (st->current) {
            pthread_mutex_lock(&g_lock);
            st->current->next = s->retired_index_bufs;
            s->retired_index_bufs = st->current;
            pthread_mutex_unlock(&g_lock);
        }
        st->current = nbuf;
        npa_st_ptr_release(ls, NPA_LEGACY_STREAM_INDEX_ENTRIES, nbuf->entries);
        npa_st_i32_release(ls, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, count);
        st->last_count = count;
        if (count > st->max_published_count)
            st->max_published_count = count;
        st->last_modern_ptr = e0;
        if (count > 0) {
            st->first_ts = e0->timestamp;
            st->last_ts = eN->timestamp;
            st->first_pos = e0->pos;
            st->last_pos = eN->pos;
        } else {
            st->first_ts = 0;
            st->last_ts = 0;
            st->first_pos = 0;
            st->last_pos = 0;
        }
    }
}

static void shadow_rebuild_streams(npa_shadow *s)
{
    unsigned i, n;
    void **new_streams = NULL;
    npa_stream_index_state *new_states = NULL;
    void **old_streams;
    unsigned old_nb;
    npa_stream_index_state *old_states;

    n = s->modern ? s->modern->nb_streams : 0;
    if (n > 0) {
        new_streams = calloc(n, sizeof(void *));
        new_states = calloc(n, sizeof(*new_states));
        if (!new_streams || !new_states)
            abort();
    }

    for (i = 0; i < n; i++) {
        AVStream *ms = s->modern->streams[i];
        AVCodecParameters *mp;
        void *ls;
        void *lp;

        if (!ms)
            continue;
        mp = ms->codecpar;
        ls = calloc(1, NPA_LEGACY_STREAM_SIZE);
        lp = calloc(1, NPA_LEGACY_CODECPAR_SIZE);

        if (!ls || !lp)
            abort();
        new_streams[i] = ls;

        npa_st_u32(ls, NPA_LEGACY_STREAM_INDEX, (uint32_t)ms->index);
        npa_st_u32(ls, NPA_LEGACY_STREAM_ID, (uint32_t)ms->id);
        npa_st_ptr(ls, NPA_LEGACY_STREAM_CODEC, NULL);
        store_rational(ls, NPA_LEGACY_STREAM_TIME_BASE, ms->time_base);
        npa_st_u64(ls, NPA_LEGACY_STREAM_START_TIME, (uint64_t)ms->start_time);
        npa_st_u64(ls, NPA_LEGACY_STREAM_DURATION, (uint64_t)ms->duration);
        npa_st_u64(ls, NPA_LEGACY_STREAM_NB_FRAMES, (uint64_t)ms->nb_frames);
        npa_st_u32(ls, NPA_LEGACY_STREAM_DISPOSITION, (uint32_t)ms->disposition);
        npa_st_u32(ls, NPA_LEGACY_STREAM_DISCARD, (uint32_t)ms->discard);
        store_rational(ls, NPA_LEGACY_STREAM_SAMPLE_ASPECT_RATIO, ms->sample_aspect_ratio);
        /* Restore the legacy "rotate" metadata tag removed with FF_API_OLD_ROTATE_API
         * before mirroring ms->metadata into the shadow (av_dict_set may allocate it). */
        if (mp && !av_dict_get(ms->metadata, "rotate", NULL, AV_DICT_MATCH_CASE)) {
            const AVPacketSideData *sd = av_packet_side_data_get(
                mp->coded_side_data, mp->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
            if (sd && sd->data && (size_t)sd->size >= 9 * sizeof(int32_t)) {
                double rotate = -av_display_rotation_get((const int32_t *)sd->data);
                if (!isnan(rotate)) {
                    if (rotate < 0.0)
                        rotate += 360.0;
                    if (fabs(rotate) >= 1e-6 && fabs(rotate - 360.0) >= 1e-6) {
                        char rotate_buf[64];
                        snprintf(rotate_buf, sizeof(rotate_buf), "%g", rotate);
                        if (av_dict_set(&ms->metadata, "rotate", rotate_buf, 0) < 0)
                            abort();
                    }
                }
            }
        }
        npa_st_ptr(ls, NPA_LEGACY_STREAM_METADATA, ms->metadata);
        store_rational(ls, NPA_LEGACY_STREAM_AVG_FRAME_RATE, ms->avg_frame_rate);
        npa_st_ptr(ls, NPA_LEGACY_STREAM_CODECPAR, lp);
        if (ms->attached_pic.size > 0 &&
            legacy_packet_from((char *)ls + NPA_LEGACY_STREAM_ATTACHED_PIC,
                               &ms->attached_pic, 1) < 0)
            abort();

        if (!mp)
            continue;
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_CODEC_TYPE, (uint32_t)mp->codec_type);
        /*
         * libavcodec/avutil renumber AVCodecID and AVPixelFormat across major
         * versions; the app matches codec ids and pixel formats against 4.4.x
         * values, so translate before copying.
         */
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_CODEC_ID, (uint32_t)npa_codec_id_to_legacy(mp->codec_id));
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_CODEC_TAG, (uint32_t)mp->codec_tag);
        /*
         * The shadow owns its extradata copy. The app frees extradata through
         * the shadow for attachment streams (sub_100AEDD90, 0x100AEE36C), so
         * aliasing the modern buffer would make the modern close free it a
         * second time.
         */
        if (mp->extradata && mp->extradata_size > 0) {
            /*
             * 4.4.x published only the OBUs for AV1, on purpose: its
             * matroskadec.c sets `extradata_offset = 4` for AV_CODEC_ID_AV1
             * with the comment "For now, propagate only the OBUs, if any.
             * Once libavcodec is updated to handle isobmff style extradata this
             * can be removed." 9.0.2's libavcodec *was* updated, so its
             * demuxer hands out the AV1CodecConfigurationRecord instead - and
             * the app feeds these bytes straight to VideoToolbox when it builds
             * the hardware decoder's format description. Measured on device:
             * with the record the description came out 0x0 and
             * VTDecompressionSessionCreateWithOptions failed (-12910), so the
             * player fell back to software; with the OBUs the hardware decoder
             * is installed. The codec unit turns the OBUs back into a record
             * for 9.0.2's decoders (npa_av1_extradata_modern).
             */
            const uint8_t *src = mp->extradata;
            int size = mp->extradata_size;

            if (mp->codec_id == AV_CODEC_ID_AV1 && size > 4 && (src[0] & 0x80) &&
                (src[0] & 0x7F) == 1) {
                src += 4;
                size -= 4;
            }
            if (size > 0) {
                void *copy = av_mallocz((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE);
                if (!copy)
                    abort();
                memcpy(copy, src, (size_t)size);
                npa_st_ptr(lp, NPA_LEGACY_CODECPAR_EXTRADATA, copy);
                npa_st_u32(lp, NPA_LEGACY_CODECPAR_EXTRADATA_SIZE, (uint32_t)size);
            }
        }
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_FORMAT, (uint32_t)npa_pix_fmt_to_legacy(mp->format));
        npa_st_u64(lp, NPA_LEGACY_CODECPAR_BIT_RATE, (uint64_t)mp->bit_rate);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_BITS_PER_CODED_SAMPLE, (uint32_t)mp->bits_per_coded_sample);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_BITS_PER_RAW_SAMPLE, (uint32_t)mp->bits_per_raw_sample);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_PROFILE, (uint32_t)mp->profile);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_LEVEL, (uint32_t)mp->level);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_WIDTH, (uint32_t)mp->width);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_HEIGHT, (uint32_t)mp->height);
        store_rational(lp, NPA_LEGACY_CODECPAR_SAMPLE_ASPECT_RATIO, mp->sample_aspect_ratio);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_FIELD_ORDER, (uint32_t)mp->field_order);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_COLOR_RANGE, (uint32_t)mp->color_range);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_COLOR_PRIMARIES, (uint32_t)mp->color_primaries);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_COLOR_TRC, (uint32_t)mp->color_trc);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_COLOR_SPACE, (uint32_t)mp->color_space);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_CHROMA_LOCATION, (uint32_t)mp->chroma_location);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_VIDEO_DELAY, (uint32_t)mp->video_delay);
        npa_st_u64(
            lp,
            NPA_LEGACY_CODECPAR_CHANNEL_LAYOUT,
            mp->ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? (uint64_t)mp->ch_layout.u.mask : 0
        );
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_CHANNELS, (uint32_t)mp->ch_layout.nb_channels);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_SAMPLE_RATE, (uint32_t)mp->sample_rate);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_BLOCK_ALIGN, (uint32_t)mp->block_align);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_FRAME_SIZE, (uint32_t)mp->frame_size);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_INITIAL_PADDING, (uint32_t)mp->initial_padding);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_TRAILING_PADDING, (uint32_t)mp->trailing_padding);
        npa_st_u32(lp, NPA_LEGACY_CODECPAR_SEEK_PREROLL, (uint32_t)mp->seek_preroll);
    }

    pthread_mutex_lock(&g_lock);
    old_streams = s->streams;
    old_nb = s->nb_streams;
    old_states = s->stream_idx_state;
    if (old_states && new_states) {
        for (i = 0; i < old_nb && i < n; i++)
            new_states[i].host_cleared = old_states[i].host_cleared;
    }
    shadow_retire_index_bufs_locked(s, old_states, old_nb);
    s->streams = new_streams;
    s->nb_streams = n;
    s->stream_idx_state = new_states;
    pthread_mutex_unlock(&g_lock);

    shadow_free_streams_array(old_streams, old_nb, old_states);
    shadow_sync_stream_indices(s, 1);
}

/*
 * The app reads AVChapter at 4.4.x offsets, where id is an int and time_base
 * sits at 0x4; the modern id is int64_t and time_base sits at 0x8. Build a
 * legacy-shaped array rather than alias the modern one.
 */
static void shadow_rebuild_chapters(npa_shadow *s)
{
    unsigned i, n;

    shadow_free_chapters(s);
    n = s->modern ? s->modern->nb_chapters : 0;
    if (!n)
        return;
    s->chapters = calloc(n, sizeof(void *));
    if (!s->chapters)
        abort();
    s->nb_chapters = n;

    for (i = 0; i < n; i++) {
        AVChapter *src = s->modern->chapters ? s->modern->chapters[i] : NULL;
        void *dst = calloc(1, NPA_LEGACY_CHAPTER_SIZE);

        if (!src || !dst)
            abort();
        s->chapters[i] = dst;
        npa_st_u32(dst, NPA_LEGACY_CHAPTER_ID, (uint32_t)src->id);
        npa_st_u32(dst, NPA_LEGACY_CHAPTER_TIME_BASE, (uint32_t)src->time_base.num);
        npa_st_u32(dst, NPA_LEGACY_CHAPTER_TIME_BASE + 4, (uint32_t)src->time_base.den);
        npa_st_u64(dst, NPA_LEGACY_CHAPTER_START, (uint64_t)src->start);
        npa_st_u64(dst, NPA_LEGACY_CHAPTER_END, (uint64_t)src->end);
        npa_st_ptr(dst, NPA_LEGACY_CHAPTER_METADATA, src->metadata);
    }
}

static void shadow_to_modern(npa_shadow *s)
{
    AVFormatContext *m = s->modern;
    AVIOContext *pb;
    unsigned i;

    if (!m)
        return;
    pb = (AVIOContext *)npa_ld_ptr_relaxed(s->shadow, NPA_LEGACY_FMT_PB);
    m->pb = pb;
    if (pb)
        atomic_store_explicit(&s->last_pb, pb, memory_order_relaxed);
    m->interrupt_callback.callback =
        (int (*)(void *))npa_ld_ptr(s->shadow, NPA_LEGACY_FMT_INTERRUPT_CALLBACK);
    m->interrupt_callback.opaque = npa_ld_ptr(s->shadow, NPA_LEGACY_FMT_INTERRUPT_OPAQUE);
    m->error_recognition = (int)npa_ld_u32(s->shadow, NPA_LEGACY_FMT_ERROR_RECOGNITION);
    m->flags = (int)npa_ld_u32(s->shadow, NPA_LEGACY_FMT_FLAGS);

    for (i = 0; i < s->nb_streams; i++) {
        if (!s->streams[i])
            continue;
        if (i < m->nb_streams && m->streams[i])
            m->streams[i]->discard =
                (enum AVDiscard)npa_ld_u32(s->streams[i], NPA_LEGACY_STREAM_DISCARD);
        /* Detect host clearing nb_index_entries (e.g. sub_100AED374 on AVI subtitles). */
        if (s->stream_idx_state && s->stream_idx_state[i].last_count > 0 &&
            npa_ld_i32_acquire(s->streams[i], NPA_LEGACY_STREAM_NB_INDEX_ENTRIES) == 0) {
            s->stream_idx_state[i].host_cleared = 1;
            s->stream_idx_state[i].last_count = 0;
        }
    }
}

static void modern_to_shadow(npa_shadow *s)
{
    AVFormatContext *m = s->modern;

    if (!m)
        return;
    if (m->pb)
        atomic_store_explicit(&s->last_pb, m->pb, memory_order_relaxed);
    npa_st_ptr(s->shadow, NPA_LEGACY_FMT_IFORMAT, m->iformat);
    npa_st_ptr_relaxed(s->shadow, NPA_LEGACY_FMT_PB, m->pb);
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_NB_STREAMS, s->nb_streams);
    npa_st_ptr(s->shadow, NPA_LEGACY_FMT_STREAMS, s->streams);
    npa_st_u64(s->shadow, NPA_LEGACY_FMT_START_TIME, (uint64_t)m->start_time);
    npa_st_u64(s->shadow, NPA_LEGACY_FMT_DURATION, (uint64_t)m->duration);
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_MAX_DELAY, (uint32_t)m->max_delay);
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_FLAGS, (uint32_t)m->flags);
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_NB_CHAPTERS, s->nb_chapters);
    npa_st_ptr(s->shadow, NPA_LEGACY_FMT_CHAPTERS, s->chapters);
    npa_st_ptr(s->shadow, NPA_LEGACY_FMT_METADATA, m->metadata);
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_ERROR_RECOGNITION, (uint32_t)m->error_recognition);
}

static npa_shadow *shadow_create(AVFormatContext *modern)
{
    npa_shadow *s = calloc(1, sizeof(*s));

    if (!s)
        return NULL;
    s->modern = modern;
    atomic_init(&s->last_pb, modern->pb);
    s->shadow = calloc(1, NPA_LEGACY_FMT_SIZE);
    if (!s->shadow) {
        free(s);
        return NULL;
    }
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_FLAGS, (uint32_t)modern->flags);
    npa_st_u32(s->shadow, NPA_LEGACY_FMT_ERROR_RECOGNITION, (uint32_t)modern->error_recognition);
    npa_st_ptr_relaxed(s->shadow, NPA_LEGACY_FMT_PB, modern->pb);
    shadow_register(s);
    return s;
}

NPA_EXPORT AVFormatContext *npa_demux_avformat_alloc_context(void)
{
    AVFormatContext *modern = avformat_alloc_context();
    npa_shadow *s;

    if (!modern)
        return NULL;
    s = shadow_create(modern);
    if (!s) {
        avformat_free_context(modern);
        return NULL;
    }
    return (AVFormatContext *)s->shadow;
}

NPA_EXPORT int npa_demux_avformat_open_input(
    AVFormatContext **ps, const char *url, const AVInputFormat *fmt, AVDictionary **options
)
{
    npa_shadow *s = ps ? shadow_lookup(*ps) : NULL;
    AVDictionary *modern_opts = NULL;
    int ret;

    if (!s) {
        AVFormatContext *modern = avformat_alloc_context();

        if (!modern)
            return AVERROR(ENOMEM);
        s = shadow_create(modern);
        if (!s) {
            avformat_free_context(modern);
            return AVERROR(ENOMEM);
        }
    }

    if (options && *options) {
        modern_opts = npa_legacy_dict_take(*options);
        *options = NULL;
    }
    shadow_to_modern(s);
    ret = avformat_open_input(&s->modern, url, fmt, options ? &modern_opts : NULL);
    /* Write back the modern dictionary on both success and failure so the app's
     * av_dict_free() releases it cleanly without touching a 16-byte shell. */
    if (options)
        *options = modern_opts;
    if (ret < 0) {
        if (ps)
            *ps = NULL;
        shadow_destroy(s);
        return ret;
    }
    shadow_rebuild_streams(s);
    shadow_rebuild_chapters(s);
    modern_to_shadow(s);
    if (ps)
        *ps = (AVFormatContext *)s->shadow;
    return ret;
}

NPA_EXPORT int npa_demux_avformat_find_stream_info(AVFormatContext *ctx, AVDictionary **options)
{
    npa_shadow *s = shadow_lookup((void *)ctx);
    AVDictionary **modern_arr = NULL;
    unsigned orig_nb = 0, i;
    int ret;

    if (!s || !s->modern)
        return AVERROR(EINVAL);
    shadow_to_modern(s);
    if (options) {
        orig_nb = s->modern->nb_streams;
        if (orig_nb > 0) {
            modern_arr = calloc(orig_nb, sizeof(*modern_arr));
            if (!modern_arr)
                abort();
            for (i = 0; i < orig_nb; i++) {
                modern_arr[i] = npa_legacy_dict_take(options[i]);
                options[i] = NULL;
            }
        }
    }
    ret = avformat_find_stream_info(s->modern, modern_arr);
    if (modern_arr) {
        for (i = 0; i < orig_nb; i++)
            options[i] = modern_arr[i];
        free(modern_arr);
    }
    if (ret >= 0) {
        shadow_rebuild_streams(s);
        shadow_rebuild_chapters(s);
        modern_to_shadow(s);
    }
    return ret;
}

NPA_EXPORT int npa_demux_av_seek_frame(
    AVFormatContext *ctx, int stream_index, int64_t timestamp, int flags
)
{
    npa_shadow *s = shadow_lookup((void *)ctx);
    int ret;

    if (!s || !s->modern)
        return AVERROR(EINVAL);
    shadow_to_modern(s);
    ret = av_seek_frame(s->modern, stream_index, timestamp, flags);
    shadow_sync_stream_indices(s, 1);
    return ret;
}

NPA_EXPORT void npa_demux_avformat_close_input(AVFormatContext **ps)
{
    npa_shadow *s;

    if (!ps || !*ps)
        return;
    s = shadow_lookup(*ps);
    if (!s)
        return;
    if (s->modern)
        avformat_close_input(&s->modern);
    *ps = NULL;
    shadow_destroy(s);
}

NPA_EXPORT void npa_demux_avformat_free_context(AVFormatContext *ctx)
{
    npa_shadow *s = shadow_lookup((void *)ctx);

    if (!s)
        return;
    if (s->modern)
        avformat_free_context(s->modern);
    shadow_destroy(s);
}

static int npa_avio_read_wrap(void *opaque, uint8_t *buf, int buf_size)
{
    npa_avio_wrap *w = (npa_avio_wrap *)opaque;
    int ret = w->orig_read(w->orig_opaque, buf, buf_size);

    /* Match FFmpeg 4.4.5 aviobuf.c:522 (FF_API_OLD_AVIO_EOF_0): do not gate on
     * buf_size > 0 because avio_feof() on a buffer_size == 0 context calls
     * fill_buffer() -> read_packet_wrapper(s, dst, 0), which must return
     * AVERROR_EOF to keep s->eof_reached == 1 and satisfy av_assert2. */
    if (ret == 0 && !(w->pb && w->pb->max_packet_size))
        return AVERROR_EOF;
    return ret;
}

static int npa_avio_write_wrap(void *opaque, const uint8_t *buf, int buf_size)
{
    npa_avio_wrap *w = (npa_avio_wrap *)opaque;

    return w->orig_write(w->orig_opaque, buf, buf_size);
}

static int64_t npa_avio_seek_wrap(void *opaque, int64_t offset, int whence)
{
    npa_avio_wrap *w = (npa_avio_wrap *)opaque;

    return w->orig_seek(w->orig_opaque, offset, whence);
}

static int avio_wrap_is_active_locked(const AVIOContext *pb)
{
    npa_shadow *s;

    if (!pb)
        return 0;
    for (s = g_shadows; s; s = s->next) {
        if (atomic_load_explicit(&s->last_pb, memory_order_relaxed) == pb ||
            (s->shadow && npa_ld_ptr_relaxed(s->shadow, NPA_LEGACY_FMT_PB) == pb))
            return 1;
    }
    return 0;
}

NPA_EXPORT AVIOContext *npa_demux_avio_alloc_context(
    unsigned char *buffer,
    int buffer_size,
    int write_flag,
    void *opaque,
    int (*read_packet)(void *, uint8_t *, int),
    int (*write_packet)(void *, const uint8_t *, int),
    int64_t (*seek)(void *, int64_t, int)
)
{
    npa_avio_wrap *w;
    AVIOContext *pb;
    int slot = -1;
    unsigned i;

    if (write_flag != 0 || !read_packet)
        return avio_alloc_context(buffer, buffer_size, write_flag, opaque,
                                  read_packet, write_packet, seek);

    pthread_mutex_lock(&g_lock);
    for (i = 0; i < NPA_AVIO_WRAP_SLOTS; i++) {
        if (g_avio_wraps[i].seq == 0) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        uint64_t oldest = UINT64_MAX;
        for (i = 0; i < NPA_AVIO_WRAP_SLOTS; i++) {
            if (g_avio_wraps[i].pb != NULL &&
                g_avio_wraps[i].pin_count == 0 &&
                !avio_wrap_is_active_locked(g_avio_wraps[i].pb) &&
                g_avio_wraps[i].seq < oldest) {
                oldest = g_avio_wraps[i].seq;
                slot = (int)i;
            }
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_lock);
        abort();
    }
    w = &g_avio_wraps[slot];
    w->seq = ++g_avio_wrap_seq;
    w->pb = NULL;
    w->orig_opaque = opaque;
    w->orig_read = read_packet;
    w->orig_write = write_packet;
    w->orig_seek = seek;
    pthread_mutex_unlock(&g_lock);

    pb = avio_alloc_context(
        buffer,
        buffer_size,
        write_flag,
        w,
        npa_avio_read_wrap,
        write_packet ? npa_avio_write_wrap : NULL,
        seek ? npa_avio_seek_wrap : NULL
    );

    pthread_mutex_lock(&g_lock);
    if (!pb) {
        avio_wrap_clear(w);
    } else {
        for (i = 0; i < NPA_AVIO_WRAP_SLOTS; i++) {
            if ((int)i != slot && g_avio_wraps[i].seq != 0 &&
                g_avio_wraps[i].pb == pb)
                avio_wrap_clear(&g_avio_wraps[i]);
        }
        w->pb = pb;
    }
    pthread_mutex_unlock(&g_lock);
    return pb;
}

NPA_EXPORT int64_t npa_demux_avio_size(AVIOContext *s)
{
    int64_t ret;

    avio_wrap_pin(s, 1);
    ret = avio_size(s);
    avio_wrap_pin(s, -1);
    return ret;
}

/* Matches FFmpeg 9.0.3 ff_index_search_timestamp (libavformat/seek.c:131-172). */
static int npa_index_search_snapshot(const AVIndexEntry *entries, int nb_entries,
                                     int64_t wanted_timestamp, int flags)
{
    int a, b, m;
    int64_t timestamp;

    a = -1;
    b = nb_entries;

    /* Optimize appending index entries at the end. */
    if (b && entries[b - 1].timestamp < wanted_timestamp)
        a = b - 1;

    while (b - a > 1) {
        m = (a + b) >> 1;

        /* Search for the next non-discarded packet. */
        while ((entries[m].flags & AVINDEX_DISCARD_FRAME) && m < b && m < nb_entries - 1) {
            m++;
            if (m == b && entries[m].timestamp >= wanted_timestamp) {
                m = b - 1;
                break;
            }
        }

        timestamp = entries[m].timestamp;
        if (timestamp >= wanted_timestamp)
            b = m;
        if (timestamp <= wanted_timestamp)
            a = m;
    }
    m = (flags & AVSEEK_FLAG_BACKWARD) ? a : b;

    if (!(flags & AVSEEK_FLAG_ANY))
        while (m >= 0 && m < nb_entries &&
               !(entries[m].flags & AVINDEX_KEYFRAME))
            m += (flags & AVSEEK_FLAG_BACKWARD) ? -1 : 1;

    if (m == nb_entries)
        return -1;
    return m;
}

NPA_EXPORT int npa_demux_av_index_search_timestamp(AVStream *st, int64_t timestamp, int flags)
{
    unsigned index = 0;
    int nb, valid;
    const AVIndexEntry *entries;
    const npa_index_buf *buf;

    if (!shadow_of_stream((void *)st, &index))
        return -1;
    nb = npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES);
    entries = (const AVIndexEntry *)npa_ld_ptr_acquire(st, NPA_LEGACY_STREAM_INDEX_ENTRIES);
    if (nb <= 0 || !entries)
        return -1;
    buf = (const npa_index_buf *)((const char *)entries - offsetof(npa_index_buf, entries));
    valid = atomic_load_explicit(&buf->valid_count, memory_order_acquire);
    if (nb > valid)
        nb = valid;
    if (nb <= 0)
        return -1;
    return npa_index_search_snapshot(entries, nb, timestamp, flags);
}

NPA_EXPORT int npa_demux_av_read_frame(AVFormatContext *ctx, AVPacket *pkt)
{
    npa_shadow *s = shadow_lookup((void *)ctx);
    AVPacket *tmp;
    int ret;

    if (!s || !s->modern)
        return AVERROR(EINVAL);
    shadow_to_modern(s);
    tmp = av_packet_alloc();
    if (!tmp)
        return AVERROR(ENOMEM);
    ret = av_read_frame(s->modern, tmp);
    shadow_sync_stream_indices(s, 0);
    if (ret >= 0 && legacy_packet_from((void *)pkt, tmp, 0) < 0)
        ret = AVERROR(ENOMEM);
    av_packet_unref(tmp);
    av_packet_free(&tmp);
    return ret;
}

/*
 * The external-subtitle loader (media::FFmpegSubtitle) reaches five entry
 * points the playback demuxer does not. It mounts its own buffered
 * AVIOContext (4096 bytes plus its own read/seek callbacks) and probes or
 * forces the input format, but the AVIOContext and AVInputFormat it stores and
 * hands back are objects this unit created and they never leave the class, so
 * those four are plain forwards. The seek is the exception: it takes the
 * shadow context the app holds, so it needs the same translation as
 * npa_demux_av_seek_frame.
 */

NPA_EXPORT const AVInputFormat *npa_demux_av_find_input_format(const char *short_name)
{
    return av_find_input_format(short_name);
}

NPA_EXPORT int npa_demux_av_probe_input_buffer(
    AVIOContext *pb,
    const AVInputFormat **fmt,
    const char *url,
    void *logctx,
    unsigned int offset,
    unsigned int max_probe_size
)
{
    int ret;

    avio_wrap_pin(pb, 1);
    ret = av_probe_input_buffer(pb, fmt, url, logctx, offset, max_probe_size);
    avio_wrap_pin(pb, -1);
    return ret;
}

NPA_EXPORT int npa_demux_avio_read(AVIOContext *s, unsigned char *buf, int size)
{
    int ret;

    avio_wrap_pin(s, 1);
    ret = avio_read(s, buf, size);
    avio_wrap_pin(s, -1);
    return ret;
}

NPA_EXPORT int64_t npa_demux_avio_seek(AVIOContext *s, int64_t offset, int whence)
{
    int64_t ret;

    avio_wrap_pin(s, 1);
    ret = avio_seek(s, offset, whence);
    avio_wrap_pin(s, -1);
    return ret;
}

NPA_EXPORT int npa_demux_avformat_seek_file(
    AVFormatContext *s, int stream_index, int64_t min_ts, int64_t ts, int64_t max_ts, int flags
)
{
    npa_shadow *shadow = shadow_lookup((void *)s);
    int ret;

    if (!shadow || !shadow->modern)
        return AVERROR(EINVAL);
    shadow_to_modern(shadow);
    ret = avformat_seek_file(shadow->modern, stream_index, min_ts, ts, max_ts, flags);
    shadow_sync_stream_indices(shadow, 1);
    return ret;
}
