/*
 * HDR (PQ/HLG) to SDR BT.709 conversion with metadata-safe tone mapping.
 */

#include <inttypes.h>
#include <math.h>
#include <string.h>

#include "libavutil/frame.h"
#include "libavutil/hdr_dynamic_metadata.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mastering_display_metadata.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"
#include "libavutil/csp.h"
#include "libavutil/time.h"

#include "avfilter.h"
#include "colorspace.h"
#include "filters.h"
#include "formats.h"
#include "video.h"

#define HDR2SDR_LUT_SIZE 4096
#define HDR2SDR_SDR_WHITE_NITS 100.0

enum HDR2SDRTransferMode {
    HDR2SDR_TRC_AUTO = 0,
    HDR2SDR_TRC_PQ,
    HDR2SDR_TRC_HLG,
    HDR2SDR_TRC_BT709,
    HDR2SDR_TRC_NB,
};

typedef struct HDR2SDRContext {
    const AVClass *class;

    int transfer_mode;
    double peak_override;
    double exposure;
    double knee;
    int report;

    int effective_trc;
    int is_hdr;
    int yuv_csp;
    enum AVColorPrimaries primaries;
    int full_range;
    int semi_planar;
    int depth;
    int code_shift;
    int chroma_shift_w;
    int chroma_shift_h;
    int chroma_width;
    int chroma_height;

    double yuv2rgb[3][3];
    double rgb2yuv_out[3][3];
    double gamut[3][3];
    int gamut_valid;

    float linear_lut[HDR2SDR_LUT_SIZE];
    float encode_lut[HDR2SDR_LUT_SIZE];
    float hlg_ootf_lut[HDR2SDR_LUT_SIZE];
    int lut_trc;
    double lut_peak;

    uint64_t frame_count;
    int64_t process_us;
} HDR2SDRContext;

typedef struct HDR2SDRThreadData {
    AVFrame *in;
    AVFrame *out;
    HDR2SDRContext *s;
} HDR2SDRThreadData;

#define OFFSET(x) offsetof(HDR2SDRContext, x)
#define FLAGS AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_FILTERING_PARAM

static const AVOption hdr2sdr_options[] = {
    { "transfer", "input transfer characteristic", OFFSET(transfer_mode),
      AV_OPT_TYPE_INT, { .i64 = HDR2SDR_TRC_AUTO },
      HDR2SDR_TRC_AUTO, HDR2SDR_TRC_NB - 1, FLAGS, .unit = "transfer" },
    { "auto",   "detect PQ, HLG, or SDR transfer from frame metadata",
      0, AV_OPT_TYPE_CONST, { .i64 = HDR2SDR_TRC_AUTO }, 0, 0, FLAGS, .unit = "transfer" },
    { "pq",     "SMPTE ST 2084 PQ",
      0, AV_OPT_TYPE_CONST, { .i64 = HDR2SDR_TRC_PQ }, 0, 0, FLAGS, .unit = "transfer" },
    { "hlg",    "ITU-R BT.2100 HLG",
      0, AV_OPT_TYPE_CONST, { .i64 = HDR2SDR_TRC_HLG }, 0, 0, FLAGS, .unit = "transfer" },
    { "bt709",  "BT.709 / sRGB SDR transfer",
      0, AV_OPT_TYPE_CONST, { .i64 = HDR2SDR_TRC_BT709 }, 0, 0, FLAGS, .unit = "transfer" },

    { "peak", "HDR peak luminance in nits used for HLG conversion and reporting",
      OFFSET(peak_override), AV_OPT_TYPE_DOUBLE, { .dbl = 0.0 }, 0.0, 100000.0, FLAGS },
    { "exposure", "linear exposure multiplier applied before highlight compression",
      OFFSET(exposure), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 }, 0.25, 4.0, FLAGS },
    { "knee", "linear level (relative to 100 nits) where highlight rolloff begins",
      OFFSET(knee), AV_OPT_TYPE_DOUBLE, { .dbl = 0.75 }, 0.10, 0.95, FLAGS },
    { "report", "log the resolved metadata plan and average processing time",
      OFFSET(report), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, FLAGS },
    { NULL }
};

AVFILTER_DEFINE_CLASS(hdr2sdr);

static av_cold int hdr2sdr_init(AVFilterContext *ctx)
{
    HDR2SDRContext *s = ctx->priv;
    av_csp_trc_function encode = av_csp_trc_func_from_id(AVCOL_TRC_BT709);

    s->lut_trc = -1;
    s->lut_peak = -1.0;

    for (int i = 0; i < HDR2SDR_LUT_SIZE; i++) {
        double value = (double)i / (HDR2SDR_LUT_SIZE - 1);
        s->encode_lut[i] = (float)encode(value);
    }

    return 0;
}

static av_cold void hdr2sdr_uninit(AVFilterContext *ctx)
{
    HDR2SDRContext *s = ctx->priv;

    if (s->report && s->frame_count > 0) {
        av_log(ctx, AV_LOG_INFO,
               "hdr2sdr: %" PRIu64 " frames, average %.3f ms per frame\n",
               s->frame_count,
               (double)s->process_us / 1000.0 / (double)s->frame_count);
    }
}

static int has_hdr_side_data(const AVFrame *frame)
{
    static const enum AVFrameSideDataType types[] = {
        AV_FRAME_DATA_MASTERING_DISPLAY_METADATA,
        AV_FRAME_DATA_CONTENT_LIGHT_LEVEL,
        AV_FRAME_DATA_DYNAMIC_HDR_PLUS,
        AV_FRAME_DATA_DYNAMIC_HDR_SMPTE_2094_APP5,
        AV_FRAME_DATA_DYNAMIC_HDR_VIVID,
        AV_FRAME_DATA_DOVI_RPU_BUFFER,
        AV_FRAME_DATA_DOVI_METADATA,
    };

    for (size_t i = 0; i < FF_ARRAY_ELEMS(types); i++) {
        if (av_frame_get_side_data(frame, types[i]))
            return 1;
    }
    return 0;
}

static double valid_luminance(double value)
{
    return isfinite(value) && value >= 1.0 && value <= 100000.0 ? value : 0.0;
}

static double resolve_peak_nits(HDR2SDRContext *s, AVFilterContext *ctx,
                                 const AVFrame *frame)
{
    AVFrameSideData *side_data;
    double peak = 0.0;

    if (s->peak_override > 0.0)
        return valid_luminance(s->peak_override) ? s->peak_override : 1000.0;

    side_data = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    if (side_data && side_data->size >= sizeof(AVMasteringDisplayMetadata)) {
        const AVMasteringDisplayMetadata *metadata =
            (const AVMasteringDisplayMetadata *)side_data->data;
        if (metadata->has_luminance && metadata->max_luminance.den > 0)
            peak = valid_luminance(av_q2d(metadata->max_luminance));
    }

    side_data = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    if (!peak && side_data && side_data->size >= sizeof(AVContentLightMetadata)) {
        const AVContentLightMetadata *metadata =
            (const AVContentLightMetadata *)side_data->data;
        if (metadata->MaxCLL >= 1 && metadata->MaxCLL <= 100000)
            peak = metadata->MaxCLL;
    }

    side_data = av_frame_get_side_data(frame, AV_FRAME_DATA_DYNAMIC_HDR_PLUS);
    if (!peak && side_data && side_data->size >= sizeof(AVDynamicHDRPlus)) {
        const AVDynamicHDRPlus *metadata =
            (const AVDynamicHDRPlus *)side_data->data;
        AVRational maxscl = { 0, 1 };

        if (metadata->num_windows >= 1 && metadata->num_windows <= 3) {
            for (int i = 0; i < 3; i++) {
                if (metadata->params[0].maxscl[i].num > 0 &&
                    metadata->params[0].maxscl[i].den > 0 &&
                    av_cmp_q(metadata->params[0].maxscl[i], maxscl) > 0)
                    maxscl = metadata->params[0].maxscl[i];
            }
            if (maxscl.num > 0)
                peak = valid_luminance(av_q2d(maxscl) * 10000.0);
        }
    }

    if (!peak) {
        peak = s->effective_trc == AVCOL_TRC_ARIB_STD_B67 ? 1000.0 : 10000.0;
        av_log(ctx, AV_LOG_DEBUG,
               "hdr2sdr: missing or invalid peak metadata, using %.0f nits\n", peak);
    }

    return peak;
}

static int resolve_transfer(HDR2SDRContext *s, const AVFrame *frame)
{
    switch (s->transfer_mode) {
    case HDR2SDR_TRC_PQ:
        return AVCOL_TRC_SMPTE2084;
    case HDR2SDR_TRC_HLG:
        return AVCOL_TRC_ARIB_STD_B67;
    case HDR2SDR_TRC_BT709:
        return AVCOL_TRC_BT709;
    default:
        break;
    }

    if (frame->color_trc == AVCOL_TRC_SMPTE2084 ||
        frame->color_trc == AVCOL_TRC_ARIB_STD_B67)
        return frame->color_trc;

    if (frame->color_trc > AVCOL_TRC_UNSPECIFIED &&
        frame->color_trc < AVCOL_TRC_NB &&
        av_csp_trc_func_inv_from_id(frame->color_trc))
        return frame->color_trc;

    if (has_hdr_side_data(frame) ||
        (frame->color_primaries == AVCOL_PRI_BT2020 &&
         frame->colorspace == AVCOL_SPC_BT2020_NCL))
        return AVCOL_TRC_SMPTE2084;

    return AVCOL_TRC_BT709;
}

static int resolve_yuv_csp(const HDR2SDRContext *s, const AVFrame *frame)
{
    switch (frame->colorspace) {
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
    case AVCOL_SPC_BT709:
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        return frame->colorspace;
    default:
        if (frame->color_primaries == AVCOL_PRI_BT2020 ||
            s->is_hdr)
            return AVCOL_SPC_BT2020_NCL;
        if (frame->color_primaries == AVCOL_PRI_BT709)
            return AVCOL_SPC_BT709;
        if (frame->height >= 720)
            return AVCOL_SPC_BT709;
        return AVCOL_SPC_BT470BG;
    }
}

static enum AVColorPrimaries resolve_primaries(HDR2SDRContext *s,
                                               const AVFrame *frame)
{
    if (s->is_hdr) {
        if (frame->color_primaries == AVCOL_PRI_BT709)
            return AVCOL_PRI_BT709;
        if (av_csp_primaries_desc_from_id(frame->color_primaries))
            return frame->color_primaries;
        return AVCOL_PRI_BT2020;
    }

    if (av_csp_primaries_desc_from_id(frame->color_primaries))
        return frame->color_primaries;
    if (s->yuv_csp == AVCOL_SPC_BT2020_NCL ||
        s->yuv_csp == AVCOL_SPC_BT2020_CL)
        return AVCOL_PRI_BT2020;
    if (s->yuv_csp == AVCOL_SPC_BT470BG)
        return AVCOL_PRI_BT470BG;
    if (s->yuv_csp == AVCOL_SPC_SMPTE170M)
        return AVCOL_PRI_SMPTE170M;
    return AVCOL_PRI_BT709;
}

static void build_gamut_matrix(HDR2SDRContext *s)
{
    const AVColorPrimariesDesc *source =
        av_csp_primaries_desc_from_id(s->primaries);
    const AVColorPrimariesDesc *target =
        av_csp_primaries_desc_from_id(AVCOL_PRI_BT709);
    double source_xyz[3][3];
    double target_xyz[3][3];
    double xyz_to_target[3][3];

    s->gamut_valid = 0;
    if (!source || !target || s->primaries == AVCOL_PRI_BT709)
        return;

    ff_fill_rgb2xyz_table(&source->prim, &source->wp, source_xyz);
    ff_fill_rgb2xyz_table(&target->prim, &target->wp, target_xyz);
    ff_matrix_invert_3x3(target_xyz, xyz_to_target);

    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            s->gamut[row][col] = 0.0;
            for (int k = 0; k < 3; k++)
                s->gamut[row][col] += xyz_to_target[row][k] * source_xyz[k][col];
        }
    }
    s->gamut_valid = 1;
}

static void update_transfer_luts(HDR2SDRContext *s, int transfer, double peak)
{
    av_csp_trc_function inverse;

    if (s->lut_trc == transfer &&
        (transfer != AVCOL_TRC_ARIB_STD_B67 || fabs(s->lut_peak - peak) < 1e-6))
        return;

    inverse = av_csp_trc_func_inv_from_id(transfer);
    for (int i = 0; i < HDR2SDR_LUT_SIZE; i++) {
        double encoded = (double)i / (HDR2SDR_LUT_SIZE - 1);
        double linear = inverse ? inverse(encoded) : encoded;

        if (transfer == AVCOL_TRC_SMPTE2084)
            linear /= HDR2SDR_SDR_WHITE_NITS;
        s->linear_lut[i] = (float)linear;
    }

    if (transfer == AVCOL_TRC_ARIB_STD_B67) {
        double gamma = FFMAX(1.2 + 0.42 * log10(peak / 1000.0), 1.0);
        double peak_relative = peak / HDR2SDR_SDR_WHITE_NITS;

        for (int i = 0; i < HDR2SDR_LUT_SIZE; i++) {
            double luma = (double)i / (HDR2SDR_LUT_SIZE - 1);
            s->hlg_ootf_lut[i] =
                (float)(peak_relative * pow(luma, gamma - 1.0));
        }
    }

    s->lut_trc = transfer;
    s->lut_peak = peak;
}

static int prepare_frame(HDR2SDRContext *s, AVFilterContext *ctx, AVFrame *frame)
{
    const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(frame->format);
    const AVLumaCoefficients *luma;
    double rgb2yuv[3][3];
    double peak;

    if (!descriptor || !(descriptor->flags & AV_PIX_FMT_FLAG_PLANAR) ||
        descriptor->nb_components < 3 || descriptor->comp[0].depth > 12)
        return AVERROR(EINVAL);

    s->depth = descriptor->comp[0].depth;
    s->code_shift = descriptor->comp[0].shift;
    s->semi_planar = frame->format == AV_PIX_FMT_NV12 ||
                     frame->format == AV_PIX_FMT_P010LE;
    s->full_range = frame->color_range == AVCOL_RANGE_JPEG ||
                    frame->format == AV_PIX_FMT_YUVJ420P ||
                    frame->format == AV_PIX_FMT_YUVJ422P ||
                    frame->format == AV_PIX_FMT_YUVJ444P;
    s->chroma_shift_w = descriptor->log2_chroma_w;
    s->chroma_shift_h = descriptor->log2_chroma_h;
    s->chroma_width = AV_CEIL_RSHIFT(frame->width, descriptor->log2_chroma_w);
    s->chroma_height = AV_CEIL_RSHIFT(frame->height, descriptor->log2_chroma_h);

    s->effective_trc = resolve_transfer(s, frame);
    s->is_hdr = s->effective_trc == AVCOL_TRC_SMPTE2084 ||
                s->effective_trc == AVCOL_TRC_ARIB_STD_B67;
    s->yuv_csp = resolve_yuv_csp(s, frame);
    s->primaries = resolve_primaries(s, frame);

    luma = av_csp_luma_coeffs_from_avcsp(s->yuv_csp);
    if (!luma)
        luma = av_csp_luma_coeffs_from_avcsp(AVCOL_SPC_BT2020_NCL);
    ff_fill_rgb2yuv_table(luma, rgb2yuv);
    ff_matrix_invert_3x3(rgb2yuv, s->yuv2rgb);

    luma = av_csp_luma_coeffs_from_avcsp(AVCOL_SPC_BT709);
    ff_fill_rgb2yuv_table(luma, s->rgb2yuv_out);

    build_gamut_matrix(s);
    peak = resolve_peak_nits(s, ctx, frame);
    update_transfer_luts(s, s->effective_trc, peak);

    if (s->report && s->frame_count == 0) {
        av_log(ctx, AV_LOG_INFO,
               "hdr2sdr plan: transfer=%s primaries=%s matrix=%s range=%s depth=%d peak=%.1f nits knee=%.2f exposure=%.2f\n",
               av_color_transfer_name(s->effective_trc),
               av_color_primaries_name(s->primaries),
               av_color_space_name(s->yuv_csp),
               s->full_range ? "full" : "limited",
               s->depth, peak, s->knee, s->exposure);
    }

    return 0;
}

static inline float lut_interpolated(const float *lut, double value)
{
    int index;

    if (value <= 0.0)
        return lut[0];
    if (value >= 1.0)
        return lut[HDR2SDR_LUT_SIZE - 1];

    index = (int)(value * (HDR2SDR_LUT_SIZE - 1) + 0.5);
    return lut[index];
}

static inline double read_luma_code(const HDR2SDRContext *s, const AVFrame *frame,
                                    int x, int y)
{
    const uint8_t *row = frame->data[0] + (ptrdiff_t)y * frame->linesize[0];
    int code;

    if (s->depth == 8) {
        code = row[x];
    } else {
        code = AV_RL16(row + 2 * x) >> s->code_shift;
    }

    if (s->full_range)
        return code / (double)((1 << s->depth) - 1);

    int shift = s->depth - 8;
    return (code - (16 << shift)) / (219.0 * (1 << shift));
}

static inline double read_chroma_code(const HDR2SDRContext *s, const AVFrame *frame,
                                      int plane, int x, int y)
{
    int chroma_x = FFMIN(x >> s->chroma_shift_w, s->chroma_width - 1);
    int chroma_y = FFMIN(y >> s->chroma_shift_h, s->chroma_height - 1);
    const int chroma_plane = s->semi_planar ? 1 : plane;
    const uint8_t *row = frame->data[chroma_plane] +
                         (ptrdiff_t)chroma_y * frame->linesize[chroma_plane];
    int code;

    if (s->semi_planar) {
        int component = 2 * chroma_x + (plane == 2);
        if (s->depth == 8)
            code = row[component];
        else
            code = AV_RL16(row + 2 * component) >> s->code_shift;
    } else if (s->depth == 8) {
        code = row[chroma_x];
    } else {
        code = AV_RL16(row + 2 * chroma_x) >> s->code_shift;
    }

    if (s->full_range)
        return (code - (1 << (s->depth - 1))) /
               (double)((1 << s->depth) - 1);

    int shift = s->depth - 8;
    return (code - (128 << shift)) / (224.0 * (1 << shift));
}

static inline double highlight_curve(double value, double knee)
{
    double excess;

    if (value <= knee)
        return value;

    excess = value - knee;
    return knee + (1.0 - knee) * excess / ((1.0 - knee) + excess);
}

static int hdr2sdr_slice(AVFilterContext *ctx, void *arg, int jobnr, int nb_jobs)
{
    HDR2SDRThreadData *thread_data = arg;
    HDR2SDRContext *s = thread_data->s;
    const AVFrame *in = thread_data->in;
    AVFrame *out = thread_data->out;
    int chroma_height = AV_CEIL_RSHIFT(out->height, 1);
    int chroma_width = AV_CEIL_RSHIFT(out->width, 1);
    int slice_start = ff_slice_pos(chroma_height, jobnr, nb_jobs);
    int slice_end = ff_slice_pos(chroma_height, jobnr + 1, nb_jobs);

    for (int chroma_y = slice_start; chroma_y < slice_end; chroma_y++) {
        int y_start = chroma_y * 2;
        int y_end = FFMIN(out->height, y_start + 2);
        uint8_t *cb_row = out->data[1] + (ptrdiff_t)chroma_y * out->linesize[1];
        uint8_t *cr_row = out->data[2] + (ptrdiff_t)chroma_y * out->linesize[2];

        for (int chroma_x = 0; chroma_x < chroma_width; chroma_x++) {
            int x_start = chroma_x * 2;
            int x_end = FFMIN(out->width, x_start + 2);
            double cb_sum = 0.0;
            double cr_sum = 0.0;
            int sample_count = 0;

            for (int y = y_start; y < y_end; y++) {
                uint8_t *y_row = out->data[0] + (ptrdiff_t)y * out->linesize[0];

                for (int x = x_start; x < x_end; x++) {
                    double yuv[3];
                    double encoded_rgb[3];
                    double linear_rgb[3];
                    double output_rgb[3];
                    double output_yuv[3];
                    double maximum;
                    double mapped;
                    double scale;
                    int y_code;

                    yuv[0] = read_luma_code(s, in, x, y);
                    yuv[1] = read_chroma_code(s, in, 1, x, y);
                    yuv[2] = read_chroma_code(s, in, 2, x, y);

                    for (int component = 0; component < 3; component++) {
                        encoded_rgb[component] =
                            s->yuv2rgb[component][0] * yuv[0] +
                            s->yuv2rgb[component][1] * yuv[1] +
                            s->yuv2rgb[component][2] * yuv[2];
                        encoded_rgb[component] = av_clipd(encoded_rgb[component], 0.0, 1.0);
                        linear_rgb[component] =
                            lut_interpolated(s->linear_lut, encoded_rgb[component]);
                    }

                    if (s->effective_trc == AVCOL_TRC_ARIB_STD_B67) {
                        double luma = 0.2627 * linear_rgb[0] +
                                      0.6780 * linear_rgb[1] +
                                      0.0593 * linear_rgb[2];
                        double ootf = lut_interpolated(s->hlg_ootf_lut,
                                                       av_clipd(luma, 0.0, 1.0));
                        for (int component = 0; component < 3; component++)
                            linear_rgb[component] *= ootf;
                    }

                    if (s->gamut_valid) {
                        double converted[3] = {
                            s->gamut[0][0] * linear_rgb[0] +
                            s->gamut[0][1] * linear_rgb[1] +
                            s->gamut[0][2] * linear_rgb[2],
                            s->gamut[1][0] * linear_rgb[0] +
                            s->gamut[1][1] * linear_rgb[1] +
                            s->gamut[1][2] * linear_rgb[2],
                            s->gamut[2][0] * linear_rgb[0] +
                            s->gamut[2][1] * linear_rgb[1] +
                            s->gamut[2][2] * linear_rgb[2],
                        };
                        memcpy(linear_rgb, converted, sizeof(converted));
                    }

                    if (s->is_hdr) {
                        maximum = FFMAX(FFMAX(linear_rgb[0], linear_rgb[1]),
                                        linear_rgb[2]) * s->exposure;
                        mapped = highlight_curve(FFMAX(maximum, 0.0), s->knee);
                        scale = maximum > 1e-12 ? mapped / maximum : 0.0;
                        for (int component = 0; component < 3; component++)
                            linear_rgb[component] *= scale;
                    }

                    for (int component = 0; component < 3; component++)
                        output_rgb[component] =
                            lut_interpolated(s->encode_lut, linear_rgb[component]);

                    for (int component = 0; component < 3; component++) {
                        output_yuv[component] =
                            s->rgb2yuv_out[component][0] * output_rgb[0] +
                            s->rgb2yuv_out[component][1] * output_rgb[1] +
                            s->rgb2yuv_out[component][2] * output_rgb[2];
                    }

                    y_code = (int)lround(16.0 + 219.0 * output_yuv[0]);
                    y_row[x] = av_clip_uint8(y_code);
                    cb_sum += output_yuv[1];
                    cr_sum += output_yuv[2];
                    sample_count++;
                }
            }

            cb_row[chroma_x] = av_clip_uint8(lround(128.0 + 224.0 * cb_sum / sample_count));
            cr_row[chroma_x] = av_clip_uint8(lround(128.0 + 224.0 * cr_sum / sample_count));
        }
    }

    return 0;
}

static void remove_hdr_side_data(AVFrame *frame)
{
    static const enum AVFrameSideDataType types[] = {
        AV_FRAME_DATA_MASTERING_DISPLAY_METADATA,
        AV_FRAME_DATA_CONTENT_LIGHT_LEVEL,
        AV_FRAME_DATA_DYNAMIC_HDR_PLUS,
        AV_FRAME_DATA_DYNAMIC_HDR_SMPTE_2094_APP5,
        AV_FRAME_DATA_DYNAMIC_HDR_VIVID,
        AV_FRAME_DATA_DOVI_RPU_BUFFER,
        AV_FRAME_DATA_DOVI_METADATA,
        AV_FRAME_DATA_ICC_PROFILE,
    };

    for (size_t i = 0; i < FF_ARRAY_ELEMS(types); i++)
        av_frame_remove_side_data(frame, types[i]);
}

static int hdr2sdr_filter_frame(AVFilterLink *inlink, AVFrame *frame)
{
    AVFilterContext *ctx = inlink->dst;
    HDR2SDRContext *s = ctx->priv;
    AVFilterLink *outlink = ctx->outputs[0];
    HDR2SDRThreadData thread_data;
    AVFrame *out;
    int ret;
    int64_t start = av_gettime_relative();
    int nb_jobs;

    ret = prepare_frame(s, ctx, frame);
    if (ret < 0) {
        av_frame_free(&frame);
        return ret;
    }

    out = ff_get_video_buffer(outlink, outlink->w, outlink->h);
    if (!out) {
        av_frame_free(&frame);
        return AVERROR(ENOMEM);
    }

    ret = av_frame_copy_props(out, frame);
    if (ret < 0) {
        av_frame_free(&out);
        av_frame_free(&frame);
        return ret;
    }

    remove_hdr_side_data(out);
    out->format = AV_PIX_FMT_YUV420P;
    out->width = outlink->w;
    out->height = outlink->h;
    out->color_primaries = AVCOL_PRI_BT709;
    out->color_trc = AVCOL_TRC_BT709;
    out->colorspace = AVCOL_SPC_BT709;
    out->color_range = AVCOL_RANGE_MPEG;
    if (out->chroma_location == AVCHROMA_LOC_UNSPECIFIED)
        out->chroma_location = AVCHROMA_LOC_LEFT;

    thread_data.in = frame;
    thread_data.out = out;
    thread_data.s = s;
    nb_jobs = FFMIN(FFMAX(1, ff_filter_get_nb_threads(ctx)),
                    AV_CEIL_RSHIFT(out->height, 1));
    ff_filter_execute(ctx, hdr2sdr_slice, &thread_data, NULL, nb_jobs);

    s->frame_count++;
    s->process_us += av_gettime_relative() - start;

    av_frame_free(&frame);
    return ff_filter_frame(outlink, out);
}

static int hdr2sdr_query_formats(const AVFilterContext *ctx,
                                AVFilterFormatsConfig **cfg_in,
                                AVFilterFormatsConfig **cfg_out)
{
    static const enum AVPixelFormat input_formats[] = {
        AV_PIX_FMT_YUV420P,
        AV_PIX_FMT_YUV422P,
        AV_PIX_FMT_YUV444P,
        AV_PIX_FMT_NV12,
        AV_PIX_FMT_YUV420P10LE,
        AV_PIX_FMT_YUV422P10LE,
        AV_PIX_FMT_YUV444P10LE,
        AV_PIX_FMT_P010LE,
        AV_PIX_FMT_YUV420P12LE,
        AV_PIX_FMT_YUV422P12LE,
        AV_PIX_FMT_YUV444P12LE,
        AV_PIX_FMT_YUVJ420P,
        AV_PIX_FMT_YUVJ422P,
        AV_PIX_FMT_YUVJ444P,
        AV_PIX_FMT_NONE,
    };
    AVFilterFormats *formats;
    int ret;

    formats = ff_make_pixel_format_list(input_formats);
    if (!formats)
        return AVERROR(ENOMEM);
    ret = ff_formats_ref(formats, &cfg_in[0]->formats);
    if (ret < 0)
        return ret;

    formats = ff_make_formats_list_singleton(AV_PIX_FMT_YUV420P);
    if (!formats)
        return AVERROR(ENOMEM);
    return ff_formats_ref(formats, &cfg_out[0]->formats);
}

static const AVFilterPad hdr2sdr_inputs[] = {
    {
        .name = "default",
        .type = AVMEDIA_TYPE_VIDEO,
        .filter_frame = hdr2sdr_filter_frame,
    },
};

const FFFilter ff_vf_hdr2sdr = {
    .p.name = "hdr2sdr",
    .p.description = NULL_IF_CONFIG_SMALL("Convert HDR PQ/HLG video to normal SDR BT.709 video."),
    .p.priv_class = &hdr2sdr_class,
    .p.flags = AVFILTER_FLAG_SLICE_THREADS,
    .init = hdr2sdr_init,
    .uninit = hdr2sdr_uninit,
    .priv_size = sizeof(HDR2SDRContext),
    FILTER_INPUTS(hdr2sdr_inputs),
    FILTER_OUTPUTS(ff_video_default_filterpad),
    FILTER_QUERY_FUNC2(hdr2sdr_query_formats),
};
