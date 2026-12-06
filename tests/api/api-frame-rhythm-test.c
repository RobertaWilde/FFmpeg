/*
 * Unit and performance checks for the frame-rhythm drop planner.
 */

#define _POSIX_C_SOURCE 200809L

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "libavfilter/frame_rhythm.h"

#define FRAME_COUNT 120
#define PERFORMANCE_LIMIT_NS 200000.0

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
    return (end->tv_sec - start->tv_sec) * 1000000000.0 +
           (end->tv_nsec - start->tv_nsec);
}

static void dump_table(const FrameRhythmTable *table)
{
    for (size_t i = 0; i < table->nb_rows; i++) {
        const FrameRhythmRecord *row = &table->rows[i];
        printf("%" PRIu64 ",%" PRId64 ",%s,%d,%u,%u,%d,%d,%s\n",
               row->frame_index, row->pts_us,
               ff_frame_rhythm_type_name(row->type), row->key,
               row->motion, row->importance, row->rhythm_slot,
               row->drop, ff_frame_rhythm_reason_name(row->reason));
    }
}

static int plan_once(const FrameRhythmConfig *config,
                     const FrameRhythmFrame *frames, size_t nb_frames,
                     FrameRhythmTable *table, FrameRhythmScheduler *scheduler)
{
    int ret = ff_frame_rhythm_scheduler_init(scheduler, config);
    if (ret < 0)
        return ret;
    return ff_frame_rhythm_scheduler_plan(scheduler, frames, nb_frames, table);
}

static void test_consecutive_keyframes(void)
{
    FrameRhythmConfig config = {
        .drop_ratio = 0.5,
        .type_weight = 1.0,
        .motion_weight = 1.0,
        .protect_keyframes = 1,
    };
    FrameRhythmFrame frames[12];
    FrameRhythmScheduler scheduler;
    FrameRhythmTable table = {0};

    for (int i = 0; i < 12; i++) {
        frames[i] = (FrameRhythmFrame) {
            .index = i,
            .pts_us = (int64_t)i * 83333,
            .type = FRAME_RHYTHM_TYPE_I,
            .key = 1,
            .motion = (uint32_t)(800 + i * 15),
        };
    }

    check(plan_once(&config, frames, 12, &table, &scheduler) == 0,
          "consecutive keyframes plan succeeds");
    check(table.nb_rows == 12, "consecutive keyframes table has one row per frame");
    check(table.nb_dropped == 0, "protected consecutive keyframes are never dropped");
    check(table.nb_protected == 12, "all consecutive keyframes are marked protected");
    for (size_t i = 0; i < table.nb_rows; i++) {
        check(table.rows[i].drop == 0, "consecutive keyframe row is retained");
        check(table.rows[i].reason == FRAME_RHYTHM_REASON_KEEP_PROTECTED,
              "consecutive keyframe reason is protected");
    }

    if (getenv("FRAME_RHYTHM_DUMP"))
        dump_table(&table);
    ff_frame_rhythm_table_free(&table);
}

static void test_zero_rate_and_no_drop(void)
{
    FrameRhythmConfig zero_ratio = {
        .drop_ratio = 0.0,
        .type_weight = 1.0,
        .motion_weight = 1.0,
        .protect_keyframes = 1,
    };
    FrameRhythmFrame frames[20];
    FrameRhythmScheduler scheduler;
    FrameRhythmTable table = {0};

    for (int i = 0; i < 20; i++) {
        frames[i] = (FrameRhythmFrame) {
            .index = i,
            .pts_us = (int64_t)i * 33333,
            .type = i % 4 == 0 ? FRAME_RHYTHM_TYPE_I : FRAME_RHYTHM_TYPE_P,
            .key = i % 4 == 0,
            .motion = (uint32_t)(i * 40),
        };
    }

    check(plan_once(&zero_ratio, frames, 20, &table, &scheduler) == 0,
          "zero drop ratio plan succeeds");
    check(table.nb_dropped == 0, "drop_ratio=0 drops no frames");
    for (size_t i = 0; i < table.nb_rows; i++)
        check(table.rows[i].drop == 0, "zero rate table has no dropped row");
    ff_frame_rhythm_table_free(&table);

    FrameRhythmConfig all_protected = {
        .drop_ratio = 1.0,
        .type_weight = 1.0,
        .motion_weight = 1.0,
        .protect_keyframes = 0,
    };
    for (int i = 0; i < 20; i++)
        frames[i].protected_frame = 1;

    check(plan_once(&all_protected, frames, 20, &table, &scheduler) == 0,
          "all-protected plan succeeds");
    check(table.nb_dropped == 0, "all frames protected cannot be dropped");
    check(table.nb_protected == 20, "all frames are counted protected");
    for (size_t i = 0; i < table.nb_rows; i++)
        check(table.rows[i].reason == FRAME_RHYTHM_REASON_KEEP_PROTECTED,
              "all-protected row reason is protected");
    ff_frame_rhythm_table_free(&table);
}

static void test_variable_frame_rate(void)
{
    FrameRhythmConfig config = {
        .drop_ratio = 0.30,
        .type_weight = 1.0,
        .motion_weight = 1.0,
        .protect_keyframes = 1,
    };
    FrameRhythmFrame frames[20];
    FrameRhythmScheduler scheduler;
    FrameRhythmTable table = {0};
    int64_t pts = 0;
    static const int64_t intervals[] = {
        100000, 33333, 50000, 200000, 25000, 75000, 120000, 40000,
        60000, 150000, 90000, 30000, 110000, 45000, 80000, 200000,
        35000, 65000, 100000, 55000
    };

    for (int i = 0; i < 20; i++) {
        if (i)
            pts += intervals[i - 1];
        frames[i] = (FrameRhythmFrame) {
            .index = i,
            .pts_us = pts,
            .type = i % 5 == 0 ? FRAME_RHYTHM_TYPE_I :
                    (i % 3 == 0 ? FRAME_RHYTHM_TYPE_B : FRAME_RHYTHM_TYPE_P),
            .key = i % 5 == 0,
            .motion = (uint32_t)((i * 137) % 1001),
        };
    }

    check(plan_once(&config, frames, 20, &table, &scheduler) == 0,
          "variable frame rate plan succeeds");
    check(table.nb_rows == 20, "variable frame rate table preserves all frames");
    check(table.nb_dropped == 6, "30 percent quota for 20 VFR frames is six drops");

    int seen_slots[6] = {0};
    for (size_t i = 0; i < table.nb_rows; i++) {
        check(table.rows[i].frame_index == i, "table order matches input frame order");
        check(table.rows[i].motion <= 1000, "motion is normalized");
        if (table.rows[i].drop) {
            check(table.rows[i].rhythm_slot >= 0 &&
                  table.rows[i].rhythm_slot < 6,
                  "VFR drop belongs to a valid rhythm slot");
            if (table.rows[i].rhythm_slot >= 0 &&
                table.rows[i].rhythm_slot < 6)
                seen_slots[table.rows[i].rhythm_slot] = 1;
            check(table.rows[i].reason == FRAME_RHYTHM_REASON_DROP_RHYTHM,
                  "VFR dropped row uses rhythm reason");
        } else if (table.rows[i].key) {
            check(table.rows[i].drop == 0, "VFR keyframes remain protected");
        }
    }
    for (int slot = 0; slot < 6; slot++)
        check(seen_slots[slot], "every VFR rhythm slot receives one weighted decision");

    if (getenv("FRAME_RHYTHM_DUMP"))
        dump_table(&table);
    ff_frame_rhythm_table_free(&table);
}

static void test_weighted_choice(void)
{
    FrameRhythmConfig config = {
        .drop_ratio = 0.125,
        .type_weight = 1.0,
        .motion_weight = 1.0,
        .protect_keyframes = 0,
    };
    FrameRhythmFrame frames[8] = {0};
    FrameRhythmScheduler scheduler;
    FrameRhythmTable table = {0};

    frames[0] = (FrameRhythmFrame){ .index = 0, .pts_us = 0,
        .type = FRAME_RHYTHM_TYPE_I, .key = 1, .motion = 1000 };
    frames[1] = (FrameRhythmFrame){ .index = 1, .pts_us = 100000,
        .type = FRAME_RHYTHM_TYPE_I, .key = 1, .motion = 900 };
    frames[2] = (FrameRhythmFrame){ .index = 2, .pts_us = 200000,
        .type = FRAME_RHYTHM_TYPE_P, .motion = 800 };
    frames[3] = (FrameRhythmFrame){ .index = 3, .pts_us = 300000,
        .type = FRAME_RHYTHM_TYPE_P, .motion = 100 };
    frames[4] = (FrameRhythmFrame){ .index = 4, .pts_us = 400000,
        .type = FRAME_RHYTHM_TYPE_B, .motion = 700 };
    frames[5] = (FrameRhythmFrame){ .index = 5, .pts_us = 500000,
        .type = FRAME_RHYTHM_TYPE_B, .motion = 20 };
    frames[6] = (FrameRhythmFrame){ .index = 6, .pts_us = 600000,
        .type = FRAME_RHYTHM_TYPE_B, .motion = 0 };
    frames[7] = (FrameRhythmFrame){ .index = 7, .pts_us = 700000,
        .type = FRAME_RHYTHM_TYPE_P, .motion = 50 };

    check(plan_once(&config, frames, 8, &table, &scheduler) == 0,
          "weighted choice plan succeeds");
    check(table.nb_dropped == 1, "one weighted rhythm drop is selected");
    check(table.rows[6].drop == 1,
          "low-importance low-motion B frame wins over keyframes and action frames");
    check(table.rows[0].drop == 0 && table.rows[1].drop == 0,
          "high-importance keyframes are not selected when protection is disabled");
    ff_frame_rhythm_table_free(&table);
}

static void test_performance_gate(void)
{
    FrameRhythmConfig config = {
        .drop_ratio = 0.25,
        .type_weight = 1.0,
        .motion_weight = 1.0,
        .protect_keyframes = 1,
    };
    FrameRhythmFrame frames[FRAME_COUNT];
    struct timespec start, end;
    double total_ns = 0.0;
    unsigned int iterations = 200;
    uint64_t dropped = 0;

    for (int i = 0; i < FRAME_COUNT; i++) {
        int type = i % 6 == 0 ? FRAME_RHYTHM_TYPE_I :
                   (i % 2 == 0 ? FRAME_RHYTHM_TYPE_P : FRAME_RHYTHM_TYPE_B);
        frames[i] = (FrameRhythmFrame) {
            .index = i,
            .pts_us = (int64_t)i * 8333,
            .type = type,
            .key = i % 6 == 0,
            .motion = (uint32_t)((i * 73) % 1001),
        };
    }

    for (unsigned int iteration = 0; iteration < iterations; iteration++) {
        FrameRhythmScheduler scheduler;
        FrameRhythmTable table = {0};
        int ret;

        check(ff_frame_rhythm_scheduler_init(&scheduler, &config) == 0,
              "benchmark scheduler init succeeds");
        clock_gettime(CLOCK_MONOTONIC, &start);
        ret = ff_frame_rhythm_scheduler_plan(&scheduler, frames, FRAME_COUNT, &table);
        clock_gettime(CLOCK_MONOTONIC, &end);
        check(ret == 0, "benchmark plan succeeds");
        if (iteration == 0)
            dropped = table.nb_dropped;
        total_ns += elapsed_ns(&start, &end);
        ff_frame_rhythm_table_free(&table);
    }

    double average_ns = total_ns / iterations;
    printf("frame rhythm performance: %u frames/second batch, %.3f us per %d frames "
           "(limit 200.000 us), first drop count=%" PRIu64 "\n",
           FRAME_COUNT, average_ns / 1000.0, FRAME_COUNT, dropped);
    check(dropped == 30, "120-frame 25 percent rhythm batch selects 30 drops");
    check(average_ns <= PERFORMANCE_LIMIT_NS,
          "120-frame decision overhead is at most 0.2 ms");
}

int main(void)
{
    test_consecutive_keyframes();
    test_zero_rate_and_no_drop();
    test_variable_frame_rate();
    test_weighted_choice();
    test_performance_gate();

    if (failures) {
        fprintf(stderr, "frame_rhythm_test: %d check(s) failed\n", failures);
        return 1;
    }

    printf("frame_rhythm_test: all checks passed\n");
    return 0;
}
