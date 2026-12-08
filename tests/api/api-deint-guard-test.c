/*
 * Unit, boundary and performance checks for the deintguard decision core.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libavutil/common.h"
#include "libavfilter/deint_guard.h"

#define PERFORMANCE_WIDTH 1920
#define PERFORMANCE_HEIGHT 1080
#define PERFORMANCE_ITERATIONS 30
#define ONE_HOUR_30FPS_FRAMES 108000
#define ONE_HOUR_LIMIT_NS 180000000000LL

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

static double elapsed_ns(const struct timespec *start,
                         const struct timespec *end)
{
    return (double)(end->tv_sec - start->tv_sec) * 1000000000.0 +
           (double)(end->tv_nsec - start->tv_nsec);
}

typedef struct TestPlane {
    DeintGuardPlane description;
    uint8_t *source;
    uint8_t *destination;
    int width;
    int height;
} TestPlane;

static int test_plane_alloc(TestPlane *plane, int width, int height)
{
    size_t size = (size_t)width * height;

    memset(plane, 0, sizeof(*plane));
    plane->width = width;
    plane->height = height;
    plane->source = calloc(1, size);
    plane->destination = calloc(1, size);
    if (!plane->source || !plane->destination) {
        free(plane->source);
        free(plane->destination);
        return -1;
    }

    plane->description = (DeintGuardPlane) {
        .src = plane->source,
        .dst = plane->destination,
        .src_linesize = width,
        .dst_linesize = width,
        .width = width,
        .height = height,
        .depth = 8,
    };
    return 0;
}

static void test_plane_free(TestPlane *plane)
{
    free(plane->source);
    free(plane->destination);
    memset(plane, 0, sizeof(*plane));
}

static void fill_alternating_fields(TestPlane *plane,
                                    uint8_t top_value,
                                    uint8_t bottom_value)
{
    int y, x;

    for (y = 0; y < plane->height; y++) {
        uint8_t *row = plane->source + (size_t)y * plane->width;
        uint8_t value = (y & 1) ? bottom_value : top_value;
        for (x = 0; x < plane->width; x++)
            row[x] = value;
    }
}

static void fill_vertical_gradient(TestPlane *plane)
{
    int y, x;

    for (y = 0; y < plane->height; y++) {
        uint8_t *row = plane->source + (size_t)y * plane->width;
        for (x = 0; x < plane->width; x++)
            row[x] = (uint8_t)((y * 3 + (x >> 3)) & 0xff);
    }
}

static DeintGuardFrame make_frame(const TestPlane *plane,
                                  int marker_order,
                                  const DeintGuardFrame *previous)
{
    DeintGuardFrame frame = {0};

    frame.index = 0;
    frame.pts_us = 0;
    frame.marker_order = marker_order;
    frame.frame_rate_num = 30;
    frame.frame_rate_den = 1;
    frame.planes = &plane->description;
    frame.nb_planes = 1;
    frame.previous = previous;
    return frame;
}

static void dump_decision(const DeintGuardDecision *decision)
{
    printf("%" PRIu64 ",%s,%u,%s,%s,%s,%u,%u,%s,%u\n",
           decision->frame_index,
           ff_deint_guard_order_name(decision->field_order),
           decision->motion,
           ff_deint_guard_action_name(decision->action),
           ff_deint_guard_order_name(decision->marker_order),
           ff_deint_guard_order_name(decision->detected_order),
           decision->comb_before, decision->comb_after,
           ff_deint_guard_reason_name(decision->reason),
           decision->active_blocks);
}

static void test_unknown_order_motion_and_comb(void)
{
    TestPlane current;
    TestPlane previous;
    DeintGuardFrame previous_frame;
    DeintGuardFrame frame;
    DeintGuardConfig config;
    DeintGuardDecision decision;
    int ret;

    check(test_plane_alloc(&current, 64, 64) == 0, "unknown-order current allocation");
    check(test_plane_alloc(&previous, 64, 64) == 0, "unknown-order previous allocation");

    fill_alternating_fields(&current, 100, 200);
    for (int y = 0; y < previous.height; y++) {
        uint8_t *row = previous.source + (size_t)y * previous.width;
        memset(row, (y & 1) ? 100 : 0, (size_t)previous.width);
    }

    previous_frame = make_frame(&previous, DEINT_GUARD_ORDER_TOP_FIRST, NULL);
    frame = make_frame(&current, DEINT_GUARD_ORDER_UNKNOWN, &previous_frame);
    frame.index = 7;
    frame.pts_us = 233333;

    check(ff_deint_guard_config_init(&config) == 0, "default config init");
    ret = ff_deint_guard_process(&config, &frame, &decision);
    check(ret == 0, "unknown-order process succeeds");
    check(decision.detected_order == DEINT_GUARD_ORDER_TOP_FIRST,
          "motion cross-field comparison detects TFF for the designed sequence");
    check(decision.order_confidence >= 200, "motion order confidence is usable");
    check(decision.field_order == DEINT_GUARD_ORDER_TOP_FIRST,
          "unknown marker resolves to motion-detected TFF");
    check(decision.action == DEINT_GUARD_ACTION_SPATIAL,
          "strong motion and comb select full spatial reconstruction");
    check(decision.comb_before >= 900, "synthetic comb frame has high before score");
    check(decision.comb_after <= 20, "priority-field reconstruction removes comb residual");
    check(current.destination[1 * current.width] == 100 &&
          current.destination[63 * current.width] == 100,
          "reconstructed non-priority rows match the retained top field");

    config.order_policy = DEINT_GUARD_ORDER_BFF;
    memset(current.destination, 0, (size_t)current.width * current.height);
    ret = ff_deint_guard_process(&config, &frame, &decision);
    check(ret == 0, "forced BFF process succeeds");
    check(decision.field_order == DEINT_GUARD_ORDER_BOTTOM_FIRST,
          "explicit BFF policy takes priority");
    check(decision.action == DEINT_GUARD_ACTION_SPATIAL,
          "forced BFF still uses spatial reconstruction for hard comb");
    check(decision.comb_after <= 20, "BFF reconstruction removes comb residual");
    check(current.destination[0] == 200 &&
          current.destination[0 * current.width + 1] == 200,
          "BFF reconstruction retains the bottom-field value");

    test_plane_free(&current);
    test_plane_free(&previous);
}

static void test_progressive_marked_interlaced(void)
{
    TestPlane plane;
    DeintGuardFrame frame;
    DeintGuardConfig config;
    DeintGuardDecision decision;
    int ret;

    check(test_plane_alloc(&plane, 64, 64) == 0, "mislabeled progressive allocation");
    fill_vertical_gradient(&plane);

    frame = make_frame(&plane, DEINT_GUARD_ORDER_TOP_FIRST, NULL);
    check(ff_deint_guard_config_init(&config) == 0, "mislabeled config init");
    ret = ff_deint_guard_process(&config, &frame, &decision);
    check(ret == 0, "mislabeled progressive decision succeeds");
    check(decision.comb_before < 50, "smooth progressive frame has low comb score");
    check(decision.field_order == DEINT_GUARD_ORDER_PROGRESSIVE,
          "interlaced marker contradicted by comb evidence resolves progressive");
    check(decision.action == DEINT_GUARD_ACTION_PASSTHROUGH,
          "progressive material incorrectly marked interlaced is passed through");
    check(decision.reason == DEINT_GUARD_REASON_PROGRESSIVE_DETECTED,
          "mislabeled progressive uses the dedicated reason");
    check(memcmp(plane.source, plane.destination,
                 (size_t)plane.width * plane.height) == 0,
          "mislabeled progressive pixels are unchanged");

    test_plane_free(&plane);
}

static void test_extremely_small_motion(void)
{
    TestPlane current;
    TestPlane previous;
    DeintGuardFrame previous_frame;
    DeintGuardFrame frame;
    DeintGuardConfig config;
    DeintGuardDecision decision;
    int ret;

    check(test_plane_alloc(&current, 64, 64) == 0, "low-motion current allocation");
    check(test_plane_alloc(&previous, 64, 64) == 0, "low-motion previous allocation");
    fill_alternating_fields(&current, 110, 190);
    memcpy(previous.source, current.source,
           (size_t)current.width * current.height);

    previous_frame = make_frame(&previous, DEINT_GUARD_ORDER_TOP_FIRST, NULL);
    frame = make_frame(&current, DEINT_GUARD_ORDER_TOP_FIRST, &previous_frame);
    check(ff_deint_guard_config_init(&config) == 0, "low-motion config init");
    ret = ff_deint_guard_process(&config, &frame, &decision);
    check(ret == 0, "tiny-motion decision succeeds");
    check(decision.motion == 0, "identical adjacent frames report zero motion");
    check(decision.comb_before >= 900, "static comb pattern is still measured");
    check(decision.action == DEINT_GUARD_ACTION_WEAVE,
          "extremely small motion selects weave instead of aggressive interpolation");
    check(decision.reason == DEINT_GUARD_REASON_LOW_MOTION_WEAVE,
          "low-motion weave uses the dedicated reason");
    check(memcmp(current.source, current.destination,
                 (size_t)current.width * current.height) == 0,
          "low-motion weave preserves the original field pair");

    test_plane_free(&current);
    test_plane_free(&previous);
}

static void test_zero_frame_rate(void)
{
    TestPlane plane;
    DeintGuardFrame frame;
    DeintGuardConfig config;
    DeintGuardDecision decision;
    static const int rates[][2] = { {0, 0}, {0, 1}, {30, 0}, {25, 1} };
    size_t i;

    check(test_plane_alloc(&plane, 16, 16) == 0, "zero-rate plane allocation");
    memset(plane.source, 128, (size_t)plane.width * plane.height);
    check(ff_deint_guard_config_init(&config) == 0, "zero-rate config init");

    for (i = 0; i < FF_ARRAY_ELEMS(rates); i++) {
        frame = make_frame(&plane, DEINT_GUARD_ORDER_PROGRESSIVE, NULL);
        frame.frame_rate_num = rates[i][0];
        frame.frame_rate_den = rates[i][1];
        check(ff_deint_guard_decide(&config, &frame, &decision) == 0,
              "zero or invalid frame rate does not break decision");
        check(decision.action == DEINT_GUARD_ACTION_PASSTHROUGH,
              "zero frame rate progressive frame remains passthrough");
    }

    test_plane_free(&plane);
}

static void test_adaptive_local_comb(void)
{
    TestPlane current;
    TestPlane previous;
    DeintGuardFrame previous_frame;
    DeintGuardFrame frame;
    DeintGuardConfig config;
    DeintGuardDecision decision;
    int y, x;
    int ret;

    check(test_plane_alloc(&current, 128, 128) == 0, "adaptive current allocation");
    check(test_plane_alloc(&previous, 128, 128) == 0, "adaptive previous allocation");

    memset(current.source, 128, (size_t)current.width * current.height);
    for (y = 0; y < 128; y++) {
        uint8_t *row = current.source + (size_t)y * current.width;
        uint8_t value = (y & 1) ? 180 : 80;
        for (x = 0; x < 32; x++)
            row[x] = value;
    }
    memset(previous.source, 128, (size_t)previous.width * previous.height);

    previous_frame = make_frame(&previous, DEINT_GUARD_ORDER_TOP_FIRST, NULL);
    frame = make_frame(&current, DEINT_GUARD_ORDER_TOP_FIRST, &previous_frame);
    check(ff_deint_guard_config_init(&config) == 0, "adaptive config init");
    ret = ff_deint_guard_process(&config, &frame, &decision);
    check(ret == 0, "adaptive local comb process succeeds");
    check(decision.action == DEINT_GUARD_ACTION_ADAPTIVE,
          "moderate localized comb selects adaptive block reconstruction");
    check(decision.active_blocks >= 2, "the two combed 16-pixel blocks are active");
    check(decision.comb_before >= 120 && decision.comb_before < 350,
          "localized comb has moderate global density");
    check(decision.comb_after < decision.comb_before / 2,
          "adaptive reconstruction substantially reduces local comb residual");
    check(current.destination[1 * current.width + 16] == 80,
          "active odd row is interpolated from the retained top field");
    check(current.destination[10 * current.width + 64] == 128,
          "clean blocks outside the comb region are copied unchanged");

    test_plane_free(&current);
    test_plane_free(&previous);
}

static void test_decision_table(void)
{
    enum { NB_FRAMES = 4 };
    TestPlane planes[NB_FRAMES];
    DeintGuardPlane descriptions[NB_FRAMES];
    DeintGuardFrame frames[NB_FRAMES];
    DeintGuardConfig config;
    DeintGuardTable table = {0};
    size_t i;
    int ret;

    for (i = 0; i < NB_FRAMES; i++) {
        check(test_plane_alloc(&planes[i], 32, 32) == 0, "table frame allocation");
        if (i == 0 || i == 3)
            fill_vertical_gradient(&planes[i]);
        else
            fill_alternating_fields(&planes[i], 90 + (int)i * 20,
                                    170 + (int)i * 10);
        descriptions[i] = planes[i].description;
        frames[i] = (DeintGuardFrame) {
            .index = (int64_t)i,
            .pts_us = (int64_t)i * 33333,
            .marker_order = i == 0 ? DEINT_GUARD_ORDER_PROGRESSIVE :
                            i == 1 ? DEINT_GUARD_ORDER_UNKNOWN :
                            DEINT_GUARD_ORDER_TOP_FIRST,
            .frame_rate_num = 30,
            .frame_rate_den = 1,
            .planes = &descriptions[i],
            .nb_planes = 1,
        };
    }

    check(ff_deint_guard_config_init(&config) == 0, "table config init");
    ret = ff_deint_guard_plan_table(&config, frames, NB_FRAMES, &table);
    check(ret == 0, "decision table planning succeeds");
    check(table.nb_rows == NB_FRAMES, "table has one row per frame");
    check(table.nb_passthrough + table.nb_weave + table.nb_adaptive +
          table.nb_spatial == NB_FRAMES, "every table row has one method");
    check(table.nb_unknown_order >= 1, "unknown-order row is counted");
    for (i = 0; i < table.nb_rows; i++) {
        check(table.rows[i].frame_index == i, "table preserves frame order");
        check(ff_deint_guard_order_name(table.rows[i].field_order) != NULL,
              "field order name is available");
        check(ff_deint_guard_action_name(table.rows[i].action) != NULL,
              "processing method name is available");
        check(table.rows[i].motion <= 1000 &&
              table.rows[i].comb_before <= 1000, "metrics are normalized");
        if (getenv("DEINT_GUARD_DUMP"))
            dump_decision(&table.rows[i]);
    }

    ff_deint_guard_table_free(&table);
    for (i = 0; i < NB_FRAMES; i++)
        test_plane_free(&planes[i]);
}

static void test_performance_gate(void)
{
    TestPlane current;
    TestPlane previous;
    DeintGuardFrame previous_frame;
    DeintGuardFrame frame;
    DeintGuardConfig config;
    DeintGuardDecision decision;
    struct timespec start;
    struct timespec end;
    double total_ns = 0.0;
    double average_ns;
    double projected_seconds;
    int iteration;

    check(test_plane_alloc(&current, PERFORMANCE_WIDTH, PERFORMANCE_HEIGHT) == 0,
          "performance current allocation");
    check(test_plane_alloc(&previous, PERFORMANCE_WIDTH, PERFORMANCE_HEIGHT) == 0,
          "performance previous allocation");

    fill_alternating_fields(&current, 100, 200);
    for (int y = 0; y < PERFORMANCE_HEIGHT; y++) {
        uint8_t *row = previous.source + (size_t)y * PERFORMANCE_WIDTH;
        memset(row, (y & 1) ? 100 : 0, PERFORMANCE_WIDTH);
    }

    previous_frame = make_frame(&previous, DEINT_GUARD_ORDER_TOP_FIRST, NULL);
    frame = make_frame(&current, DEINT_GUARD_ORDER_UNKNOWN, &previous_frame);
    check(ff_deint_guard_config_init(&config) == 0, "performance config init");

    for (iteration = 0; iteration < PERFORMANCE_ITERATIONS; iteration++) {
        int ret;

        clock_gettime(CLOCK_MONOTONIC, &start);
        ret = ff_deint_guard_process(&config, &frame, &decision);
        clock_gettime(CLOCK_MONOTONIC, &end);
        check(ret == 0, "performance iteration succeeds");
        total_ns += elapsed_ns(&start, &end);
    }

    average_ns = total_ns / PERFORMANCE_ITERATIONS;
    projected_seconds = average_ns * ONE_HOUR_30FPS_FRAMES / 1.0e9;
    printf("deint_guard performance: %dx%d process average %.3f ms/frame; "
           "projected one-hour 30fps %.1f s (limit 180.0 s)\n",
           PERFORMANCE_WIDTH, PERFORMANCE_HEIGHT, average_ns / 1.0e6,
           projected_seconds);
    check(average_ns * ONE_HOUR_30FPS_FRAMES <= ONE_HOUR_LIMIT_NS,
          "one-hour 1080p30 processing fits the 180 second budget");
    check(decision.comb_after < decision.comb_before,
          "benchmark frame still reports comb reduction");

    test_plane_free(&current);
    test_plane_free(&previous);
}

int main(void)
{
    test_unknown_order_motion_and_comb();
    test_progressive_marked_interlaced();
    test_extremely_small_motion();
    test_adaptive_local_comb();
    test_zero_frame_rate();
    test_decision_table();
    test_performance_gate();

    if (failures) {
        fprintf(stderr, "api-deint-guard-test: %d check(s) failed\n", failures);
        return 1;
    }

    printf("api-deint-guard-test: all checks passed\n");
    return 0;
}
