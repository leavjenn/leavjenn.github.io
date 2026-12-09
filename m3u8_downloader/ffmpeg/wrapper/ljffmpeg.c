/*
 * ljffmpeg.c — Minimal stream-copy mux wrapper (JNI).
 *
 * Muxes the first video track + first audio track from 1-2 local inputs
 * (concatenated .ts / local m3u8 playlist / mp4/m4a files) into a single MP4 by copy.
 * Timestamp policy matches ffmpeg CLI -c copy: subtract each input start_time,
 * interleave dual inputs by DTS into the muxer (av_interleaved_write_frame), output
 * movflags=+faststart. No transcoding. Failures fall back to the media3 path in Kotlin.
 *
 * LGPL: this file is distributed under LGPL-2.1-or-later (see tools/ffmpeg/README.md),
 * sharing the license of the FFmpeg libraries; libavformat.so etc. stay dynamically
 * linked for replaceability. FFmpeg sources are unmodified (build-time config only).
 */
#include <jni.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef LJ_LOG_TAG
#define LJ_LOG_TAG "ljffmpeg"
#endif

static atomic_int g_cancel = 0;
static char g_last_error[512] = "";

static int interrupt_cb(void *opaque) {
    (void)opaque;
    return atomic_load(&g_cancel) ? 1 : 0;
}

static void set_error_msg(const char *msg) {
    snprintf(g_last_error, sizeof(g_last_error), "%s", msg ? msg : "unknown error");
}

/* Capture error/warning log tail: movenc refusal reasons appear only in logs,
 * appended to lastError for upstream LjLog diagnosis (e.g. missing-extradata EINVAL). */
static char g_log_tail[1024];
static size_t g_log_len = 0;

static void lj_log_cb(void *ptr, int level, const char *fmt, va_list vl) {
    (void)ptr;
    if (level > AV_LOG_WARNING) return;
    char line[512];
    vsnprintf(line, sizeof(line), fmt, vl);
    for (char *p = line; *p; p++) {
        if (*p == '\n' || *p == '\r') *p = ' ';
    }
    size_t n = strlen(line);
    if (g_log_len + n + 1 >= sizeof(g_log_tail)) {
        g_log_len = 0;
        g_log_tail[0] = '\0';
    }
    memcpy(g_log_tail + g_log_len, line, n);
    g_log_len += n;
    g_log_tail[g_log_len] = '\0';
}

static void append_log_tail(void) {
    if (g_log_len == 0) return;
    size_t cur = strlen(g_last_error);
    size_t room = sizeof(g_last_error) - cur - 1;
    if (room == 0) return;
    const char *tail = g_log_tail;
    size_t tail_len = g_log_len;
    size_t want = 260;
    if (tail_len > want) tail += tail_len - want;
    snprintf(g_last_error + cur, room, " | %s", tail);
}

static void set_error_av(const char *what, int err) {
    char buf[256];
    buf[0] = '\0';
    av_strerror(err, buf, sizeof(buf));
    snprintf(g_last_error, sizeof(g_last_error), "%s: %s", what, buf);
    append_log_tail();
}

/* Codec whitelist the MP4 muxer can carry; anything else fails fast to the media3 fallback. */
static int codec_allowed(enum AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264:
        case AV_CODEC_ID_HEVC:
        case AV_CODEC_ID_MPEG4:
        case AV_CODEC_ID_AV1:
        case AV_CODEC_ID_VP8:
        case AV_CODEC_ID_VP9:
        case AV_CODEC_ID_AAC:
        case AV_CODEC_ID_MP3:
        case AV_CODEC_ID_AC3:
        case AV_CODEC_ID_EAC3:
        case AV_CODEC_ID_OPUS:
        case AV_CODEC_ID_FLAC:
        case AV_CODEC_ID_ALAC:
            return 1;
        default:
            return 0;
    }
}

/*
 * Parameter backfill: TS audio tracks often keep sample_rate/channels == 0 after
 * find_stream_info, and HLS video tracks often width/height == 0 (parsers only produce
 * extradata; parameters are derived by decoders — why ffmpeg CLI opens decoders).
 * movenc validates these fields at header write (missing => EINVAL). Only zero fields are backfilled from the decoder.
 */
static void fill_missing_params(AVCodecParameters *par) {
    int need = 0;
    if (par->codec_type == AVMEDIA_TYPE_AUDIO &&
        (par->sample_rate == 0 || par->ch_layout.nb_channels == 0)) {
        need = 1;
    } else if (par->codec_type == AVMEDIA_TYPE_VIDEO &&
               (par->width <= 0 || par->height <= 0)) {
        need = 1;
    }
    if (!need) return;
    const AVCodec *dec = avcodec_find_decoder(par->codec_id);
    if (!dec) return;
    AVCodecContext *ctx = avcodec_alloc_context3(dec);
    if (!ctx) return;
    if (avcodec_parameters_to_context(ctx, par) >= 0 && avcodec_open2(ctx, dec, NULL) >= 0) {
        if (par->sample_rate == 0) par->sample_rate = ctx->sample_rate;
        if (par->ch_layout.nb_channels == 0) {
            av_channel_layout_copy(&par->ch_layout, &ctx->ch_layout);
        }
        if (par->width <= 0) par->width = ctx->width;
        if (par->height <= 0) par->height = ctx->height;
    }
    avcodec_free_context(&ctx);
}

typedef void (*progress_fn)(void *opaque, int percent);

typedef struct Track {
    int in_stream_index;
    AVStream *in_stream;
    AVStream *out_stream;
    AVBSFContext *bsf; /* only AAC needs aac_adtstoasc; NULL otherwise */
    int out_index;
} Track;

typedef struct Input {
    AVFormatContext *ctx;
    Track *tracks;
    int track_count;
    int64_t start_us; /* container start_time in AV_TIME_BASE units (us) */
    AVPacket *peek;   /* next converted packet to write; NULL at EOF */
    int64_t peek_dts_us;
    int64_t cur_pts_us; /* raw PTS (us, start subtracted) of peek, for progress */
    int eof;
} Input;

static void free_inputs(Input *inputs, int count) {
    if (!inputs) return;
    for (int i = 0; i < count; i++) {
        if (inputs[i].peek) av_packet_free(&inputs[i].peek);
        for (int j = 0; j < inputs[i].track_count; j++) {
            if (inputs[i].tracks[j].bsf) av_bsf_free(&inputs[i].tracks[j].bsf);
        }
        free(inputs[i].tracks);
        if (inputs[i].ctx) avformat_close_input(&inputs[i].ctx);
    }
    free(inputs);
}

static Track *find_track(Input *in, int stream_index) {
    for (int i = 0; i < in->track_count; i++) {
        if (in->tracks[i].in_stream_index == stream_index) return &in->tracks[i];
    }
    return NULL;
}

static int64_t rescale_to_us(int64_t v, AVRational tb) {
    if (v == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
    return av_rescale_q_rnd(v, tb, AV_TIME_BASE_Q, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
}

static int64_t rescale_from_us(int64_t us, AVRational tb) {
    if (us == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
    return av_rescale_q_rnd(us, AV_TIME_BASE_Q, tb, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
}

/* Read one filtered, timestamp-converted packet into in->peek; 1 = packet, 0 = EOF, <0 = error. */
static int read_next_into_peek(Input *in) {
    AVPacket *pkt = av_packet_alloc();
    if (!pkt) return AVERROR(ENOMEM);
    for (;;) {
        if (atomic_load(&g_cancel)) {
            av_packet_free(&pkt);
            return AVERROR_EXIT;
        }
        int ret = av_read_frame(in->ctx, pkt);
        if (ret < 0) {
            av_packet_free(&pkt);
            if (ret == AVERROR_EOF) {
                in->eof = 1;
                return 0;
            }
            return ret;
        }
        Track *tr = find_track(in, pkt->stream_index);
        if (!tr) {
            av_packet_unref(pkt);
            continue;
        }
        AVPacket *cur = pkt;
        AVPacket *filtered = NULL;
        if (tr->bsf) {
            ret = av_bsf_send_packet(tr->bsf, pkt);
            av_packet_unref(pkt);
            if (ret < 0) {
                av_packet_free(&filtered);
                av_packet_free(&pkt);
                return ret;
            }
            filtered = av_packet_alloc();
            if (!filtered) {
                av_packet_free(&pkt);
                return AVERROR(ENOMEM);
            }
            ret = av_bsf_receive_packet(tr->bsf, filtered);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                /* aac_adtstoasc is 1:1; unreachable in practice, keep reading source packets */
                av_packet_free(&filtered);
                if (ret == AVERROR_EOF) {
                    av_packet_free(&pkt);
                    in->eof = 1;
                    return 0;
                }
                continue;
            }
            if (ret < 0) {
                av_packet_free(&filtered);
                av_packet_free(&pkt);
                return ret;
            }
            cur = filtered;
        }
        int64_t pts_us = rescale_to_us(cur->pts, tr->in_stream->time_base);
        int64_t dts_us = rescale_to_us(cur->dts, tr->in_stream->time_base);
        if (pts_us != AV_NOPTS_VALUE) pts_us -= in->start_us;
        if (dts_us != AV_NOPTS_VALUE) dts_us -= in->start_us;
        /* A sample DTS slightly before container start (small negative delta): clamp to 0 so the muxer does not reject negative DTS */
        if (pts_us < 0 && pts_us != AV_NOPTS_VALUE) pts_us = 0;
        if (dts_us < 0 && dts_us != AV_NOPTS_VALUE) dts_us = 0;

        cur->pts = rescale_from_us(pts_us, tr->out_stream->time_base);
        cur->dts = rescale_from_us(dts_us, tr->out_stream->time_base);
        if (cur->duration > 0) {
            int64_t dur_us = rescale_to_us(cur->duration, tr->in_stream->time_base);
            cur->duration = rescale_from_us(dur_us, tr->out_stream->time_base);
        }
        cur->stream_index = tr->out_index;
        cur->pos = -1;

        in->cur_pts_us = (pts_us == AV_NOPTS_VALUE) ? dts_us : pts_us;
        in->peek_dts_us = (dts_us == AV_NOPTS_VALUE) ? in->cur_pts_us : dts_us;
        in->peek = cur;
        /* When pkt and cur share one allocation, do not free twice; on the bsf path pkt was unrefd and only its shell remains */
        if (cur != pkt) {
            av_packet_free(&pkt);
        }
        return 1;
    }
}

static int init_bsf_for_track(Track *tr) {
    if (tr->in_stream->codecpar->codec_id != AV_CODEC_ID_AAC) return 0;
    const AVBitStreamFilter *bsf = av_bsf_get_by_name("aac_adtstoasc");
    if (!bsf) return 0; /* movenc passes non-ADTS input through; absence is not fatal */
    AVBSFContext *ctx = NULL;
    int ret = av_bsf_alloc(bsf, &ctx);
    if (ret < 0) return ret;
    ret = avcodec_parameters_copy(ctx->par_in, tr->in_stream->codecpar);
    if (ret < 0) {
        av_bsf_free(&ctx);
        return ret;
    }
    ctx->time_base_in = tr->in_stream->time_base;
    ret = av_bsf_init(ctx);
    if (ret < 0) {
        av_bsf_free(&ctx);
        return ret;
    }
    tr->bsf = ctx;
    return 0;
}

/* Core mux: inputs/out_path are UTF-8 filesystem paths. Returns 0 on success, <0 on failure. */
static int lj_mux(const char *const *input_paths, int input_count,
                  const char *out_path, int64_t total_duration_us,
                  progress_fn on_progress, void *progress_opaque) {
    av_log_set_level(AV_LOG_WARNING);
    av_log_set_callback(lj_log_cb);
    g_log_len = 0;
    g_log_tail[0] = '\0';
    Input *inputs = calloc((size_t)input_count, sizeof(Input));
    AVFormatContext *out_ctx = NULL;
    int ret = AVERROR(ENOMEM);
    int have_video = 0, have_audio = 0;
    int64_t max_in_duration_us = 0;

    if (!inputs) {
        set_error_av("alloc inputs", AVERROR(ENOMEM));
        return ret;
    }

    /* 1) Open all inputs and probe streams */
    for (int i = 0; i < input_count; i++) {
        inputs[i].ctx = NULL;
        inputs[i].start_us = 0;
        ret = avformat_open_input(&inputs[i].ctx, input_paths[i], NULL, NULL);
        if (ret < 0) {
            set_error_av("open input", ret);
            goto fail;
        }
        inputs[i].ctx->interrupt_callback.callback = interrupt_cb;
        inputs[i].ctx->interrupt_callback.opaque = NULL;
        ret = avformat_find_stream_info(inputs[i].ctx, NULL);
        if (ret < 0) {
            set_error_av("find stream info", ret);
            goto fail;
        }
        if (inputs[i].ctx->start_time != AV_NOPTS_VALUE) {
            inputs[i].start_us = inputs[i].ctx->start_time; /* already in us */
        }
        if (inputs[i].ctx->duration > max_in_duration_us) {
            max_in_duration_us = inputs[i].ctx->duration;
        }
        /* Track selection: first video track + first audio track overall;
         * single input takes its multiplexed A/V, dual inputs take one track from each (CLI -map 0:v:0 -map 1:a:0 equivalent). */
        int cap = 2, cnt = 0;
        Track *tracks = calloc((size_t)cap, sizeof(Track));
        if (!tracks) {
            ret = AVERROR(ENOMEM);
            set_error_av("alloc tracks", ret);
            goto fail;
        }
        for (unsigned s = 0; s < inputs[i].ctx->nb_streams; s++) {
            AVStream *st = inputs[i].ctx->streams[s];
            enum AVMediaType type = st->codecpar->codec_type;
            Track *slot = NULL;
            if (type == AVMEDIA_TYPE_VIDEO && !have_video) {
                slot = &tracks[cnt];
                have_video = 1;
            } else if (type == AVMEDIA_TYPE_AUDIO && !have_audio) {
                slot = &tracks[cnt];
                have_audio = 1;
            }
            if (!slot) continue;
            if (!codec_allowed(st->codecpar->codec_id)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "unsupported codec %s for mp4 copy (fallback needed)",
                         avcodec_get_name(st->codecpar->codec_id));
                set_error_msg(msg);
                free(tracks);
                ret = AVERROR(ENOSYS);
                goto fail;
            }
            slot->in_stream_index = (int)s;
            slot->in_stream = st;
            cnt++;
        }
        inputs[i].tracks = tracks;
        inputs[i].track_count = cnt;
        if (cnt == 0) {
            set_error_msg("no usable audio/video stream in input");
            ret = AVERROR_INVALIDDATA;
            goto fail;
        }
    }
    if (!have_video && !have_audio) {
        set_error_msg("no usable audio/video stream");
        ret = AVERROR_INVALIDDATA;
        goto fail;
    }

    /* 2) Output context and streams */
    ret = avformat_alloc_output_context2(&out_ctx, NULL, "mp4", out_path);
    if (ret < 0 || !out_ctx) {
        set_error_av("alloc output", ret < 0 ? ret : AVERROR(ENOMEM));
        goto fail;
    }
    if (out_ctx->oformat->flags & AVFMT_GLOBALHEADER) {
        /* mp4 needs no global header; per-codec extradata was backfilled by parsers */
    }
    av_opt_set(out_ctx, "movflags", "+faststart", 0);
    int next_out_index = 0;
    for (int i = 0; i < input_count; i++) {
        for (int j = 0; j < inputs[i].track_count; j++) {
            Track *tr = &inputs[i].tracks[j];
            AVStream *ost = avformat_new_stream(out_ctx, NULL);
            if (!ost) {
                ret = AVERROR(ENOMEM);
                set_error_av("new stream", ret);
                goto fail;
            }
            fill_missing_params(tr->in_stream->codecpar);
            ret = avcodec_parameters_copy(ost->codecpar, tr->in_stream->codecpar);
            if (ret < 0) {
                set_error_av("copy codecpar", ret);
                goto fail;
            }
            ost->codecpar->codec_tag = 0;
            ost->time_base = tr->in_stream->time_base;
            tr->out_stream = ost;
            tr->out_index = next_out_index++;
            ret = init_bsf_for_track(tr);
            if (ret < 0) {
                set_error_av("init bsf", ret);
                goto fail;
            }
        }
    }

    ret = avio_open(&out_ctx->pb, out_path, AVIO_FLAG_WRITE);
    if (ret < 0) {
        set_error_av("open output", ret);
        goto fail;
    }
    ret = avformat_write_header(out_ctx, NULL);
    if (ret < 0) {
        set_error_av("write header", ret);
        goto fail;
    }

    /* 3) Prime one packet per input, then merge-write in DTS order (bounded memory for dual input) */
    int64_t progress_total = total_duration_us > 0 ? total_duration_us : max_in_duration_us;
    int64_t max_pts_us = 0;
    int last_percent = -1;
    for (int i = 0; i < input_count; i++) {
        ret = read_next_into_peek(&inputs[i]);
        if (ret < 0) {
            set_error_av("read first packet", ret);
            goto fail_close;
        }
    }
    for (;;) {
        if (atomic_load(&g_cancel)) {
            set_error_msg("cancelled");
            ret = AVERROR_EXIT;
            goto fail_close;
        }
        int best = -1;
        int64_t best_dts = INT64_MAX;
        for (int i = 0; i < input_count; i++) {
            if (!inputs[i].peek) continue;
            int64_t d = inputs[i].peek_dts_us == AV_NOPTS_VALUE ? 0 : inputs[i].peek_dts_us;
            if (d < best_dts) {
                best_dts = d;
                best = i;
            }
        }
        if (best < 0) break;
        if (inputs[best].cur_pts_us > max_pts_us) max_pts_us = inputs[best].cur_pts_us;
        ret = av_interleaved_write_frame(out_ctx, inputs[best].peek);
        inputs[best].peek = NULL; /* ownership moved to muxer (on failure the muxer does not take it, see below) */
        if (ret < 0) {
            set_error_av("write packet", ret);
            goto fail_close;
        }
        if (progress_total > 0 && on_progress) {
            int percent = (int)((max_pts_us * 100) / progress_total);
            if (percent > 99) percent = 99;
            if (percent < 0) percent = 0;
            if (percent != last_percent) {
                last_percent = percent;
                on_progress(progress_opaque, percent);
            }
        }
        ret = read_next_into_peek(&inputs[best]);
        if (ret < 0) {
            set_error_av("read packet", ret);
            goto fail_close;
        }
    }
    ret = av_write_trailer(out_ctx);
    if (ret < 0) {
        set_error_av("write trailer", ret);
        goto fail_close;
    }
    if (on_progress) on_progress(progress_opaque, 100);
    goto done;

fail_close:
    if (out_ctx && out_ctx->pb) avio_closep(&out_ctx->pb);
    /* fallthrough: remove the partial output file */
    remove(out_path);
    goto cleanup;

fail:
    remove(out_path);

cleanup:
    if (out_ctx) avformat_free_context(out_ctx);
    free_inputs(inputs, input_count);
    if (ret < 0 && g_last_error[0] == '\0') set_error_av(LJ_LOG_TAG, ret);
    return ret;

done:
    if (out_ctx && out_ctx->pb) avio_closep(&out_ctx->pb);
    avformat_free_context(out_ctx);
    free_inputs(inputs, input_count);
    g_last_error[0] = '\0';
    return 0;
}

/* ------------------------------------------------------------------ JNI */

typedef struct {
    JNIEnv *env;
    jobject callback;
    jmethodID method;
} ProgressBridge;

static void jni_progress(void *opaque, int percent) {
    ProgressBridge *b = (ProgressBridge *)opaque;
    if (!b || !b->callback || !b->method || !b->env) return;
    (*b->env)->CallVoidMethod(b->env, b->callback, b->method, (jint)percent);
    if ((*b->env)->ExceptionCheck(b->env)) {
        (*b->env)->ExceptionClear(b->env);
    }
}

JNIEXPORT jint JNICALL
Java_com_leavjenn_m3u8downloader_download_engine_FfmpegMuxer_nativeMux(
        JNIEnv *env, jobject thiz, jobjectArray inputs, jstring output,
        jlong total_duration_us, jobject callback) {
    (void)thiz;
    atomic_store(&g_cancel, 0);
    g_last_error[0] = '\0';

    jsize count = inputs ? (*env)->GetArrayLength(env, inputs) : 0;
    if (count <= 0 || !output) {
        set_error_msg("invalid arguments");
        return -1;
    }
    const char **paths = calloc((size_t)count, sizeof(char *));
    const char *out_path = NULL;
    ProgressBridge bridge = {0};
    int ret = -1;

    if (!paths) {
        set_error_msg("out of memory");
        return -1;
    }
    for (jsize i = 0; i < count; i++) {
        jstring s = (jstring)(*env)->GetObjectArrayElement(env, inputs, i);
        if (!s) {
            set_error_msg("null input path");
            goto cleanup;
        }
        paths[i] = strdup((*env)->GetStringUTFChars(env, s, NULL));
        (*env)->DeleteLocalRef(env, s);
        if (!paths[i]) {
            set_error_msg("out of memory");
            goto cleanup;
        }
    }
    out_path = (*env)->GetStringUTFChars(env, output, NULL);
    if (!out_path) {
        set_error_msg("null output path");
        goto cleanup;
    }
    if (callback) {
        jclass cls = (*env)->GetObjectClass(env, callback);
        bridge.env = env;
        bridge.callback = callback;
        bridge.method =
                cls ? (*env)->GetMethodID(env, cls, "onProgress", "(I)V") : NULL;
        if (cls) (*env)->DeleteLocalRef(env, cls);
        if (!bridge.method) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            bridge.callback = NULL;
        }
    }
    ret = lj_mux((const char *const *)paths, (int)count, out_path,
                 (int64_t)total_duration_us,
                 bridge.callback ? jni_progress : NULL, &bridge);

cleanup:
    if (out_path) (*env)->ReleaseStringUTFChars(env, output, out_path);
    for (jsize i = 0; i < count; i++) {
        free((void *)paths[i]);
    }
    free((void *)paths);
    return ret;
}

JNIEXPORT void JNICALL
Java_com_leavjenn_m3u8downloader_download_engine_FfmpegMuxer_nativeCancel(
        JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    atomic_store(&g_cancel, 1);
}

JNIEXPORT jstring JNICALL
Java_com_leavjenn_m3u8downloader_download_engine_FfmpegMuxer_nativeLastError(
        JNIEnv *env, jobject thiz) {
    (void)thiz;
    return (*env)->NewStringUTF(env, g_last_error);
}
