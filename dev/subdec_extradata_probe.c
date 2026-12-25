/* Real bridge/FFmpeg lifetime probe; included only in the test dylib. */
#include "npa_ffmpeg_modern_bridge.c"
#include <stdio.h>
#include <malloc/malloc.h>

static int check_context(AVCodecContext *shadow, const char *step)
{
    npa_ctx_shadow *entry = npa_ctx_find(shadow);
    const void *extra = NPA_LD(shadow, NPA_LEGACY_CTX_EXTRADATA, void *);
    if (extra != entry->modern->extradata) {
        fprintf(stderr, "%s: shadow extradata no longer aliases its owner\n", step);
        return 1;
    }
    if (entry->modern->extradata_size != 279988 ||
        ((const unsigned char *)extra)[0] != 0x5a ||
        ((const unsigned char *)extra)[279987] != 0x5a) {
        fprintf(stderr, "%s: extradata contents were lost\n", step);
        return 1;
    }
    return 0;
}


/* Check allocation capacity before reading padding; the old copies are too small. */
static int check_padding(const unsigned char *data, int size)
{
    if (!data || malloc_size(data) < (size_t)size + AV_INPUT_BUFFER_PADDING_SIZE) {
        fprintf(stderr, "buffer lacks capacity for FFmpeg padding\n");
        return 1;
    }
    for (int i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; i++) {
        if (data[size + i]) {
            fprintf(stderr, "FFmpeg padding is not zero\n");
            return 1;
        }
    }
    return 0;
}

static int probe_padding(int mode)
{
    unsigned char source[65];
    const unsigned char *copy = NULL;
    int size = sizeof(source), result;
    AVCodecContext *ctx = avcodec_alloc_context3(NULL);
    AVCodecParameters *par = avcodec_parameters_alloc();
    unsigned char shadow[NPA_LEGACY_PARAMS_SIZE] = {0};
    unsigned char packet[NPA_LEGACY_PACKET_SIZE] = {0};
    npa_shadow *format = NULL;
    AVPacket modern_packet = {0};

    memset(source, 0x5a, sizeof(source));
    if (mode == 5) {
        npa_ctx_set_extradata(ctx, source, size);
        copy = ctx->extradata;
    } else if (mode == 6) {
        NPA_ST(shadow, NPA_LEGACY_PARAMS_EXTRADATA, void *, source);
        NPA_ST(shadow, NPA_LEGACY_PARAMS_EXTRADATA_SIZE, int, size);
        npa_params_in(par, shadow);
        copy = par->extradata;
    } else if (mode == 7 || mode == 8) {
        if (mode == 7)
            source[0] = 0x81; /* Existing AV1 record. */
        copy = npa_av1_extradata_modern(source, sizeof(source), 0, 0,
                                       AV_PIX_FMT_YUV420P, &size);
        if (size != (int)sizeof(source) + (mode == 8 ? 4 : 0))
            abort();
    } else if (mode == 9) {
        AVFormatContext *modern = avformat_alloc_context();
        AVStream *stream = avformat_new_stream(modern, NULL);
        stream->codecpar->extradata = av_mallocz(sizeof(source) + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(stream->codecpar->extradata, source, sizeof(source));
        stream->codecpar->extradata_size = sizeof(source);
        format = shadow_create(modern);
        shadow_rebuild_streams(format);
        void *params = npa_ld_ptr(format->streams[0], NPA_LEGACY_STREAM_CODECPAR);
        copy = npa_ld_ptr(params, NPA_LEGACY_CODECPAR_EXTRADATA);
        if (npa_ld_u32(params, NPA_LEGACY_CODECPAR_EXTRADATA_SIZE) != sizeof(source))
            abort();
    } else if (mode == 10) {
        modern_packet.data = source;
        modern_packet.size = sizeof(source);
        if (legacy_packet_from(packet, &modern_packet, 0) < 0)
            abort();
        copy = npa_ld_ptr(packet, NPA_LEGACY_PACKET_DATA);
        if (npa_ld_u32(packet, NPA_LEGACY_PACKET_SIZE_FIELD) != sizeof(source))
            abort();
    } else {
        abort();
    }
    result = check_padding(copy, size);
    if (memcmp(copy + (mode == 8 ? 4 : 0), source, sizeof(source))) {
        fprintf(stderr, "copied payload changed\n");
        result = 1;
    }
    if (mode == 7 || mode == 8) {
        int legacy_size;
        const void *legacy = npa_av1_extradata_legacy(copy, size, &legacy_size);
        if (legacy != copy + 4 || legacy_size != size - 4)
            abort();
        av_free((void *)copy);
    }
    if (format) {
        avformat_free_context(format->modern);
        shadow_destroy(format);
    }
    if (mode == 10)
        legacy_packet_release(packet);
    avcodec_free_context(&ctx);
    avcodec_parameters_free(&par);
    return result;
}

static int probe_empty_subtitle(int mode)
{
    const AVCodec *codec = npa_shadow_avcodec_find_decoder(0x17006);
    AVCodecContext *ctx = npa_shadow_avcodec_alloc_context3(codec);
    unsigned char presentation[] = {
        0x16, 0, 11, 0x07, 0x80, 0x04, 0x38, 0, 0, 0, 0, 0, 0, 0,
        0x80, 0, 0
    };
    unsigned char invalid[] = {0xff, 0, 0};
    unsigned char packet[NPA_LEGACY_PACKET_SIZE] = {0};
    struct npa_legacy_subtitle sub;
    int result = 0;

    if (!ctx || npa_shadow_avcodec_open2(ctx, codec, NULL) < 0)
        abort();
    npa_ctx_find(ctx)->modern->err_recognition = AV_EF_EXPLODE;
    NPA_ST(packet, NPA_LEGACY_PKT_DATA, void *,
           mode == 12 ? (void *)invalid : (void *)presentation);
    NPA_ST(packet, NPA_LEGACY_PKT_SIZE, int,
           mode == 12 ? (int)sizeof(invalid) : (mode == 11 ? 14 : 17));
    for (int i = 0; i < 3; i++) {
        int got = -1;
        memset(&sub, 0xa5, sizeof(sub));
        int ret = npa_subdec_avcodec_decode_subtitle2(ctx, (AVSubtitle *)&sub,
                                                     &got, (AVPacket *)packet);
        if ((mode == 12 ? ret != AVERROR_INVALIDDATA : ret != (mode == 11 ? 14 : 17)) ||
            got != (mode == 13 ? 1 : 0)) {
            fprintf(stderr, "empty subtitle: return code or got changed\n");
            result = 1;
        }
        int empty = sub.num_rects == 0 && sub.rects == NULL;
        /* Exercise the app's unconditional release even when got == 0. */
        npa_subdec_avsubtitle_free((AVSubtitle *)&sub);
        if (!empty || npa_sub_find((AVSubtitle *)&sub) || sub.num_rects || sub.rects) {
            fprintf(stderr, "empty subtitle: output or registry was not cleared\n");
            result = 1;
        }
    }
    npa_shadow_avcodec_free_context(&ctx);
    return result;
}

static int probe_codec_id_mapping(int mode)
{
    if (mode == 14) {
        AVCodecContext *ctx = npa_codec_avcodec_alloc_context3(NULL);
        AVCodecParameters *par = npa_codec_avcodec_parameters_alloc();
        unsigned char legacy_par[NPA_LEGACY_PARAMS_SIZE] = {0};
        npa_ctx_shadow *ctx_entry = npa_ctx_find(ctx);
        npa_params_shadow *par_entry = npa_params_find(par);

        if (!ctx || !par || !ctx_entry || !par_entry)
            abort();
        if (npa_codec_id_to_legacy(AV_CODEC_ID_NONE) != AV_CODEC_ID_NONE ||
            npa_codec_id_to_modern(AV_CODEC_ID_NONE) != AV_CODEC_ID_NONE) {
            fprintf(stderr, "AV_CODEC_ID_NONE mapping was polluted\n");
            goto fail14;
        }
        if (npa_codec_avcodec_find_decoder(AV_CODEC_ID_NONE) != NULL ||
            npa_subdec_avcodec_find_decoder(AV_CODEC_ID_NONE) != NULL) {
            fprintf(stderr, "find_decoder(AV_CODEC_ID_NONE) returned a decoder\n");
            goto fail14;
        }
        if (npa_codec_avcodec_parameters_from_context(par, ctx) < 0 ||
            npa_codec_avcodec_parameters_to_context(ctx, par) < 0 ||
            npa_codec_avcodec_parameters_to_context(ctx, (AVCodecParameters *)legacy_par) < 0) {
            fprintf(stderr, "AV_CODEC_ID_NONE parameter round-trip failed\n");
            goto fail14;
        }
        if (NPA_LD(ctx, NPA_LEGACY_CTX_CODEC_ID, unsigned) != 0 ||
            ctx_entry->modern->codec_id != AV_CODEC_ID_NONE ||
            NPA_LD(par, NPA_LEGACY_PARAMS_CODEC_ID, unsigned) != 0 ||
            par_entry->modern->codec_id != AV_CODEC_ID_NONE) {
            fprintf(stderr, "AV_CODEC_ID_NONE changed across shadow round-trip\n");
            goto fail14;
        }
        npa_codec_avcodec_parameters_free(&par);
        npa_codec_avcodec_free_context(&ctx);
        return 0;
fail14:
        npa_codec_avcodec_parameters_free(&par);
        npa_codec_avcodec_free_context(&ctx);
        return 1;
    }
    if (mode == 15) {
        static const struct {
            enum AVCodecID id;
            enum AVMediaType type;
        } cases[] = {
            { AV_CODEC_ID_RV60, AVMEDIA_TYPE_VIDEO },
            { AV_CODEC_ID_QOI, AVMEDIA_TYPE_VIDEO },
            { AV_CODEC_ID_QOA, AVMEDIA_TYPE_AUDIO },
            { AV_CODEC_ID_BONK, AVMEDIA_TYPE_AUDIO },
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            AVFormatContext *modern = avformat_alloc_context();
            AVStream *stream = avformat_new_stream(modern, NULL);
            npa_shadow *format;
            void *lp;
            unsigned expected = (unsigned)(NPA_SYNTHETIC_CODEC_ID_TAG | cases[i].id);
            unsigned legacy_id;
            const AVCodec *codec;
            AVCodecContext *ctx = NULL, *from_demux = NULL, *from_shim = NULL;
            AVCodecParameters *par = NULL;
            int failed = 0;

            if (!modern || !stream)
                abort();
            stream->codecpar->codec_type = cases[i].type;
            stream->codecpar->codec_id = cases[i].id;
            format = shadow_create(modern);
            shadow_rebuild_streams(format);
            lp = npa_ld_ptr(format->streams[0], NPA_LEGACY_STREAM_CODECPAR);
            legacy_id = npa_ld_u32(lp, NPA_LEGACY_CODECPAR_CODEC_ID);
            if (!legacy_id || (int)legacy_id <= 0 || legacy_id != expected) {
                fprintf(stderr, "post-4.4 codec %d got legacy id 0x%x\n",
                        cases[i].id, legacy_id);
                failed = 1;
            }
            codec = npa_codec_avcodec_find_decoder((enum AVCodecID)legacy_id);
            if (!codec || codec->id != cases[i].id) {
                fprintf(stderr, "find_decoder(0x%x) did not resolve codec %d\n",
                        legacy_id, cases[i].id);
                failed = 1;
            }
            if (!failed) {
                ctx = npa_codec_avcodec_alloc_context3(codec);
                from_demux = npa_codec_avcodec_alloc_context3(NULL);
                from_shim = npa_codec_avcodec_alloc_context3(NULL);
                par = npa_codec_avcodec_parameters_alloc();
                if (!ctx || !from_demux || !from_shim || !par)
                    abort();
                if (NPA_LD(ctx, NPA_LEGACY_CTX_CODEC_ID, unsigned) != expected ||
                    npa_ctx_find(ctx)->modern->codec_id != cases[i].id) {
                    fprintf(stderr, "alloc_context3 lost synthetic codec id %d\n", cases[i].id);
                    failed = 1;
                }
                if (npa_codec_avcodec_parameters_to_context(from_demux, lp) < 0 ||
                    NPA_LD(from_demux, NPA_LEGACY_CTX_CODEC_ID, unsigned) != expected ||
                    npa_ctx_find(from_demux)->modern->codec_id != cases[i].id) {
                    fprintf(stderr, "demux codecpar -> context lost codec id %d\n", cases[i].id);
                    failed = 1;
                }
                if (npa_codec_avcodec_parameters_from_context(par, ctx) < 0 ||
                    NPA_LD(par, NPA_LEGACY_PARAMS_CODEC_ID, unsigned) != expected ||
                    npa_params_find(par)->modern->codec_id != cases[i].id ||
                    npa_codec_avcodec_parameters_to_context(from_shim, par) < 0 ||
                    NPA_LD(from_shim, NPA_LEGACY_CTX_CODEC_ID, unsigned) != expected ||
                    npa_ctx_find(from_shim)->modern->codec_id != cases[i].id) {
                    fprintf(stderr, "shim params round-trip lost codec id %d\n", cases[i].id);
                    failed = 1;
                }
            }
            npa_codec_avcodec_parameters_free(&par);
            npa_codec_avcodec_free_context(&from_shim);
            npa_codec_avcodec_free_context(&from_demux);
            npa_codec_avcodec_free_context(&ctx);
            avformat_free_context(format->modern);
            shadow_destroy(format);
            if (failed)
                return 1;
        }
        return 0;
    }
    if (mode == 16) {
        for (size_t i = 0; i < sizeof(npa_codec_id_map) / sizeof(npa_codec_id_map[0]); i++) {
            int modern = npa_codec_id_map[i].modern;
            int legacy = npa_codec_id_map[i].legacy;
            if (legacy <= 0 ||
                npa_codec_id_to_legacy(modern) != legacy ||
                npa_codec_id_to_modern(legacy) != modern ||
                npa_codec_id_to_modern(npa_codec_id_to_legacy(modern)) != modern) {
                fprintf(stderr, "codec id map entry (%d -> %d) is not invertible\n",
                        modern, legacy);
                return 1;
            }
            if (((unsigned)legacy & NPA_SYNTHETIC_CODEC_ID_TAG) &&
                legacy != (NPA_SYNTHETIC_CODEC_ID_TAG | modern)) {
                fprintf(stderr, "synthetic codec id entry (%d -> 0x%x) is malformed\n",
                        modern, (unsigned)legacy);
                return 1;
            }
        }
        if (npa_codec_id_to_modern(156) != AV_CODEC_ID_NONE ||
            npa_codec_id_to_modern(NPA_SYNTHETIC_CODEC_ID_TAG) != AV_CODEC_ID_NONE ||
            npa_codec_id_to_modern(NPA_SYNTHETIC_CODEC_ID_TAG | 999999) != AV_CODEC_ID_NONE ||
            npa_codec_id_to_legacy(NPA_SYNTHETIC_CODEC_ID_TAG | 999999) != AV_CODEC_ID_NONE ||
            npa_codec_id_to_legacy(-1) != -1 ||
            npa_codec_id_to_modern(-1) != -1 ||
            npa_codec_id_to_legacy(AV_CODEC_ID_XWD) != 157 ||
            npa_codec_id_to_modern(157) != AV_CODEC_ID_XWD ||
            npa_codec_id_to_legacy(AV_CODEC_ID_VVC) != 196 ||
            npa_codec_id_to_modern(196) != AV_CODEC_ID_VVC ||
            npa_pix_fmt_to_legacy(195) != -1) {
            fprintf(stderr, "codec/pixfmt boundary invariant failed\n");
            return 1;
        }
        return 0;
    }
    abort();
}

struct mem_avio_state {
    const unsigned char *data;
    size_t size;
    size_t pos;
    int eof_hits;
    int seek_calls;
    void *expected_opaque;
    int seek_opaque_ok;
};

static int mem_read_zero_eof(void *opaque, uint8_t *buf, int buf_size)
{
    struct mem_avio_state *st = (struct mem_avio_state *)opaque;
    size_t avail;

    if (st->pos >= st->size) {
        st->eof_hits++;
        return 0; /* Legacy FFmpeg 4.4.5 EOF convention. */
    }
    avail = st->size - st->pos;
    if (avail > (size_t)buf_size)
        avail = (size_t)buf_size;
    memcpy(buf, st->data + st->pos, avail);
    st->pos += avail;
    return (int)avail;
}

static int64_t mem_seek_check_opaque(void *opaque, int64_t offset, int whence)
{
    struct mem_avio_state *st = (struct mem_avio_state *)opaque;
    int64_t target;

    st->seek_calls++;
    if (opaque != st->expected_opaque)
        return AVERROR(EINVAL);
    st->seek_opaque_ok = 1;
    if (whence == AVSEEK_SIZE)
        return (int64_t)st->size;
    if (whence == SEEK_SET)
        target = offset;
    else if (whence == SEEK_CUR)
        target = (int64_t)st->pos + offset;
    else if (whence == SEEK_END)
        target = (int64_t)st->size + offset;
    else
        return AVERROR(EINVAL);
    if (target < 0 || (size_t)target > st->size)
        return AVERROR(EINVAL);
    st->pos = (size_t)target;
    return target;
}

static int wrap_slot_in_use_for_pb(const AVIOContext *pb)
{
    int found = 0;

    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < NPA_AVIO_WRAP_SLOTS; i++) {
        if (g_avio_wraps[i].seq != 0 && g_avio_wraps[i].pb == pb) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

static int probe_time_index(void)
{
    AVFormatContext *modern = avformat_alloc_context();
    AVStream *video = avformat_new_stream(modern, NULL);
    AVStream *small = avformat_new_stream(modern, NULL);
    AVStream *sub = avformat_new_stream(modern, NULL);
    npa_shadow *format;
    AVStream *st;
    const AVIndexEntry *entries, *orig_entries;
    npa_index_buf *buf_node;
    int nb, idx_back, idx_fwd;
    int result = 0;

    if (!modern || !video || !small || !sub)
        abort();
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->width = 1280;
    video->time_base = (AVRational){1, 1000};
    small->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    small->codecpar->width = 1280;
    small->time_base = (AVRational){1, 1000};
    sub->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
    sub->time_base = (AVRational){1, 1000};

    av_add_index_entry(video, 100, 0, 10, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(video, 200, 1000, 10, 0, 0);
    av_add_index_entry(video, 300, 2000, 10, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(video, 400, 3000, 10, 0, 0);
    av_add_index_entry(small, 10, 0, 5, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(small, 20, 500, 5, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(sub, 50, 0, 5, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(sub, 60, 1000, 5, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(sub, 70, 2000, 5, 0, AVINDEX_KEYFRAME);

    format = shadow_create(modern);
    if (!format)
        abort();
    shadow_rebuild_streams(format);
    st = (AVStream *)format->streams[0];

    /* (a) sub_100AECDE0 exact read order + codec_info_nb_frames (+0x108). */
    if (npa_ld_u32(st, NPA_LEGACY_STREAM_CODEC_INFO_NB_FRAMES) == 0) {
        fprintf(stderr, "time-index: codec_info_nb_frames (+0x108) stayed 0\n");
        result = 1;
        goto out;
    }
    nb = npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES);
    idx_back = npa_demux_av_index_search_timestamp(st, 1500, AVSEEK_FLAG_BACKWARD);
    entries = (const AVIndexEntry *)npa_ld_ptr_acquire(st, NPA_LEGACY_STREAM_INDEX_ENTRIES);
    if (nb != 4 || idx_back != 0 || !entries || entries[idx_back].timestamp != 0) {
        fprintf(stderr, "time-index: backward keyframe search failed (nb=%d idx=%d)\n",
                nb, idx_back);
        result = 1;
        goto out;
    }
    idx_fwd = npa_demux_av_index_search_timestamp(st, 1500, 0);
    if (idx_fwd != 2 || idx_fwd + 1 >= nb || entries[idx_fwd].timestamp != 2000) {
        fprintf(stderr, "time-index: forward keyframe search failed (nb=%d idx=%d)\n",
                nb, idx_fwd);
        result = 1;
        goto out;
    }

    /* Dynamic in-place append stays on the same snapshot buffer. */
    orig_entries = entries;
    av_add_index_entry(video, 500, 4000, 10, 0, AVINDEX_KEYFRAME);
    av_add_index_entry(video, 600, 5000, 10, 0, 0);
    shadow_sync_stream_indices(format, 0);
    entries = (const AVIndexEntry *)npa_ld_ptr_acquire(st, NPA_LEGACY_STREAM_INDEX_ENTRIES);
    nb = npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES);
    if (entries != orig_entries || format->retired_index_bufs != NULL || nb != 6 ||
        npa_demux_av_index_search_timestamp(st, 4500, AVSEEK_FLAG_BACKWARD) != 4) {
        fprintf(stderr, "time-index: in-place append path failed (nb=%d)\n", nb);
        result = 1;
        goto out;
    }

    /* Growing past initial capacity (64) reallocates and retires old buffer. */
    for (int i = 6; i < 70; i++)
        av_add_index_entry(video, (i + 1) * 100, (int64_t)i * 1000, 10, 0,
                           (i % 2 == 0) ? AVINDEX_KEYFRAME : 0);
    shadow_sync_stream_indices(format, 0);
    nb = npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES);
    if (nb != 70 || !format->retired_index_bufs ||
        format->stream_idx_state[0].current->alloc_cap < 70) {
        fprintf(stderr, "time-index: geometric growth failed (nb=%d)\n", nb);
        result = 1;
        goto out;
    }

    /* (b) Shrinking index keeps alloc_cap >= historical max (70) and zero-fills tail. */
    modern->streams[0] = small;
    shadow_sync_stream_indices(format, 1);
    modern->streams[0] = video;
    nb = npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES);
    entries = (const AVIndexEntry *)npa_ld_ptr_acquire(st, NPA_LEGACY_STREAM_INDEX_ENTRIES);
    buf_node = format->stream_idx_state[0].current;
    if (nb != 2 || !entries || !buf_node ||
        buf_node->alloc_cap < 70 ||
        malloc_size(buf_node) < sizeof(*buf_node) + 70 * sizeof(AVIndexEntry)) {
        fprintf(stderr, "time-index: shrink violated monotonic capacity (nb=%d cap=%d)\n",
                nb, buf_node ? buf_node->alloc_cap : -1);
        result = 1;
        goto out;
    }
    for (int i = 2; i < 70; i++) {
        if (entries[i].pos != 0 || entries[i].timestamp != 0 ||
            entries[i].flags != 0 || entries[i].min_distance != 0) {
            fprintf(stderr, "time-index: shrunk tail entry %d was not zeroed\n", i);
            result = 1;
            goto out;
        }
    }

    /* (b.i) Stale reader nb=70 paired with shrunk bufB (valid_count=2) clamps
     * search to [0..1] instead of binary-searching zero-filled tail entries. */
    npa_st_i32_release(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, 70);
    idx_back = npa_demux_av_index_search_timestamp(st, 250, AVSEEK_FLAG_BACKWARD);
    idx_fwd = npa_demux_av_index_search_timestamp(st, 250, 0);
    npa_st_i32_release(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, 2);
    if (idx_back != 0 || idx_fwd != 1) {
        fprintf(stderr, "time-index: valid_count clamp failed (back=%d fwd=%d)\n",
                idx_back, idx_fwd);
        result = 1;
        goto out;
    }

    /* (b.ii) After shrink, verify_contents=0 throttles small append (no in-place
     * overwrite of bufB->entries[2]), while verify_contents=1 allocates bufC. */
    av_add_index_entry(small, 30, 1000, 5, 0, AVINDEX_KEYFRAME);
    modern->streams[0] = small;
    shadow_sync_stream_indices(format, 0);
    if (format->stream_idx_state[0].current != buf_node ||
        npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES) != 2 ||
        atomic_load_explicit(&buf_node->valid_count, memory_order_acquire) != 2 ||
        buf_node->entries[2].pos != 0 || buf_node->entries[2].timestamp != 0) {
        fprintf(stderr, "time-index: post-shrink throttled append mutated bufB\n");
        modern->streams[0] = video;
        result = 1;
        goto out;
    }
    shadow_sync_stream_indices(format, 1);
    modern->streams[0] = video;
    if (format->stream_idx_state[0].current == buf_node ||
        npa_ld_i32_acquire(st, NPA_LEGACY_STREAM_NB_INDEX_ENTRIES) != 3 ||
        buf_node->entries[2].pos != 0 || buf_node->entries[2].timestamp != 0 ||
        format->stream_idx_state[0].current->entries[2].timestamp != 1000) {
        fprintf(stderr, "time-index: post-shrink rebuild did not preserve retired bufB\n");
        result = 1;
        goto out;
    }

    /* (c) Host clearing subtitle nb_index_entries persists across stream rebuild. */
    if (npa_ld_i32_acquire(format->streams[2], NPA_LEGACY_STREAM_NB_INDEX_ENTRIES) != 3) {
        fprintf(stderr, "time-index: subtitle stream did not mirror initial 3 entries\n");
        result = 1;
        goto out;
    }
    npa_st_i32_release(format->streams[2], NPA_LEGACY_STREAM_NB_INDEX_ENTRIES, 0);
    shadow_to_modern(format);
    shadow_rebuild_streams(format);
    if (npa_ld_i32_acquire(format->streams[2], NPA_LEGACY_STREAM_NB_INDEX_ENTRIES) != 0 ||
        npa_demux_av_index_search_timestamp((AVStream *)format->streams[2], 1000, 0) != -1) {
        fprintf(stderr, "time-index: host-cleared subtitle stream was repopulated\n");
        result = 1;
        goto out;
    }

out:
    avformat_free_context(format->modern);
    shadow_destroy(format);
    return result;
}

static int probe_avio_eof(void)
{
    static const unsigned char raw[] = "ABCDEFGH";
    static const unsigned char srt[] =
        "1\n00:00:00,000 --> 00:00:01,000\nhello\n\n";
    struct mem_avio_state mem = {raw, sizeof(raw) - 1, 0, 0, 0, &mem, 0};
    struct mem_avio_state srt_mem = {srt, sizeof(srt) - 1, 0, 0, 0, &srt_mem, 0};
    unsigned char buf[16];
    AVIOContext *pb;
    AVFormatContext *ctx = NULL;
    const AVInputFormat *fmt = NULL;
    unsigned char *avio_buf;
    unsigned char pkt[NPA_LEGACY_PACKET_SIZE] = {0};
    int n, packets = 0, ret;

    /* (a) buffer_size = 0 EOF=0, seek opaque passthrough, and 300-orphan LRU pressure. */
    pb = npa_demux_avio_alloc_context(NULL, 0, 0, &mem,
                                      mem_read_zero_eof, NULL, mem_seek_check_opaque);
    if (!pb || !wrap_slot_in_use_for_pb(pb)) {
        fprintf(stderr, "avio-eof: buffer_size=0 alloc/wrap failed\n");
        return 1;
    }
    n = npa_demux_avio_read(pb, buf, sizeof(buf));
    if (n != 8 || memcmp(buf, raw, 8) != 0 || mem.eof_hits == 0) {
        fprintf(stderr, "avio-eof: short read at EOF returned %d (eof_hits=%d)\n",
                n, mem.eof_hits);
        av_freep(&pb);
        return 1;
    }
    n = npa_demux_avio_read(pb, buf, sizeof(buf));
    if (n != AVERROR_EOF) {
        fprintf(stderr, "avio-eof: read past EOF returned %d instead of AVERROR_EOF\n", n);
        av_freep(&pb);
        return 1;
    }
    if (npa_demux_avio_seek(pb, 2, SEEK_SET) != 2 || !mem.seek_opaque_ok) {
        fprintf(stderr, "avio-eof: seek did not receive original opaque\n");
        av_freep(&pb);
        return 1;
    }
    n = npa_demux_avio_read(pb, buf, sizeof(buf));
    if (n != 6 || memcmp(buf, raw + 2, 6) != 0) {
        fprintf(stderr, "avio-eof: post-seek read returned %d\n", n);
        av_freep(&pb);
        return 1;
    }
    ctx = npa_demux_avformat_alloc_context();
    npa_st_ptr(ctx, NPA_LEGACY_FMT_PB, pb);
    shadow_to_modern(shadow_lookup(ctx));
    for (int i = 0; i < 300; i++) {
        struct mem_avio_state orphan_st = {raw, sizeof(raw) - 1, 0, 0, 0, &orphan_st, 0};
        AVIOContext *opb = npa_demux_avio_alloc_context(
            NULL, 0, 0, &orphan_st, mem_read_zero_eof, NULL, mem_seek_check_opaque);
        if (!opb) {
            fprintf(stderr, "avio-eof: orphan alloc %d failed\n", i);
            npa_demux_avformat_free_context(ctx);
            av_freep(&pb);
            return 1;
        }
        av_freep(&opb);
    }
    mem.seek_opaque_ok = 0;
    if (!wrap_slot_in_use_for_pb(pb) ||
        npa_demux_avio_seek(pb, 0, SEEK_SET) != 0 || !mem.seek_opaque_ok ||
        npa_demux_avio_read(pb, buf, sizeof(buf)) != 8 || memcmp(buf, raw, 8) != 0) {
        fprintf(stderr, "avio-eof: active pb was corrupted by 300 orphan allocations\n");
        npa_demux_avformat_free_context(ctx);
        av_freep(&pb);
        return 1;
    }
    npa_demux_avformat_free_context(ctx);
    av_freep(&pb);

    /* Standalone pinned AVIOContext (no shadow attached) survives 300 distinct
     * simultaneous orphan allocations (forcing full-table LRU eviction), then
     * becomes eligible for LRU eviction once unpinned. */
    mem.pos = 0;
    mem.eof_hits = 0;
    mem.seek_opaque_ok = 0;
    AVIOContext *pinned_pb = npa_demux_avio_alloc_context(
        NULL, 0, 0, &mem, mem_read_zero_eof, NULL, mem_seek_check_opaque);
    AVIOContext *orphans[300] = {0};
    if (!pinned_pb)
        abort();
    avio_wrap_pin(pinned_pb, 1);
    for (int i = 0; i < 300; i++) {
        struct mem_avio_state orphan_st = {raw, sizeof(raw) - 1, 0, 0, 0, &orphan_st, 0};
        orphans[i] = npa_demux_avio_alloc_context(
            NULL, 0, 0, &orphan_st, mem_read_zero_eof, NULL, mem_seek_check_opaque);
        if (!orphans[i]) {
            for (int j = 0; j < i; j++)
                av_freep(&orphans[j]);
            avio_wrap_pin(pinned_pb, -1);
            av_freep(&pinned_pb);
            fprintf(stderr, "avio-eof: pinned orphan alloc %d failed\n", i);
            return 1;
        }
    }
    for (int i = 0; i < 300; i++)
        av_freep(&orphans[i]);
    if (!wrap_slot_in_use_for_pb(pinned_pb)) {
        avio_wrap_pin(pinned_pb, -1);
        av_freep(&pinned_pb);
        fprintf(stderr, "avio-eof: pinned standalone pb was evicted\n");
        return 1;
    }
    avio_wrap_pin(pinned_pb, -1);
    if (npa_demux_avio_size(pinned_pb) != (int64_t)mem.size || !mem.seek_opaque_ok ||
        npa_demux_avio_seek(pinned_pb, 0, SEEK_SET) != 0 ||
        npa_demux_avio_read(pinned_pb, buf, sizeof(buf)) != 8 || memcmp(buf, raw, 8) != 0) {
        av_freep(&pinned_pb);
        fprintf(stderr, "avio-eof: unpinned standalone pb failed seek/read\n");
        return 1;
    }
    for (int i = 0; i < 300; i++) {
        struct mem_avio_state orphan_st = {raw, sizeof(raw) - 1, 0, 0, 0, &orphan_st, 0};
        orphans[i] = npa_demux_avio_alloc_context(
            NULL, 0, 0, &orphan_st, mem_read_zero_eof, NULL, mem_seek_check_opaque);
        if (!orphans[i]) {
            for (int j = 0; j < i; j++)
                av_freep(&orphans[j]);
            av_freep(&pinned_pb);
            fprintf(stderr, "avio-eof: post-unpin orphan alloc %d failed\n", i);
            return 1;
        }
    }
    for (int i = 0; i < 300; i++)
        av_freep(&orphans[i]);
    if (wrap_slot_in_use_for_pb(pinned_pb)) {
        av_freep(&pinned_pb);
        fprintf(stderr, "avio-eof: unpinned standalone pb was not evicted\n");
        return 1;
    }
    av_freep(&pinned_pb);

    /* (b) buffer_size = 4096 SRT: failed open_input preserves pb wrapper for retry. */
    avio_buf = av_malloc(4096);
    if (!avio_buf)
        abort();
    pb = npa_demux_avio_alloc_context(avio_buf, 4096, 0, &srt_mem,
                                      mem_read_zero_eof, NULL, mem_seek_check_opaque);
    if (!pb)
        abort();
    ret = npa_demux_av_probe_input_buffer(pb, &fmt, "test.srt", NULL, 0, 0);
    if (ret < 0 || !fmt) {
        fprintf(stderr, "avio-eof: SRT probe failed (ret=%d fmt=%p)\n",
                ret, (const void *)fmt);
        av_freep(&pb->buffer);
        av_freep(&pb);
        return 1;
    }
    if (npa_demux_avio_size(pb) != (int64_t)srt_mem.size || !srt_mem.seek_opaque_ok) {
        fprintf(stderr, "avio-eof: SRT avio_size/seek opaque check failed\n");
        av_freep(&pb->buffer);
        av_freep(&pb);
        return 1;
    }
    const AVInputFormat *bad_fmt = npa_demux_av_find_input_format("matroska");
    if (!bad_fmt) {
        fprintf(stderr, "avio-eof: matroska input format unavailable\n");
        av_freep(&pb->buffer);
        av_freep(&pb);
        return 1;
    }
    ctx = npa_demux_avformat_alloc_context();
    npa_st_ptr(ctx, NPA_LEGACY_FMT_PB, pb);
    ret = npa_demux_avformat_open_input(&ctx, "test.srt", bad_fmt, NULL);
    if (ret >= 0 || ctx != NULL || !wrap_slot_in_use_for_pb(pb)) {
        fprintf(stderr, "avio-eof: failed open_input did not preserve pb wrap (ret=%d ctx=%p)\n",
                ret, (void *)ctx);
        if (ctx)
            npa_demux_avformat_close_input(&ctx);
        av_freep(&pb->buffer);
        av_freep(&pb);
        return 1;
    }
    srt_mem.seek_opaque_ok = 0;
    if (npa_demux_avio_seek(pb, 0, SEEK_SET) != 0 ||
        npa_demux_avio_size(pb) != (int64_t)srt_mem.size || !srt_mem.seek_opaque_ok) {
        fprintf(stderr, "avio-eof: seek after failed open_input broke\n");
        av_freep(&pb->buffer);
        av_freep(&pb);
        return 1;
    }
    ctx = npa_demux_avformat_alloc_context();
    npa_st_ptr(ctx, NPA_LEGACY_FMT_PB, pb);
    ret = npa_demux_avformat_open_input(&ctx, "test.srt", fmt, NULL);
    if (ret < 0 || !ctx) {
        fprintf(stderr, "avio-eof: SRT retry open_input failed (%d)\n", ret);
        if (ctx)
            npa_demux_avformat_free_context(ctx);
        av_freep(&pb->buffer);
        av_freep(&pb);
        return 1;
    }
    for (int i = 0; i < 16; i++) {
        ret = npa_demux_av_read_frame(ctx, (AVPacket *)pkt);
        if (ret == AVERROR_EOF)
            break;
        if (ret < 0) {
            fprintf(stderr, "avio-eof: SRT read_frame error %d\n", ret);
            break;
        }
        packets++;
        legacy_packet_release(pkt);
    }
    npa_demux_avformat_close_input(&ctx);
    av_freep(&pb->buffer);
    av_freep(&pb);
    if (packets < 1 || ret != AVERROR_EOF) {
        fprintf(stderr, "avio-eof: SRT stream got packets=%d ret=%d\n", packets, ret);
        return 1;
    }
    return 0;
}

static int probe_subdec_skip(void)
{
    const AVCodec *codec = npa_codec_avcodec_find_decoder(27 /* AV_CODEC_ID_H264 */);
    AVCodecContext *ctx;
    npa_ctx_shadow *entry;
    unsigned char empty_pkt[NPA_LEGACY_PACKET_SIZE] = {0};
    int result = 0;

    if (!codec) {
        fprintf(stderr, "subdec-skip: H.264 decoder unavailable\n");
        return 1;
    }
    ctx = npa_codec_avcodec_alloc_context3(codec);
    if (!ctx || npa_codec_avcodec_open2(ctx, codec, NULL) < 0)
        abort();
    entry = npa_ctx_find(ctx);

    /* Simulate lag: host raises skip_* on the shadow before send_packet. */
    NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_FRAME, int, AVDISCARD_NONREF);
    NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_LOOP_FILTER, int, AVDISCARD_ALL);
    NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_IDCT, int, AVDISCARD_NONREF);
    (void)npa_codec_avcodec_send_packet(ctx, empty_pkt);
    if (entry->modern->skip_frame != AVDISCARD_NONREF ||
        entry->modern->skip_loop_filter != AVDISCARD_ALL ||
        entry->modern->skip_idct != AVDISCARD_NONREF) {
        fprintf(stderr, "subdec-skip: lag discard settings did not reach modern ctx\n");
        result = 1;
        goto out;
    }

    /* Simulate sub_100A81590 seek order: flush FIRST, clear shadow AFTER. */
    npa_codec_avcodec_flush_buffers(ctx);
    NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_FRAME, int, AVDISCARD_DEFAULT);
    NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_LOOP_FILTER, int, AVDISCARD_DEFAULT);
    NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_IDCT, int, AVDISCARD_DEFAULT);
    (void)npa_codec_avcodec_send_packet(ctx, NULL);
    if (entry->modern->skip_frame != AVDISCARD_DEFAULT ||
        entry->modern->skip_loop_filter != AVDISCARD_DEFAULT ||
        entry->modern->skip_idct != AVDISCARD_DEFAULT) {
        fprintf(stderr, "subdec-skip: post-flush reset did not reach modern ctx\n");
        result = 1;
        goto out;
    }

out:
    npa_codec_avcodec_free_context(&ctx);
    return result;
}

static struct npa_legacy_avdict *make_legacy_dict(const char *const *kv, int count)
{
    struct npa_legacy_avdict *d = malloc(16);

    if (!d)
        abort();
    d->count = count;
    d->elems = calloc((size_t)count, sizeof(*d->elems));
    if (!d->elems)
        abort();
    for (int i = 0; i < count; i++) {
        d->elems[i].key = strdup(kv[i * 2]);
        d->elems[i].value = strdup(kv[i * 2 + 1]);
        if (!d->elems[i].key || !d->elems[i].value)
            abort();
    }
    return d;
}

static int probe_demux_dict_rotate_buf_sws(void)
{
    static const unsigned char srt[] =
        "1\n00:00:00,000 --> 00:00:01,000\nhello\n\n";
    static const char *const fail_kv[] = {"npa_fail_opt", "keep"};
    static const char *const open_kv[] = {
        "probesize", "32768",
        "npa_unknown_opt", "xyz",
    };
    static const char *const stream_kv[] = {"npa_stream_opt", "abc"};
    struct mem_avio_state srt_mem = {srt, sizeof(srt) - 1, 0, 0, 0, &srt_mem, 0};
    unsigned char *avio_buf;
    AVIOContext *pb;
    const AVInputFormat *fmt = NULL, *bad_fmt;
    AVFormatContext *ctx = NULL;
    AVDictionary *opts = NULL;
    AVDictionary *stream_opts[1] = {NULL};
    const AVDictionaryEntry *entry;
    AVFormatContext *modern = NULL;
    npa_shadow *format = NULL;
    int ret, result = 0;

    /* 1. 16-byte legacy AVDictionary conversion on open_input (fail + success)
     *    and per-stream dictionary array on find_stream_info. */
    avio_buf = av_malloc(4096);
    if (!avio_buf)
        abort();
    pb = npa_demux_avio_alloc_context(avio_buf, 4096, 0, &srt_mem,
                                      mem_read_zero_eof, NULL, mem_seek_check_opaque);
    if (!pb)
        abort();
    if (npa_demux_av_probe_input_buffer(pb, &fmt, "test.srt", NULL, 0, 0) < 0 || !fmt)
        abort();
    bad_fmt = npa_demux_av_find_input_format("matroska");
    if (!bad_fmt)
        abort();

    ctx = npa_demux_avformat_alloc_context();
    npa_st_ptr(ctx, NPA_LEGACY_FMT_PB, pb);
    opts = (AVDictionary *)make_legacy_dict(fail_kv, 1);
    ret = npa_demux_avformat_open_input(&ctx, "test.srt", bad_fmt, &opts);
    entry = av_dict_get(opts, "npa_fail_opt", NULL, 0);
    if (ret >= 0 || ctx != NULL || !opts || !entry || strcmp(entry->value, "keep") != 0) {
        fprintf(stderr, "demux-audit: failed open_input lost unconsumed dict (ret=%d opts=%p)\n",
                ret, (void *)opts);
        result = 1;
    }
    av_dict_free(&opts);

    if (npa_demux_avio_seek(pb, 0, SEEK_SET) != 0)
        abort();
    ctx = npa_demux_avformat_alloc_context();
    npa_st_ptr(ctx, NPA_LEGACY_FMT_PB, pb);
    opts = (AVDictionary *)make_legacy_dict(open_kv, 2);
    ret = npa_demux_avformat_open_input(&ctx, "test.srt", fmt, &opts);
    entry = av_dict_get(opts, "npa_unknown_opt", NULL, 0);
    if (ret < 0 || !ctx || !opts ||
        av_dict_get(opts, "probesize", NULL, 0) != NULL ||
        !entry || strcmp(entry->value, "xyz") != 0 ||
        shadow_lookup(ctx)->modern->probesize != 32768) {
        fprintf(stderr, "demux-audit: open_input dict consumption/writeback failed (ret=%d)\n", ret);
        result = 1;
    }
    av_dict_free(&opts);

    if (ctx && shadow_lookup(ctx)->modern->nb_streams == 1) {
        stream_opts[0] = (AVDictionary *)make_legacy_dict(stream_kv, 1);
        ret = npa_demux_avformat_find_stream_info(ctx, stream_opts);
        entry = av_dict_get(stream_opts[0], "npa_stream_opt", NULL, 0);
        if (ret < 0 || !stream_opts[0] || !entry || strcmp(entry->value, "abc") != 0) {
            fprintf(stderr, "demux-audit: find_stream_info stream dict array failed (ret=%d)\n", ret);
            result = 1;
        }
        av_dict_free(&stream_opts[0]);
    } else {
        fprintf(stderr, "demux-audit: expected 1 SRT stream after open_input\n");
        result = 1;
    }
    if (ctx)
        npa_demux_avformat_close_input(&ctx);
    av_freep(&pb->buffer);
    av_freep(&pb);

    /* 2. DISPLAYMATRIX -> "rotate" metadata (before mirroring ms->metadata),
     *    codecpar padding/preroll sync, attached_pic READONLY, and empty
     *    non-owned packet pointer clearing. */
    modern = avformat_alloc_context();
    if (!modern)
        abort();
    AVStream *s0 = avformat_new_stream(modern, NULL);
    AVStream *s1 = avformat_new_stream(modern, NULL);
    AVStream *s2 = avformat_new_stream(modern, NULL);
    if (!s0 || !s1 || !s2)
        abort();

    AVPacketSideData *sd0 = av_packet_side_data_new(
        &s0->codecpar->coded_side_data, &s0->codecpar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(int32_t), 0);
    AVPacketSideData *sd1 = av_packet_side_data_new(
        &s1->codecpar->coded_side_data, &s1->codecpar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(int32_t), 0);
    AVPacketSideData *sd2 = av_packet_side_data_new(
        &s2->codecpar->coded_side_data, &s2->codecpar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(int32_t), 0);
    if (!sd0 || !sd1 || !sd2)
        abort();
    /* av_display_rotation_set takes a clockwise angle; -av_display_rotation_get
     * yields +90 for 90.0 and wraps -90.0 to +270. */
    av_display_rotation_set((int32_t *)sd0->data, 90.0);
    av_display_rotation_set((int32_t *)sd1->data, -90.0);
    av_display_rotation_set((int32_t *)sd2->data, 90.0);
    if (av_dict_set(&s2->metadata, "rotate", "180", 0) < 0)
        abort();
    s0->codecpar->initial_padding = 1024;
    s0->codecpar->trailing_padding = 512;
    s0->codecpar->seek_preroll = 2048;
    if (av_new_packet(&s0->attached_pic, 16) < 0)
        abort();
    memset(s0->attached_pic.data, 0x33, 16);
    if (!av_buffer_is_writable(s0->attached_pic.buf))
        abort();

    format = shadow_create(modern);
    if (!format)
        abort();
    shadow_rebuild_streams(format);

    AVDictionary *m0 = npa_ld_ptr(format->streams[0], NPA_LEGACY_STREAM_METADATA);
    AVDictionary *m1 = npa_ld_ptr(format->streams[1], NPA_LEGACY_STREAM_METADATA);
    AVDictionary *m2 = npa_ld_ptr(format->streams[2], NPA_LEGACY_STREAM_METADATA);
    const AVDictionaryEntry *r0 = av_dict_get(m0, "rotate", NULL, AV_DICT_MATCH_CASE);
    const AVDictionaryEntry *r1 = av_dict_get(m1, "rotate", NULL, AV_DICT_MATCH_CASE);
    const AVDictionaryEntry *r2 = av_dict_get(m2, "rotate", NULL, AV_DICT_MATCH_CASE);
    if (!r0 || strcmp(r0->value, "90") != 0 ||
        !r1 || strcmp(r1->value, "270") != 0 ||
        !r2 || strcmp(r2->value, "180") != 0) {
        fprintf(stderr, "demux-audit: rotate metadata mismatch (r0=%s r1=%s r2=%s)\n",
                r0 ? r0->value : "NULL", r1 ? r1->value : "NULL", r2 ? r2->value : "NULL");
        result = 1;
    }

    void *lp0 = npa_ld_ptr(format->streams[0], NPA_LEGACY_STREAM_CODECPAR);
    if (npa_ld_u32(lp0, NPA_LEGACY_CODECPAR_INITIAL_PADDING) != 1024 ||
        npa_ld_u32(lp0, NPA_LEGACY_CODECPAR_TRAILING_PADDING) != 512 ||
        npa_ld_u32(lp0, NPA_LEGACY_CODECPAR_SEEK_PREROLL) != 2048) {
        fprintf(stderr, "demux-audit: codecpar padding/preroll mismatch\n");
        result = 1;
    }

    struct npa_legacy_avbuffer_ref *pic_ref = npa_ld_ptr(
        (char *)format->streams[0] + NPA_LEGACY_STREAM_ATTACHED_PIC, NPA_LEGACY_PACKET_BUF);
    if (!pic_ref || !pic_ref->buffer || pic_ref->buffer->flags != AV_BUFFER_FLAG_READONLY) {
        fprintf(stderr, "demux-audit: attached_pic buffer missing AV_BUFFER_FLAG_READONLY\n");
        result = 1;
    }

    unsigned char stack_bytes[4] = {1, 2, 3, 4};
    AVPacket empty_nonowned = {0};
    unsigned char lpkt[NPA_LEGACY_PACKET_SIZE] = {0};
    empty_nonowned.data = stack_bytes;
    empty_nonowned.size = 0;
    if (legacy_packet_from(lpkt, &empty_nonowned, 0) < 0)
        abort();
    struct npa_legacy_avbuffer_ref *eref = npa_ld_ptr(lpkt, NPA_LEGACY_PACKET_BUF);
    if (!eref || !eref->buffer || eref->buffer->data != NULL ||
        npa_ld_ptr(lpkt, NPA_LEGACY_PACKET_DATA) != NULL) {
        fprintf(stderr, "demux-audit: empty non-owned packet retained stack pointer\n");
        result = 1;
    }
    legacy_packet_release(lpkt);

    avformat_free_context(format->modern);
    shadow_destroy(format);

    /* 3. npa_sws_scale NULL context guard. */
    if (npa_sws_scale(NULL, NULL, NULL, 0, 0, NULL, NULL) != AVERROR(EINVAL)) {
        fprintf(stderr, "demux-audit: npa_sws_scale(NULL) did not return EINVAL\n");
        result = 1;
    }
    return result;
}

NPA_EXPORT int npa_probe_extradata(int mode)
{
    if (mode == 20)
        return probe_demux_dict_rotate_buf_sws();
    if (mode == 17)
        return probe_time_index();
    if (mode == 18)
        return probe_avio_eof();
    if (mode == 19)
        return probe_subdec_skip();
    if (mode >= 14)
        return probe_codec_id_mapping(mode);
    if (mode >= 11)
        return probe_empty_subtitle(mode);
    if (mode >= 5)
        return probe_padding(mode);
    AVCodecContext *ctx = npa_shadow_avcodec_alloc_context3(NULL);
    AVCodecParameters *par = npa_shadow_avcodec_parameters_alloc();
    const AVCodec *codec = npa_shadow_avcodec_find_decoder(0x17006);
    unsigned char *extra = av_mallocz(279988 + AV_INPUT_BUFFER_PADDING_SIZE);
    int result = 0;

    if (!ctx || !par || !codec || !extra)
        abort();
    memset(extra, 0x5a, 279988);
    NPA_ST(ctx, NPA_LEGACY_CTX_CODEC_TYPE, int, AVMEDIA_TYPE_SUBTITLE);
    NPA_ST(ctx, NPA_LEGACY_CTX_CODEC_ID, int, 0x17006);
    NPA_ST(ctx, NPA_LEGACY_CTX_EXTRADATA, void *, extra);
    NPA_ST(ctx, NPA_LEGACY_CTX_EXTRADATA_SIZE, int, 279988);
    NPA_ST(ctx, NPA_LEGACY_CTX_PKT_TIMEBASE, AVRational, ((AVRational){1, 1000}));
    if (npa_shadow_avcodec_open2(ctx, codec, NULL) < 0)
        abort();
    av_free(extra);

    if (mode == 0) {
        /* Match the app's write after open2. */
        NPA_ST(ctx, NPA_LEGACY_CTX_PKT_TIMEBASE, AVRational, ((AVRational){1, 10000}));
        /* Presentation with a 1920x1080 canvas and no objects, then display.
         * The second packet clears using the cached presentation state. */
        unsigned char presentation[] = {
            0x16, 0, 11, 0x07, 0x80, 0x04, 0x38, 0, 0, 0, 0, 0, 0, 0,
            0x80, 0, 0
        };
        unsigned char display[] = {0x80, 0, 0};
        unsigned char packet[NPA_LEGACY_PACKET_SIZE] = {0};
        struct npa_legacy_subtitle sub = {0};
        for (int i = 0; i < 3; i++) {
            int got = 0;
            void *data = i ? (void *)display : (void *)presentation;
            NPA_ST(packet, NPA_LEGACY_PKT_DATA, void *, data);
            NPA_ST(packet, NPA_LEGACY_PKT_SIZE, int,
                   i ? (int)sizeof(display) : (int)sizeof(presentation));
            NPA_ST(packet, NPA_LEGACY_PKT_PTS, int64_t, i * 1000);
            if (npa_subdec_avcodec_decode_subtitle2(ctx, (AVSubtitle *)&sub,
                                                   &got, (AVPacket *)packet) < 0 || !got)
                abort();
            if (sub.pts != i * 100000) {
                fprintf(stderr, "subtitle decode: post-open timebase was ignored\n");
                result = 1;
            }
            npa_subdec_avsubtitle_free((AVSubtitle *)&sub);
            if (result)
                break;
            result = check_context(ctx, "subtitle decode");
            if (result)
                break;
            npa_ctx_shadow *entry = npa_ctx_find(ctx);
            if (entry->modern->width != 1920 || entry->modern->height != 1080) {
                fprintf(stderr, "subtitle decode: decoder state was overwritten\n");
                result = 1;
                break;
            }
        }
    } else if (mode == 1) {
        for (int i = 0; i < 3 && !result; i++) {
            if (npa_shadow_avcodec_parameters_from_context(par, ctx) < 0)
                abort();
            result = check_context(ctx, "parameters_from_context");
        }
    } else if (mode == 2) {
        /* Reuse source parameters across independent destination conversions. */
        AVCodecContext *destination = npa_shadow_avcodec_alloc_context3(NULL);
        if (npa_shadow_avcodec_parameters_from_context(par, ctx) < 0)
            abort();
        for (int i = 0; i < 3 && !result; i++) {
            if (npa_shadow_avcodec_parameters_to_context(destination, par) < 0)
                abort();
            npa_params_shadow *entry = npa_params_find(par);
            if (NPA_LD(par, NPA_LEGACY_PARAMS_EXTRADATA, void *) != entry->modern->extradata) {
                fprintf(stderr, "parameters_to_context: source shadow lost its owner\n");
                result = 1;
            } else {
                result = check_context(destination, "parameters_to_context destination");
            }
        }
        npa_shadow_avcodec_free_context(&destination);
    } else if (mode == 3) {
        NPA_ST(ctx, NPA_LEGACY_CTX_SKIP_FRAME, int, AVDISCARD_NONKEY);
        for (int i = 0; i < 3 && !result; i++) {
            npa_codec_avcodec_flush_buffers(ctx);
            result = check_context(ctx, "flush");
            if (npa_ctx_find(ctx)->modern->skip_frame != AVDISCARD_NONKEY) {
                fprintf(stderr, "flush: app discard setting was ignored\n");
                result = 1;
            }
        }
    } else if (mode == 4) {
        if (npa_codec_avcodec_close(ctx) < 0)
            abort();
        result = check_context(ctx, "close");
    } else {
        abort();
    }
    npa_shadow_avcodec_parameters_free(&par);
    npa_shadow_avcodec_free_context(&ctx);
    return result;
}
