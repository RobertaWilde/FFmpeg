/*
 * High-level, bounded video thumbnail generation.
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include "libavutil/common.h"
#include "libavutil/dict.h"
#include "libavutil/error.h"
#include "libavutil/frame.h"
#include "libavutil/imgutils.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libavutil/time.h"

#include "libavcodec/avcodec.h"

#include "libavformat/avformat.h"

#include "libswscale/swscale.h"

#include "thumbnail_generator.h"

#define DEFAULT_MAX_PACKET_BYTES (64 * 1024 * 1024)
#define DEFAULT_MAX_DECODED_FRAMES 8192
#define DEFAULT_TIMEOUT_US (15 * 1000 * 1000)
#define DEFAULT_QUALITY 5

#define MAX_PROBE_BYTES (16 * 1024 * 1024)
#define MAX_FORMAT_PROBE_BYTES (4 * 1024 * 1024)
#define MAX_PROBE_PACKETS 256
#define MAX_INPUT_STREAMS 1024
#define MAX_DECODE_ERRORS 64
#define MAX_DECODER_THREADS 16

typedef struct ThumbnailConfig {
    const char *url;
    int64_t timestamp_us;
    int64_t decode_pixels;
    int64_t decode_bytes;
    int64_t timeout_us;
    int64_t packet_bytes;
    int max_decoded_frames;
    int max_width;
    int max_height;
    int quality;
    int thread_count;
} ThumbnailConfig;

typedef struct ThumbnailCall {
    ThumbnailConfig cfg;

    AVFormatContext *fmt;
    AVCodecContext *dec;
    AVStream *st;
    int stream_index;

    AVPacket *pkt;
    AVFrame *frame;
    AVFrame *last;

    int64_t deadline;
    int64_t base_ts;
    int64_t last_ts;
    int64_t last_duration;

    int decoded_frames;
    int read_packets;
    int decode_errors;
    int have_packet;
    int flush_sent;
    int eof;
    int timed_out;
    int cap_exceeded;
    int base_known;
} ThumbnailCall;

static int thumbnail_timed_out(ThumbnailCall *call)
{
    if (!call->timed_out && av_gettime_relative() >= call->deadline)
        call->timed_out = 1;
    return call->timed_out;
}

static int thumbnail_interrupt_cb(void *opaque)
{
    return thumbnail_timed_out(opaque);
}

static int64_t clamp_positive_i64(int64_t value, int64_t def, int64_t hard)
{
    if (value <= 0)
        return def;
    return FFMIN(value, hard);
}

static int validate_request(const AVThumbnailRequest *request,
                            ThumbnailConfig *cfg, int64_t now)
{
    if (!request || !request->url || !request->url[0])
        return AVERROR(EINVAL);
    if (request->timestamp_us < 0 ||
        request->timestamp_us > AV_THUMBNAIL_HARD_MAX_TIMESTAMP_US)
        return AVERROR(ERANGE);
    if (request->max_width < 0 || request->max_height < 0 ||
        request->max_width > AV_THUMBNAIL_HARD_MAX_DIMENSION ||
        request->max_height > AV_THUMBNAIL_HARD_MAX_DIMENSION)
        return AVERROR(EINVAL);
    if (request->max_decode_pixels < 0 || request->max_decode_bytes < 0 ||
        request->timeout_us < 0 || request->quality < 0 ||
        request->quality > 31 ||
        request->max_packet_bytes < 0 || request->max_decoded_frames < 0 ||
        request->thread_count < 0)
        return AVERROR(EINVAL);

    cfg->url               = request->url;
    cfg->timestamp_us      = request->timestamp_us;
    cfg->decode_pixels     = clamp_positive_i64(request->max_decode_pixels,
                                                AV_THUMBNAIL_HARD_MAX_DECODE_PIXELS,
                                                AV_THUMBNAIL_HARD_MAX_DECODE_PIXELS);
    cfg->decode_bytes      = clamp_positive_i64(request->max_decode_bytes,
                                                AV_THUMBNAIL_HARD_MAX_DECODE_BYTES,
                                                AV_THUMBNAIL_HARD_MAX_DECODE_BYTES);
    cfg->packet_bytes      = clamp_positive_i64(request->max_packet_bytes,
                                                DEFAULT_MAX_PACKET_BYTES,
                                                AV_THUMBNAIL_HARD_MAX_PACKET_BYTES);
    cfg->max_decoded_frames = request->max_decoded_frames > 0 ?
                              FFMIN(request->max_decoded_frames,
                                    AV_THUMBNAIL_HARD_MAX_DECODED_FRAMES) :
                              DEFAULT_MAX_DECODED_FRAMES;
    cfg->timeout_us        = clamp_positive_i64(request->timeout_us,
                                                DEFAULT_TIMEOUT_US,
                                                AV_THUMBNAIL_HARD_MAX_TIMEOUT_US);
    cfg->max_width         = request->max_width;
    cfg->max_height        = request->max_height;
    cfg->quality           = request->quality ? request->quality : DEFAULT_QUALITY;
    cfg->thread_count      = request->thread_count ?
                             FFMIN(request->thread_count, MAX_DECODER_THREADS) : 1;

    if (av_sat_add64(now, cfg->timeout_us) == INT64_MAX && cfg->timeout_us > 0)
        return AVERROR(ERANGE);

    return 0;
}

static void free_stream_options(AVDictionary ***options, int nb_streams)
{
    AVDictionary **opts = *options;

    if (!opts)
        return;
    for (int i = 0; i < nb_streams; i++)
        av_dict_free(&opts[i]);
    av_freep(options);
}

static int thumbnail_get_buffer2(AVCodecContext *avctx, AVFrame *frame,
                                 int flags)
{
    ThumbnailCall *call = avctx->opaque;
    int64_t pixels, bytes;

    if (!call)
        return AVERROR(EINVAL);
    if (frame->width <= 0 || frame->height <= 0)
        return avcodec_default_get_buffer2(avctx, frame, flags);

    pixels = (int64_t)frame->width * frame->height;
    if (pixels > call->cfg.decode_pixels) {
        call->cap_exceeded = 1;
        return AVERROR(EFBIG);
    }
    if (av_image_check_size2(frame->width, frame->height,
                             call->cfg.decode_pixels, frame->format,
                             0, avctx) < 0) {
        call->cap_exceeded = 1;
        return AVERROR(EFBIG);
    }
    bytes = av_image_get_buffer_size(frame->format, frame->width,
                                     frame->height, 0);
    if (bytes < 0 || bytes > call->cfg.decode_bytes) {
        call->cap_exceeded = 1;
        return AVERROR(EFBIG);
    }

    return avcodec_default_get_buffer2(avctx, frame, flags);
}

static int open_video(ThumbnailCall *call)
{
    AVDictionary **stream_options = NULL;
    const AVCodec *codec = NULL;
    AVStream *st = NULL;
    int64_t probe_pixels;
    int nb_streams = 0;
    int stream_index = -1;
    int ret;

    call->fmt = avformat_alloc_context();
    if (!call->fmt)
        return AVERROR(ENOMEM);

    call->fmt->interrupt_callback.callback = thumbnail_interrupt_cb;
    call->fmt->interrupt_callback.opaque   = call;
    probe_pixels = FFMIN(AV_THUMBNAIL_HARD_MAX_DECODE_PIXELS,
                         AV_THUMBNAIL_HARD_MAX_DECODE_BYTES / 8);
    call->fmt->probesize                   = FFMIN3(MAX_PROBE_BYTES,
                                                    AV_THUMBNAIL_HARD_MAX_DECODE_BYTES,
                                                    AV_THUMBNAIL_HARD_MAX_PACKET_BYTES);
    call->fmt->format_probesize            = FFMIN(MAX_FORMAT_PROBE_BYTES,
                                                   call->fmt->probesize);
    call->fmt->max_probe_packets           = MAX_PROBE_PACKETS;

    ret = avformat_open_input(&call->fmt, call->cfg.url, NULL, NULL);
    if (ret < 0)
        return ret;

    if (call->fmt->nb_streams <= 0 || call->fmt->nb_streams > MAX_INPUT_STREAMS)
        return call->fmt->nb_streams > MAX_INPUT_STREAMS ?
               AVERROR(EFBIG) : AVERROR_INVALIDDATA;

    nb_streams = call->fmt->nb_streams;
    stream_options = av_calloc(nb_streams, sizeof(*stream_options));
    if (!stream_options)
        return AVERROR(ENOMEM);
    for (int i = 0; i < nb_streams; i++) {
        ret = av_dict_set_int(&stream_options[i], "max_pixels",
                              probe_pixels, 0);
        if (ret < 0)
            goto fail;
    }

    ret = avformat_find_stream_info(call->fmt, stream_options);
    if (ret < 0 && thumbnail_timed_out(call)) {
        ret = AVERROR(ETIMEDOUT);
        goto fail;
    }
    if (ret < 0) {
        av_log(call->fmt, AV_LOG_WARNING,
               "Could not read complete stream information: %s\n",
               av_err2str(ret));
        ret = 0;
    }

    ret = av_find_best_stream(call->fmt, AVMEDIA_TYPE_VIDEO, -1, -1,
                              &codec, 0);
    if (ret >= 0) {
        stream_index = ret;
        st = call->fmt->streams[stream_index];
    }
    if (stream_index >= 0 && st &&
        (st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        stream_index = -1;
        st = NULL;
        codec = NULL;
    }

    if (stream_index < 0) {
        for (int i = 0; i < call->fmt->nb_streams; i++) {
            AVStream *candidate = call->fmt->streams[i];
            const AVCodec *candidate_codec;

            if (candidate->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
                (candidate->disposition & AV_DISPOSITION_ATTACHED_PIC))
                continue;
            candidate_codec = avcodec_find_decoder(candidate->codecpar->codec_id);
            if (!candidate_codec)
                continue;
            stream_index = i;
            st = candidate;
            codec = candidate_codec;
            break;
        }
    }

    if (stream_index < 0 || !codec) {
        ret = AVERROR(ENOSYS);
        goto fail;
    }

    if (st->codecpar->width > 0 && st->codecpar->height > 0 &&
        (int64_t)st->codecpar->width * st->codecpar->height >
        call->cfg.decode_pixels) {
        ret = AVERROR(EFBIG);
        goto fail;
    }
    if (st->codecpar->width > 0 && st->codecpar->height > 0 &&
        st->codecpar->format >= 0) {
        int64_t bytes = av_image_get_buffer_size(st->codecpar->format,
                                                 st->codecpar->width,
                                                 st->codecpar->height, 1);
        if (bytes < 0 || bytes > call->cfg.decode_bytes) {
            ret = AVERROR(EFBIG);
            goto fail;
        }
    }

    call->stream_index = stream_index;
    call->st           = st;
    call->dec           = avcodec_alloc_context3(codec);
    if (!call->dec) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    ret = avcodec_parameters_to_context(call->dec, st->codecpar);
    if (ret < 0)
        goto fail;

    call->dec->pkt_timebase  = st->time_base;
    call->dec->max_pixels    = call->cfg.decode_pixels;
    call->dec->thread_count  = call->cfg.thread_count;
    call->dec->thread_type   = FF_THREAD_SLICE;
    call->dec->get_buffer2   = thumbnail_get_buffer2;
    call->dec->opaque        = call;

    ret = avcodec_open2(call->dec, codec, NULL);
    if (ret < 0)
        goto fail;
    if (call->cap_exceeded) {
        ret = AVERROR(EFBIG);
        goto fail;
    }

    free_stream_options(&stream_options, nb_streams);
    return 0;

fail:
    free_stream_options(&stream_options, nb_streams);
    return ret;
}

static void close_video(ThumbnailCall *call)
{
    avcodec_free_context(&call->dec);
    avformat_close_input(&call->fmt);
    call->fmt = NULL;
    call->st = NULL;
    call->stream_index = -1;
}

static int add_us_to_timestamp(int64_t base, int64_t timestamp_us,
                               AVRational time_base, int64_t *out_ts)
{
    int64_t delta = av_rescale_q_rnd(timestamp_us, AV_TIME_BASE_Q, time_base,
                                     AV_ROUND_DOWN);

    if (delta == INT64_MIN || base > INT64_MAX - delta)
        return AVERROR(ERANGE);
    *out_ts = base + delta;
    return 0;
}

static int64_t timestamp_to_stream(AVFormatContext *fmt, AVStream *st,
                                   int64_t timestamp_us, int64_t *out_ts)
{
    int ret;

    if (st->start_time != AV_NOPTS_VALUE) {
        *out_ts = st->start_time;
    } else if (fmt->start_time != AV_NOPTS_VALUE) {
        int64_t start = av_rescale_q_rnd(fmt->start_time, AV_TIME_BASE_Q,
                                        st->time_base, AV_ROUND_DOWN);
        if (start == INT64_MIN)
            return AVERROR(ERANGE);
        *out_ts = start;
    } else {
        return 1;
    }

    ret = add_us_to_timestamp(*out_ts, timestamp_us, st->time_base, out_ts);
    if (ret < 0)
        return ret;
    return 0;
}

static int frame_has_supported_format(const AVFrame *frame)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(frame->format);

    if (!desc || (desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
        return 0;
    return 1;
}

static int validate_frame(ThumbnailCall *call, const AVFrame *frame)
{
    int64_t pixels, bytes;

    if (frame->width <= 0 || frame->height <= 0)
        return AVERROR_INVALIDDATA;
    pixels = (int64_t)frame->width * frame->height;
    if (pixels > call->cfg.decode_pixels) {
        call->cap_exceeded = 1;
        return AVERROR(EFBIG);
    }
    if (av_image_check_size2(frame->width, frame->height,
                             call->cfg.decode_pixels, frame->format,
                             0, call->dec) < 0) {
        call->cap_exceeded = 1;
        return AVERROR(EFBIG);
    }
    bytes = av_image_get_buffer_size(frame->format, frame->width,
                                     frame->height, 1);
    if (bytes < 0 || bytes > call->cfg.decode_bytes) {
        call->cap_exceeded = 1;
        return AVERROR(EFBIG);
    }
    if (!frame_has_supported_format(frame))
        return AVERROR(ENOSYS);
    return 0;
}

static int decode_next_frame(ThumbnailCall *call, AVFrame *frame)
{
    int ret;

    for (;;) {
        if (thumbnail_timed_out(call))
            return AVERROR(ETIMEDOUT);
        if (call->cap_exceeded)
            return AVERROR(EFBIG);

        ret = avcodec_receive_frame(call->dec, frame);
        if (ret == 0) {
            call->decoded_frames++;
            if (call->decoded_frames > call->cfg.max_decoded_frames) {
                call->cap_exceeded = 1;
                av_frame_unref(frame);
                return AVERROR(EFBIG);
            }
            ret = validate_frame(call, frame);
            if (ret < 0) {
                av_frame_unref(frame);
                return ret;
            }
            return 0;
        }
        if (ret == AVERROR_EOF)
            return AVERROR_EOF;
        if (ret != AVERROR(EAGAIN)) {
            if (ret == AVERROR(ENOMEM))
                return ret;
            call->decode_errors++;
            return call->decode_errors >= MAX_DECODE_ERRORS ?
                   AVERROR(EIO) : ret;
        }

        if (call->have_packet) {
            ret = avcodec_send_packet(call->dec, call->pkt);
            call->have_packet = 0;
            av_packet_unref(call->pkt);
            if (ret == AVERROR(EAGAIN))
                continue;
            if (ret < 0) {
                if (ret == AVERROR(ENOMEM))
                    return ret;
                call->decode_errors++;
                if (call->decode_errors >= MAX_DECODE_ERRORS)
                    return AVERROR(EIO);
            }
            continue;
        }

        if (call->flush_sent)
            return AVERROR_EOF;

        if (!call->eof) {
            for (;;) {
                if (thumbnail_timed_out(call))
                    return AVERROR(ETIMEDOUT);

                ret = av_read_frame(call->fmt, call->pkt);
                if (ret == AVERROR_EOF) {
                    call->eof = 1;
                    break;
                }
                if (ret < 0)
                    return ret;
                call->read_packets++;
                if (call->read_packets > AV_THUMBNAIL_HARD_MAX_READ_PACKETS) {
                    av_packet_unref(call->pkt);
                    call->cap_exceeded = 1;
                    return AVERROR(EFBIG);
                }
                if (call->pkt->stream_index != call->stream_index) {
                    av_packet_unref(call->pkt);
                    continue;
                }

                if (call->pkt->size < 0 ||
                    call->pkt->size > call->cfg.packet_bytes) {
                    av_packet_unref(call->pkt);
                    call->cap_exceeded = 1;
                    return AVERROR(EFBIG);
                }
                call->have_packet = 1;
                break;
            }
            if (call->have_packet)
                continue;
        }

        ret = avcodec_send_packet(call->dec, NULL);
        if (ret == AVERROR(EAGAIN))
            continue;
        if (ret < 0 && ret != AVERROR_EOF)
            return ret == AVERROR(ENOMEM) ? ret : AVERROR(EIO);
        call->flush_sent = 1;
    }
}

static int64_t estimate_frame_duration(ThumbnailCall *call, AVFrame *frame)
{
    AVRational rate = av_guess_frame_rate(call->fmt, call->st, frame);
    int64_t duration;

    if (rate.num <= 0 || rate.den <= 0)
        return 0;
    duration = av_rescale_q_rnd(1, av_inv_q(rate), call->st->time_base,
                                AV_ROUND_NEAR_INF);
    return duration == INT64_MIN ? 0 : FFMAX(duration, 1);
}

static int64_t frame_timestamp(ThumbnailCall *call, AVFrame *frame)
{
    int64_t duration;

    if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
        return frame->best_effort_timestamp;
    if (frame->pts != AV_NOPTS_VALUE)
        return frame->pts;
    if (frame->pkt_dts != AV_NOPTS_VALUE)
        return frame->pkt_dts;
    if (call->last_ts != AV_NOPTS_VALUE) {
        duration = call->last_duration > 0 ? call->last_duration :
                   estimate_frame_duration(call, frame);
        return av_sat_add64(call->last_ts, duration);
    }
    return AV_NOPTS_VALUE;
}

static int64_t frame_duration(ThumbnailCall *call, AVFrame *frame,
                              int64_t timestamp)
{
    int64_t duration = frame->duration;

    if (duration <= 0 && call->last_ts != AV_NOPTS_VALUE &&
        timestamp != AV_NOPTS_VALUE && timestamp > call->last_ts)
        duration = timestamp - call->last_ts;
    if (duration <= 0)
        duration = estimate_frame_duration(call, frame);
    return FFMAX(duration, 0);
}

static void reset_decode_state(ThumbnailCall *call)
{
    av_packet_unref(call->pkt);
    av_frame_unref(call->last);
    call->have_packet  = 0;
    call->flush_sent   = 0;
    call->eof          = 0;
    call->last_ts      = AV_NOPTS_VALUE;
    call->last_duration = 0;
}

static void reset_read_state(ThumbnailCall *call)
{
    av_packet_unref(call->pkt);
    call->have_packet = 0;
    call->flush_sent  = 0;
    call->eof         = 0;
}

static int seek_to(ThumbnailCall *call, int64_t timestamp)
{
    int ret;

    ret = av_seek_frame(call->fmt, call->stream_index, timestamp,
                        AVSEEK_FLAG_BACKWARD);
    if (ret < 0)
        return ret;

    avformat_flush(call->fmt);
    avcodec_flush_buffers(call->dec);
    reset_decode_state(call);
    return 0;
}

static int remember_frame(ThumbnailCall *call, const AVFrame *frame,
                          int64_t timestamp, int64_t duration)
{
    int ret;

    av_frame_unref(call->last);
    ret = av_frame_ref(call->last, frame);
    if (ret < 0)
        return ret;
    call->last_ts       = timestamp;
    call->last_duration = duration;
    return 0;
}

static int decode_until(ThumbnailCall *call, int64_t target,
                        AVFrame *selected, int64_t *selected_ts)
{
    int ret;

    for (;;) {
        int64_t timestamp, duration;

        av_frame_unref(call->frame);
        ret = decode_next_frame(call, call->frame);
        if (ret == AVERROR_EOF) {
            if (call->last_ts != AV_NOPTS_VALUE) {
                int64_t end = av_sat_add64(call->last_ts,
                                           call->last_duration);
                if (call->last_duration > 0 && target <= end) {
                    ret = av_frame_ref(selected, call->last);
                    if (ret < 0)
                        return ret;
                    *selected_ts = call->last_ts;
                    return 0;
                }
            }
            return call->decoded_frames > 0 ?
                   AVERROR(ERANGE) : AVERROR(EIO);
        }
        if (ret == AVERROR(ETIMEDOUT) || ret == AVERROR(EFBIG) ||
            ret == AVERROR(ENOMEM) || ret == AVERROR(ENOSYS))
            return ret;
        if (ret < 0)
            return AVERROR(EIO);

        timestamp = frame_timestamp(call, call->frame);
        duration  = frame_duration(call, call->frame, timestamp);

        if (timestamp != AV_NOPTS_VALUE && timestamp >= target) {
            ret = av_frame_ref(selected, call->frame);
            if (ret < 0)
                return ret;
            *selected_ts = timestamp;
            return 0;
        }

        if (timestamp != AV_NOPTS_VALUE) {
            ret = remember_frame(call, call->frame, timestamp, duration);
            if (ret < 0)
                return ret;
        }
    }
}

static int find_frame(ThumbnailCall *call, AVFrame *selected,
                      int64_t *selected_ts)
{
    int64_t target = 0;
    int ret;

    ret = timestamp_to_stream(call->fmt, call->st, call->cfg.timestamp_us,
                              &target);
    if (ret < 0)
        return ret;
    if (ret > 0) {
        call->base_known = 0;
        call->base_ts = 0;
    } else {
        call->base_known = 1;
        call->base_ts = target -
                        av_rescale_q_rnd(call->cfg.timestamp_us,
                                         AV_TIME_BASE_Q, call->st->time_base,
                                         AV_ROUND_DOWN);
    }

    if (!call->base_known && call->cfg.timestamp_us > 0) {
        int64_t first_ts, first_duration;

        av_frame_unref(call->frame);
        ret = decode_next_frame(call, call->frame);
        if (ret == AVERROR_EOF)
            return AVERROR(EIO);
        if (ret < 0)
            return ret;

        first_ts = frame_timestamp(call, call->frame);
        first_duration = frame_duration(call, call->frame, first_ts);
        call->base_ts = first_ts != AV_NOPTS_VALUE ? first_ts : 0;
        call->base_known = 1;
        ret = add_us_to_timestamp(call->base_ts, call->cfg.timestamp_us,
                                  call->st->time_base, &target);
        if (ret < 0)
            return ret;
        ret = remember_frame(call, call->frame, first_ts, first_duration);
        if (ret < 0)
            return ret;
        if (target <= call->base_ts) {
            ret = av_frame_ref(selected, call->frame);
            if (ret < 0)
                return ret;
            *selected_ts = call->base_ts;
            return 0;
        }
    }

    if (call->cfg.timestamp_us > 0) {
        int64_t decoded_before_attempt = call->decoded_frames;

        ret = seek_to(call, target);
        if (ret < 0) {
            av_log(call->fmt, AV_LOG_DEBUG,
                   "Seek failed, falling back to sequential decoding: %s\n",
                   av_err2str(ret));
            reset_read_state(call);
        }

        ret = decode_until(call, target, selected, selected_ts);
        if (ret < 0 &&
            ret != AVERROR(ETIMEDOUT) && ret != AVERROR(EFBIG) &&
            ret != AVERROR(ENOMEM) && ret != AVERROR(ENOSYS) &&
            call->decoded_frames == decoded_before_attempt &&
            call->base_known) {
            av_log(call->fmt, AV_LOG_DEBUG,
                   "Seek produced no frames, retrying from the beginning\n");
            ret = seek_to(call, call->base_ts);
            if (ret < 0)
                return AVERROR(EIO);
            ret = decode_until(call, target, selected, selected_ts);
        }
        return ret;
    }

    ret = decode_until(call, call->base_ts, selected, selected_ts);
    if (ret >= 0 && !call->base_known) {
        call->base_ts = *selected_ts;
        call->base_known = *selected_ts != AV_NOPTS_VALUE;
    }
    return ret;
}

static void fit_dimensions(int src_w, int src_h, int max_w, int max_h,
                           int *out_w, int *out_h)
{
    int limit_w, limit_h, fitted_w, fitted_h;

    limit_w = max_w > 0 ? FFMIN(max_w, AV_THUMBNAIL_HARD_MAX_DIMENSION) :
                          AV_THUMBNAIL_HARD_MAX_DIMENSION;
    limit_h = max_h > 0 ? FFMIN(max_h, AV_THUMBNAIL_HARD_MAX_DIMENSION) :
                          AV_THUMBNAIL_HARD_MAX_DIMENSION;

    fitted_w = FFMIN(src_w, limit_w);
    fitted_h = FFMIN(src_h, limit_h);

    if (fitted_w == src_w && fitted_h == src_h) {
        *out_w = src_w;
        *out_h = src_h;
    } else if ((int64_t)fitted_w * src_h <= (int64_t)fitted_h * src_w) {
        *out_w = fitted_w;
        *out_h = FFMAX(1, av_rescale_rnd(src_h, fitted_w, src_w,
                                        AV_ROUND_NEAR_INF));
    } else {
        *out_h = fitted_h;
        *out_w = FFMAX(1, av_rescale_rnd(src_w, fitted_h, src_h,
                                        AV_ROUND_NEAR_INF));
    }
}

static int scale_frame(ThumbnailCall *call, const AVFrame *src, AVFrame *dst)
{
    enum AVPixelFormat dst_format;
    struct SwsContext *sws;
    int out_w, out_h;
    int ret;

    fit_dimensions(src->width, src->height, call->cfg.max_width,
                   call->cfg.max_height, &out_w, &out_h);
    dst_format = (out_w & 1) || (out_h & 1) ?
                 AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;

    sws = sws_getContext(src->width, src->height, src->format,
                         out_w, out_h, dst_format,
                         SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws)
        return AVERROR(ENOSYS);

    dst->format = dst_format;
    dst->width  = out_w;
    dst->height = out_h;
    dst->color_range   = AVCOL_RANGE_JPEG;
    dst->colorspace    = src->colorspace;
    dst->color_primaries = src->color_primaries;
    dst->color_trc     = src->color_trc;

    ret = av_image_get_buffer_size(dst_format, out_w, out_h, 1);
    if (ret < 0 || ret > AV_THUMBNAIL_HARD_MAX_DECODE_BYTES)
        ret = AVERROR(EFBIG);
    if (ret < 0) {
        sws_freeContext(sws);
        return ret;
    }

    ret = av_frame_get_buffer(dst, 0);
    if (ret < 0) {
        sws_freeContext(sws);
        return ret;
    }

    ret = sws_scale_frame(sws, dst, src);
    sws_freeContext(sws);
    return ret;
}

static int encode_jpeg(ThumbnailCall *call, const AVFrame *frame,
                       AVThumbnailResult *result)
{
    const AVCodec *codec;
    AVCodecContext *enc = NULL;
    AVPacket *pkt = NULL;
    int ret = 0;

    codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec)
        return AVERROR(ENOSYS);

    enc = avcodec_alloc_context3(codec);
    pkt = av_packet_alloc();
    if (!enc || !pkt) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    enc->width        = frame->width;
    enc->height       = frame->height;
    enc->pix_fmt      = frame->format;
    enc->time_base    = AV_TIME_BASE_Q;
    enc->color_range  = AVCOL_RANGE_JPEG;
    enc->thread_count = 1;
    enc->qmin         = call->cfg.quality;
    enc->qmax         = call->cfg.quality;

    ret = avcodec_open2(enc, codec, NULL);
    if (ret < 0)
        goto end;

    ret = avcodec_send_frame(enc, frame);
    if (ret < 0)
        goto end;

    ret = avcodec_receive_packet(enc, pkt);
    if (ret == AVERROR(EAGAIN)) {
        ret = avcodec_send_frame(enc, NULL);
        if (ret < 0)
            goto end;
        ret = avcodec_receive_packet(enc, pkt);
    }
    if (ret < 0)
        goto end;
    if (pkt->size <= 0) {
        ret = AVERROR(EIO);
        goto end;
    }
    if (pkt->size > AV_THUMBNAIL_HARD_MAX_OUTPUT_BYTES) {
        ret = AVERROR(EFBIG);
        goto end;
    }

    result->data = av_malloc(pkt->size);
    if (!result->data) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    memcpy(result->data, pkt->data, pkt->size);
    result->size   = pkt->size;
    result->width  = enc->width;
    result->height = enc->height;

end:
    av_packet_free(&pkt);
    avcodec_free_context(&enc);
    return ret;
}

static int64_t timestamp_relative_us(const ThumbnailCall *call,
                                    int64_t timestamp)
{
    int64_t delta;

    if (timestamp == AV_NOPTS_VALUE || !call->base_known)
        return AV_NOPTS_VALUE;
    delta = av_sat_sub64(timestamp, call->base_ts);
    if (delta < 0)
        delta = 0;
    delta = av_rescale_q_rnd(delta, call->st->time_base, AV_TIME_BASE_Q,
                             AV_ROUND_DOWN);
    return delta == INT64_MIN ? AV_NOPTS_VALUE : delta;
}

int av_thumbnail_generate(const AVThumbnailRequest *request,
                          AVThumbnailResult *result)
{
    ThumbnailCall call = { 0 };
    AVFrame *selected = NULL;
    AVFrame *scaled = NULL;
    int64_t selected_ts = AV_NOPTS_VALUE;
    int64_t now = av_gettime_relative();
    int ret;

    if (!result)
        return AVERROR(EINVAL);
    memset(result, 0, sizeof(*result));

    ret = validate_request(request, &call.cfg, now);
    if (ret < 0)
        return ret;

    call.deadline   = now + call.cfg.timeout_us;
    call.base_ts    = AV_NOPTS_VALUE;
    call.last_ts    = AV_NOPTS_VALUE;
    call.frame      = av_frame_alloc();
    call.last       = av_frame_alloc();
    call.pkt        = av_packet_alloc();
    selected        = av_frame_alloc();
    scaled          = av_frame_alloc();
    if (!call.frame || !call.last || !call.pkt || !selected || !scaled) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    ret = open_video(&call);
    if (ret < 0) {
        if (thumbnail_timed_out(&call))
            ret = AVERROR(ETIMEDOUT);
        else if (call.cap_exceeded)
            ret = AVERROR(EFBIG);
        else if (ret != AVERROR(ENOMEM) && ret != AVERROR(ENOSYS) &&
                 ret != AVERROR(ENOENT) && ret != AVERROR(EACCES) &&
                 ret != AVERROR(EFBIG) && ret != AVERROR(ERANGE) &&
                 ret != AVERROR(ETIMEDOUT))
            ret = AVERROR(EIO);
        goto end;
    }

    ret = find_frame(&call, selected, &selected_ts);
    if (ret < 0)
        goto end;

    ret = scale_frame(&call, selected, scaled);
    if (ret < 0)
        goto end;
    if (thumbnail_timed_out(&call)) {
        ret = AVERROR(ETIMEDOUT);
        goto end;
    }

    scaled->pts = 0;
    scaled->duration = 1;
    ret = encode_jpeg(&call, scaled, result);
    if (ret < 0)
        goto end;

    result->timestamp_us = timestamp_relative_us(&call, selected_ts);

end:
    if (ret < 0) {
        av_freep(&result->data);
        memset(result, 0, sizeof(*result));
        if (thumbnail_timed_out(&call))
            ret = AVERROR(ETIMEDOUT);
        else if (call.cap_exceeded)
            ret = AVERROR(EFBIG);
    }

    close_video(&call);
    av_frame_free(&call.frame);
    av_frame_free(&call.last);
    av_packet_free(&call.pkt);
    av_frame_free(&selected);
    av_frame_free(&scaled);
    return ret;
}

void av_thumbnail_result_uninit(AVThumbnailResult *result)
{
    if (!result)
        return;
    av_freep(&result->data);
    memset(result, 0, sizeof(*result));
}
