/*
 * End-to-end checks for the hdr2sdr filter and its metadata handling.
 */

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavfilter/avfilter.h"
#include "libavfilter/buffersink.h"
#include "libavfilter/buffersrc.h"
#include "libavutil/csp.h"
#include "libavutil/frame.h"
#include "libavutil/hdr_dynamic_metadata.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/log.h"
#include "libavutil/mastering_display_metadata.h"
#include "libavutil/pixfmt.h"
#include "libavutil/time.h"

static int failure_count;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failure_count++;
    }
}

static void set_y_sample(AVFrame *frame, int x, int y, int depth, int value)
{
    uint8_t *row = frame->data[0] + (ptrdiff_t)y * frame->linesize[0];
    if (depth == 8)
        row[x] = (uint8_t)value;
    else
        AV_WL16(row + 2 * x, (uint16_t)value);
}

static void set_chroma_sample(AVFrame *frame, int plane, int x, int y,
                              int depth, int value)
{
    uint8_t *row = frame->data[plane] + (ptrdiff_t)y * frame->linesize[plane];
    if (depth == 8)
        row[x] = (uint8_t)value;
    else
        AV_WL16(row + 2 * x, (uint16_t)value);
}

static AVFrame *make_p010_frame(int width, int height)
{
    AVFrame *frame = av_frame_alloc();
    AVMasteringDisplayMetadata *mastering;
    int chroma_width = AV_CEIL_RSHIFT(width, 1);
    int chroma_height = AV_CEIL_RSHIFT(height, 1);
    av_csp_trc_function oetf = av_csp_trc_func_from_id(AVCOL_TRC_SMPTE2084);

    if (!frame)
        return NULL;

    frame->format = AV_PIX_FMT_P010LE;
    frame->width = width;
    frame->height = height;
    frame->color_range = AVCOL_RANGE_MPEG;
    frame->color_primaries = AVCOL_PRI_BT2020;
    frame->color_trc = AVCOL_TRC_SMPTE2084;
    frame->colorspace = AVCOL_SPC_BT2020_NCL;

    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        return NULL;
    }

    for (int y = 0; y < height; y++) {
        uint8_t *row = frame->data[0] + (ptrdiff_t)y * frame->linesize[0];
        for (int x = 0; x < width; x++) {
            double nits = pow(10.0, 4.0 * x / (width - 1));
            double signal = oetf ? oetf(nits) : nits / 10000.0;
            int code = (int)lround(64.0 + 876.0 * av_clipd(signal, 0.0, 1.0));
            AV_WL16(row + 2 * x, (uint16_t)(code << 6));
        }
    }

    for (int y = 0; y < chroma_height; y++) {
        uint8_t *row = frame->data[1] + (ptrdiff_t)y * frame->linesize[1];
        for (int x = 0; x < chroma_width; x++) {
            AV_WL16(row + 4 * x,      (uint16_t)(512 << 6));
            AV_WL16(row + 4 * x + 2,  (uint16_t)(512 << 6));
        }
    }

    mastering = av_mastering_display_metadata_create_side_data(frame);
    if (mastering) {
        mastering->has_luminance = 1;
        mastering->has_primaries = 0;
        mastering->max_luminance = av_d2q(1000.0, 100000);
        mastering->min_luminance = av_d2q(0.0001, 100000);
    }

    return frame;
}

static AVFrame *make_test_frame(int width, int height, int transfer,
                                int metadata_kind, double hlg_peak)
{
    AVFrame *frame = av_frame_alloc();
    int depth = transfer == AVCOL_TRC_BT709 ? 8 : 10;
    int pixel_format = depth == 8 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_YUV420P10LE;
    int shift = depth - 8;
    int y_offset = 16 << shift;
    int y_scale = 219 << shift;
    int chroma_center = 128 << shift;
    int chroma_width = AV_CEIL_RSHIFT(width, 1);
    int chroma_height = AV_CEIL_RSHIFT(height, 1);
    av_csp_trc_function oetf = av_csp_trc_func_from_id(transfer);

    if (!frame)
        return NULL;
    frame->format = pixel_format;
    frame->width = width;
    frame->height = height;
    frame->color_range = AVCOL_RANGE_MPEG;

    if (transfer == AVCOL_TRC_BT709) {
        frame->color_primaries = AVCOL_PRI_BT709;
        frame->color_trc = AVCOL_TRC_BT709;
        frame->colorspace = AVCOL_SPC_BT709;
    } else {
        frame->color_primaries = AVCOL_PRI_BT2020;
        frame->color_trc = transfer;
        frame->colorspace = AVCOL_SPC_BT2020_NCL;
    }
    if (metadata_kind == 7)
        frame->colorspace = AVCOL_SPC_UNSPECIFIED;

    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        return NULL;
    }

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            double signal;
            int code;

            if (transfer == AVCOL_TRC_SMPTE2084) {
                double nits = pow(10.0, 4.0 * x / (width - 1));
                signal = oetf ? oetf(nits) : nits / 10000.0;
            } else if (transfer == AVCOL_TRC_ARIB_STD_B67) {
                if (hlg_peak > 0.0) {
                    double nits = pow(hlg_peak, (double)x / (width - 1));
                    double gamma = FFMAX(1.2 + 0.42 * log10(hlg_peak / 1000.0), 1.0);
                    double scene_linear = pow(nits / hlg_peak, 1.0 / gamma);
                    signal = oetf ? oetf(scene_linear) : scene_linear;
                } else {
                    signal = oetf ? oetf((double)x / (width - 1)) : (double)x / (width - 1);
                }
            } else {
                signal = oetf ? oetf((double)x / (width - 1)) : (double)x / (width - 1);
            }
            signal = av_clipd(signal, 0.0, 1.0);
            code = (int)lround(y_offset + y_scale * signal);
            set_y_sample(frame, x, y, depth, av_clip(code, 0, (1 << depth) - 1));
        }
    }

    for (int plane = 1; plane <= 2; plane++) {
        for (int y = 0; y < chroma_height; y++) {
            for (int x = 0; x < chroma_width; x++)
                set_chroma_sample(frame, plane, x, y, depth, chroma_center);
        }
    }

    if (metadata_kind == 1 || metadata_kind == 2 || metadata_kind == 4) {
        AVMasteringDisplayMetadata *mastering =
            av_mastering_display_metadata_create_side_data(frame);
        AVContentLightMetadata *content =
            av_content_light_metadata_create_side_data(frame);
        double peak = metadata_kind == 2 ? 4000.0 : 1000.0;

        if (mastering) {
            mastering->has_luminance = 1;
            mastering->has_primaries = 0;
            mastering->max_luminance = av_d2q(peak, 100000);
            mastering->min_luminance = av_d2q(0.0001, 100000);
        }
        if (content) {
            content->MaxCLL = (unsigned)peak;
            content->MaxFALL = metadata_kind == 2 ? 1200 : 400;
        }
    } else if (metadata_kind == 5 || metadata_kind == 6) {
        AVDynamicHDRPlus *dynamic =
            av_dynamic_hdr_plus_create_side_data(frame);
        if (dynamic) {
            dynamic->application_version = 1;
            dynamic->num_windows = metadata_kind == 5 ? 1 : 0;
            for (int i = 0; i < 3; i++)
                dynamic->params[0].maxscl[i] = av_make_q(1000, 10000);
            dynamic->params[0].average_maxrgb = av_make_q(100, 10000);
            dynamic->targeted_system_display_maximum_luminance =
                av_make_q(1000, 1);
        }
    } else if (metadata_kind == 3) {
        AVMasteringDisplayMetadata *mastering =
            av_mastering_display_metadata_create_side_data(frame);
        av_content_light_metadata_create_side_data(frame);
        if (mastering) {
            mastering->has_luminance = 1;
            mastering->has_primaries = 0;
            mastering->max_luminance = (AVRational){ 0, 0 };
            mastering->min_luminance = (AVRational){ -1, 1 };
        }
        AVFrameSideData *icc_side_data =
            av_frame_new_side_data(frame, AV_FRAME_DATA_ICC_PROFILE, 4);
        if (icc_side_data)
            memcpy(icc_side_data->data, "ICC!", 4);
    }

    return frame;
}

static int convert_frame(AVFrame *input, const char *options, AVFrame **output)
{
    AVFilterGraph *graph = avfilter_graph_alloc();
    AVFilterContext *buffer_source = NULL;
    AVFilterContext *hdr_filter = NULL;
    AVFilterContext *buffer_sink = NULL;
    const AVFilter *source_filter = avfilter_get_by_name("buffer");
    const AVFilter *hdr = avfilter_get_by_name("hdr2sdr");
    const AVFilter *sink_filter = avfilter_get_by_name("buffersink");
    char arguments[160];
    int ret;

    if (!graph || !source_filter || !hdr || !sink_filter) {
        avfilter_graph_free(&graph);
        return AVERROR_FILTER_NOT_FOUND;
    }

    snprintf(arguments, sizeof(arguments),
             "video_size=%dx%d:pix_fmt=%d:time_base=1/25:pixel_aspect=1/1",
             input->width, input->height, input->format);

    ret = avfilter_graph_create_filter(&buffer_source, source_filter, "in",
                                       arguments, NULL, graph);
    if (ret < 0)
        goto done;
    ret = avfilter_graph_create_filter(&hdr_filter, hdr, "hdr2sdr",
                                       options, NULL, graph);
    if (ret < 0)
        goto done;
    ret = avfilter_graph_create_filter(&buffer_sink, sink_filter, "out",
                                       NULL, NULL, graph);
    if (ret < 0)
        goto done;

    ret = avfilter_link(buffer_source, 0, hdr_filter, 0);
    if (ret < 0)
        goto done;
    ret = avfilter_link(hdr_filter, 0, buffer_sink, 0);
    if (ret < 0)
        goto done;
    ret = avfilter_graph_config(graph, NULL);
    if (ret < 0)
        goto done;

    ret = av_buffersrc_add_frame(buffer_source, input);
    if (ret < 0)
        goto done;

    *output = av_frame_alloc();
    if (!*output) {
        ret = AVERROR(ENOMEM);
        goto done;
    }
    ret = av_buffersink_get_frame(buffer_sink, *output);

done:
    avfilter_graph_free(&graph);
    return ret;
}

static int output_y(const AVFrame *frame, int x)
{
    return frame->data[0][x];
}

static void check_output_properties(const AVFrame *output, const char *name)
{
    check(output != NULL, name);
    if (!output)
        return;

    check(output->format == AV_PIX_FMT_YUV420P, "output is 8-bit YUV 4:2:0");
    check(output->width == 64 && output->height == 8, "output dimensions are preserved");
    check(output->color_primaries == AVCOL_PRI_BT709, "output primaries are BT.709");
    check(output->color_trc == AVCOL_TRC_BT709, "output transfer is BT.709");
    check(output->colorspace == AVCOL_SPC_BT709, "output matrix is BT.709");
    check(output->color_range == AVCOL_RANGE_MPEG, "output uses limited range");
    check(av_frame_get_side_data(output, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) == NULL,
          "mastering side data is removed from SDR output");
    check(av_frame_get_side_data(output, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL) == NULL,
          "content light side data is removed from SDR output");
    check(av_frame_get_side_data(output, AV_FRAME_DATA_ICC_PROFILE) == NULL,
          "ICC profile side data is removed from SDR output");
}

static void check_ramp(const AVFrame *output, const char *name)
{
    int previous = -1;
    int distinct = 0;
    int minimum = 255;
    int maximum = 0;
    int last_value;
    int high_distinct = 0;
    int previous_high = -1;

    for (int x = 0; x < output->width; x++) {
        int value = output_y(output, x);
        check(value >= 0 && value <= 235, "limited-range luma stays in valid codes");
        check(value >= previous, "ramp remains monotonic");
        if (value != previous)
            distinct++;
        if (x >= 32 && x <= 56) {
            if (value != previous_high)
                high_distinct++;
            previous_high = value;
        }
        previous = value;
    }

    for (int x = 0; x < output->width; x++) {
        int value = output_y(output, x);
        minimum = FFMIN(minimum, value);
        maximum = FFMAX(maximum, value);
    }
    last_value = output_y(output, output->width - 1);

    printf("%s: y[0]=%d y[32]=%d y[40]=%d y[48]=%d y[56]=%d y[63]=%d distinct=%d high_distinct=%d range=%d..%d\n",
           name, output_y(output, 0), output_y(output, 32), output_y(output, 40),
           output_y(output, 48), output_y(output, 56), last_value,
           distinct, high_distinct, minimum, maximum);

    check(distinct >= 16, "tone-mapped ramp retains many distinguishable levels");
    check(high_distinct >= 4, "bright highlight ramp retains detail");
    check(maximum <= 235, "highlights are not clipped beyond limited white");
    check(maximum - minimum >= 70, "converted image keeps broad tonal contrast");
}

static void test_metadata_cases(void)
{
    struct Case {
        const char *name;
        int transfer;
        int metadata_kind;
        const char *options;
        int normal_x;
        int normal_min;
        int normal_max;
        double hlg_peak;
    } cases[] = {
        { "pq-hdr10-1000", AVCOL_TRC_SMPTE2084, 1, NULL, 32, 200, 232, 0.0 },
        { "pq-hdr10-4000", AVCOL_TRC_SMPTE2084, 2, NULL, 32, 200, 232, 0.0 },
        { "pq-metadata-missing", AVCOL_TRC_SMPTE2084, 0, NULL, 32, 200, 232, 0.0 },
        { "pq-invalid-metadata", AVCOL_TRC_SMPTE2084, 3, NULL, 32, 200, 232, 0.0 },
        { "pq-hdr10plus-dynamic", AVCOL_TRC_SMPTE2084, 5, NULL, 32, 200, 232, 0.0 },
        { "pq-dynamic-invalid", AVCOL_TRC_SMPTE2084, 6, NULL, 32, 200, 232, 0.0 },
        { "pq-missing-matrix", AVCOL_TRC_SMPTE2084, 7, NULL, 32, 200, 232, 0.0 },
        { "hlg-metadata-1000", AVCOL_TRC_ARIB_STD_B67, 4, NULL, 42, 190, 232, 1000.0 },
        { "hlg-explicit-peak", AVCOL_TRC_ARIB_STD_B67, 0,
          "transfer=hlg:peak=1000", 42, 190, 232, 1000.0 },
        { "sdr-bt709", AVCOL_TRC_BT709, 0, NULL, 63, 220, 235, 0.0 },
    };

    for (size_t i = 0; i < FF_ARRAY_ELEMS(cases); i++) {
        AVFrame *input = make_test_frame(64, 8, cases[i].transfer,
                                         cases[i].metadata_kind, cases[i].hlg_peak);
        AVFrame *output = NULL;
        int ret;

        check(input != NULL, "test frame allocation succeeds");
        ret = convert_frame(input, cases[i].options, &output);
        check(ret == 0, cases[i].name);
        if (ret == 0) {
            check_output_properties(output, cases[i].name);
            check_ramp(output, cases[i].name);
            check(output_y(output, cases[i].normal_x) >= cases[i].normal_min &&
                  output_y(output, cases[i].normal_x) <= cases[i].normal_max,
                  "reference brightness maps to a normal SDR code level");
        }
        av_frame_free(&output);
        av_frame_free(&input);
    }
}

static void test_p010_input(void)
{
    AVFrame *input = make_p010_frame(64, 8);
    AVFrame *output = NULL;

    check(input != NULL, "P010 test frame allocation succeeds");
    if (!input)
        return;

    check(convert_frame(input, NULL, &output) == 0, "P010 input converts");
    if (output) {
        check_output_properties(output, "P010 input");
        check_ramp(output, "p010-pq-hdr10");
        check(output_y(output, 32) >= 200 && output_y(output, 32) <= 232,
              "P010 reference brightness maps normally");
    }

    av_frame_free(&output);
    av_frame_free(&input);
}

static void test_metadata_does_not_change_pq_absolute_mapping(void)
{
    AVFrame *first_input = make_test_frame(64, 8, AVCOL_TRC_SMPTE2084, 1, 0.0);
    AVFrame *second_input = make_test_frame(64, 8, AVCOL_TRC_SMPTE2084, 2, 0.0);
    AVFrame *first_output = NULL;
    AVFrame *second_output = NULL;
    int identical = 1;

    check(convert_frame(first_input, NULL, &first_output) == 0, "first PQ metadata case");
    check(convert_frame(second_input, NULL, &second_output) == 0, "second PQ metadata case");

    if (first_output && second_output) {
        for (int x = 0; x < 64; x++) {
            if (output_y(first_output, x) != output_y(second_output, x))
                identical = 0;
        }
        check(identical, "PQ absolute luminance mapping is independent of static peak metadata");
    }

    av_frame_free(&first_output);
    av_frame_free(&second_output);
    av_frame_free(&first_input);
    av_frame_free(&second_input);
}

static void test_performance_benchmark(void)
{
    AVFrame *input;
    AVFrame *output = NULL;
    AVFilterGraph *graph;
    AVFilterContext *source;
    AVFilterContext *filter;
    AVFilterContext *sink;
    const AVFilter *source_filter = avfilter_get_by_name("buffer");
    const AVFilter *hdr_filter = avfilter_get_by_name("hdr2sdr");
    const AVFilter *sink_filter = avfilter_get_by_name("buffersink");
    int64_t start, end;
    double total_ms = 0.0;
    int frame_count = 30;
    int ret;
    char arguments[160];

    if (!getenv("HDR2SDR_BENCH"))
        return;

    input = make_test_frame(1920, 1080, AVCOL_TRC_SMPTE2084, 1, 0.0);
    check(input != NULL, "1080p benchmark frame allocation");
    graph = avfilter_graph_alloc();
    snprintf(arguments, sizeof(arguments),
             "video_size=1920x1080:pix_fmt=%d:time_base=1/30:pixel_aspect=1/1",
             input->format);
    ret = avfilter_graph_create_filter(&source, source_filter, "in",
        arguments, NULL, graph);
    check(ret == 0, "benchmark buffer source");
    ret = avfilter_graph_create_filter(&filter, hdr_filter, "hdr2sdr",
                                       "report=0", NULL, graph);
    check(ret == 0, "benchmark hdr2sdr");
    ret = avfilter_graph_create_filter(&sink, sink_filter, "out", NULL, NULL, graph);
    check(ret == 0, "benchmark buffersink");
    ret = avfilter_link(source, 0, filter, 0);
    check(ret == 0, "benchmark input link");
    ret = avfilter_link(filter, 0, sink, 0);
    check(ret == 0, "benchmark output link");
    ret = avfilter_graph_config(graph, NULL);
    check(ret == 0, "benchmark graph configuration");

    for (int i = 0; i < frame_count; i++) {
        av_frame_free(&output);
        output = av_frame_alloc();
        start = av_gettime_relative();
        ret = av_buffersrc_write_frame(source, input);
        check(ret == 0, "benchmark frame push");
        ret = av_buffersink_get_frame(sink, output);
        end = av_gettime_relative();
        check(ret == 0, "benchmark frame pull");
        total_ms += (end - start) / 1000.0;
    }

    printf("hdr2sdr benchmark: %d 1080p frames, %.3f ms/frame\n",
           frame_count, total_ms / frame_count);

    av_frame_free(&output);
    avfilter_graph_free(&graph);
    av_frame_free(&input);
}

int main(void)
{
    av_log_set_level(AV_LOG_ERROR);
    test_metadata_cases();
    test_p010_input();
    test_metadata_does_not_change_pq_absolute_mapping();
    test_performance_benchmark();

    if (failure_count) {
        fprintf(stderr, "api-hdr2sdr: %d check(s) failed\n", failure_count);
        return 1;
    }
    printf("api-hdr2sdr: all checks passed\n");
    return 0;
}
