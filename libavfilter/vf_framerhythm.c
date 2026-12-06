/*
 * Frame-rhythm drop strategy weighted by picture type and motion.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "libavutil/common.h"
#include "libavutil/file_open.h"
#include "libavutil/frame.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

#include "avfilter.h"
#include "filters.h"
#include "frame_rhythm.h"
#include "video.h"

typedef struct FrameRhythmContext {
    const AVClass *class;

    double target_fps;
    double drop_ratio;
    double type_weight;
    double motion_weight;
    int protect_keyframes;
    int window_frames;
    char *record_file;
    int record_format;

    FILE *record_fp;
    FrameRhythmScheduler scheduler;
    AVFrame **queue;
    int nb_queue;
    int queue_capacity;
    AVFrame *motion_reference;

    uint64_t frames_seen;
    uint64_t frames_output;
    uint64_t frames_dropped;
} FrameRhythmContext;

#define OFFSET(x) offsetof(FrameRhythmContext, x)
#define FLAGS AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_FILTERING_PARAM

static const AVOption framerhythm_options[] = {
    { "fps", "target frame rate; when positive it derives drop_ratio from the input frame rate",
      OFFSET(target_fps), AV_OPT_TYPE_DOUBLE, { .dbl = 0.0 }, 0.0, 1000000.0, FLAGS },
    { "drop_ratio", "fraction of frames selected for dropping when fps is zero",
      OFFSET(drop_ratio), AV_OPT_TYPE_DOUBLE, { .dbl = 0.25 }, 0.0, 1.0, FLAGS },
    { "type_weight", "weight assigned to frame type importance",
      OFFSET(type_weight), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 }, 0.0, 10.0, FLAGS },
    { "motion_weight", "weight assigned to normalized motion importance",
      OFFSET(motion_weight), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 }, 0.0, 10.0, FLAGS },
    { "protect_keyframes", "keep keyframes out of the drop candidate set",
      OFFSET(protect_keyframes), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, FLAGS },
    { "window", "number of frames planned as one rhythm table before output",
      OFFSET(window_frames), AV_OPT_TYPE_INT, { .i64 = 30 }, 1, 10000, FLAGS },
    { "record", "write the frame/type/motion/drop table to this file",
      OFFSET(record_file), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, FLAGS },
    { "record_format", "record file format",
      OFFSET(record_format), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 1, FLAGS, .unit = "record_format" },
    { "csv", "comma-separated table", 0, AV_OPT_TYPE_CONST, { .i64 = 0 }, 0, 0, FLAGS, .unit = "record_format" },
    { "json", "JSON Lines table", 0, AV_OPT_TYPE_CONST, { .i64 = 1 }, 0, 0, FLAGS, .unit = "record_format" },
    { NULL }
};

AVFILTER_DEFINE_CLASS(framerhythm);

static const enum AVPixelFormat framerhythm_pix_fmts[] = {
    AV_PIX_FMT_YUV420P,  AV_PIX_FMT_YUV422P,  AV_PIX_FMT_YUV444P,
    AV_PIX_FMT_YUV410P,  AV_PIX_FMT_YUV411P,
    AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUVJ444P,
    AV_PIX_FMT_YUVJ411P, AV_PIX_FMT_YUVJ440P,
    AV_PIX_FMT_GRAY8,
    AV_PIX_FMT_YUV420P9,  AV_PIX_FMT_YUV422P9,  AV_PIX_FMT_YUV444P9,
    AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV422P10, AV_PIX_FMT_YUV444P10,
    AV_PIX_FMT_YUV420P12, AV_PIX_FMT_YUV422P12, AV_PIX_FMT_YUV444P12,
    AV_PIX_FMT_YUV420P14, AV_PIX_FMT_YUV422P14, AV_PIX_FMT_YUV444P14,
    AV_PIX_FMT_YUV420P16, AV_PIX_FMT_YUV422P16, AV_PIX_FMT_YUV444P16,
    AV_PIX_FMT_NONE
};

static av_cold int framerhythm_init(AVFilterContext *ctx)
{
    FrameRhythmContext *s = ctx->priv;

    if (s->record_file && s->record_file[0]) {
        s->record_fp = avpriv_fopen_utf8(s->record_file, "w");
        if (!s->record_fp) {
            av_log(ctx, AV_LOG_ERROR, "Cannot open frame rhythm record '%s': %s\n",
                   s->record_file, strerror(errno));
            return AVERROR(errno);
        }

        if (s->record_format == 0) {
            fputs("frame_index,pts_us,frame_type,is_key,motion,importance,"
                  "rhythm_slot,drop,reason\n", s->record_fp);
        }
    }

    return 0;
}

static av_cold void framerhythm_uninit(AVFilterContext *ctx)
{
    FrameRhythmContext *s = ctx->priv;

    for (int i = 0; i < s->nb_queue; i++)
        av_frame_free(&s->queue[i]);
    av_freep(&s->queue);
    av_frame_free(&s->motion_reference);

    if (s->record_fp) {
        fclose(s->record_fp);
        s->record_fp = NULL;
    }

    av_log(ctx, AV_LOG_INFO,
           "frame rhythm: %"PRIu64" frames in, %"PRIu64" output, "
           "%"PRIu64" dropped\n",
           s->frames_seen, s->frames_output, s->frames_dropped);
}

static int framerhythm_config_input(AVFilterLink *inlink)
{
    AVFilterContext *ctx = inlink->dst;
    FrameRhythmContext *s = ctx->priv;
    FilterLink *input_link = ff_filter_link(inlink);
    FrameRhythmConfig config;
    double source_fps = 0.0;
    double drop_ratio = s->drop_ratio;
    int ret;

    if (input_link->frame_rate.num > 0 && input_link->frame_rate.den > 0)
        source_fps = av_q2d(input_link->frame_rate);

    if (s->target_fps > 0.0) {
        if (source_fps > 0.0) {
            drop_ratio = 1.0 - s->target_fps / source_fps;
            if (drop_ratio < 0.0)
                drop_ratio = 0.0;
            else if (drop_ratio > 1.0)
                drop_ratio = 1.0;
        } else {
            av_log(ctx, AV_LOG_WARNING,
                   "Input frame rate is unknown; using drop_ratio=%.3f instead of fps=%.3f\n",
                   drop_ratio, s->target_fps);
        }
    }

    config = (FrameRhythmConfig) {
        .drop_ratio = drop_ratio,
        .type_weight = s->type_weight,
        .motion_weight = s->motion_weight,
        .protect_keyframes = s->protect_keyframes,
    };

    ret = ff_frame_rhythm_scheduler_init(&s->scheduler, &config);
    if (ret < 0)
        return ret;

    av_log(ctx, AV_LOG_VERBOSE,
           "window:%d drop_ratio:%.3f type_weight:%.3f motion_weight:%.3f "
           "protect_keyframes:%d source_fps:%.3f record:%s\n",
           s->window_frames, drop_ratio, s->type_weight, s->motion_weight,
           s->protect_keyframes, source_fps,
           s->record_file ? s->record_file : "(none)");

    return 0;
}

static int map_frame_type(enum AVPictureType picture_type, int is_key)
{
    switch (picture_type) {
    case AV_PICTURE_TYPE_I:  return FRAME_RHYTHM_TYPE_I;
    case AV_PICTURE_TYPE_P:  return FRAME_RHYTHM_TYPE_P;
    case AV_PICTURE_TYPE_B:  return FRAME_RHYTHM_TYPE_B;
    case AV_PICTURE_TYPE_S:  return FRAME_RHYTHM_TYPE_S;
    case AV_PICTURE_TYPE_SI: return FRAME_RHYTHM_TYPE_SI;
    case AV_PICTURE_TYPE_SP: return FRAME_RHYTHM_TYPE_SP;
    case AV_PICTURE_TYPE_BI: return FRAME_RHYTHM_TYPE_BI;
    default:                 return is_key ? FRAME_RHYTHM_TYPE_I
                                          : FRAME_RHYTHM_TYPE_UNKNOWN;
    }
}

static uint32_t measure_motion(const AVFrame *current, const AVFrame *reference)
{
    const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(current->format);
    int depth = descriptor ? descriptor->comp[0].depth : 8;
    int bytes_per_sample = depth > 8 ? 2 : 1;
    unsigned int maximum_sample = depth >= 16 ? 65535u : (1u << depth) - 1;
    uint64_t sum_absolute_difference = 0;
    uint64_t sample_count = 0;

    if (!reference || current->width != reference->width ||
        current->height != reference->height || current->format != reference->format ||
        !maximum_sample)
        return 0;

    for (int y = 0; y < current->height; y += 8) {
        for (int x = 0; x < current->width; x += 8) {
            int difference;

            if (bytes_per_sample == 1) {
                int current_sample = current->data[0][y * current->linesize[0] + x];
                int reference_sample = reference->data[0][y * reference->linesize[0] + x];
                difference = current_sample - reference_sample;
            } else {
                const uint8_t *current_pixel =
                    current->data[0] + y * current->linesize[0] + x * 2;
                const uint8_t *reference_pixel =
                    reference->data[0] + y * reference->linesize[0] + x * 2;
                difference = (int)AV_RN16(current_pixel) -
                             (int)AV_RN16(reference_pixel);
            }

            sum_absolute_difference += (uint64_t)(difference < 0 ? -difference : difference);
            sample_count++;
        }
    }

    if (!sample_count)
        return 0;

    uint64_t motion = sum_absolute_difference * 1000ULL /
                      (sample_count * maximum_sample);
    return (uint32_t)FFMIN(motion, 1000);
}

static int append_queued_frame(FrameRhythmContext *s, AVFrame *frame)
{
    if (s->nb_queue == s->queue_capacity) {
        int new_capacity = s->queue_capacity ? s->queue_capacity * 2 : 32;
        AVFrame **new_queue = av_realloc_array(s->queue, new_capacity,
                                               sizeof(*new_queue));
        if (!new_queue)
            return AVERROR(ENOMEM);
        s->queue = new_queue;
        s->queue_capacity = new_capacity;
    }

    s->queue[s->nb_queue++] = frame;
    return 0;
}

static int write_record_row(FrameRhythmContext *s,
                            const FrameRhythmRecord *row)
{
    if (!s->record_fp)
        return 0;

    if (s->record_format == 0) {
        int written = fprintf(s->record_fp,
                              "%"PRIu64",%"PRId64",%s,%d,%u,%u,%d,%d,%s\n",
                              row->frame_index, row->pts_us,
                              ff_frame_rhythm_type_name(row->type),
                              row->key, row->motion, row->importance,
                              row->rhythm_slot, row->drop,
                              ff_frame_rhythm_reason_name(row->reason));
        if (written < 0 || ferror(s->record_fp))
            return AVERROR(EIO);
    } else {
        int written = fprintf(s->record_fp,
                              "{\"frame_index\":%" PRIu64 ",\"pts_us\":%" PRId64 ","
                              "\"frame_type\":\"%s\",\"is_key\":%d,\"motion\":%u,"
                              "\"importance\":%u,\"rhythm_slot\":%d,\"drop\":%d,"
                              "\"reason\":\"%s\"}\n",
                              row->frame_index, row->pts_us,
                              ff_frame_rhythm_type_name(row->type),
                              row->key, row->motion, row->importance,
                              row->rhythm_slot, row->drop,
                              ff_frame_rhythm_reason_name(row->reason));
        if (written < 0 || ferror(s->record_fp))
            return AVERROR(EIO);
    }

    return 0;
}

static void discard_queue(FrameRhythmContext *s)
{
    for (int i = 0; i < s->nb_queue; i++)
        av_frame_free(&s->queue[i]);
    s->nb_queue = 0;
}

static int process_batch(AVFilterContext *ctx, AVFilterLink *inlink,
                         AVFilterLink *outlink)
{
    FrameRhythmContext *s = ctx->priv;
    size_t nb_frames = (size_t)s->nb_queue;
    FrameRhythmFrame *inputs = av_calloc(nb_frames, sizeof(*inputs));
    FrameRhythmTable table = {0};
    AVFrame *motion_reference = NULL;
    int ret;

    if (!inputs) {
        discard_queue(s);
        return AVERROR(ENOMEM);
    }

    for (size_t i = 0; i < nb_frames; i++) {
        AVFrame *frame = s->queue[i];
        const AVFrame *motion_source = i == 0 ? s->motion_reference
                                              : s->queue[i - 1];
        int is_key = !!(frame->flags & AV_FRAME_FLAG_KEY);
        int64_t pts_us = frame->pts == AV_NOPTS_VALUE ?
            FRAME_RHYTHM_NOPTS :
            av_rescale_q(frame->pts, inlink->time_base, AV_TIME_BASE_Q);

        inputs[i] = (FrameRhythmFrame) {
            .index = (int64_t)(s->frames_seen + (uint64_t)i),
            .pts_us = pts_us,
            .type = map_frame_type(frame->pict_type, is_key),
            .key = is_key,
            .motion = measure_motion(frame, motion_source),
        };
    }

    ret = ff_frame_rhythm_scheduler_plan(&s->scheduler, inputs, nb_frames, &table);
    if (ret < 0) {
        av_freep(&inputs);
        discard_queue(s);
        return ret;
    }

    for (size_t i = 0; i < table.nb_rows; i++) {
        ret = write_record_row(s, &table.rows[i]);
        if (ret < 0) {
            ff_frame_rhythm_table_free(&table);
            av_freep(&inputs);
            discard_queue(s);
            return ret;
        }
    }

    if (nb_frames > 0) {
        motion_reference = av_frame_alloc();
        if (!motion_reference) {
            ff_frame_rhythm_table_free(&table);
            av_freep(&inputs);
            discard_queue(s);
            return AVERROR(ENOMEM);
        }
        ret = av_frame_ref(motion_reference, s->queue[nb_frames - 1]);
        if (ret < 0) {
            av_frame_free(&motion_reference);
            ff_frame_rhythm_table_free(&table);
            av_freep(&inputs);
            discard_queue(s);
            return ret;
        }
    }

    for (size_t i = 0; i < nb_frames; i++) {
        AVFrame *frame = s->queue[i];
        s->queue[i] = NULL;

        if (table.rows[i].drop) {
            av_frame_free(&frame);
            s->frames_dropped++;
            continue;
        }

        ret = ff_filter_frame(outlink, frame);
        if (ret < 0) {
            av_frame_free(&motion_reference);
            ff_frame_rhythm_table_free(&table);
            av_freep(&inputs);
            for (size_t j = i + 1; j < nb_frames; j++)
                av_frame_free(&s->queue[j]);
            s->nb_queue = 0;
            return ret;
        }
        s->frames_output++;
    }

    av_frame_free(&s->motion_reference);
    s->motion_reference = motion_reference;

    s->frames_seen += nb_frames;
    s->nb_queue = 0;
    ff_frame_rhythm_table_free(&table);
    av_freep(&inputs);
    return 0;
}

static int framerhythm_activate(AVFilterContext *ctx)
{
    FrameRhythmContext *s = ctx->priv;
    AVFilterLink *inlink = ctx->inputs[0];
    AVFilterLink *outlink = ctx->outputs[0];
    int status = 0;
    int64_t status_pts = AV_NOPTS_VALUE;
    int ret;

    FF_FILTER_FORWARD_STATUS_BACK(outlink, inlink);

    while (s->nb_queue < s->window_frames &&
           ff_inlink_check_available_frame(inlink)) {
        AVFrame *frame = NULL;

        ret = ff_inlink_consume_frame(inlink, &frame);
        if (ret < 0)
            return ret;
        if (ret == 0)
            break;

        ret = append_queued_frame(s, frame);
        if (ret < 0) {
            av_frame_free(&frame);
            return ret;
        }
    }

    if (s->nb_queue >= s->window_frames) {
        ret = process_batch(ctx, inlink, outlink);
        if (ret < 0)
            return ret;
    }

    ret = ff_inlink_acknowledge_status(inlink, &status, &status_pts);
    if (ret > 0) {
        if (s->nb_queue > 0) {
            ret = process_batch(ctx, inlink, outlink);
            if (ret < 0)
                return ret;
        }
        ff_outlink_set_status(outlink, status, status_pts);
        return 0;
    }
    if (ret < 0)
        return ret;

    if (s->nb_queue < s->window_frames)
        FF_FILTER_FORWARD_WANTED(outlink, inlink);

    return 0;
}

static const AVFilterPad framerhythm_inputs[] = {
    {
        .name = "default",
        .type = AVMEDIA_TYPE_VIDEO,
        .config_props = framerhythm_config_input,
    },
};

const FFFilter ff_vf_framerhythm = {
    .p.name        = "framerhythm",
    .p.description = NULL_IF_CONFIG_SMALL(
        "Drop frames with a type- and motion-weighted rhythm strategy and record the decisions."),
    .p.priv_class  = &framerhythm_class,
    .p.flags       = AVFILTER_FLAG_METADATA_ONLY,
    .init          = framerhythm_init,
    .uninit        = framerhythm_uninit,
    .priv_size     = sizeof(FrameRhythmContext),
    .activate      = framerhythm_activate,
    FILTER_INPUTS(framerhythm_inputs),
    FILTER_OUTPUTS(ff_video_default_filterpad),
    FILTER_PIXFMTS_ARRAY(framerhythm_pix_fmts),
};
