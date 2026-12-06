#include "frame_rhythm.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RHYTHM_MIN(a, b) ((a) < (b) ? (a) : (b))
#define RHYTHM_MAX(a, b) ((a) > (b) ? (a) : (b))

const char *ff_frame_rhythm_type_name(int type)
{
    switch (type) {
    case FRAME_RHYTHM_TYPE_I:  return "I";
    case FRAME_RHYTHM_TYPE_P:  return "P";
    case FRAME_RHYTHM_TYPE_B:  return "B";
    case FRAME_RHYTHM_TYPE_S:  return "S";
    case FRAME_RHYTHM_TYPE_SI: return "SI";
    case FRAME_RHYTHM_TYPE_SP: return "SP";
    case FRAME_RHYTHM_TYPE_BI: return "BI";
    default:                   return "?";
    }
}

const char *ff_frame_rhythm_reason_name(int reason)
{
    switch (reason) {
    case FRAME_RHYTHM_REASON_KEEP_PROTECTED:    return "protected";
    case FRAME_RHYTHM_REASON_DROP_RHYTHM:       return "rhythm";
    case FRAME_RHYTHM_REASON_KEEP_NO_CANDIDATE: return "no_candidate";
    case FRAME_RHYTHM_REASON_KEEP_QUOTA:
    default:                                   return "quota";
    }
}

uint32_t ff_frame_rhythm_importance(const FrameRhythmScheduler *scheduler,
                                    const FrameRhythmFrame *frame)
{
    static const uint16_t type_base[FRAME_RHYTHM_TYPE_BI + 1] = {
        [FRAME_RHYTHM_TYPE_UNKNOWN] = 500,
        [FRAME_RHYTHM_TYPE_I]       = 850,
        [FRAME_RHYTHM_TYPE_P]       = 500,
        [FRAME_RHYTHM_TYPE_B]       = 200,
        [FRAME_RHYTHM_TYPE_S]       = 350,
        [FRAME_RHYTHM_TYPE_SI]      = 800,
        [FRAME_RHYTHM_TYPE_SP]      = 450,
        [FRAME_RHYTHM_TYPE_BI]      = 800,
    };

    uint32_t base = type_base[frame->type];

    if (frame->key && base < 1000)
        base = 1000;

    return base * scheduler->type_weight_q +
           frame->motion * scheduler->motion_weight_q;
}

int ff_frame_rhythm_scheduler_init(FrameRhythmScheduler *scheduler,
                                  const FrameRhythmConfig *config)
{
    if (!scheduler || !config)
        return -EINVAL;
    if (config->drop_ratio < 0.0 || config->drop_ratio > 1.0 ||
        config->drop_ratio != config->drop_ratio ||
        config->type_weight < 0.0 || config->type_weight > 100.0 ||
        config->type_weight != config->type_weight ||
        config->motion_weight < 0.0 || config->motion_weight > 100.0 ||
        config->motion_weight != config->motion_weight)
        return -EINVAL;

    memset(scheduler, 0, sizeof(*scheduler));
    scheduler->config = *config;
    scheduler->drop_permille =
        (uint32_t)(config->drop_ratio * 1000.0 + 0.5);
    scheduler->type_weight_q =
        (uint32_t)(config->type_weight * 1000.0 + 0.5);
    scheduler->motion_weight_q =
        (uint32_t)(config->motion_weight * 1000.0 + 0.5);

    if (scheduler->drop_permille > 1000)
        scheduler->drop_permille = 1000;

    return 0;
}

void ff_frame_rhythm_table_free(FrameRhythmTable *table)
{
    if (!table)
        return;
    free(table->rows);
    memset(table, 0, sizeof(*table));
}

static int frame_is_protected(const FrameRhythmScheduler *scheduler,
                             const FrameRhythmFrame *frame)
{
    return frame->protected_frame ||
           (scheduler->config.protect_keyframes && frame->key);
}

static int choose_fill_candidate(const FrameRhythmScheduler *scheduler,
                                 const FrameRhythmTable *table,
                                 const FrameRhythmFrame *frames,
                                 size_t nb_frames)
{
    int best = -1;

    for (size_t i = 0; i < nb_frames; i++) {
        if (table->rows[i].drop ||
            frame_is_protected(scheduler, &frames[i]))
            continue;
        if (best < 0 ||
            table->rows[i].importance < table->rows[best].importance ||
            (table->rows[i].importance == table->rows[best].importance &&
             i < (size_t)best))
            best = (int)i;
    }

    return best;
}

int ff_frame_rhythm_scheduler_plan(FrameRhythmScheduler *scheduler,
                                   const FrameRhythmFrame *frames,
                                   size_t nb_frames,
                                   FrameRhythmTable *table)
{
    uint64_t remainder;
    size_t wanted;
    int *slot_of = NULL;
    int *best_in_slot = NULL;
    int use_time_slots = 0;
    int64_t min_pts = INT64_MAX;
    int64_t max_pts = INT64_MIN;

    if (!scheduler || !table || (nb_frames && !frames))
        return -EINVAL;

    memset(table, 0, sizeof(*table));
    if (!nb_frames)
        return 0;

    table->rows = calloc(nb_frames, sizeof(*table->rows));
    if (!table->rows)
        return -ENOMEM;
    table->nb_rows = nb_frames;

    for (size_t i = 0; i < nb_frames; i++) {
        FrameRhythmRecord *row = &table->rows[i];

        row->frame_index = frames[i].index >= 0 ?
            (uint64_t)frames[i].index : (uint64_t)(scheduler->seen + i);
        row->pts_us    = frames[i].pts_us;
        row->type      = frames[i].type;
        row->key       = frames[i].key ? 1 : 0;
        row->motion    = frames[i].motion <= 1000 ? frames[i].motion : 1000;
        row->importance = ff_frame_rhythm_importance(scheduler, &frames[i]);
        row->rhythm_slot = -1;
        row->reason = FRAME_RHYTHM_REASON_KEEP_QUOTA;

        if (frame_is_protected(scheduler, &frames[i])) {
            row->reason = FRAME_RHYTHM_REASON_KEEP_PROTECTED;
            table->nb_protected++;
        }

        if (frames[i].pts_us != FRAME_RHYTHM_NOPTS) {
            min_pts = RHYTHM_MIN(min_pts, frames[i].pts_us);
            max_pts = RHYTHM_MAX(max_pts, frames[i].pts_us);
        }
    }

    scheduler->seen += nb_frames;
    remainder = (uint64_t)scheduler->quota_remainder +
                (uint64_t)nb_frames * scheduler->drop_permille;
    scheduler->quota_target += remainder / 1000;
    scheduler->quota_remainder = (uint32_t)(remainder % 1000);

    wanted = 0;
    if (scheduler->quota_target > scheduler->selected) {
        uint64_t backlog = scheduler->quota_target - scheduler->selected;
        wanted = backlog < nb_frames ? (size_t)backlog : nb_frames;
    }

    if (!wanted)
        return 0;

    slot_of = malloc(nb_frames * sizeof(*slot_of));
    best_in_slot = malloc(wanted * sizeof(*best_in_slot));
    if (!slot_of || !best_in_slot) {
        free(slot_of);
        free(best_in_slot);
        ff_frame_rhythm_table_free(table);
        return -ENOMEM;
    }

    for (size_t slot = 0; slot < wanted; slot++)
        best_in_slot[slot] = -1;

    if (max_pts > min_pts)
        use_time_slots = 1;

    for (size_t i = 0; i < nb_frames; i++) {
        size_t slot;

        if (use_time_slots && frames[i].pts_us != FRAME_RHYTHM_NOPTS) {
            uint64_t span = (uint64_t)(max_pts - min_pts);
            uint64_t position = (uint64_t)(frames[i].pts_us - min_pts);
            slot = (size_t)(position * wanted / span);
            if (slot >= wanted)
                slot = wanted - 1;
        } else {
            slot = i * wanted / nb_frames;
            if (slot >= wanted)
                slot = wanted - 1;
        }
        slot_of[i] = (int)slot;

        if (frame_is_protected(scheduler, &frames[i]))
            continue;

        if (best_in_slot[slot] < 0 ||
            table->rows[i].importance <
                table->rows[best_in_slot[slot]].importance ||
            (table->rows[i].importance ==
                 table->rows[best_in_slot[slot]].importance &&
             i < (size_t)best_in_slot[slot]))
            best_in_slot[slot] = (int)i;
    }

    for (size_t slot = 0; slot < wanted; slot++) {
        int index = best_in_slot[slot];

        if (index < 0)
            continue;

        table->rows[index].drop = 1;
        table->rows[index].reason = FRAME_RHYTHM_REASON_DROP_RHYTHM;
        table->rows[index].rhythm_slot = (int)slot;
        table->nb_dropped++;
        scheduler->selected++;
    }

    while (table->nb_dropped < wanted) {
        int index = choose_fill_candidate(scheduler, table, frames, nb_frames);

        if (index < 0)
            break;

        table->rows[index].drop = 1;
        table->rows[index].reason = FRAME_RHYTHM_REASON_DROP_RHYTHM;
        table->rows[index].rhythm_slot = slot_of[index];
        table->nb_dropped++;
        scheduler->selected++;
    }

    for (size_t i = 0; i < nb_frames; i++) {
        if (table->rows[i].drop)
            continue;
        if (frame_is_protected(scheduler, &frames[i]))
            table->rows[i].reason = FRAME_RHYTHM_REASON_KEEP_PROTECTED;
        else if (table->nb_dropped >= wanted)
            table->rows[i].reason = FRAME_RHYTHM_REASON_KEEP_QUOTA;
        else
            table->rows[i].reason = FRAME_RHYTHM_REASON_KEEP_NO_CANDIDATE;
    }

    free(slot_of);
    free(best_in_slot);
    return 0;
}
