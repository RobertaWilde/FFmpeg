/*
 * Field-order decision, motion measurement and comb residual assessment
 * for the deintguard filter.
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

#ifndef AVFILTER_DEINT_GUARD_H
#define AVFILTER_DEINT_GUARD_H

#include <stddef.h>
#include <stdint.h>

#define DEINT_GUARD_NOPTS INT64_MIN

enum DeintGuardOrderPolicy {
    DEINT_GUARD_ORDER_AUTO = 0,
    DEINT_GUARD_ORDER_TFF  = 1,
    DEINT_GUARD_ORDER_BFF  = 2,
};

enum DeintGuardFieldOrder {
    DEINT_GUARD_ORDER_UNKNOWN     = 0,
    DEINT_GUARD_ORDER_PROGRESSIVE = 1,
    DEINT_GUARD_ORDER_TOP_FIRST   = 2,
    DEINT_GUARD_ORDER_BOTTOM_FIRST = 3,
};

enum DeintGuardAction {
    DEINT_GUARD_ACTION_PASSTHROUGH = 0,
    DEINT_GUARD_ACTION_WEAVE       = 1,
    DEINT_GUARD_ACTION_ADAPTIVE    = 2,
    DEINT_GUARD_ACTION_SPATIAL     = 3,
};

enum DeintGuardReason {
    DEINT_GUARD_REASON_PROGRESSIVE_MARKER  = 0,
    DEINT_GUARD_REASON_PROGRESSIVE_DETECTED = 1,
    DEINT_GUARD_REASON_LOW_MOTION_WEAVE    = 2,
    DEINT_GUARD_REASON_MARKER_ORDER         = 3,
    DEINT_GUARD_REASON_MOTION_ORDER         = 4,
    DEINT_GUARD_REASON_FALLBACK_ORDER       = 5,
    DEINT_GUARD_REASON_POLICY_ORDER         = 6,
    DEINT_GUARD_REASON_COMB_ADAPTIVE        = 7,
    DEINT_GUARD_REASON_COMB_SPATIAL         = 8,
};

typedef struct DeintGuardPlane {
    const uint8_t *src;
    uint8_t *dst;
    ptrdiff_t src_linesize;
    ptrdiff_t dst_linesize;
    int width;
    int height;
    int depth;
} DeintGuardPlane;

typedef struct DeintGuardFrame {
    int64_t index;
    int64_t pts_us;
    int marker_order;
    int frame_rate_num;
    int frame_rate_den;
    const DeintGuardPlane *planes;
    int nb_planes;
    const struct DeintGuardFrame *previous;
} DeintGuardFrame;

typedef struct DeintGuardConfig {
    int order_policy;
    int motion_low;      ///< motion permille at or below which a clean weave is safe
    int comb_low;        ///< comb-density permille below which a frame is clean/progressive
    int comb_high;       ///< comb-density permille at/above which full reconstruction is used
    int block_size;      ///< local reconstruction block size in component pixels
} DeintGuardConfig;

typedef struct DeintGuardDecision {
    uint64_t frame_index;
    int64_t pts_us;
    int marker_order;
    int detected_order;
    int field_order;
    int action;
    int reason;
    uint32_t motion;             ///< normalized mean temporal difference, 0..1000
    uint32_t order_confidence;   ///< motion-based field-order confidence, 0..1000
    uint32_t comb_before;       ///< detected comb density before filtering, 0..1000
    uint32_t comb_after;        ///< detected comb density after filtering, 0..1000
    uint32_t block_count;
    uint32_t active_blocks;
} DeintGuardDecision;

typedef struct DeintGuardTable {
    DeintGuardDecision *rows;
    size_t nb_rows;
    uint64_t nb_passthrough;
    uint64_t nb_weave;
    uint64_t nb_adaptive;
    uint64_t nb_spatial;
    uint64_t nb_unknown_order;
    uint64_t nb_mislabeled_progressive;
    uint64_t comb_before_sum;
    uint64_t comb_after_sum;
} DeintGuardTable;

int ff_deint_guard_config_init(DeintGuardConfig *config);

int ff_deint_guard_decide(const DeintGuardConfig *config,
                          const DeintGuardFrame *frame,
                          DeintGuardDecision *decision);

int ff_deint_guard_render(const DeintGuardConfig *config,
                          const DeintGuardFrame *frame,
                          DeintGuardDecision *decision);

int ff_deint_guard_render_plane(const DeintGuardConfig *config,
                                const DeintGuardFrame *frame,
                                DeintGuardDecision *decision,
                                int plane_index);

int ff_deint_guard_process(const DeintGuardConfig *config,
                           const DeintGuardFrame *frame,
                           DeintGuardDecision *decision);

int ff_deint_guard_plan_table(const DeintGuardConfig *config,
                              const DeintGuardFrame *frames,
                              size_t nb_frames,
                              DeintGuardTable *table);

void ff_deint_guard_table_free(DeintGuardTable *table);

uint32_t ff_deint_guard_comb_score(const DeintGuardPlane *plane);
uint32_t ff_deint_guard_motion_score(const DeintGuardFrame *frame);

const char *ff_deint_guard_order_name(int order);
const char *ff_deint_guard_action_name(int action);
const char *ff_deint_guard_reason_name(int reason);

#endif /* AVFILTER_DEINT_GUARD_H */
