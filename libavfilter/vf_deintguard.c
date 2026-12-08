/*
 * Motion-aware field-order deinterlacing with an explicit per-frame decision
 * table and comb residual assessment.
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
#include <stdio.h>
#include <string.h>

#include "libavutil/common.h"
#include "libavutil/dict.h"
#include "libavutil/file_open.h"
#include "libavutil/frame.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

#include "avfilter.h"
#include "deint_guard.h"
#include "filters.h"
#include "video.h"

typedef struct DeintGuardContext {
    const AVClass *class;

    int order_policy;
    int motion_low;
    int comb_low;
    int comb_high;
    int block_size;
    char *record_file;
    int record_format;

    FILE *record_fp;
    DeintGuardConfig config;
    AVFrame *previous;

    uint64_t frames_seen;
    uint64_t count_passthrough;
    uint64_t count_weave;
    uint64_t count_adaptive;
    uint64_t count_spatial;
    uint64_t unknown_order;
    uint64_t mislabeled_progressive;
    uint64_t comb_before_sum;
    uint64_t comb_after_sum;
} DeintGuardContext;

#define OFFSET(x) offsetof(DeintGuardContext, x)
#define FLAGS AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_FILTERING_PARAM

static const AVOption deintguard_options[] = {
    { "order", "field order policy", OFFSET(order_policy), AV_OPT_TYPE_INT,
      { .i64 = DEINT_GUARD_ORDER_AUTO }, DEINT_GUARD_ORDER_AUTO,
      DEINT_GUARD_ORDER_BFF, FLAGS, .unit = "order" },
        { "auto", "use frame field markers and motion-based order detection",
          0, AV_OPT_TYPE_CONST, { .i64 = DEINT_GUARD_ORDER_AUTO },
          INT_MIN, INT_MAX, FLAGS, .unit = "order" },
        { "tff", "top field first; keep the top-field priority parity",
          0, AV_OPT_TYPE_CONST, { .i64 = DEINT_GUARD_ORDER_TFF },
          INT_MIN, INT_MAX, FLAGS, .unit = "order" },
        { "bff", "bottom field first; keep the bottom-field priority parity",
          0, AV_OPT_TYPE_CONST, { .i64 = DEINT_GUARD_ORDER_BFF },
          INT_MIN, INT_MAX, FLAGS, .unit = "order" },
    { "motion_low", "motion permille at or below which low-motion weave is used",
      OFFSET(motion_low), AV_OPT_TYPE_INT, { .i64 = 12 }, 0, 1000, FLAGS },
    { "comb_low", "comb density permille below which a frame is clean or progressive",
      OFFSET(comb_low), AV_OPT_TYPE_INT, { .i64 = 120 }, 0, 1000, FLAGS },
    { "comb_high", "comb density permille at or above which full priority-field reconstruction is used",
      OFFSET(comb_high), AV_OPT_TYPE_INT, { .i64 = 350 }, 0, 1000, FLAGS },
    { "block_size", "block size used for local comb reconstruction",
      OFFSET(block_size), AV_OPT_TYPE_INT, { .i64 = 16 }, 4, 64, FLAGS },
    { "record", "write the frame/field-order/motion/method decision table to this file",
      OFFSET(record_file), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, FLAGS },
    { "record_format", "decision record format", OFFSET(record_format),
      AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 1, FLAGS, .unit = "record_format" },
        { "csv",  "comma-separated decision table", 0, AV_OPT_TYPE_CONST,
          { .i64 = 0 }, INT_MIN, INT_MAX, FLAGS, .unit = "record_format" },
        { "json", "JSON Lines decision table", 0, AV_OPT_TYPE_CONST,
          { .i64 = 1 }, INT_MIN, INT_MAX, FLAGS, .unit = "record_format" },
    { NULL }
};

AVFILTER_DEFINE_CLASS(deintguard);

static const enum AVPixelFormat deintguard_pix_fmts[] = {
    AV_PIX_FMT_YUV420P,   AV_PIX_FMT_YUV422P,   AV_PIX_FMT_YUV444P,
    AV_PIX_FMT_YUV410P,   AV_PIX_FMT_YUV411P,   AV_PIX_FMT_YUV440P,
    AV_PIX_FMT_GRAY8,
    AV_PIX_FMT_YUVJ420P,  AV_PIX_FMT_YUVJ422P,  AV_PIX_FMT_YUVJ444P,
    AV_PIX_FMT_YUVJ411P,  AV_PIX_FMT_YUVJ440P,
    AV_PIX_FMT_YUV420P9,  AV_PIX_FMT_YUV422P9,  AV_PIX_FMT_YUV444P9,
    AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV422P10, AV_PIX_FMT_YUV444P10,
    AV_PIX_FMT_YUV420P12, AV_PIX_FMT_YUV422P12, AV_PIX_FMT_YUV444P12,
    AV_PIX_FMT_YUV420P14, AV_PIX_FMT_YUV422P14, AV_PIX_FMT_YUV444P14,
    AV_PIX_FMT_YUV420P16, AV_PIX_FMT_YUV422P16, AV_PIX_FMT_YUV444P16,
    AV_PIX_FMT_YUVA420P,  AV_PIX_FMT_YUVA422P,  AV_PIX_FMT_YUVA444P,
    AV_PIX_FMT_GBRP,      AV_PIX_FMT_GBRP9,     AV_PIX_FMT_GBRP10,
    AV_PIX_FMT_GBRP12,    AV_PIX_FMT_GBRP14,    AV_PIX_FMT_GBRP16,
    AV_PIX_FMT_GBRAP,
    AV_PIX_FMT_NONE
};

static av_cold int deintguard_init(AVFilterContext *ctx)
{
    DeintGuardContext *s = ctx->priv;

    if (s->comb_low > s->comb_high) {
        av_log(ctx, AV_LOG_ERROR, "comb_low (%d) must not be greater than comb_high (%d)\n",
               s->comb_low, s->comb_high);
        return AVERROR(EINVAL);
    }

    s->config = (DeintGuardConfig) {
        .order_policy = s->order_policy,
        .motion_low  = s->motion_low,
        .comb_low    = s->comb_low,
        .comb_high   = s->comb_high,
        .block_size  = s->block_size,
    };

    if (s->record_file && s->record_file[0]) {
        s->record_fp = avpriv_fopen_utf8(s->record_file, "w");
        if (!s->record_fp) {
            av_log(ctx, AV_LOG_ERROR, "Cannot open deintguard record '%s': %s\n",
                   s->record_file, strerror(errno));
            return AVERROR(errno);
        }
        if (s->record_format == 0) {
            fputs("frame,field_order,motion,method,pts_us,marker_order,"
                  "detected_order,comb_before,comb_after,reason,active_blocks\n",
                  s->record_fp);
        }
    }

    return 0;
}

static av_cold void deintguard_uninit(AVFilterContext *ctx)
{
    DeintGuardContext *s = ctx->priv;

    av_frame_free(&s->previous);
    if (s->record_fp) {
        fclose(s->record_fp);
        s->record_fp = NULL;
    }

    if (s->frames_seen) {
        av_log(ctx, AV_LOG_INFO,
               "deintguard: %" PRIu64 " frames; passthrough=%" PRIu64
               " weave=%" PRIu64 " adaptive=%" PRIu64 " spatial=%" PRIu64
               "; unknown_order=%" PRIu64 " mislabeled_progressive=%" PRIu64
               "; mean comb before=%.1f after=%.1f permille\n",
               s->frames_seen, s->count_passthrough, s->count_weave,
               s->count_adaptive, s->count_spatial, s->unknown_order,
               s->mislabeled_progressive,
               (double)s->comb_before_sum / s->frames_seen,
               (double)s->comb_after_sum / s->frames_seen);
    }
}

static int deintguard_config_output(AVFilterLink *outlink)
{
    AVFilterContext *ctx = outlink->src;
    DeintGuardContext *s = ctx->priv;
    FilterLink *inlink = ff_filter_link(ctx->inputs[0]);

    if (inlink->frame_rate.num <= 0 || inlink->frame_rate.den <= 0) {
        av_log(ctx, AV_LOG_WARNING,
               "Input frame rate is zero or unknown; frame-rate-independent "
               "motion and comb decisions continue without timing division\n");
    } else {
        av_log(ctx, AV_LOG_VERBOSE,
               "order=%s motion_low=%d comb_low=%d comb_high=%d block=%d "
               "frame_rate=%d/%d record=%s\n",
               ff_deint_guard_order_name(s->order_policy == DEINT_GUARD_ORDER_TFF ?
                                         DEINT_GUARD_ORDER_TOP_FIRST :
                                         s->order_policy == DEINT_GUARD_ORDER_BFF ?
                                         DEINT_GUARD_ORDER_BOTTOM_FIRST :
                                         DEINT_GUARD_ORDER_UNKNOWN),
               s->motion_low, s->comb_low, s->comb_high, s->block_size,
               inlink->frame_rate.num, inlink->frame_rate.den,
               s->record_file ? s->record_file : "(none)");
    }

    return 0;
}

static void fill_plane_description(DeintGuardPlane *plane,
                                   const AVFrame *frame, int plane_index,
                                   const AVPixFmtDescriptor *descriptor,
                                   int depth)
{
    int width = frame->width;
    int height = frame->height;

    if (plane_index == 1 || plane_index == 2) {
        width = AV_CEIL_RSHIFT(width, descriptor->log2_chroma_w);
        height = AV_CEIL_RSHIFT(height, descriptor->log2_chroma_h);
    }

    plane->src = frame->data[plane_index];
    plane->src_linesize = frame->linesize[plane_index];
    plane->width = width;
    plane->height = height;
    plane->depth = depth;
}

static int write_record_row(DeintGuardContext *s,
                            const DeintGuardDecision *decision)
{
    if (!s->record_fp)
        return 0;

    if (s->record_format == 0) {
        int written = fprintf(s->record_fp,
                              "%" PRIu64 ",%s,%u,%s,%" PRId64 ",%s,%s,"
                              "%u,%u,%s,%u\n",
                              decision->frame_index,
                              ff_deint_guard_order_name(decision->field_order),
                              decision->motion,
                              ff_deint_guard_action_name(decision->action),
                              decision->pts_us,
                              ff_deint_guard_order_name(decision->marker_order),
                              ff_deint_guard_order_name(decision->detected_order),
                              decision->comb_before, decision->comb_after,
                              ff_deint_guard_reason_name(decision->reason),
                              decision->active_blocks);
        if (written < 0 || ferror(s->record_fp))
            return AVERROR(EIO);
    } else {
        int written = fprintf(s->record_fp,
                              "{\"frame\":%" PRIu64 ",\"field_order\":\"%s\","
                              "\"motion\":%u,\"method\":\"%s\",\"pts_us\":%" PRId64 ","
                              "\"marker_order\":\"%s\",\"detected_order\":\"%s\","
                              "\"comb_before\":%u,\"comb_after\":%u,"
                              "\"reason\":\"%s\",\"active_blocks\":%u}\n",
                              decision->frame_index,
                              ff_deint_guard_order_name(decision->field_order),
                              decision->motion,
                              ff_deint_guard_action_name(decision->action),
                              decision->pts_us,
                              ff_deint_guard_order_name(decision->marker_order),
                              ff_deint_guard_order_name(decision->detected_order),
                              decision->comb_before, decision->comb_after,
                              ff_deint_guard_reason_name(decision->reason),
                              decision->active_blocks);
        if (written < 0 || ferror(s->record_fp))
            return AVERROR(EIO);
    }

    return 0;
}

static void attach_decision_metadata(AVFrame *frame,
                                     const DeintGuardDecision *decision)
{
    av_dict_set_int(&frame->metadata, "deintguard.frame",
                    (int64_t)decision->frame_index, 0);
    av_dict_set(&frame->metadata, "deintguard.field_order",
                ff_deint_guard_order_name(decision->field_order), 0);
    av_dict_set_int(&frame->metadata, "deintguard.motion",
                    decision->motion, 0);
    av_dict_set(&frame->metadata, "deintguard.method",
                ff_deint_guard_action_name(decision->action), 0);
    av_dict_set_int(&frame->metadata, "deintguard.comb_before",
                    decision->comb_before, 0);
    av_dict_set_int(&frame->metadata, "deintguard.comb_after",
                    decision->comb_after, 0);
    av_dict_set(&frame->metadata, "deintguard.reason",
                ff_deint_guard_reason_name(decision->reason), 0);
}

typedef struct DeintGuardRenderThreadData {
    const DeintGuardConfig *config;
    const DeintGuardFrame *frame;
    DeintGuardDecision *decision;
} DeintGuardRenderThreadData;

static int deintguard_render_plane_job(AVFilterContext *ctx, void *arg,
                                       int jobnr, int nb_jobs)
{
    DeintGuardRenderThreadData *thread_data = arg;

    return ff_deint_guard_render_plane(thread_data->config,
                                       thread_data->frame,
                                       thread_data->decision, jobnr);
}

static int deintguard_filter_frame(AVFilterLink *inlink, AVFrame *frame)
{
    AVFilterContext *ctx = inlink->dst;
    AVFilterLink *outlink = ctx->outputs[0];
    DeintGuardContext *s = ctx->priv;
    const AVPixFmtDescriptor *descriptor;
    FilterLink *in_filter_link = ff_filter_link(inlink);
    DeintGuardPlane planes[4] = {0};
    DeintGuardPlane previous_planes[4] = {0};
    DeintGuardFrame input = {0};
    DeintGuardFrame previous_frame = {0};
    DeintGuardTable table = {0};
    DeintGuardDecision *decision;
    AVFrame *out = frame;
    int depth;
    int nb_planes = 0;
    int p;
    int ret;

    if (ctx->is_disabled)
        return ff_filter_frame(outlink, frame);

    descriptor = av_pix_fmt_desc_get(frame->format);
    depth = descriptor ? descriptor->comp[0].depth : 8;
    for (p = 0; p < 4 && frame->data[p]; p++) {
        fill_plane_description(&planes[p], frame, p, descriptor, depth);
        nb_planes = p + 1;
    }

    input.planes = planes;
    input.nb_planes = nb_planes;
    input.index = s->frames_seen;
    input.pts_us = frame->pts == AV_NOPTS_VALUE ? DEINT_GUARD_NOPTS :
                   av_rescale_q(frame->pts, inlink->time_base, AV_TIME_BASE_Q);
    input.frame_rate_num = in_filter_link->frame_rate.num;
    input.frame_rate_den = in_filter_link->frame_rate.den;

    if (!(frame->flags & AV_FRAME_FLAG_INTERLACED)) {
        input.marker_order = DEINT_GUARD_ORDER_PROGRESSIVE;
    } else if (frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) {
        input.marker_order = DEINT_GUARD_ORDER_TOP_FIRST;
    } else {
        input.marker_order = DEINT_GUARD_ORDER_BOTTOM_FIRST;
    }

    if (s->previous && s->previous->format == frame->format &&
        s->previous->width == frame->width && s->previous->height == frame->height) {
        for (p = 0; p < nb_planes; p++)
            fill_plane_description(&previous_planes[p], s->previous, p,
                                   descriptor, depth);
        previous_frame.planes = previous_planes;
        previous_frame.nb_planes = nb_planes;
        input.previous = &previous_frame;
    }

    /* The complete frame/order/motion/method row is decided before rendering. */
    ret = ff_deint_guard_plan_table(&s->config, &input, 1, &table);
    if (ret < 0)
    {
        av_frame_free(&frame);
        return ret;
    }
    decision = &table.rows[0];

    if (decision->action == DEINT_GUARD_ACTION_ADAPTIVE ||
        decision->action == DEINT_GUARD_ACTION_SPATIAL) {
        DeintGuardPlane residual_plane;

        out = ff_get_video_buffer(outlink, frame->width, frame->height);
        if (!out) {
            ff_deint_guard_table_free(&table);
            av_frame_free(&frame);
            return AVERROR(ENOMEM);
        }
        ret = av_frame_copy_props(out, frame);
        if (ret < 0) {
            av_frame_free(&out);
            ff_deint_guard_table_free(&table);
            av_frame_free(&frame);
            return ret;
        }

        for (p = 0; p < nb_planes; p++) {
            planes[p].dst = out->data[p];
            planes[p].dst_linesize = out->linesize[p];
        }

        DeintGuardRenderThreadData render_data = {
            .config = &s->config,
            .frame = &input,
            .decision = decision,
        };
        int nb_render_jobs = FFMIN(nb_planes, ff_filter_get_nb_threads(ctx));

        ret = ff_filter_execute(ctx, deintguard_render_plane_job,
                                &render_data, NULL, nb_render_jobs);
        if (ret < 0) {
            av_frame_free(&out);
            ff_deint_guard_table_free(&table);
            av_frame_free(&frame);
            return ret;
        }

        residual_plane = planes[0];
        residual_plane.src = out->data[0];
        residual_plane.src_linesize = out->linesize[0];
        decision->comb_after = ff_deint_guard_comb_score(&residual_plane);
    } else {
        decision->comb_after = decision->comb_before;
    }

    out->flags &= ~(AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST);
    attach_decision_metadata(out, decision);

    ret = write_record_row(s, decision);
    if (ret < 0) {
        if (out != frame)
            av_frame_free(&out);
        av_frame_free(&frame);
        ff_deint_guard_table_free(&table);
        return ret;
    }

    s->frames_seen++;
    s->comb_before_sum += decision->comb_before;
    s->comb_after_sum += decision->comb_after;
    if (decision->marker_order == DEINT_GUARD_ORDER_UNKNOWN)
        s->unknown_order++;
    if (decision->reason == DEINT_GUARD_REASON_PROGRESSIVE_DETECTED)
        s->mislabeled_progressive++;
    switch (decision->action) {
    case DEINT_GUARD_ACTION_PASSTHROUGH: s->count_passthrough++; break;
    case DEINT_GUARD_ACTION_WEAVE:       s->count_weave++; break;
    case DEINT_GUARD_ACTION_ADAPTIVE:    s->count_adaptive++; break;
    case DEINT_GUARD_ACTION_SPATIAL:     s->count_spatial++; break;
    }

    av_frame_free(&s->previous);
    s->previous = av_frame_clone(frame);
    if (!s->previous) {
        if (out != frame)
            av_frame_free(&out);
        av_frame_free(&frame);
        ff_deint_guard_table_free(&table);
        return AVERROR(ENOMEM);
    }

    ret = ff_filter_frame(outlink, out);
    if (out != frame)
        av_frame_free(&frame);
    ff_deint_guard_table_free(&table);
    return ret;
}

static const AVFilterPad deintguard_inputs[] = {
    {
        .name = "default",
        .type = AVMEDIA_TYPE_VIDEO,
        .filter_frame = deintguard_filter_frame,
        .config_props = deintguard_config_output,
    },
};

const FFFilter ff_vf_deintguard = {
    .p.name        = "deintguard",
    .p.description = NULL_IF_CONFIG_SMALL(
        "Detect field order and motion, build a per-frame decision table, "
        "and reduce comb residual with motion-adaptive field reconstruction."),
    .p.priv_class  = &deintguard_class,
    .p.flags       = AVFILTER_FLAG_SUPPORT_TIMELINE_GENERIC |
                     AVFILTER_FLAG_SLICE_THREADS,
    .init          = deintguard_init,
    .uninit        = deintguard_uninit,
    .priv_size     = sizeof(DeintGuardContext),
    FILTER_INPUTS(deintguard_inputs),
    FILTER_OUTPUTS(ff_video_default_filterpad),
    FILTER_PIXFMTS_ARRAY(deintguard_pix_fmts),
};
