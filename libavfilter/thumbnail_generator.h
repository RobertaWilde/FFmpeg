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

#ifndef AVFILTER_THUMBNAIL_GENERATOR_H
#define AVFILTER_THUMBNAIL_GENERATOR_H

#include <stddef.h>
#include <stdint.h>

#include "libavutil/avutil.h"

/**
 * @file
 * @ingroup lavfi
 * Bounded thumbnail generation for upload pipelines.
 *
 * The generator accepts a media URL and a time relative to the first
 * presented video frame, seeks without trusting container duration, decodes
 * one frame, scales it, and encodes it as JPEG.  Every request owns all of
 * its demuxing, decoding and encoding state, so separate requests can be
 * executed concurrently without synchronization.
 *
 * The following hard limits cannot be raised by callers:
 * - AV_THUMBNAIL_HARD_MAX_DECODE_PIXELS decoded pixels per video frame
 * - AV_THUMBNAIL_HARD_MAX_DECODE_BYTES bytes per decoded frame
 * - AV_THUMBNAIL_HARD_MAX_PACKET_BYTES bytes per demuxed video packet
 * - AV_THUMBNAIL_HARD_MAX_DECODED_FRAMES decoded frames per request
 * - AV_THUMBNAIL_HARD_MAX_READ_PACKETS demuxed packets per request
 * - AV_THUMBNAIL_HARD_MAX_OUTPUT_BYTES encoded JPEG bytes
 * - AV_THUMBNAIL_HARD_MAX_TIMESTAMP_US requested timestamp
 * - AV_THUMBNAIL_HARD_MAX_TIMEOUT_US wall-clock timeout
 *
 * Packet, frame, output byte and timeout limits are checked before the
 * corresponding allocation or operation.  A request that exceeds a limit
 * fails with AVERROR(EFBIG); a timeout fails with AVERROR(ETIMEDOUT).  A
 * requested timestamp outside the actual presented frames fails with
 * AVERROR(ERANGE).  Corrupt or undecodable input fails with AVERROR(EIO).
 * Unsupported codecs, pixel formats or encoders fail with AVERROR(ENOSYS).
 */

/** Maximum decoded pixels accepted for one video frame. */
#define AV_THUMBNAIL_HARD_MAX_DECODE_PIXELS INT64_C(67108864)
/** Maximum bytes accepted for one decoded video frame. */
#define AV_THUMBNAIL_HARD_MAX_DECODE_BYTES  INT64_C(268435456)
/** Maximum bytes accepted for one demuxed video packet. */
#define AV_THUMBNAIL_HARD_MAX_PACKET_BYTES  INT64_C(134217728)
/** Maximum number of frames decoded while locating a request. */
#define AV_THUMBNAIL_HARD_MAX_DECODED_FRAMES 65536
/** Maximum number of demuxed packets read while locating a request. */
#define AV_THUMBNAIL_HARD_MAX_READ_PACKETS 262144
/** Maximum encoded JPEG bytes returned for one request. */
#define AV_THUMBNAIL_HARD_MAX_OUTPUT_BYTES  INT64_C(67108864)
/** Maximum timestamp relative to the first frame, in microseconds (365 days). */
#define AV_THUMBNAIL_HARD_MAX_TIMESTAMP_US  INT64_C(31536000000000)
/** Maximum wall-clock time spent on one request, in microseconds. */
#define AV_THUMBNAIL_HARD_MAX_TIMEOUT_US    INT64_C(60000000)
/** Maximum output width or height. */
#define AV_THUMBNAIL_HARD_MAX_DIMENSION     16384

/**
 * A thumbnail generation request.
 *
 * The caller must zero-initialize the structure.  All fields with a value of
 * zero select the implementation default, except timestamp_us, which has no
 * special value.
 */
typedef struct AVThumbnailRequest {
    /**
     * Input URL or local path.  Must not be NULL.
     */
    const char *url;

    /**
     * Requested presentation time in microseconds, relative to the first
     * presented video frame.  Must be non-negative and no larger than
     * AV_THUMBNAIL_HARD_MAX_TIMESTAMP_US.
     *
     * The container duration is treated as untrusted and is never used to
     * decide whether this value is valid.
     */
    int64_t timestamp_us;

    /**
     * Bounding box for the JPEG, in pixels.  Zero means unlimited.  The
     * aspect ratio is preserved and images are never upscaled.
     */
    int max_width;
    int max_height;

    /**
     * JPEG quality, from 1 (best) to 31 (smallest).  Zero selects 5.
     */
    int quality;

    /**
     * Per-frame decode limit in pixels.  Zero selects
     * AV_THUMBNAIL_HARD_MAX_DECODE_PIXELS.  Larger values are clamped to the
     * hard limit.
     */
    int64_t max_decode_pixels;

    /**
     * Per-frame decode limit in bytes.  Zero selects
     * AV_THUMBNAIL_HARD_MAX_DECODE_BYTES.  Larger values are clamped to the
     * hard limit.
     */
    int64_t max_decode_bytes;

    /**
     * Maximum demuxed video packet size in bytes.  Zero selects 64 MiB.
     * Larger values are clamped to AV_THUMBNAIL_HARD_MAX_PACKET_BYTES.
     */
    int max_packet_bytes;

    /**
     * Maximum frames decoded for this request.  Zero selects 8192.  Larger
     * values are clamped to AV_THUMBNAIL_HARD_MAX_DECODED_FRAMES.
     */
    int max_decoded_frames;

    /**
     * Wall-clock timeout in microseconds.  Zero selects 15 seconds.  Larger
     * values are clamped to AV_THUMBNAIL_HARD_MAX_TIMEOUT_US.
     */
    int64_t timeout_us;

    /**
     * Slice-decoder thread count.  Zero selects one thread.  Values are
     * clamped to [1, 16].  Frame threading is not used because a single
     * thumbnail does not benefit from it.  Requests remain independent
     * regardless of this value.
     */
    int thread_count;
} AVThumbnailRequest;

/**
 * A generated JPEG thumbnail.
 *
 * The returned buffer is owned by the result and must be released with
 * av_thumbnail_result_uninit().  The buffer is valid until that call.
 */
typedef struct AVThumbnailResult {
    uint8_t *data;
    size_t size;
    int width;
    int height;

    /**
     * Timestamp of the selected frame in microseconds, relative to the first
     * presented video frame.  AV_NOPTS_VALUE if the input provided no usable
     * timestamps; the thumbnail is still valid in that case.
     */
    int64_t timestamp_us;
} AVThumbnailResult;

/**
 * Generate one JPEG thumbnail.
 *
 * This function is thread-safe and may be called concurrently with different
 * requests and results.  The caller must not share a single result structure
 * between concurrent calls.
 *
 * @param request  request; must not be NULL
 * @param result   output; must not be NULL and must be zero-initialized or
 *                 previously released with av_thumbnail_result_uninit()
 *
 * @return 0 on success, or a negative AVERROR on failure.  On failure result
 *         is left empty.  In particular:
 *         - AVERROR(EINVAL): malformed request
 *         - AVERROR(EFBIG): a configured or hard resource limit was exceeded
 *         - AVERROR(ERANGE): timestamp overflow or requested time is outside
 *                            the actual presented frames
 *         - AVERROR(ETIMEDOUT): request deadline elapsed
 *         - AVERROR(EIO): corrupt, truncated, or undecodable input
 *         - AVERROR(ENOSYS): unsupported codec, pixel format, or encoder
 */
int av_thumbnail_generate(const AVThumbnailRequest *request,
                          AVThumbnailResult *result);

/**
 * Release the buffer held by a thumbnail result.  Safe to call on a
 * zero-initialized or already released result.
 */
void av_thumbnail_result_uninit(AVThumbnailResult *result);

#endif /* AVFILTER_THUMBNAIL_GENERATOR_H */
