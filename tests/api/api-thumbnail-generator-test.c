/*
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libavutil/error.h"
#include "libavutil/frame.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"
#include "libavutil/time.h"

#include "libavfilter/thumbnail_generator.h"

#include "config.h"

#if HAVE_THREADS
#include <pthread.h>
#endif

#define CHECK(condition, message) do {                                  \
    if (!(condition)) {                                                 \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", message,                 \
                __FILE__, __LINE__);                                   \
        return AVERROR(EINVAL);                                         \
    }                                                                   \
} while (0)

static int write_file(const char *path, const uint8_t *data, size_t size)
{
    FILE *file = fopen(path, "wb");
    size_t written;

    if (!file)
        return AVERROR(errno);
    written = fwrite(data, 1, size, file);
    fclose(file);
    return written == size ? 0 : AVERROR(EIO);
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");
    uint8_t *data;
    long length;

    if (!file)
        return NULL;
    if (fseek(file, 0, SEEK_END) < 0) {
        fclose(file);
        return NULL;
    }
    length = ftell(file);
    if (length <= 0 || fseek(file, 0, SEEK_SET) < 0) {
        fclose(file);
        return NULL;
    }
    data = av_malloc(length);
    if (!data) {
        fclose(file);
        return NULL;
    }
    if (fread(data, 1, length, file) != (size_t)length) {
        av_free(data);
        fclose(file);
        return NULL;
    }
    fclose(file);
    *size = length;
    return data;
}

static int make_video(const char *path, const char *format_name,
                      enum AVCodecID codec_id, int width, int height,
                      int fps, int duration_sec, int gop)
{
    AVFormatContext *fmt = NULL;
    AVCodecContext *enc = NULL;
    AVStream *st;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    const AVCodec *codec;
    int frame_count = fps * duration_sec;
    int ret;

    ret = avformat_alloc_output_context2(&fmt, NULL, format_name, path);
    if (ret < 0)
        goto end;

    codec = avcodec_find_encoder(codec_id);
    if (!codec) {
        ret = AVERROR(ENOSYS);
        goto end;
    }

    enc = avcodec_alloc_context3(codec);
    if (!enc) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    enc->width      = width;
    enc->height     = height;
    enc->pix_fmt    = AV_PIX_FMT_YUV420P;
    enc->time_base  = (AVRational) { 1, fps };
    enc->framerate  = (AVRational) { fps, 1 };
    enc->gop_size   = gop;
    enc->thread_count = 1;
    if (codec_id == AV_CODEC_ID_MJPEG)
        enc->color_range = AVCOL_RANGE_JPEG;

    st = avformat_new_stream(fmt, NULL);
    if (!st) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    ret = avcodec_open2(enc, codec, NULL);
    if (ret < 0)
        goto end;
    ret = avcodec_parameters_from_context(st->codecpar, enc);
    if (ret < 0)
        goto end;
    st->time_base = enc->time_base;
    st->avg_frame_rate = enc->framerate;

    frame = av_frame_alloc();
    pkt = av_packet_alloc();
    if (!frame || !pkt) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    frame->format = enc->pix_fmt;
    frame->width  = enc->width;
    frame->height = enc->height;
    ret = av_frame_get_buffer(frame, 0);
    if (ret < 0)
        goto end;

    if (!(fmt->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&fmt->pb, path, AVIO_FLAG_WRITE);
        if (ret < 0)
            goto end;
    }
    ret = avformat_write_header(fmt, NULL);
    if (ret < 0)
        goto end;

    for (int i = 0; i < frame_count; i++) {
        ret = av_frame_make_writable(frame);
        if (ret < 0)
            goto end;

        for (int y = 0; y < height; y++)
            memset(frame->data[0] + y * frame->linesize[0],
                   (i * 7 + y * 3) & 0xff, width);
        for (int plane = 1; plane <= 2; plane++) {
            for (int y = 0; y < height / 2; y++)
                memset(frame->data[plane] + y * frame->linesize[plane],
                       (i * 11 + plane * 53) & 0xff, width / 2);
        }

        frame->pts = i;
        frame->duration = 1;
        frame->pict_type = i % gop == 0 ?
                           AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        ret = avcodec_send_frame(enc, frame);
        if (ret < 0)
            goto end;

        while ((ret = avcodec_receive_packet(enc, pkt)) >= 0) {
            av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
            pkt->stream_index = st->index;
            ret = av_interleaved_write_frame(fmt, pkt);
            av_packet_unref(pkt);
            if (ret < 0)
                goto end;
        }
        if (ret != AVERROR(EAGAIN)) {
            ret = ret == AVERROR_EOF ? 0 : ret;
            goto end;
        }
    }

    ret = avcodec_send_frame(enc, NULL);
    if (ret < 0)
        goto end;
    while ((ret = avcodec_receive_packet(enc, pkt)) >= 0) {
        av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
        pkt->stream_index = st->index;
        ret = av_interleaved_write_frame(fmt, pkt);
        av_packet_unref(pkt);
        if (ret < 0)
            goto end;
    }
    if (ret != AVERROR_EOF)
        goto end;
    ret = av_write_trailer(fmt);
    if (ret < 0)
        goto end;
    ret = 0;

end:
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&enc);
    if (fmt && fmt->pb)
        avio_closep(&fmt->pb);
    avformat_free_context(fmt);
    return ret;
}

static int forge_mp4_duration(const char *src, const char *dst, uint32_t duration)
{
    uint8_t *data;
    size_t size;
    int ret;

    data = read_file(src, &size);
    if (!data)
        return AVERROR(EIO);

    for (size_t i = 4; i + 24 < size; i++) {
        if (!memcmp(data + i, "mvhd", 4) || !memcmp(data + i, "mdhd", 4)) {
            int box_start = i - 4;

            if (data[box_start + 8] == 0) {
                uint32_t value = duration;
                data[box_start + 24] = value >> 24;
                data[box_start + 25] = value >> 16;
                data[box_start + 26] = value >> 8;
                data[box_start + 27] = value;
            }
        }
    }

    ret = write_file(dst, data, size);
    av_free(data);
    return ret;
}

static int copy_and_zero_prefix(const char *src, const char *dst, size_t zero)
{
    uint8_t *data;
    size_t size;
    int ret;

    data = read_file(src, &size);
    if (!data)
        return AVERROR(EIO);
    if (zero > size)
        zero = size;
    memset(data, 0, zero);
    ret = write_file(dst, data, size);
    av_free(data);
    return ret;
}

static int check_jpeg(const AVThumbnailResult *result, int max_width,
                      int max_height)
{
    CHECK(result->data && result->size > 4, "thumbnail is not empty");
    CHECK(result->data[0] == 0xff && result->data[1] == 0xd8,
          "JPEG SOI marker");
    CHECK(result->data[result->size - 2] == 0xff &&
          result->data[result->size - 1] == 0xd9,
          "JPEG EOI marker");
    CHECK(result->width > 0 && result->height > 0,
          "thumbnail dimensions");
    CHECK(result->width <= max_width && result->height <= max_height,
          "thumbnail bounding box");
    return 0;
}

static int generate_ok(const char *path, int64_t timestamp_us,
                       int max_width, int max_height,
                       AVThumbnailResult *result)
{
    AVThumbnailRequest request = {
        .url          = path,
        .timestamp_us = timestamp_us,
        .max_width    = max_width,
        .max_height   = max_height,
        .thread_count = 1,
    };
    return av_thumbnail_generate(&request, result);
}

static int generate_expect_error(const char *path, int64_t timestamp_us,
                                 int expected)
{
    AVThumbnailRequest request = {
        .url          = path,
        .timestamp_us = timestamp_us,
        .max_width    = 64,
        .max_height   = 64,
    };
    AVThumbnailResult result;
    int ret = av_thumbnail_generate(&request, &result);

    CHECK(ret == expected, "expected error code");
    CHECK(!result.data && !result.size, "failed result is empty");
    av_thumbnail_result_uninit(&result);
    return 0;
}

#if HAVE_THREADS
typedef struct ConcurrentArg {
    const char *path;
    int id;
    int failures;
} ConcurrentArg;

static void *concurrent_worker(void *opaque)
{
    ConcurrentArg *arg = opaque;

    for (int i = 0; i < 25; i++) {
        AVThumbnailResult result;
        int64_t timestamp = (i % 5) * 250000LL;
        int ret = generate_ok(arg->path, timestamp, 64, 64, &result);

        if (ret < 0 || check_jpeg(&result, 64, 64) < 0)
            arg->failures++;
        av_thumbnail_result_uninit(&result);
    }
    return NULL;
}
#endif

int main(void)
{
    static const char normal[]  = "api-thumbnail-generator-normal.mp4";
    static const char mjpeg[]   = "api-thumbnail-generator-normal.avi";
    static const char long_vid[] = "api-thumbnail-generator-long.mp4";
    static const char raw[]     = "api-thumbnail-generator-raw.m4v";
    static const char no_key[]  = "api-thumbnail-generator-no-key.m4v";
    static const char corrupt[] = "api-thumbnail-generator-corrupt.bin";
    static const char forged[]  = "api-thumbnail-generator-forged.mp4";
    static const char forged_short[] = "api-thumbnail-generator-forged-short.mp4";
    AVThumbnailResult result;
    AVThumbnailRequest request;
    int ret;

    av_log_set_level(AV_LOG_QUIET);

    ret = make_video(normal, "mp4", AV_CODEC_ID_MPEG4,
                     160, 90, 30, 2, 30);
    CHECK(ret >= 0, "create MP4/MPEG-4 fixture");
    ret = make_video(mjpeg, "avi", AV_CODEC_ID_MJPEG,
                     160, 90, 30, 2, 1);
    CHECK(ret >= 0, "create AVI/MJPEG fixture");
    ret = make_video(long_vid, "mp4", AV_CODEC_ID_MPEG4,
                     64, 36, 1, 3600, 60);
    CHECK(ret >= 0, "create one-hour fixture");
    ret = make_video(raw, "m4v", AV_CODEC_ID_MPEG4,
                     160, 90, 30, 2, 30);
    CHECK(ret >= 0, "create raw MPEG-4 fixture");
    ret = copy_and_zero_prefix(raw, no_key, 8192);
    CHECK(ret >= 0, "create no-keyframe-prefix fixture");
    ret = forge_mp4_duration(normal, forged, 86400000);
    CHECK(ret >= 0, "forge container duration");
    ret = forge_mp4_duration(normal, forged_short, 1);
    CHECK(ret >= 0, "forge short container duration");

    result = (AVThumbnailResult) { 0 };
    ret = generate_ok(normal, 0, 64, 64, &result);
    CHECK(ret >= 0, "MP4 first-frame thumbnail");
    CHECK(result.timestamp_us >= 0 && result.timestamp_us < 100000,
          "first-frame timestamp");
    CHECK(check_jpeg(&result, 64, 64) >= 0, "first-frame JPEG");
    av_thumbnail_result_uninit(&result);

    ret = generate_ok(normal, 1500000, 64, 64, &result);
    CHECK(ret >= 0, "MP4 seek thumbnail");
    CHECK(result.timestamp_us >= 1400000 && result.timestamp_us <= 1600000,
          "seek timestamp");
    CHECK(check_jpeg(&result, 64, 64) >= 0, "seek JPEG");
    av_thumbnail_result_uninit(&result);

    ret = generate_ok(mjpeg, 1500000, 64, 64, &result);
    CHECK(ret >= 0, "MJPEG/AVI seek thumbnail");
    CHECK(check_jpeg(&result, 64, 64) >= 0, "MJPEG JPEG");
    av_thumbnail_result_uninit(&result);

    ret = generate_ok(long_vid, 1800000000LL, 32, 32, &result);
    CHECK(ret >= 0, "one-hour video middle thumbnail");
    CHECK(result.timestamp_us >= 1799000000LL &&
          result.timestamp_us <= 1801000000LL, "long-video timestamp");
    CHECK(check_jpeg(&result, 32, 32) >= 0, "long-video JPEG");
    av_thumbnail_result_uninit(&result);

    ret = generate_ok(forged, 1500000, 64, 64, &result);
    CHECK(ret >= 0, "forged-long duration still finds actual frame");
    CHECK(check_jpeg(&result, 64, 64) >= 0, "forged duration JPEG");
    av_thumbnail_result_uninit(&result);

    ret = generate_ok(forged_short, 1500000, 64, 64, &result);
    CHECK(ret >= 0, "forged-short duration still finds actual frame");
    CHECK(check_jpeg(&result, 64, 64) >= 0, "forged-short JPEG");
    av_thumbnail_result_uninit(&result);

    CHECK(generate_expect_error(normal, 3000000, AVERROR(ERANGE)) >= 0,
          "out-of-range seek is rejected");
    CHECK(generate_expect_error(forged, 86400000000LL, AVERROR(ERANGE)) >= 0,
          "forged duration does not authorize out-of-range seek");
    CHECK(generate_expect_error(normal, AV_THUMBNAIL_HARD_MAX_TIMESTAMP_US + 1,
                                AVERROR(ERANGE)) >= 0,
          "timestamp beyond hard limit is rejected");

    ret = write_file(corrupt, (const uint8_t *)"not a media file", 17);
    CHECK(ret >= 0, "create corrupt fixture");
    CHECK(generate_expect_error(corrupt, 0, AVERROR(EIO)) >= 0,
          "corrupt file fails observably");

    result = (AVThumbnailResult) { 0 };
    ret = generate_ok(no_key, 1500000, 64, 64, &result);
    if (ret >= 0) {
        CHECK(check_jpeg(&result, 64, 64) >= 0, "no-keyframe JPEG");
        av_thumbnail_result_uninit(&result);
    } else {
        CHECK(ret == AVERROR(EIO) || ret == AVERROR(ERANGE),
              "no-keyframe input returns result or clear failure");
        CHECK(!result.data && !result.size, "no-keyframe failure is empty");
    }

    request = (AVThumbnailRequest) {
        .url                = normal,
        .timestamp_us       = 1500000,
        .max_width          = 64,
        .max_height         = 64,
        .max_decode_pixels  = 1000,
    };
    ret = av_thumbnail_generate(&request, &result);
    CHECK(ret == AVERROR(EFBIG), "decode pixel cap");
    CHECK(!result.data, "pixel-cap result is empty");

    request.max_decode_pixels = 0;
    request.max_decode_bytes  = 1000;
    ret = av_thumbnail_generate(&request, &result);
    CHECK(ret == AVERROR(EFBIG), "decode byte cap");
    CHECK(!result.data, "byte-cap result is empty");

    request.max_decode_bytes = 0;
    request.max_decoded_frames = 1;
    ret = av_thumbnail_generate(&request, &result);
    CHECK(ret == AVERROR(EFBIG), "decoded frame cap");
    CHECK(!result.data, "frame-cap result is empty");

    request.max_decoded_frames = 0;
    request.max_packet_bytes = 100;
    ret = av_thumbnail_generate(&request, &result);
    CHECK(ret == AVERROR(EFBIG), "packet size cap");
    CHECK(!result.data, "packet-cap result is empty");

    request.max_packet_bytes = 0;
    request.max_decode_pixels = 0;
    ret = av_thumbnail_generate(&request, &result);
    CHECK(ret >= 0, "resource limits restored");
    av_thumbnail_result_uninit(&result);

#if HAVE_THREADS
    {
        pthread_t threads[8];
        ConcurrentArg args[8] = { 0 };
        int failed = 0;

        for (int i = 0; i < 8; i++) {
            args[i].path = normal;
            args[i].id = i;
            CHECK(!pthread_create(&threads[i], NULL,
                                  concurrent_worker, &args[i]),
                  "start concurrent worker");
        }
        for (int i = 0; i < 8; i++) {
            pthread_join(threads[i], NULL);
            failed += args[i].failures;
        }
        CHECK(!failed, "concurrent generations");
    }
#endif

    remove(normal);
    remove(mjpeg);
    remove(long_vid);
    remove(raw);
    remove(no_key);
    remove(corrupt);
    remove(forged);
    remove(forged_short);
    printf("thumbnail generator API tests passed\n");
    return 0;
}
