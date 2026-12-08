/*
 * Decision table, motion/field-order analysis and comb reconstruction for
 * the deintguard filter.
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

#include "deint_guard.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define GUARD_MIN(a, b) ((a) < (b) ? (a) : (b))
#define GUARD_MAX(a, b) ((a) > (b) ? (a) : (b))
#define GUARD_CLAMP(v, lo, hi) GUARD_MIN(GUARD_MAX(v, lo), hi)

const char *ff_deint_guard_order_name(int order)
{
    switch (order) {
    case DEINT_GUARD_ORDER_PROGRESSIVE:  return "progressive";
    case DEINT_GUARD_ORDER_TOP_FIRST:    return "tff";
    case DEINT_GUARD_ORDER_BOTTOM_FIRST: return "bff";
    case DEINT_GUARD_ORDER_UNKNOWN:
    default:                             return "unknown";
    }
}

const char *ff_deint_guard_action_name(int action)
{
    switch (action) {
    case DEINT_GUARD_ACTION_WEAVE:     return "weave";
    case DEINT_GUARD_ACTION_ADAPTIVE:  return "adaptive";
    case DEINT_GUARD_ACTION_SPATIAL:   return "spatial";
    case DEINT_GUARD_ACTION_PASSTHROUGH:
    default:                           return "passthrough";
    }
}

const char *ff_deint_guard_reason_name(int reason)
{
    switch (reason) {
    case DEINT_GUARD_REASON_PROGRESSIVE_MARKER:  return "progressive_marker";
    case DEINT_GUARD_REASON_PROGRESSIVE_DETECTED: return "progressive_detected";
    case DEINT_GUARD_REASON_LOW_MOTION_WEAVE:    return "low_motion_weave";
    case DEINT_GUARD_REASON_MARKER_ORDER:        return "marker_order";
    case DEINT_GUARD_REASON_MOTION_ORDER:         return "motion_order";
    case DEINT_GUARD_REASON_FALLBACK_ORDER:      return "fallback_top_first";
    case DEINT_GUARD_REASON_POLICY_ORDER:       return "policy_order";
    case DEINT_GUARD_REASON_COMB_ADAPTIVE:       return "comb_adaptive";
    case DEINT_GUARD_REASON_COMB_SPATIAL:        return "comb_spatial";
    default:                                     return "unknown_reason";
    }
}

int ff_deint_guard_config_init(DeintGuardConfig *config)
{
    if (!config)
        return -EINVAL;

    memset(config, 0, sizeof(*config));
    config->order_policy = DEINT_GUARD_ORDER_AUTO;
    config->motion_low   = 12;
    config->comb_low     = 120;
    config->comb_high    = 350;
    config->block_size   = 16;
    return 0;
}

static int config_valid(const DeintGuardConfig *config)
{
    return config &&
           config->order_policy >= DEINT_GUARD_ORDER_AUTO &&
           config->order_policy <= DEINT_GUARD_ORDER_BFF &&
           config->motion_low >= 0 && config->motion_low <= 1000 &&
           config->comb_low >= 0 && config->comb_low <= 1000 &&
           config->comb_high >= 0 && config->comb_high <= 1000 &&
           config->comb_low <= config->comb_high &&
           config->block_size >= 4 && config->block_size <= 64;
}

static int sample_value(const uint8_t *row, int x, int depth)
{
    if (depth > 8)
        return ((const uint16_t *)row)[x];
    return row[x];
}

static void set_sample_value(uint8_t *row, int x, int depth, int value)
{
    if (depth > 8)
        ((uint16_t *)row)[x] = (uint16_t)GUARD_CLAMP(value, 0, 65535);
    else
        row[x] = (uint8_t)GUARD_CLAMP(value, 0, 255);
}

static int plane_max_value(int depth)
{
    depth = GUARD_CLAMP(depth, 8, 16);
    return depth >= 16 ? 65535 : (1 << depth) - 1;
}

uint32_t ff_deint_guard_comb_score(const DeintGuardPlane *plane)
{
    int max_value;
    int edge_threshold;
    int highpass_threshold;
    int x_step, y_step;
    uint64_t combed = 0;
    uint64_t total = 0;
    int y, x;

    if (!plane || !plane->src || plane->width <= 0 || plane->height < 3)
        return 0;

    max_value = plane_max_value(plane->depth);
    edge_threshold = GUARD_MAX(1, max_value * 9 / 255);
    highpass_threshold = edge_threshold * 6;
    x_step = GUARD_MAX(1, plane->width / 128);
    y_step = GUARD_MAX(1, plane->height / 64);

    for (y = 2; y < plane->height - 2; y += y_step) {
        const uint8_t *row_m2 = plane->src + (size_t)(y - 2) * plane->src_linesize;
        const uint8_t *row_m1 = plane->src + (size_t)(y - 1) * plane->src_linesize;
        const uint8_t *row_0  = plane->src + (size_t)y * plane->src_linesize;
        const uint8_t *row_p1 = plane->src + (size_t)(y + 1) * plane->src_linesize;
        const uint8_t *row_p2 = plane->src + (size_t)(y + 2) * plane->src_linesize;

        for (x = 0; x < plane->width; x += x_step) {
            int center   = sample_value(row_0, x, plane->depth);
            int up1      = sample_value(row_m1, x, plane->depth);
            int down1    = sample_value(row_p1, x, plane->depth);
            int up2      = sample_value(row_m2, x, plane->depth);
            int down2    = sample_value(row_p2, x, plane->depth);
            int vertical1 = abs(center - up1);
            int vertical2 = abs(center - down1);
            int highpass = abs(4 * center - 3 * (up1 + down1) + (up2 + down2));

            total++;
            if (vertical1 > edge_threshold &&
                vertical2 > edge_threshold &&
                highpass > highpass_threshold)
                combed++;
        }
    }

    if (!total) {
        for (y = 0; y + 1 < plane->height; y += y_step) {
            const uint8_t *row0 = plane->src + (size_t)y * plane->src_linesize;
            const uint8_t *row1 = plane->src + (size_t)(y + 1) * plane->src_linesize;

            for (x = 0; x < plane->width; x += x_step) {
                total++;
                if (abs(sample_value(row0, x, plane->depth) -
                        sample_value(row1, x, plane->depth)) > edge_threshold)
                    combed++;
            }
        }
    }

    if (!total)
        return 0;
    return (uint32_t)(combed * 1000ULL / total);
}

static uint32_t plane_mean_absolute_difference(const DeintGuardPlane *current,
                                               const DeintGuardPlane *reference,
                                               int current_parity,
                                               int reference_parity)
{
    int max_value;
    int x_step;
    uint64_t sum = 0;
    uint64_t count = 0;
    int field_lines;
    int line;
    int x;

    if (!current || !reference || !current->src || !reference->src ||
        current->width != reference->width ||
        current->height != reference->height ||
        current->depth != reference->depth)
        return 0;

    max_value = plane_max_value(current->depth);
    x_step = GUARD_MAX(1, current->width / 128);
    field_lines = (current->height + 1) / 2;

    for (line = 0; line < field_lines; line++) {
        int y_current = 2 * line + current_parity;
        int y_reference = 2 * line + reference_parity;
        const uint8_t *current_row;
        const uint8_t *reference_row;

        if (y_current >= current->height || y_reference >= reference->height)
            break;

        current_row = current->src + (size_t)y_current * current->src_linesize;
        reference_row = reference->src + (size_t)y_reference * reference->src_linesize;

        for (x = 0; x < current->width; x += x_step) {
            int difference = sample_value(current_row, x, current->depth) -
                             sample_value(reference_row, x, reference->depth);
            sum += (uint64_t)(difference < 0 ? -difference : difference);
            count++;
        }
    }

    if (!count)
        return 0;
    return (uint32_t)GUARD_CLAMP(sum * 1000ULL / count / max_value, 0, 1000);
}

uint32_t ff_deint_guard_motion_score(const DeintGuardFrame *frame)
{
    const DeintGuardPlane *current;
    const DeintGuardPlane *reference;
    int max_value;
    int x_step;
    int y_step;
    uint64_t sum = 0;
    uint64_t count = 0;
    int y, x;

    if (!frame || frame->nb_planes < 1 || !frame->planes ||
        !frame->previous || frame->previous->nb_planes < 1 ||
        !frame->previous->planes)
        return 0;

    current = &frame->planes[0];
    reference = &frame->previous->planes[0];
    if (!current->src || !reference->src ||
        current->width != reference->width ||
        current->height != reference->height ||
        current->depth != reference->depth)
        return 0;

    max_value = plane_max_value(current->depth);
    x_step = GUARD_MAX(1, current->width / 128);
    y_step = GUARD_MAX(1, current->height / 64);

    for (y = 0; y < current->height; y += y_step) {
        const uint8_t *current_row = current->src + (size_t)y * current->src_linesize;
        const uint8_t *reference_row = reference->src + (size_t)y * reference->src_linesize;

        for (x = 0; x < current->width; x += x_step) {
            int difference = sample_value(current_row, x, current->depth) -
                             sample_value(reference_row, x, reference->depth);
            sum += (uint64_t)(difference < 0 ? -difference : difference);
            count++;
        }
    }

    if (!count)
        return 0;
    return (uint32_t)GUARD_CLAMP(sum * 1000ULL / count / max_value, 0, 1000);
}

static int detect_motion_order(const DeintGuardFrame *frame,
                               uint32_t *confidence)
{
    uint32_t tff_distance;
    uint32_t bff_distance;
    uint32_t low;
    uint32_t high;
    uint32_t margin;

    *confidence = 0;
    if (!frame->previous || frame->previous->nb_planes < 1 ||
        !frame->previous->planes)
        return DEINT_GUARD_ORDER_UNKNOWN;

    /*
     * In a TFF sequence the current top field is temporally adjacent to the
     * previous bottom field.  In a BFF sequence the cross pairing is reversed.
     * Compare corresponding field line ordinals rather than identical row parity.
     */
    tff_distance = plane_mean_absolute_difference(&frame->planes[0],
                                                  &frame->previous->planes[0],
                                                  0, 1);
    bff_distance = plane_mean_absolute_difference(&frame->planes[0],
                                                  &frame->previous->planes[0],
                                                  1, 0);
    low = GUARD_MIN(tff_distance, bff_distance);
    high = GUARD_MAX(tff_distance, bff_distance);
    margin = high - low;

    if (margin < 12 || margin * 4 < high)
        return DEINT_GUARD_ORDER_UNKNOWN;

    *confidence = (uint32_t)GUARD_CLAMP((int)margin * 16, 0, 1000);
    return tff_distance < bff_distance ?
           DEINT_GUARD_ORDER_TOP_FIRST : DEINT_GUARD_ORDER_BOTTOM_FIRST;
}

int ff_deint_guard_decide(const DeintGuardConfig *config,
                          const DeintGuardFrame *frame,
                          DeintGuardDecision *decision)
{
    int detected_order;
    uint32_t confidence = 0;
    int marker_order;

    if (!config_valid(config) || !frame || !frame->planes ||
        frame->nb_planes <= 0 || !decision)
        return -EINVAL;

    memset(decision, 0, sizeof(*decision));
    decision->frame_index = frame->index >= 0 ? (uint64_t)frame->index : 0;
    decision->pts_us = frame->pts_us;
    decision->marker_order = frame->marker_order;
    marker_order = frame->marker_order;

    decision->comb_before = ff_deint_guard_comb_score(&frame->planes[0]);
    decision->motion = ff_deint_guard_motion_score(frame);
    decision->detected_order = detect_motion_order(frame, &confidence);
    decision->order_confidence = confidence;
    detected_order = decision->detected_order;

    if (marker_order == DEINT_GUARD_ORDER_PROGRESSIVE) {
        decision->field_order = DEINT_GUARD_ORDER_PROGRESSIVE;
        decision->action = DEINT_GUARD_ACTION_PASSTHROUGH;
        decision->reason = DEINT_GUARD_REASON_PROGRESSIVE_MARKER;
        return 0;
    }

    if (config->order_policy == DEINT_GUARD_ORDER_TFF) {
        decision->field_order = DEINT_GUARD_ORDER_TOP_FIRST;
        decision->reason = DEINT_GUARD_REASON_POLICY_ORDER;
    } else if (config->order_policy == DEINT_GUARD_ORDER_BFF) {
        decision->field_order = DEINT_GUARD_ORDER_BOTTOM_FIRST;
        decision->reason = DEINT_GUARD_REASON_POLICY_ORDER;
    } else if (marker_order == DEINT_GUARD_ORDER_TOP_FIRST ||
               marker_order == DEINT_GUARD_ORDER_BOTTOM_FIRST) {
        decision->field_order = marker_order;
        decision->reason = DEINT_GUARD_REASON_MARKER_ORDER;
    } else if (detected_order != DEINT_GUARD_ORDER_UNKNOWN &&
               confidence >= 200) {
        decision->field_order = detected_order;
        decision->reason = DEINT_GUARD_REASON_MOTION_ORDER;
    } else {
        /* Unknown marker and inconclusive motion evidence: use top-first as
         * the deterministic priority default instead of failing the stream. */
        decision->field_order = DEINT_GUARD_ORDER_TOP_FIRST;
        decision->reason = DEINT_GUARD_REASON_FALLBACK_ORDER;
        decision->marker_order = DEINT_GUARD_ORDER_UNKNOWN;
    }

    if (decision->comb_before < (uint32_t)config->comb_low) {
        if (marker_order == DEINT_GUARD_ORDER_TOP_FIRST ||
            marker_order == DEINT_GUARD_ORDER_BOTTOM_FIRST) {
            decision->field_order = DEINT_GUARD_ORDER_PROGRESSIVE;
            decision->action = DEINT_GUARD_ACTION_PASSTHROUGH;
            decision->reason = DEINT_GUARD_REASON_PROGRESSIVE_DETECTED;
        } else if (decision->motion <= (uint32_t)config->motion_low) {
            decision->action = DEINT_GUARD_ACTION_WEAVE;
            decision->reason = DEINT_GUARD_REASON_LOW_MOTION_WEAVE;
        } else {
            decision->action = DEINT_GUARD_ACTION_PASSTHROUGH;
            decision->reason = DEINT_GUARD_REASON_PROGRESSIVE_DETECTED;
        }
        return 0;
    }

    if (decision->motion <= (uint32_t)config->motion_low) {
        decision->action = DEINT_GUARD_ACTION_WEAVE;
        decision->reason = DEINT_GUARD_REASON_LOW_MOTION_WEAVE;
    } else if (decision->comb_before >= (uint32_t)config->comb_high) {
        decision->action = DEINT_GUARD_ACTION_SPATIAL;
        decision->reason = DEINT_GUARD_REASON_COMB_SPATIAL;
    } else {
        decision->action = DEINT_GUARD_ACTION_ADAPTIVE;
        decision->reason = DEINT_GUARD_REASON_COMB_ADAPTIVE;
    }

    return 0;
}

static int region_is_combed(const DeintGuardPlane *plane,
                           int x0, int y0, int width, int height,
                           int comb_low)
{
    DeintGuardPlane region = *plane;
    region.src = plane->src + (size_t)y0 * plane->src_linesize +
                 (plane->depth > 8 ? (size_t)x0 * 2 : x0);
    region.src_linesize = plane->src_linesize;
    region.width = width;
    region.height = height;

    return ff_deint_guard_comb_score(&region) >= (uint32_t)comb_low;
}

static void interpolate_row_segment(const DeintGuardPlane *plane,
                                     int y, int x0, int x1,
                                     uint8_t *dst_row)
{
    const uint8_t *src_row = plane->src + (size_t)y * plane->src_linesize;
    const uint8_t *up_row = y > 0 ?
        plane->src + (size_t)(y - 1) * plane->src_linesize : NULL;
    const uint8_t *down_row = y + 1 < plane->height ?
        plane->src + (size_t)(y + 1) * plane->src_linesize : NULL;
    int x;

    for (x = x0; x < x1; x++) {
        int value;

        if (up_row && down_row) {
            int up = sample_value(up_row, x, plane->depth);
            int down = sample_value(down_row, x, plane->depth);
            value = (up + down + 1) >> 1;
        } else if (up_row) {
            value = sample_value(up_row, x, plane->depth);
        } else if (down_row) {
            value = sample_value(down_row, x, plane->depth);
        } else {
            value = sample_value(src_row, x, plane->depth);
        }
        set_sample_value(dst_row, x, plane->depth, value);
    }
}

int ff_deint_guard_render_plane(const DeintGuardConfig *config,
                                const DeintGuardFrame *frame,
                                DeintGuardDecision *decision,
                                int plane_index)
{
    int retain_parity;
    int block_size;

    if (!config_valid(config) || !frame || !frame->planes ||
        frame->nb_planes <= 0 || !decision)
        return -EINVAL;
    if (plane_index < 0 || plane_index >= frame->nb_planes)
        return -EINVAL;

    if (decision->action == DEINT_GUARD_ACTION_PASSTHROUGH ||
        decision->action == DEINT_GUARD_ACTION_WEAVE) {
        const DeintGuardPlane *plane = &frame->planes[plane_index];
        int row_bytes = plane->width * (plane->depth > 8 ? 2 : 1);
        int y;

        if (plane->src && plane->dst && plane->width > 0 &&
            plane->height > 0) {
            for (y = 0; y < plane->height; y++) {
                memcpy(plane->dst + (size_t)y * plane->dst_linesize,
                       plane->src + (size_t)y * plane->src_linesize,
                       (size_t)row_bytes);
            }
        }
        return 0;
    }

    retain_parity = decision->field_order == DEINT_GUARD_ORDER_BOTTOM_FIRST ? 1 : 0;
    block_size = config->block_size;

    {
        const DeintGuardPlane *plane = &frame->planes[plane_index];
        int x_blocks;
        int y_blocks;
        uint8_t *active_blocks = NULL;
        int by, bx;
        int y;

        if (!plane->src || !plane->dst || plane->width <= 0 ||
            plane->height <= 0)
            return 0;

        x_blocks = (plane->width + block_size - 1) / block_size;
        y_blocks = (plane->height + block_size - 1) / block_size;

        if (decision->action == DEINT_GUARD_ACTION_ADAPTIVE) {
            active_blocks = calloc((size_t)x_blocks * y_blocks, 1);
            if (!active_blocks)
                return -ENOMEM;

            for (by = 0; by < y_blocks; by++) {
                int y0 = by * block_size;
                int block_height = GUARD_MIN(block_size, plane->height - y0);
                for (bx = 0; bx < x_blocks; bx++) {
                    int x0 = bx * block_size;
                    int block_width = GUARD_MIN(block_size, plane->width - x0);
                    if (region_is_combed(plane, x0, y0, block_width,
                                         block_height, config->comb_low))
                        active_blocks[by * x_blocks + bx] = 1;
                }
            }

            if (plane_index == 0) {
                decision->block_count = (uint32_t)x_blocks * y_blocks;
                for (by = 0; by < y_blocks; by++)
                    for (bx = 0; bx < x_blocks; bx++)
                        decision->active_blocks += active_blocks[by * x_blocks + bx];
            }
        } else if (plane_index == 0) {
            decision->block_count = (uint32_t)x_blocks * y_blocks;
            decision->active_blocks = decision->block_count;
        }

        for (y = 0; y < plane->height; y++) {
            uint8_t *dst_row = plane->dst + (size_t)y * plane->dst_linesize;
            const uint8_t *src_row = plane->src + (size_t)y * plane->src_linesize;
            int reconstruct_row = (y & 1) != retain_parity;

            if (!reconstruct_row) {
                memcpy(dst_row, src_row,
                       (size_t)plane->width * (plane->depth > 8 ? 2 : 1));
                continue;
            }

            if (decision->action == DEINT_GUARD_ACTION_SPATIAL) {
                interpolate_row_segment(plane, y, 0, plane->width, dst_row);
                continue;
            }

            for (bx = 0; bx < x_blocks; bx++) {
                int x0 = bx * block_size;
                int x1 = GUARD_MIN(plane->width, x0 + block_size);
                int block_y = y / block_size;

                if (active_blocks[block_y * x_blocks + bx])
                    interpolate_row_segment(plane, y, x0, x1, dst_row);
                else
                    memcpy(dst_row + (plane->depth > 8 ? (size_t)x0 * 2 : x0),
                           src_row + (plane->depth > 8 ? (size_t)x0 * 2 : x0),
                           (size_t)(x1 - x0) * (plane->depth > 8 ? 2 : 1));
            }
        }

        free(active_blocks);
    }

    return 0;
}

int ff_deint_guard_render(const DeintGuardConfig *config,
                          const DeintGuardFrame *frame,
                          DeintGuardDecision *decision)
{
    int plane_index;
    int ret;

    if (!config_valid(config) || !frame || !frame->planes ||
        frame->nb_planes <= 0 || !decision)
        return -EINVAL;

    for (plane_index = 0; plane_index < frame->nb_planes; plane_index++) {
        ret = ff_deint_guard_render_plane(config, frame, decision, plane_index);
        if (ret < 0)
            return ret;
    }

    return 0;
}

int ff_deint_guard_process(const DeintGuardConfig *config,
                           const DeintGuardFrame *frame,
                           DeintGuardDecision *decision)
{
    DeintGuardPlane residual_plane;
    int ret;

    ret = ff_deint_guard_decide(config, frame, decision);
    if (ret < 0)
        return ret;

    ret = ff_deint_guard_render(config, frame, decision);
    if (ret < 0)
        return ret;

    if (frame->nb_planes > 0 && frame->planes[0].dst) {
        residual_plane = frame->planes[0];
        residual_plane.src = frame->planes[0].dst;
        residual_plane.src_linesize = frame->planes[0].dst_linesize;
        decision->comb_after = ff_deint_guard_comb_score(&residual_plane);
    } else {
        decision->comb_after = decision->comb_before;
    }

    return 0;
}

int ff_deint_guard_plan_table(const DeintGuardConfig *config,
                              const DeintGuardFrame *frames,
                              size_t nb_frames,
                              DeintGuardTable *table)
{
    size_t i;
    int ret;

    if (!table)
        return -EINVAL;

    memset(table, 0, sizeof(*table));
    if (nb_frames == 0)
        return 0;
    if (!frames || !config_valid(config))
        return -EINVAL;

    table->rows = calloc(nb_frames, sizeof(*table->rows));
    if (!table->rows)
        return -ENOMEM;
    table->nb_rows = nb_frames;

    for (i = 0; i < nb_frames; i++) {
        DeintGuardDecision *row = &table->rows[i];

        ret = ff_deint_guard_decide(config, &frames[i], row);
        if (ret < 0) {
            free(table->rows);
            memset(table, 0, sizeof(*table));
            return ret;
        }

        table->comb_before_sum += row->comb_before;
        table->comb_after_sum += row->comb_after;
        if (row->marker_order == DEINT_GUARD_ORDER_UNKNOWN)
            table->nb_unknown_order++;
        if (row->reason == DEINT_GUARD_REASON_PROGRESSIVE_DETECTED)
            table->nb_mislabeled_progressive++;

        switch (row->action) {
        case DEINT_GUARD_ACTION_PASSTHROUGH: table->nb_passthrough++; break;
        case DEINT_GUARD_ACTION_WEAVE:       table->nb_weave++; break;
        case DEINT_GUARD_ACTION_ADAPTIVE:   table->nb_adaptive++; break;
        case DEINT_GUARD_ACTION_SPATIAL:     table->nb_spatial++; break;
        }
    }

    return 0;
}

void ff_deint_guard_table_free(DeintGuardTable *table)
{
    if (!table)
        return;
    free(table->rows);
    memset(table, 0, sizeof(*table));
}
