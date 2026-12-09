/*
 * Streaming waveform-similarity overlap-add speed rearrangement engine.
 *
 * The scheduler places one Hann-windowed grain every `hop` output samples and
 * advances the analysis position by `hop * speed` input samples per grain.
 * Analysis positions are derived from the grain index as rounded absolute
 * positions, so the long-term input/output ratio is exact and no error can
 * accumulate over arbitrarily long material.  A small search around the
 * nominal analysis position minimises the waveform distance against the
 * previous grain, which keeps grain boundaries continuous instead of
 * producing the frame-skip-like stutter of naive chunk repetition.
 *
 * All buffers are fixed-size and allocated once; the ring indices and the
 * overlap-add state are the only per-stream state.  A single mutex serialises
 * every public entry point.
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

#include <math.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "libavutil/error.h"
#include "libavutil/mem.h"

#include "audio_speed_rearrange.h"

#define RING_MASK(cap) ((size_t)(cap) - 1u)

#define CORRELATION_LENGTH 32

static void set_error(AudioSpeedRearrange *r, int code, const char *fmt, ...)
{
	va_list ap;

	r->last_error_code = code;
	va_start(ap, fmt);
	vsnprintf(r->last_error, sizeof(r->last_error), fmt, ap);
	va_end(ap);
}

static int validate_config(const AudioSpeedRearrangeConfig *cfg,
							char *message, size_t message_size)
{
	if (!isfinite(cfg->speed) || cfg->speed <= 0.0) {
		snprintf(message, message_size,
				 "invalid speed %g: speed must be a finite positive number "
				 "(zero and negative speeds are not supported)", cfg->speed);
		return AVERROR(EINVAL);
	}
	if (cfg->speed < AUDIO_SPEED_REARRANGE_MIN_SPEED ||
		cfg->speed > AUDIO_SPEED_REARRANGE_MAX_SPEED) {
		snprintf(message, message_size,
				 "speed %g is outside the supported range [%g, %g]; "
				 "use 0.25, 0.5 or 0.75 for the programme delivery speeds",
				 cfg->speed, AUDIO_SPEED_REARRANGE_MIN_SPEED,
				 AUDIO_SPEED_REARRANGE_MAX_SPEED);
		return AVERROR(EINVAL);
	}
	if (cfg->sample_rate <= 0 ||
		cfg->sample_rate > AUDIO_SPEED_REARRANGE_MAX_SAMPLE_RATE) {
		snprintf(message, message_size,
				 "invalid sample rate %d: expected 1..%d Hz",
				 cfg->sample_rate, AUDIO_SPEED_REARRANGE_MAX_SAMPLE_RATE);
		return AVERROR(EINVAL);
	}
	if (cfg->channels < 1 || cfg->channels > AUDIO_SPEED_REARRANGE_MAX_CHANNELS) {
		snprintf(message, message_size,
				 "invalid channel count %d: expected 1..%d",
				 cfg->channels, AUDIO_SPEED_REARRANGE_MAX_CHANNELS);
		return AVERROR(EINVAL);
	}
	if (cfg->window_samples != 0 &&
		(cfg->window_samples < 256 ||
		 cfg->window_samples > AUDIO_SPEED_REARRANGE_MAX_WINDOW)) {
		snprintf(message, message_size,
				 "window_samples %d is outside [256, %d] or zero for automatic",
				 cfg->window_samples, AUDIO_SPEED_REARRANGE_MAX_WINDOW);
		return AVERROR(EINVAL);
	}
	if (cfg->search_samples != 0 &&
		(cfg->search_samples < 0 ||
		 cfg->search_samples > AUDIO_SPEED_REARRANGE_MAX_SEARCH)) {
		snprintf(message, message_size,
				 "search_samples %d is outside [0, %d] or zero for automatic",
				 cfg->search_samples, AUDIO_SPEED_REARRANGE_MAX_SEARCH);
		return AVERROR(EINVAL);
	}
	return 0;
}

static void derive_parameters(AudioSpeedRearrange *r)
{
	const AudioSpeedRearrangeConfig *cfg = &r->config;
	int window = cfg->window_samples;
	int search = cfg->search_samples;

	if (!window) {
		/* Roughly 24 ms of analysis window at the configured rate; short
		 * enough to localise transients and keep grain jitter bounded. */
		window = (int)((long long)cfg->sample_rate * 24 / 1000);
		window = FFMAX(256, FFMIN(2048, window));
	}
	/* Keep the window a multiple of eight so the half-window synthesis hop is
	 * a multiple of four and the three delivery speeds pace exactly. */
	window &= ~7;
	if (window < 256)
		window = 256;

	r->window = window;
	r->hop = window / 2;

	if (!search)
		search = FFMAX(8, FFMIN(16, r->hop / 32));
	r->search = search;
}

static size_t engine_buffer_bytes(const AudioSpeedRearrange *r)
{
	size_t bytes = (size_t)r->window * sizeof(float);
	bytes += (size_t)r->hop * sizeof(float);
	for (int c = 0; c < r->config.channels; c++) {
		bytes += AUDIO_SPEED_REARRANGE_INPUT_CAP * sizeof(float);
		bytes += AUDIO_SPEED_REARRANGE_OUTPUT_CAP * sizeof(float);
		bytes += (size_t)r->window * sizeof(float) * 2;
	}
	return bytes;
}

int ff_audio_speed_rearrange_init(AudioSpeedRearrange *r,
								  const AudioSpeedRearrangeConfig *config)
{
	int ret;

	if (!r || !config)
		return AVERROR(EINVAL);

	memset(r, 0, sizeof(*r));

	ret = validate_config(config, r->last_error, sizeof(r->last_error));
	if (ret < 0) {
		r->last_error_code = ret;
		return ret;
	}

	r->config = *config;
	derive_parameters(r);

	ret = ff_mutex_init(&r->lock, NULL);
	if (ret != 0) {
		set_error(r, AVERROR(ret), "mutex init failed: %s", strerror(ret));
		r->last_error_code = AVERROR(ret);
		return r->last_error_code;
	}
	r->lock_initialized = 1;

	r->window_function = av_malloc_array((size_t)r->window, sizeof(float));
	r->normalization = av_malloc_array((size_t)r->hop, sizeof(float));
	if (!r->window_function || !r->normalization)
		goto fail_nomem;

	for (int c = 0; c < r->config.channels; c++) {
		AudioSpeedRearrangeChannel *ch = &r->channels_state[c];

		ch->input_ring = av_malloc_array(AUDIO_SPEED_REARRANGE_INPUT_CAP,
										 sizeof(float));
		ch->output_ring = av_malloc_array(AUDIO_SPEED_REARRANGE_OUTPUT_CAP,
										  sizeof(float));
		ch->accumulator = av_calloc((size_t)r->window, sizeof(float));
		ch->previous_segment = av_malloc_array((size_t)r->window,
												sizeof(float));
		if (!ch->input_ring || !ch->output_ring ||
			!ch->accumulator || !ch->previous_segment)
			goto fail_nomem;
	}

	{
		const double pi = 4.0 * atan(1.0);
		int i;

		for (i = 0; i < r->window; i++) {
			r->window_function[i] =
				0.5f * (1.0f - (float)cos(2.0 * pi * (double)i /
										  (double)(r->window - 1)));
		}
		for (i = 0; i < r->hop; i++) {
			float gain = r->window_function[i] +
						 r->window_function[i + r->hop];
			r->normalization[i] = gain > 1e-6f ? 1.0f / gain : 1.0f;
		}
	}

	r->buffer_bytes = engine_buffer_bytes(r);
	r->buffer_cap_bytes = r->buffer_bytes;

	if (r->buffer_cap_bytes > AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES) {
		set_error(r, AVERROR(EINVAL),
				  "configuration exceeds the hard buffer cap (%zu > %u bytes)",
				  r->buffer_cap_bytes,
				  (unsigned)AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES);
		r->last_error_code = AVERROR(EINVAL);
		goto fail;
	}

	return 0;

fail_nomem:
	set_error(r, AVERROR(ENOMEM), "failed to allocate fixed engine buffers");
	r->last_error_code = AVERROR(ENOMEM);
fail:
	ff_audio_speed_rearrange_free(r);
	return r->last_error_code;
}

void ff_audio_speed_rearrange_free(AudioSpeedRearrange *r)
{
	if (!r)
		return;

	if (r->lock_initialized)
		ff_mutex_destroy(&r->lock);
	r->lock_initialized = 0;

	av_freep(&r->window_function);
	av_freep(&r->normalization);

	for (int c = 0; c < AUDIO_SPEED_REARRANGE_MAX_CHANNELS; c++) {
		AudioSpeedRearrangeChannel *ch = &r->channels_state[c];

		av_freep(&ch->input_ring);
		av_freep(&ch->output_ring);
		av_freep(&ch->accumulator);
		av_freep(&ch->previous_segment);
	}
}

AudioSpeedRearrange *ff_audio_speed_rearrange_alloc(
		const AudioSpeedRearrangeConfig *config)
{
	AudioSpeedRearrange *r = av_mallocz(sizeof(*r));

	if (!r)
		return NULL;
	if (ff_audio_speed_rearrange_init(r, config) < 0) {
		av_free(r);
		return NULL;
	}
	return r;
}

void ff_audio_speed_rearrange_release(AudioSpeedRearrange *r)
{
	if (!r)
		return;
	ff_audio_speed_rearrange_free(r);
	av_free(r);
}

const char *ff_audio_speed_rearrange_error_string(const AudioSpeedRearrange *r)
{
	if (!r)
		return "null engine";

	if (r->lock_initialized)
		ff_mutex_lock((AVMutex *)&r->lock);
	const char *message = r->last_error[0] ? r->last_error : "no error";
	if (r->lock_initialized)
		ff_mutex_unlock((AVMutex *)&r->lock);
	return message;
}

const char *ff_audio_speed_rearrange_speed_label(double speed)
{
	if (speed == 0.25)
		return "0.25";
	if (speed == 0.5)
		return "0.5";
	if (speed == 0.75)
		return "0.75";
	return NULL;
}

static uint64_t nominal_position_locked(const AudioSpeedRearrange *r,
										 uint64_t grain_index)
{
	double position = (double)grain_index * (double)r->hop *
					  r->config.speed;

	return (uint64_t)llround(position);
}

/* Map an absolute input sample index to a circular input-ring slot.
 * The caller holds the mutex and the index is known to be valid. */
static float input_sample_locked(const AudioSpeedRearrange *r, int channel,
								 uint64_t absolute_index)
{
	uint64_t oldest = r->total_input - r->input_count;
	size_t offset = (size_t)(absolute_index - oldest);
	size_t slot = (r->input_read_pos + offset) &
				  RING_MASK(AUDIO_SPEED_REARRANGE_INPUT_CAP);

	if (absolute_index >= r->total_input || absolute_index < oldest)
		return 0.0f;
	return r->channels_state[channel].input_ring[slot];
}

static int candidate_available_locked(const AudioSpeedRearrange *r,
									 int64_t start, int length)
{
	return start >= 0 &&
		   (uint64_t)start + (uint64_t)length <= r->total_input;
}

/* Choose the alignment offset minimising waveform distance between the
 * current grain's first overlap half and the previous grain's second half,
 * which are the two regions overlap-added at the next synthesis block.
 * Uses channel 0 only so all channels share one time alignment. */
static int choose_alignment_locked(AudioSpeedRearrange *r, uint64_t nominal)
{
	int best_shift = 0;
	float best_distance = INFINITY;
	int correlation = FFMIN(CORRELATION_LENGTH, r->hop);
	int d;

	if (!r->config.alignment || r->search <= 0 || r->grain_index == 0 ||
		!r->channels_state[0].previous_segment)
		return 0;

	for (d = -r->search; d <= r->search; d++) {
		int64_t candidate = (int64_t)nominal + d;
		float distance = 0.0f;
		int i;

		if (!candidate_available_locked(r, candidate, r->window))
			continue;

		for (i = 0; i < correlation; i++) {
			float current = input_sample_locked(
				r, 0, (uint64_t)(candidate + i));
			float reference = r->channels_state[0].previous_segment
								 [r->hop + i];
			float delta = current - reference;

			distance += delta * delta;
		}

		if (distance < best_distance) {
			best_distance = distance;
			best_shift = d;
		}
	}

	return best_shift;
}

static void write_output_block_locked(AudioSpeedRearrange *r)
{
	size_t write_slot = (r->output_read_pos + r->output_count) &
						RING_MASK(AUDIO_SPEED_REARRANGE_OUTPUT_CAP);
	int c, i;

	for (c = 0; c < r->config.channels; c++) {
		float *ring = r->channels_state[c].output_ring;

		for (i = 0; i < r->hop; i++) {
			float value = r->channels_state[c].accumulator[i] *
						  r->normalization[i];
			size_t slot;

			if (value > 1.0f)
				value = 1.0f;
			else if (value < -1.0f)
				value = -1.0f;

			slot = (write_slot + (size_t)i) &
				   RING_MASK(AUDIO_SPEED_REARRANGE_OUTPUT_CAP);
			ring[slot] = value;
		}
	}

	r->output_count += (size_t)r->hop;
}

static void run_grain_locked(AudioSpeedRearrange *r)
{
	uint64_t nominal = nominal_position_locked(r, r->grain_index);
	int shift = choose_alignment_locked(r, nominal);
	int64_t chosen_signed = (int64_t)nominal + shift;
	uint64_t chosen;
	int c, i;

	if (chosen_signed < 0)
		chosen_signed = 0;
	chosen = (uint64_t)chosen_signed;

	if (shift != 0)
		r->alignment_shifts++;

	for (c = 0; c < r->config.channels; c++) {
		AudioSpeedRearrangeChannel *ch = &r->channels_state[c];

		for (i = 0; i < r->window; i++) {
			float sample = input_sample_locked(r, c, chosen + (uint64_t)i);

			ch->accumulator[i] += sample * r->window_function[i];
			if (c == 0)
				ch->previous_segment[i] = sample;
		}
	}

	write_output_block_locked(r);

	for (c = 0; c < r->config.channels; c++) {
		AudioSpeedRearrangeChannel *ch = &r->channels_state[c];

		memmove(ch->accumulator, ch->accumulator + r->hop,
				(size_t)(r->window - r->hop) * sizeof(float));
		memset(ch->accumulator + (r->window - r->hop), 0,
			   (size_t)r->hop * sizeof(float));
	}

	/* Reclaim input older than the current nominal search lower bound; future
	 * nominal positions are monotonic so this data can never be read again. */
	{
		uint64_t oldest = r->total_input - r->input_count;
		uint64_t frontier = nominal >= (uint64_t)r->search
								? nominal - (uint64_t)r->search
								: 0;

		if (frontier > oldest) {
			int64_t drop = FFMIN((int64_t)r->input_count,
								 (int64_t)(frontier - oldest));

			r->input_read_pos = (r->input_read_pos + (size_t)drop) &
								RING_MASK(AUDIO_SPEED_REARRANGE_INPUT_CAP);
			r->input_count -= (size_t)drop;
		}
	}

	r->grain_index++;
}

static void emit_tail_locked(AudioSpeedRearrange *r)
{
	write_output_block_locked(r);
	r->tail_emitted = 1;
}

/* Produce every grain that the available input and output ring space allow.
 * At end-of-stream the scheduler runs the remaining boundary grains (reading
 * missing samples as silence) until the exact target output count is covered. */
static void pump_locked(AudioSpeedRearrange *r)
{
	for (;;) {
		uint64_t nominal;
		uint64_t need;

		if (r->output_count + (size_t)r->hop >
			AUDIO_SPEED_REARRANGE_OUTPUT_CAP)
			break;

		if (!r->eof) {
			nominal = nominal_position_locked(r, r->grain_index);
			need = nominal + (uint64_t)r->window +
				   (uint64_t)r->search;
			if (r->total_input < need)
				break;
			run_grain_locked(r);
			continue;
		}

		if (r->tail_emitted)
			break;

		/* One block is emitted per grain and one final overlap-add tail
		 * block is emitted afterwards.  Run another grain while the output
		 * grid has not reached the exact target count or the next nominal
		 * analysis position still falls inside the available input. */
		nominal = nominal_position_locked(r, r->grain_index);
		if ((uint64_t)(r->grain_index + 1) * (uint64_t)r->hop <
				r->output_target ||
			nominal < r->total_input) {
			run_grain_locked(r);
		} else {
			emit_tail_locked(r);
		}
	}
}

static int validate_frame_locked(AudioSpeedRearrange *r,
								 const AudioSpeedRearrangeFrame *frame)
{
	if (frame->sample_rate != r->config.sample_rate) {
		set_error(r, AVERROR_INVALIDDATA,
				  "sample rate changed from %d Hz to %d Hz mid-stream; "
				  "reinitialise the rearranger for the new rate instead of "
				  "feeding mixed-rate frames",
				  r->config.sample_rate, frame->sample_rate);
		return AVERROR_INVALIDDATA;
	}
	if (frame->channels != r->config.channels) {
		set_error(r, AVERROR_INVALIDDATA,
				  "channel count changed from %d to %d mid-stream",
				  r->config.channels, frame->channels);
		return AVERROR_INVALIDDATA;
	}
	if (frame->nb_samples < 0) {
		set_error(r, AVERROR_INVALIDDATA,
				  "frame has negative nb_samples (%d)", frame->nb_samples);
		return AVERROR_INVALIDDATA;
	}
	if (frame->nb_samples == 0)
		return 0;
	if (!frame->planes) {
		set_error(r, AVERROR_INVALIDDATA,
				  "frame carries no plane array");
		return AVERROR_INVALIDDATA;
	}
	for (int c = 0; c < r->config.channels; c++) {
		if (!frame->planes[c]) {
			set_error(r, AVERROR_INVALIDDATA,
					  "frame plane %d is NULL for %d samples",
					  c, frame->nb_samples);
			return AVERROR_INVALIDDATA;
		}
	}
	if (frame->pts != AUDIO_SPEED_REARRANGE_NOPTS && r->have_last_pts &&
		frame->pts < (int64_t)r->last_pts) {
		set_error(r, AVERROR_INVALIDDATA,
				  "non-monotonic frame PTS: %" PRId64 " follows %" PRIu64,
				  frame->pts, r->last_pts);
		return AVERROR_INVALIDDATA;
	}
	return 0;
}

int ff_audio_speed_rearrange_push(AudioSpeedRearrange *r,
								  const AudioSpeedRearrangeFrame *frame)
{
	int ret;

	if (!r || !frame)
		return AVERROR(EINVAL);

	ff_mutex_lock(&r->lock);

	ret = validate_frame_locked(r, frame);
	if (ret < 0) {
		r->rejected_frames++;
		r->last_error_code = ret;
		ff_mutex_unlock(&r->lock);
		return ret;
	}

	if (frame->nb_samples > 0) {
		pump_locked(r);

		if (r->input_count + (size_t)frame->nb_samples >
			AUDIO_SPEED_REARRANGE_INPUT_CAP) {
			set_error(r, AVERROR(EAGAIN),
					  "input ring capacity exceeded; drain output with pop()");
			r->last_error_code = AVERROR(EAGAIN);
			ff_mutex_unlock(&r->lock);
			return AVERROR(EAGAIN);
		}

		for (int c = 0; c < r->config.channels; c++) {
			const float *src = frame->planes[c];
			float *ring = r->channels_state[c].input_ring;
			size_t write_slot = (r->input_read_pos + r->input_count) &
								RING_MASK(AUDIO_SPEED_REARRANGE_INPUT_CAP);
			size_t first = (size_t)FFMIN(frame->nb_samples,
										 AUDIO_SPEED_REARRANGE_INPUT_CAP -
											 write_slot);

			memcpy(ring + write_slot, src, first * sizeof(float));
			if (first < (size_t)frame->nb_samples) {
				memcpy(ring, src + first,
					   ((size_t)frame->nb_samples - first) * sizeof(float));
			}
		}

		r->input_count += (size_t)frame->nb_samples;
		r->total_input += (uint64_t)frame->nb_samples;
		if (frame->pts != AUDIO_SPEED_REARRANGE_NOPTS) {
			r->last_pts = (uint64_t)frame->pts;
			r->have_last_pts = 1;
		}

		pump_locked(r);
	}

	ff_mutex_unlock(&r->lock);
	return 0;
}

int ff_audio_speed_rearrange_pop(AudioSpeedRearrange *r,
								 float *const *planes, int max_samples,
								 int *got_samples)
{
	int got;

	if (!r || !planes || !got_samples || max_samples < 0)
		return AVERROR(EINVAL);

	ff_mutex_lock(&r->lock);

	pump_locked(r);

	got = (int)FFMIN((size_t)max_samples, r->output_count);
	if (r->eof) {
		uint64_t remaining = r->output_target > r->total_output
								 ? r->output_target - r->total_output
								 : 0;

		got = (int)FFMIN((size_t)got, FFMIN(remaining, (uint64_t)INT_MAX));
	}
	if (got > 0) {
		size_t read_slot = r->output_read_pos;
		size_t first = (size_t)FFMIN(got,
									 AUDIO_SPEED_REARRANGE_OUTPUT_CAP -
										 read_slot);

		for (int c = 0; c < r->config.channels; c++) {
			float *dst = planes[c];
			const float *ring = r->channels_state[c].output_ring;

			memcpy(dst, ring + read_slot, first * sizeof(float));
			if (first < (size_t)got)
				memcpy(dst + first, ring, (size_t)(got - (int)first) *
											sizeof(float));
		}

		r->output_read_pos = (read_slot + (size_t)got) &
							 RING_MASK(AUDIO_SPEED_REARRANGE_OUTPUT_CAP);
		r->output_count -= (size_t)got;
		r->total_output += (uint64_t)got;
	}

	*got_samples = got;
	ff_mutex_unlock(&r->lock);
	return 0;
}

int ff_audio_speed_rearrange_flush(AudioSpeedRearrange *r)
{
	if (!r)
		return AVERROR(EINVAL);

	ff_mutex_lock(&r->lock);
	if (!r->eof) {
		r->eof = 1;
		r->output_target = (uint64_t)llround(
			(double)r->total_input / r->config.speed);
		pump_locked(r);
	}
	ff_mutex_unlock(&r->lock);
	return 0;
}

void ff_audio_speed_rearrange_reset(AudioSpeedRearrange *r)
{
	if (!r)
		return;

	ff_mutex_lock(&r->lock);

	r->input_read_pos = 0;
	r->input_count = 0;
	r->output_read_pos = 0;
	r->output_count = 0;
	r->total_input = 0;
	r->total_output = 0;
	r->grain_index = 0;
	r->alignment_shifts = 0;
	r->output_target = 0;
	r->last_pts = 0;
	r->have_last_pts = 0;
	r->eof = 0;
	r->tail_emitted = 0;
	r->rejected_frames = 0;
	r->last_error_code = 0;
	r->last_error[0] = '\0';

	for (int c = 0; c < r->config.channels; c++) {
		AudioSpeedRearrangeChannel *ch = &r->channels_state[c];

		memset(ch->input_ring, 0,
			   AUDIO_SPEED_REARRANGE_INPUT_CAP * sizeof(float));
		memset(ch->output_ring, 0,
			   AUDIO_SPEED_REARRANGE_OUTPUT_CAP * sizeof(float));
		memset(ch->accumulator, 0, (size_t)r->window * sizeof(float));
		memset(ch->previous_segment, 0, (size_t)r->window * sizeof(float));
	}

	ff_mutex_unlock(&r->lock);
}

int ff_audio_speed_rearrange_get_stats(const AudioSpeedRearrange *r,
									   AudioSpeedRearrangeStats *stats)
{
	if (!r || !stats)
		return AVERROR(EINVAL);

	ff_mutex_lock((AVMutex *)&r->lock);

	memset(stats, 0, sizeof(*stats));
	stats->speed = r->config.speed;
	stats->sample_rate = r->config.sample_rate;
	stats->channels = r->config.channels;
	stats->window_samples = r->window;
	stats->hop_samples = r->hop;
	stats->search_samples = r->search;
	stats->alignment = r->config.alignment;
	stats->eof = r->eof;
	stats->input_samples = r->total_input;
	stats->output_samples = r->total_output;
	stats->grains = r->grain_index;
	stats->alignment_shifts = r->alignment_shifts;
	stats->rejected_frames = r->rejected_frames;
	stats->buffer_bytes = r->buffer_bytes;
	stats->buffer_cap_bytes = r->buffer_cap_bytes;
	stats->last_error_code = r->last_error_code;
	memcpy(stats->last_error, r->last_error, sizeof(stats->last_error));

	ff_mutex_unlock((AVMutex *)&r->lock);
	return 0;
}
