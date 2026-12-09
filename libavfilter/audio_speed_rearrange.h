/*
 * Bounded and thread-safe audio speed-change rearrangement engine.
 *
 * The engine performs pitch-preserving time-scale modification with a
 * streaming, waveform-similarity aligned overlap-add (WSOLA-like) grain
 * scheduler.  Every buffer is allocated once at init from fixed, rate and
 * channel-count dependent constants: memory usage is bounded and does not
 * grow with the length of the processed material.  All entry points take an
 * internal mutex, so frames may be pushed and output pulled from different
 * threads.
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

#ifndef AVFILTER_AUDIO_SPEED_REARRANGE_H
#define AVFILTER_AUDIO_SPEED_REARRANGE_H

#include <stddef.h>
#include <stdint.h>

#include "libavutil/thread.h"

/*
 * Supported playback speed range.  The three programme delivery speeds
 * 0.25, 0.5 and 0.75 are exact binary fractions and are always accepted.
 * Speed is the output/input playback-rate ratio: speed 0.5 stretches an
 * input of T seconds into 2*T seconds of output.
 */
#define AUDIO_SPEED_REARRANGE_MIN_SPEED       0.0625
#define AUDIO_SPEED_REARRANGE_MAX_SPEED       16.0
#define AUDIO_SPEED_REARRANGE_RECOMMENDED      1

#define AUDIO_SPEED_REARRANGE_MAX_CHANNELS     32
#define AUDIO_SPEED_REARRANGE_MAX_SAMPLE_RATE  768000

/*
 * Fixed per-channel ring capacities (samples).  The input ring only has to
 * hold one analysis window plus the alignment search margin and a small
 * amount of un-pumped data; the output ring only has to hold a few synthesis
 * hops.  Neither is ever resized.
 */
#define AUDIO_SPEED_REARRANGE_INPUT_CAP       16384
#define AUDIO_SPEED_REARRANGE_OUTPUT_CAP      8192
#define AUDIO_SPEED_REARRANGE_MAX_WINDOW      4096
#define AUDIO_SPEED_REARRANGE_MAX_SEARCH      128

/* Conservative resident-memory hard cap for a maximally configured engine
 * (32 channels, largest window and both rings).  The runtime accounting in
 * AudioSpeedRearrangeStats::buffer_cap_bytes never exceeds this value. */
#define AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES (8u * 1024u * 1024u)

#define AUDIO_SPEED_REARRANGE_NOPTS           INT64_MIN

typedef struct AudioSpeedRearrangeConfig {
	double speed;             /* playback speed factor, must be finite and positive */
	int sample_rate;          /* input/output sample rate in Hz */
	int channels;             /* number of planar channels, 1..MAX_CHANNELS */
	int window_samples;       /* analysis window length, 0 selects the automatic value */
	int search_samples;       /* WSOLA alignment radius, 0 selects the automatic value */
	int alignment;            /* enable waveform-similarity alignment (default 1) */
} AudioSpeedRearrangeConfig;

typedef struct AudioSpeedRearrangeFrame {
	int sample_rate;         /* may differ from the configured rate only to trigger rejection */
	int channels;
	int nb_samples;
	int64_t pts;              /* AUDIO_SPEED_REARRANGE_NOPTS when unknown */
	const float *const *planes; /* planar float, one pointer per channel */
} AudioSpeedRearrangeFrame;

typedef struct AudioSpeedRearrangeStats {
	double speed;
	int sample_rate;
	int channels;
	int window_samples;
	int hop_samples;
	int search_samples;
	int alignment;
	int eof;
	uint64_t input_samples;   /* samples accepted per channel */
	uint64_t output_samples;  /* samples delivered per channel */
	uint64_t grains;
	uint64_t alignment_shifts;
	uint64_t rejected_frames;
	size_t buffer_bytes;      /* currently allocated engine buffers */
	size_t buffer_cap_bytes;  /* fixed capacity footprint of this configuration */
	int last_error_code;
	char last_error[192];
} AudioSpeedRearrangeStats;

typedef struct AudioSpeedRearrangeChannel {
	float *input_ring;        /* AUDIO_SPEED_REARRANGE_INPUT_CAP */
	float *output_ring;       /* AUDIO_SPEED_REARRANGE_OUTPUT_CAP */
	float *accumulator;       /* window_samples overlap-add state */
	float *previous_segment;  /* window_samples reference for alignment */
} AudioSpeedRearrangeChannel;

typedef struct AudioSpeedRearrange {
	AVMutex lock;
	int lock_initialized;

	AudioSpeedRearrangeConfig config;
	int window;
	int hop;
	int search;
	float *window_function;   /* window_samples */
	float *normalization;     /* hop inverse overlap-add gain */

	AudioSpeedRearrangeChannel channels_state[AUDIO_SPEED_REARRANGE_MAX_CHANNELS];

	size_t input_read_pos;    /* oldest valid sample slot in each input ring */
	size_t input_count;       /* valid samples in each input ring */
	size_t output_read_pos;
	size_t output_count;

	uint64_t total_input;     /* samples ever pushed per channel */
	uint64_t total_output;    /* samples ever popped per channel */
	uint64_t grain_index;
	uint64_t alignment_shifts;
	uint64_t output_target;    /* exact end-of-stream output sample count */

	uint64_t last_pts;
	int have_last_pts;
	int eof;
	int tail_emitted;

	uint64_t rejected_frames;
	size_t buffer_bytes;
	size_t buffer_cap_bytes;

	int last_error_code;
	char last_error[192];
} AudioSpeedRearrange;

/*
 * Initialise a caller-allocated engine.  On failure the struct is left in a
 * state where ff_audio_speed_rearrange_free() is safe to call.  Returns 0 on
 * success or a negative AVERROR code; the reason is stored in
 * r->last_error and returned by ff_audio_speed_rearrange_error_string().
 */
int ff_audio_speed_rearrange_init(AudioSpeedRearrange *r,
								  const AudioSpeedRearrangeConfig *config);

/* Release all engine buffers and the mutex.  Does not free r itself. */
void ff_audio_speed_rearrange_free(AudioSpeedRearrange *r);

/* Allocate and initialise an engine; returns NULL on allocation/validation
 * failure (the validation error is only observable via the return code). */
AudioSpeedRearrange *ff_audio_speed_rearrange_alloc(
		const AudioSpeedRearrangeConfig *config);
void ff_audio_speed_rearrange_release(AudioSpeedRearrange *r);

/*
 * Append one planar float frame.  The call validates the frame and the
 * stream parameters before touching engine state.  Returns 0 on success,
 * AVERROR(EAGAIN) when the bounded output ring is full and the caller must
 * drain with ff_audio_speed_rearrange_pop(), or another negative AVERROR
 * code for a rejected frame/configuration.  Rejected frames are counted in
 * stats.rejected_frames and do not corrupt the stream state.
 */
int ff_audio_speed_rearrange_push(AudioSpeedRearrange *r,
								  const AudioSpeedRearrangeFrame *frame);

/*
 * Retrieve up to max_samples planar float samples into the caller-provided
 * planes (each plane must point to at least max_samples floats).  got_samples
 * receives the number of samples written (0 when no output is currently
 * available or after end-of-stream).  Non-blocking; the engine pumps as many
 * complete grains as the bounded rings allow.
 */
int ff_audio_speed_rearrange_pop(AudioSpeedRearrange *r,
								 float *const *planes, int max_samples,
								 int *got_samples);

/* Mark the input end-of-stream and flush the final overlap-add tail into the
 * output ring.  After this returns, pop() delivers all remaining samples. */
int ff_audio_speed_rearrange_flush(AudioSpeedRearrange *r);

/* Reset stream state and counters while keeping the configuration and the
 * fixed buffers (used to recover after a rejected parameter change). */
void ff_audio_speed_rearrange_reset(AudioSpeedRearrange *r);

int ff_audio_speed_rearrange_get_stats(const AudioSpeedRearrange *r,
									   AudioSpeedRearrangeStats *stats);
const char *ff_audio_speed_rearrange_error_string(const AudioSpeedRearrange *r);

/* Human-readable name of a supported speed档位; returns NULL for unsupported. */
const char *ff_audio_speed_rearrange_speed_label(double speed);

#endif /* AVFILTER_AUDIO_SPEED_REARRANGE_H */
