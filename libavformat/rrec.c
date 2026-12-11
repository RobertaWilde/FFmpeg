/*
 * RREC - robust recording container
 *
 * Copyright (c) 2026 Feedback UID 82167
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

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__) || defined(__APPLE__)
#include <sys/statvfs.h>
#endif
#endif

#include "libavutil/avstring.h"
#include "libavutil/bprint.h"
#include "libavutil/channel_layout.h"
#include "libavutil/crc.h"
#include "libavutil/file_open.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/time.h"
#include "libavutil/version.h"

#include "avformat.h"
#include "demux.h"
#include "mux.h"
#include "os_support.h"

#define RREC_MAGIC "RREC0001"
#define RREC_VERSION 1

#define RREC_TAG_HEADER   MKTAG('R', 'R', 'H', 'D')
#define RREC_TAG_STREAM   MKTAG('R', 'S', 'T', 'M')
#define RREC_TAG_BLOCK    MKTAG('R', 'B', 'L', 'K')
#define RREC_TAG_PACKET   MKTAG('R', 'P', 'K', 'T')
#define RREC_TAG_INDEX    MKTAG('R', 'I', 'D', 'X')
#define RREC_TAG_TRAILER  MKTAG('R', 'E', 'N', 'D')

#define RREC_HEADER_CONTINUATION (1U << 0)

#define RREC_TRAILER_CLEAN       (1U << 0)
#define RREC_TRAILER_CONTINUED   (1U << 1)
#define RREC_TRAILER_SPACE_STOP  (1U << 2)

typedef struct RrecBlockInfo {
    uint64_t block_id;
    uint64_t block_offset;
    uint64_t index_offset;
    uint32_t packet_count;
} RrecBlockInfo;

typedef struct RrecMuxContext {
    const AVClass *class;

    AVIOContext *pb;
    int owns_pb;
    int lock_fd;
    char *lock_path;
    char *target_path;

    int checkpoint_packets;
    int64_t reserve_bytes;
    char *fallback;
    int fallback_used;

    const AVCRC *crc_table;
    uint64_t session_id;
    uint64_t next_block_id;
    uint64_t current_block_id;
    int64_t block_offset;
    int block_active;
    uint32_t block_packets;
    uint32_t index_count;
    AVBPrint index_buffer;

    RrecBlockInfo *blocks;
    unsigned int nb_blocks;
    unsigned int blocks_capacity;

    int trailer_written;
    int graceful_stop;
    int degraded;
} RrecMuxContext;

typedef struct RrecDemuxContext {
    const AVCRC *crc_table;
} RrecDemuxContext;

static void rrec_bp_wl32(AVBPrint *bp, uint32_t value)
{
    uint8_t bytes[4];
    AV_WL32(bytes, value);
    av_bprint_append_data(bp, bytes, sizeof(bytes));
}

static void rrec_bp_wl64(AVBPrint *bp, uint64_t value)
{
    uint8_t bytes[8];
    AV_WL64(bytes, value);
    av_bprint_append_data(bp, bytes, sizeof(bytes));
}

static int rrec_write_record_header(AVIOContext *pb, uint32_t tag, uint64_t payload_size)
{
    avio_wl32(pb, tag);
    avio_wl64(pb, payload_size);
    return pb->error < 0 ? pb->error : 0;
}

static int rrec_io_error(AVIOContext *pb)
{
    return pb && pb->error < 0 ? pb->error : 0;
}

static char *rrec_lock_name(const char *url)
{
    const char *path = url;

    if (!path || !*path || !strcmp(path, "-") || !strncmp(path, "pipe:", 5))
        return NULL;
    if (!strncmp(path, "file://localhost/", 17))
        path += 17;
    else if (!strncmp(path, "file://", 7))
        path += 7;
    else if (!strncmp(path, "file:", 5))
        path += 5;
    if (!*path)
        return NULL;
    return av_asprintf("%s.lock", path);
}

static int rrec_acquire_lock(RrecMuxContext *r, const char *path)
{
    char *lock_path = rrec_lock_name(path);
    int fd;

    if (!lock_path)
        return 0;

    fd = avpriv_open(lock_path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        int ret = AVERROR(errno);
        av_freep(&lock_path);
        return ret;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        int err = errno;
        close(fd);
        av_freep(&lock_path);
        if (err == EWOULDBLOCK || err == EAGAIN)
            return AVERROR(EAGAIN);
        return AVERROR(err);
    }

    r->lock_fd  = fd;
    r->lock_path = lock_path;
    return 0;
}

static void rrec_release_lock(RrecMuxContext *r)
{
    if (r->lock_fd >= 0) {
        flock(r->lock_fd, LOCK_UN);
        close(r->lock_fd);
        r->lock_fd = -1;
    }
    av_freep(&r->lock_path);
}

#if defined(__linux__) || defined(__APPLE__)
static int rrec_available_bytes(const char *path, int64_t *available)
{
    struct statvfs status;

    if (!path || statvfs(path, &status) < 0)
        return AVERROR(errno);
    *available = (int64_t)status.f_bavail * (int64_t)status.f_frsize;
    return 0;
}
#else
static int rrec_available_bytes(const char *path, int64_t *available)
{
    *available = INT64_MAX;
    return 0;
}
#endif

static int rrec_check_capacity(RrecMuxContext *r, int64_t needed)
{
    int64_t available;
    int ret;

    if (r->reserve_bytes <= 0)
        return 0;

    ret = rrec_available_bytes(r->lock_path ? r->lock_path : r->target_path,
                               &available);
    if (ret < 0)
        return 0;
    if (available < needed + r->reserve_bytes)
        return AVERROR(ENOSPC);
    return 0;
}

static int rrec_write_file_header(AVFormatContext *s, RrecMuxContext *r, uint32_t flags)
{
    uint8_t header[16];
    int ret;

    avio_write(s->pb, RREC_MAGIC, 8);
    AV_WL32(header, RREC_VERSION);
    AV_WL32(header + 4, flags);
    AV_WL64(header + 8, r->session_id);
    ret = rrec_write_record_header(s->pb, RREC_TAG_HEADER, sizeof(header));
    if (ret == 0) {
        avio_write(s->pb, header, sizeof(header));
        avio_flush(s->pb);
        ret = rrec_io_error(s->pb);
    }
    return ret;
}

static int rrec_write_stream_headers(AVFormatContext *s, RrecMuxContext *r)
{
    for (unsigned int i = 0; i < s->nb_streams; i++) {
        AVStream *st = s->streams[i];
        AVCodecParameters *par = st->codecpar;
        AVBPrint payload;
        int ret;

        av_bprint_init(&payload, 0, AV_BPRINT_SIZE_UNLIMITED);
        rrec_bp_wl32(&payload, (uint32_t)st->index);
        rrec_bp_wl32(&payload, (uint32_t)par->codec_type);
        rrec_bp_wl32(&payload, (uint32_t)par->codec_id);
        rrec_bp_wl32(&payload, par->codec_tag);
        rrec_bp_wl32(&payload, (uint32_t)st->time_base.num);
        rrec_bp_wl32(&payload, (uint32_t)st->time_base.den);
        rrec_bp_wl32(&payload, (uint32_t)par->width);
        rrec_bp_wl32(&payload, (uint32_t)par->height);
        rrec_bp_wl32(&payload, (uint32_t)par->sample_rate);
        rrec_bp_wl32(&payload, (uint32_t)par->ch_layout.nb_channels);
        rrec_bp_wl32(&payload, (uint32_t)par->ch_layout.order);
        rrec_bp_wl64(&payload, par->ch_layout.order == AV_CHANNEL_ORDER_NATIVE
                              ? par->ch_layout.u.mask : 0);
        rrec_bp_wl64(&payload, (uint64_t)par->bit_rate);
        rrec_bp_wl32(&payload, (uint32_t)par->bits_per_coded_sample);
        rrec_bp_wl32(&payload, (uint32_t)par->extradata_size);
        if (par->extradata_size > 0)
            av_bprint_append_data(&payload, par->extradata, par->extradata_size);

        ret = rrec_write_record_header(s->pb, RREC_TAG_STREAM, payload.len);
        if (ret == 0)
            avio_write(s->pb, payload.str, payload.len);
        ret = ret < 0 ? ret : rrec_io_error(s->pb);
        av_bprint_finalize(&payload, NULL);
        if (ret < 0)
            return ret;
    }
    return 0;
}

static int rrec_flush_block(AVFormatContext *s, RrecMuxContext *r)
{
    RrecBlockInfo info;
    int ret;

    if (!r->block_active)
        return 0;

    info.block_id       = r->current_block_id;
    info.block_offset    = (uint64_t)r->block_offset;
    info.index_offset   = (uint64_t)avio_tell(s->pb);
    info.packet_count   = r->block_packets;

    ret = rrec_write_record_header(s->pb, RREC_TAG_INDEX,
                                   4 + r->index_buffer.len);
    if (ret == 0) {
        avio_wl32(s->pb, r->index_count);
        avio_write(s->pb, r->index_buffer.str, r->index_buffer.len);
        avio_flush(s->pb);
        ret = rrec_io_error(s->pb);
    }
    av_bprint_clear(&r->index_buffer);
    r->index_count = 0;
    r->block_packets = 0;
    r->block_active = 0;

    if (ret < 0)
        return ret;

    if (r->nb_blocks == r->blocks_capacity) {
        unsigned int new_capacity = r->blocks_capacity ? r->blocks_capacity * 2 : 16;
        RrecBlockInfo *blocks = av_realloc_array(r->blocks, new_capacity, sizeof(*blocks));
        if (!blocks)
            return AVERROR(ENOMEM);
        r->blocks = blocks;
        r->blocks_capacity = new_capacity;
    }
    r->blocks[r->nb_blocks++] = info;
    return 0;
}

static int rrec_write_trailer_payload(AVFormatContext *s, RrecMuxContext *r,
                                      uint32_t flags, const char *next_url)
{
    AVBPrint payload;
    uint64_t file_packets = 0;
    int ret;

    for (unsigned int i = 0; i < r->nb_blocks; i++)
        file_packets += r->blocks[i].packet_count;

    av_bprint_init(&payload, 0, AV_BPRINT_SIZE_UNLIMITED);
    rrec_bp_wl32(&payload, RREC_VERSION);
    rrec_bp_wl32(&payload, flags);
    rrec_bp_wl64(&payload, r->session_id);
    rrec_bp_wl64(&payload, file_packets);
    rrec_bp_wl32(&payload, r->nb_blocks);
    for (unsigned int i = 0; i < r->nb_blocks; i++) {
        rrec_bp_wl64(&payload, r->blocks[i].block_id);
        rrec_bp_wl64(&payload, r->blocks[i].block_offset);
        rrec_bp_wl64(&payload, r->blocks[i].index_offset);
        rrec_bp_wl32(&payload, r->blocks[i].packet_count);
    }
    if (next_url) {
        rrec_bp_wl32(&payload, (uint32_t)strlen(next_url));
        av_bprint_append_data(&payload, next_url, strlen(next_url));
    } else {
        rrec_bp_wl32(&payload, 0);
    }

    ret = rrec_write_record_header(s->pb, RREC_TAG_TRAILER, payload.len);
    if (ret == 0) {
        avio_write(s->pb, payload.str, payload.len);
        avio_flush(s->pb);
        ret = rrec_io_error(s->pb);
    }
    av_bprint_finalize(&payload, NULL);
    return ret;
}

static int rrec_start_block(AVFormatContext *s, RrecMuxContext *r)
{
    uint8_t header[16];
    int ret;

    r->current_block_id = r->next_block_id++;
    r->block_offset = avio_tell(s->pb);
    AV_WL64(header, r->current_block_id);
    AV_WL64(header + 8, r->session_id);
    ret = rrec_write_record_header(s->pb, RREC_TAG_BLOCK, sizeof(header));
    if (ret == 0) {
        avio_write(s->pb, header, sizeof(header));
        ret = rrec_io_error(s->pb);
    }
    if (ret < 0)
        return ret;
    r->block_active = 1;
    r->block_packets = 0;
    return 0;
}

static int rrec_switch_fallback(AVFormatContext *s, RrecMuxContext *r)
{
    char *next_url = r->fallback;
    int ret;

    if (!next_url || !*next_url || r->fallback_used)
        return AVERROR(ENOSPC);

    ret = rrec_flush_block(s, r);
    if (ret < 0)
        return ret;
    ret = rrec_write_trailer_payload(s, r, RREC_TRAILER_CONTINUED, next_url);
    if (ret < 0)
        return ret;
    r->trailer_written = 1;

    avio_closep(&r->pb);
    s->pb = NULL;
    rrec_release_lock(r);
    av_freep(&r->target_path);

    r->target_path = av_strdup(next_url);
    if (!r->target_path)
        return AVERROR(ENOMEM);
    ret = rrec_acquire_lock(r, r->target_path);
    if (ret < 0)
        return ret;
    ret = avio_open2(&r->pb, r->target_path, AVIO_FLAG_WRITE,
                     &s->interrupt_callback, NULL);
    if (ret < 0)
        return ret;
    s->pb = r->pb;

    av_freep(&r->blocks);
    r->nb_blocks = 0;
    r->blocks_capacity = 0;
    r->next_block_id = 1;
    r->block_active = 0;
    r->trailer_written = 0; /* the fallback file needs its own final trailer */
    r->fallback_used = 1;
    r->degraded = 1;

    ret = rrec_write_file_header(s, r, RREC_HEADER_CONTINUATION);
    if (ret < 0)
        return ret;
    ret = rrec_write_stream_headers(s, r);
    if (ret < 0)
        return ret;

    av_log(s, AV_LOG_WARNING,
           "Primary recording space is below reserve; continuing to fallback '%s'\n",
           next_url);
    return 0;
}

static int rrec_handle_low_space(AVFormatContext *s, RrecMuxContext *r, int64_t needed)
{
    int ret = rrec_check_capacity(r, needed);
    if (ret >= 0)
        return 0;

    av_log(s, AV_LOG_WARNING,
           "Recording volume has less than the reserved %"PRId64" bytes; "
           "finalizing the current RREC file\n", r->reserve_bytes);

    if (r->fallback && !r->fallback_used)
        return rrec_switch_fallback(s, r);

    ret = rrec_flush_block(s, r);
    if (ret < 0)
        return ret;
    ret = rrec_write_trailer_payload(s, r, RREC_TRAILER_SPACE_STOP, NULL);
    if (ret < 0)
        return ret;
    r->trailer_written = 1;
    r->graceful_stop = 1;
    return AVERROR(ENOSPC);
}

static int rrec_init(AVFormatContext *s)
{
    RrecMuxContext *r = s->priv_data;

    r->lock_fd = -1;
    av_bprint_init(&r->index_buffer, 0, AV_BPRINT_SIZE_UNLIMITED);
    return 0;
}

static int rrec_write_header(AVFormatContext *s)
{
    RrecMuxContext *r = s->priv_data;
    const char *target;
    int ret;

    r->crc_table = av_crc_get_table(AV_CRC_32_IEEE);
    r->session_id = (uint64_t)av_gettime_relative();
    r->next_block_id = 1;

    if (s->pb) {
        r->pb = s->pb;
        r->owns_pb = 0;
    } else {
        target = s->url && *s->url ? s->url : "-";
        if (!strcmp(target, "-") || !strncmp(target, "pipe:", 5)) {
            const char *pipe_target = !strcmp(target, "-") ? "pipe:1" : target;
            ret = avio_open2(&r->pb, pipe_target, AVIO_FLAG_WRITE,
                             &s->interrupt_callback, NULL);
            if (ret < 0)
                return ret;
        } else {
            r->target_path = av_strdup(target);
            if (!r->target_path)
                return AVERROR(ENOMEM);
            ret = rrec_acquire_lock(r, r->target_path);
            if (ret < 0) {
                av_log(s, AV_LOG_ERROR,
                       "Cannot acquire RREC recording lock for '%s': %s\n",
                       target, av_err2str(ret));
                return ret;
            }
            ret = avio_open2(&r->pb, r->target_path, AVIO_FLAG_WRITE,
                             &s->interrupt_callback, NULL);
            if (ret < 0)
                return ret;
        }
        r->owns_pb = 1;
        s->pb = r->pb;
    }

    ret = rrec_write_file_header(s, r, 0);
    if (ret < 0)
        return ret;
    return rrec_write_stream_headers(s, r);
}

static int rrec_write_packet(AVFormatContext *s, AVPacket *pkt)
{
    RrecMuxContext *r = s->priv_data;
    uint8_t header[36];
    uint8_t crc_bytes[4];
    uint32_t crc;
    int64_t packet_offset;
    int ret;

    if (!pkt)
        return 0;
    if (pkt->size < 0 || pkt->stream_index < 0 ||
        pkt->stream_index >= (int)s->nb_streams)
        return AVERROR_INVALIDDATA;

    ret = rrec_handle_low_space(s, r, (int64_t)pkt->size + 128);
    if (ret < 0)
        return ret;
    if (r->graceful_stop)
        return AVERROR(ENOSPC);

    if (!r->block_active) {
        ret = rrec_start_block(s, r);
        if (ret < 0)
            return ret;
    }

    packet_offset = avio_tell(s->pb);
    AV_WL32(header + 0, (uint32_t)pkt->stream_index);
    AV_WL32(header + 4, (uint32_t)pkt->flags);
    AV_WL64(header + 8, (uint64_t)pkt->pts);
    AV_WL64(header + 16, (uint64_t)pkt->dts);
    AV_WL64(header + 24, (uint64_t)pkt->duration);
    AV_WL32(header + 32, (uint32_t)pkt->size);

    crc = av_crc(r->crc_table, 0, header, sizeof(header));
    crc = av_crc(r->crc_table, crc, pkt->data, (size_t)pkt->size);
    AV_WL32(crc_bytes, crc);

    ret = rrec_write_record_header(s->pb, RREC_TAG_PACKET,
                                   sizeof(header) + (uint64_t)pkt->size + sizeof(crc_bytes));
    if (ret == 0) {
        avio_write(s->pb, header, sizeof(header));
        avio_write(s->pb, pkt->data, pkt->size);
        avio_write(s->pb, crc_bytes, sizeof(crc_bytes));
        ret = rrec_io_error(s->pb);
    }
    if (ret < 0)
        return ret;

    rrec_bp_wl32(&r->index_buffer, (uint32_t)pkt->stream_index);
    rrec_bp_wl32(&r->index_buffer, (uint32_t)pkt->flags);
    rrec_bp_wl32(&r->index_buffer, (uint32_t)pkt->size);
    rrec_bp_wl64(&r->index_buffer, (uint64_t)packet_offset);
    r->index_count++;
    r->block_packets++;

    if (r->block_packets >= (uint32_t)r->checkpoint_packets)
        return rrec_flush_block(s, r);
    return 0;
}

static int rrec_write_trailer(AVFormatContext *s)
{
    RrecMuxContext *r = s->priv_data;
    int ret = 0;

    if (r->trailer_written)
        return 0;
    if (r->block_active)
        ret = rrec_flush_block(s, r);
    if (ret == 0)
        ret = rrec_write_trailer_payload(s, r, RREC_TRAILER_CLEAN, NULL);
    r->trailer_written = 1;
    if (ret < 0)
        av_log(s, AV_LOG_ERROR, "Failed to write RREC index trailer: %s\n",
               av_err2str(ret));
    return ret;
}

static void rrec_deinit(AVFormatContext *s)
{
    RrecMuxContext *r = s->priv_data;

    if (r->owns_pb) {
        avio_closep(&r->pb);
        s->pb = NULL;
    }
    rrec_release_lock(r);
    av_freep(&r->target_path);
    av_freep(&r->blocks);
    av_bprint_finalize(&r->index_buffer, NULL);
}

#define OFFSET(x) offsetof(RrecMuxContext, x)
static const AVOption rrec_mux_options[] = {
    { "checkpoint_packets", "Write a compact index after this many packets",
      OFFSET(checkpoint_packets), AV_OPT_TYPE_INT, { .i64 = 256 }, 1, 100000,
      AV_OPT_FLAG_ENCODING_PARAM },
    { "reserve_bytes", "Reserved free space used for graceful low-disk finalization",
      OFFSET(reserve_bytes), AV_OPT_TYPE_INT64, { .i64 = 1024 * 1024 }, 0, INT64_MAX,
      AV_OPT_FLAG_ENCODING_PARAM },
    { "fallback", "Alternate RREC path used when the primary volume is low on space",
      OFFSET(fallback), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0,
      AV_OPT_FLAG_ENCODING_PARAM },
    { NULL }
};

static const AVClass rrec_mux_class = {
    .class_name = "rrec muxer",
    .item_name  = av_default_item_name,
    .option     = rrec_mux_options,
    .version     = LIBAVUTIL_VERSION_INT,
};

static int rrec_probe(const AVProbeData *probe)
{
    if (probe->buf_size >= 8 &&
        !memcmp(probe->buf, RREC_MAGIC, 8))
        return AVPROBE_SCORE_MAX - 1;
    return 0;
}

static int rrec_read_u32(AVIOContext *pb, uint32_t *value)
{
    uint8_t bytes[4];
    if (avio_read(pb, bytes, sizeof(bytes)) != (int)sizeof(bytes))
        return AVERROR_EOF;
    *value = AV_RL32(bytes);
    return 0;
}

static int rrec_read_u64(AVIOContext *pb, uint64_t *value)
{
    uint8_t bytes[8];
    if (avio_read(pb, bytes, sizeof(bytes)) != (int)sizeof(bytes))
        return AVERROR_EOF;
    *value = AV_RL64(bytes);
    return 0;
}

static int rrec_read_stream(AVFormatContext *s, uint64_t record_size)
{
    AVIOContext *pb = s->pb;
    AVStream *st;
    AVCodecParameters *par;
    uint32_t stream_index, codec_type, codec_id, codec_tag;
    uint32_t tb_num, tb_den, width, height, sample_rate;
    uint32_t channels, layout_order, bits_per_coded_sample, extradata_size;
    uint64_t layout_mask, bit_rate;
    int ret;

    (void)record_size;
    ret  = rrec_read_u32(pb, &stream_index);
    ret |= rrec_read_u32(pb, &codec_type);
    ret |= rrec_read_u32(pb, &codec_id);
    ret |= rrec_read_u32(pb, &codec_tag);
    ret |= rrec_read_u32(pb, &tb_num);
    ret |= rrec_read_u32(pb, &tb_den);
    ret |= rrec_read_u32(pb, &width);
    ret |= rrec_read_u32(pb, &height);
    ret |= rrec_read_u32(pb, &sample_rate);
    ret |= rrec_read_u32(pb, &channels);
    ret |= rrec_read_u32(pb, &layout_order);
    ret |= rrec_read_u64(pb, &layout_mask);
    ret |= rrec_read_u64(pb, &bit_rate);
    ret |= rrec_read_u32(pb, &bits_per_coded_sample);
    ret |= rrec_read_u32(pb, &extradata_size);
    if (ret < 0)
        return ret;
    if (extradata_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
        return AVERROR_INVALIDDATA;

    st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);
    par = st->codecpar;

    st->id = (int)stream_index;
    st->time_base.num = (int)tb_num;
    st->time_base.den = (int)tb_den;
    par->codec_type = (enum AVMediaType)codec_type;
    par->codec_id = (enum AVCodecID)codec_id;
    par->codec_tag = codec_tag;
    par->width = (int)width;
    par->height = (int)height;
    par->sample_rate = (int)sample_rate;
    par->bit_rate = (int64_t)bit_rate;
    par->bits_per_coded_sample = (int)bits_per_coded_sample;

    par->ch_layout.nb_channels = (int)channels;
    par->ch_layout.order = (enum AVChannelOrder)layout_order;
    if (par->ch_layout.order == AV_CHANNEL_ORDER_NATIVE) {
        par->ch_layout.u.mask = layout_mask;
    } else {
        av_channel_layout_default(&par->ch_layout, (int)channels);
    }

    if (extradata_size) {
        par->extradata = av_mallocz((size_t)extradata_size +
                                    AV_INPUT_BUFFER_PADDING_SIZE);
        if (!par->extradata)
            return AVERROR(ENOMEM);
        par->extradata_size = (int)extradata_size;
        if (avio_read(pb, par->extradata, extradata_size) != (int)extradata_size)
            return AVERROR_EOF;
    }
    return 0;
}

static int rrec_read_header(AVFormatContext *s)
{
    RrecDemuxContext *d = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t magic[8];

    d->crc_table = av_crc_get_table(AV_CRC_32_IEEE);
    if (avio_read(pb, magic, sizeof(magic)) != (int)sizeof(magic))
        return AVERROR_INVALIDDATA;
    if (memcmp(magic, RREC_MAGIC, sizeof(magic)))
        return AVERROR_INVALIDDATA;

    while (1) {
        uint32_t tag;
        uint64_t record_size;
        int ret;

        ret = rrec_read_u32(pb, &tag);
        if (ret == AVERROR_EOF)
            return AVERROR_INVALIDDATA;
        if (ret < 0)
            return ret;
        ret = rrec_read_u64(pb, &record_size);
        if (ret < 0)
            return ret;

        if (tag == RREC_TAG_STREAM) {
            ret = rrec_read_stream(s, record_size);
            if (ret < 0)
                return ret;
        } else if (tag == RREC_TAG_PACKET) {
            if (avio_seek(pb, -(int64_t)(sizeof(tag) + sizeof(record_size)),
                          SEEK_CUR) < 0)
                return AVERROR(EIO);
            return 0;
        } else {
            int64_t skipped = avio_skip(pb, (int64_t)record_size);
            if (skipped < 0)
                return (int)skipped;
        }
    }
}

static int rrec_read_packet_payload(AVFormatContext *s, AVPacket *pkt,
                                    uint64_t record_size)
{
    RrecDemuxContext *d = s->priv_data;
    AVIOContext *pb = s->pb;
    uint8_t header[36];
    uint8_t crc_bytes[4];
    uint32_t stream_index, flags, data_size, stored_crc, calculated_crc;
    int64_t pts, dts, duration;
    int ret;

    if (avio_read(pb, header, sizeof(header)) != (int)sizeof(header))
        return AVERROR_EOF;

    stream_index = AV_RL32(header + 0);
    flags        = AV_RL32(header + 4);
    pts          = (int64_t)AV_RL64(header + 8);
    dts          = (int64_t)AV_RL64(header + 16);
    duration     = (int64_t)AV_RL64(header + 24);
    data_size    = AV_RL32(header + 32);

    if (stream_index >= (uint32_t)s->nb_streams ||
        data_size > INT_MAX ||
        record_size != (uint64_t)sizeof(header) + data_size + sizeof(crc_bytes))
        return AVERROR_INVALIDDATA;

    ret = av_new_packet(pkt, (int)data_size);
    if (ret < 0)
        return ret;
    if (data_size && avio_read(pb, pkt->data, (int)data_size) != (int)data_size) {
        av_packet_unref(pkt);
        return AVERROR_EOF;
    }

    if (avio_read(pb, crc_bytes, sizeof(crc_bytes)) != (int)sizeof(crc_bytes)) {
        av_packet_unref(pkt);
        return AVERROR_EOF;
    }
    stored_crc = AV_RL32(crc_bytes);
    calculated_crc = av_crc(d->crc_table, 0, header, sizeof(header));
    calculated_crc = av_crc(d->crc_table, calculated_crc, pkt->data, data_size);
    if (calculated_crc != stored_crc) {
        av_packet_unref(pkt);
        av_log(s, AV_LOG_WARNING, "RREC packet CRC mismatch; stopping at last complete record\n");
        return AVERROR_EOF;
    }

    pkt->stream_index = (int)stream_index;
    pkt->pts = pts;
    pkt->dts = dts;
    pkt->duration = duration;
    pkt->flags = (int)(flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_CORRUPT));
    return 0;
}

static int rrec_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    AVIOContext *pb = s->pb;

    while (1) {
        uint32_t tag;
        uint64_t record_size;
        int ret;

        ret = rrec_read_u32(pb, &tag);
        if (ret < 0)
            return ret;
        ret = rrec_read_u64(pb, &record_size);
        if (ret < 0)
            return AVERROR_EOF;

        if (tag == RREC_TAG_PACKET)
            return rrec_read_packet_payload(s, pkt, record_size);
        if (tag == RREC_TAG_TRAILER)
            return AVERROR_EOF;

        ret = avio_skip(pb, (int64_t)record_size);
        if (ret < 0)
            return ret;
    }
}

const FFInputFormat ff_rrec_demuxer = {
    .p.name         = "rrec",
    .p.long_name    = NULL_IF_CONFIG_SMALL("Robust recording container with periodic indexes"),
    .p.extensions   = "rrec",
    .priv_data_size = sizeof(RrecDemuxContext),
    .read_probe     = rrec_probe,
    .read_header    = rrec_read_header,
    .read_packet    = rrec_read_packet,
    .p.flags        = AVFMT_GENERIC_INDEX,
};

const FFOutputFormat ff_rrec_muxer = {
    .p.name         = "rrec",
    .p.long_name    = NULL_IF_CONFIG_SMALL("Robust recording container with periodic indexes"),
    .p.extensions   = "rrec",
    .priv_data_size = sizeof(RrecMuxContext),
    .p.priv_class   = &rrec_mux_class,
    .p.audio_codec  = AV_CODEC_ID_AAC,
    .p.video_codec  = AV_CODEC_ID_MPEG4,
    .p.flags        = AVFMT_NOFILE,
    .init           = rrec_init,
    .write_header   = rrec_write_header,
    .write_packet   = rrec_write_packet,
    .write_trailer  = rrec_write_trailer,
    .deinit         = rrec_deinit,
};
