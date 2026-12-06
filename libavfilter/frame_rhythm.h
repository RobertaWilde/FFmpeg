/*
 * Frame-rhythm drop planning for the framerhythm filter.
 */

#ifndef AVFILTER_FRAME_RHYTHM_H
#define AVFILTER_FRAME_RHYTHM_H

#include <stddef.h>
#include <stdint.h>

#define FRAME_RHYTHM_NOPTS INT64_MIN

enum FrameRhythmType {
    FRAME_RHYTHM_TYPE_UNKNOWN = 0,
    FRAME_RHYTHM_TYPE_I       = 1,
    FRAME_RHYTHM_TYPE_P       = 2,
    FRAME_RHYTHM_TYPE_B       = 3,
    FRAME_RHYTHM_TYPE_S       = 4,
    FRAME_RHYTHM_TYPE_SI      = 5,
    FRAME_RHYTHM_TYPE_SP      = 6,
    FRAME_RHYTHM_TYPE_BI      = 7,
};

enum FrameRhythmReason {
    FRAME_RHYTHM_REASON_KEEP_QUOTA        = 0,
    FRAME_RHYTHM_REASON_KEEP_PROTECTED    = 1,
    FRAME_RHYTHM_REASON_DROP_RHYTHM       = 2,
    FRAME_RHYTHM_REASON_KEEP_NO_CANDIDATE = 3,
};

typedef struct FrameRhythmFrame {
    int64_t index;
    int64_t pts_us;
    int type;
    int key;
    uint32_t motion;
    unsigned int protected_frame;
} FrameRhythmFrame;

typedef struct FrameRhythmRecord {
    uint64_t frame_index;
    int64_t pts_us;
    int type;
    int key;
    uint32_t motion;
    uint32_t importance;
    int rhythm_slot;
    int drop;
    int reason;
} FrameRhythmRecord;

typedef struct FrameRhythmConfig {
    double drop_ratio;
    double type_weight;
    double motion_weight;
    int protect_keyframes;
} FrameRhythmConfig;

typedef struct FrameRhythmTable {
    FrameRhythmRecord *rows;
    size_t nb_rows;
    uint64_t nb_dropped;
    uint64_t nb_protected;
} FrameRhythmTable;

typedef struct FrameRhythmScheduler {
    FrameRhythmConfig config;
    uint32_t drop_permille;
    uint32_t type_weight_q;
    uint32_t motion_weight_q;
    uint64_t seen;
    uint64_t quota_target;
    uint64_t selected;
    uint32_t quota_remainder;
} FrameRhythmScheduler;

int ff_frame_rhythm_scheduler_init(FrameRhythmScheduler *scheduler,
                                   const FrameRhythmConfig *config);

int ff_frame_rhythm_scheduler_plan(FrameRhythmScheduler *scheduler,
                                   const FrameRhythmFrame *frames,
                                   size_t nb_frames,
                                   FrameRhythmTable *table);

void ff_frame_rhythm_table_free(FrameRhythmTable *table);

const char *ff_frame_rhythm_type_name(int type);
const char *ff_frame_rhythm_reason_name(int reason);
uint32_t ff_frame_rhythm_importance(const FrameRhythmScheduler *scheduler,
                                    const FrameRhythmFrame *frame);

#endif
