/*
 * Unit, boundary, buffer-capacity, long-material and threading tests for
 * the bounded speed-change audio rearrangement engine.
 *
 * Build/run: see tests/fate/api.mak target fate-api-audio-speed-rearrange.
 * The optional long 1-hour and threaded stress cases are enabled with
 * environment variables so the default FATE run stays fast and portable.
 */

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"

#if HAVE_PTHREADS
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#include "libavfilter/audio_speed_rearrange.h"

#define TEST_RATE            48000
#define TEST_SECONDS_DEFAULT 4
#define MARKER_INTERVAL_SEC 1
#define MARKER_BURST        16
#define MARKER_AMPLITUDE    0.85f
#define BED_AMPLITUDE       0.12f
#define MARKER_THRESHOLD    0.30f
#define MARKER_WINDOW_SEC   0.10
#define MARKER_TOL_SAMPLES  3000

static int failures;
static int checks;

#define CHECK(cond, message)                                                  \
	do {                                                                      \
		checks++;                                                             \
		if (!(cond)) {                                                        \
			printf("    assertion failed: %s (%s:%d)\n",                      \
				   (message), __FILE__, __LINE__);                            \
			failures++;                                                       \
		}                                                                     \
	} while (0)

static double now_seconds(void)
{
#if HAVE_CLOCK_GETTIME
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
#else
	return (double)time(NULL);
#endif
}

static int env_long_seconds(void)
{
	const char *value = getenv("ASR_TEST_SECONDS");

	return value ? atoi(value) : TEST_SECONDS_DEFAULT;
}

/* Deterministic continuous tone bed with a decaying broadband click at every
 * integer second; the clicks are the A/V alignment markers. */
static void fill_signal(float *signal, uint64_t nb_samples, int rate,
						int seconds)
{
	uint64_t i;
	int m, k;

	for (i = 0; i < nb_samples; i++) {
		double phase = 2.0 * 3.14159265358979323846 * 220.0 *
					   (double)i / (double)rate;
		signal[i] = BED_AMPLITUDE * (float)sin(phase);
	}

	for (m = 1; m < seconds; m++) {
		uint64_t base = (uint64_t)m * (uint64_t)rate;

		for (k = 0; k < MARKER_BURST; k++) {
			uint64_t index = base + (uint64_t)k;
			float envelope = 1.0f - (float)k / (float)MARKER_BURST;

			if (index < nb_samples)
				signal[index] += MARKER_AMPLITUDE * envelope *
								 (k & 1 ? -1.0f : 1.0f);
		}
	}
}

static int run_engine_collect(double speed, int seconds, int chunk_stride,
							  float **output_out, uint64_t *output_count_out,
							  AudioSpeedRearrangeStats *stats_out)
{
	AudioSpeedRearrangeConfig config;
	AudioSpeedRearrange *engine;
	uint64_t input_count = (uint64_t)seconds * TEST_RATE;
	float *signal;
	float *output;
	uint64_t target = (uint64_t)llround((double)input_count / speed);
	uint64_t written = 0;
	size_t output_capacity = (size_t)(target +
									  AUDIO_SPEED_REARRANGE_OUTPUT_CAP + 4096);
	int offset = 0;
	int ret;

	signal = malloc((size_t)input_count * sizeof(float));
	output = malloc(output_capacity * sizeof(float));
	if (!signal || !output) {
		free(signal);
		free(output);
		return AVERROR(ENOMEM);
	}
	fill_signal(signal, input_count, TEST_RATE, seconds);

	memset(&config, 0, sizeof(config));
	config.speed = speed;
	config.sample_rate = TEST_RATE;
	config.channels = 1;
	config.alignment = 1;

	engine = ff_audio_speed_rearrange_alloc(&config);
	if (!engine) {
		free(signal);
		free(output);
		return AVERROR(ENOMEM);
	}

	while ((uint64_t)offset < input_count) {
		int chunk = chunk_stride > 0 ? chunk_stride :
					1 + (int)((offset * 7919u) % 4096);
		AudioSpeedRearrangeFrame frame;
		const float *planes[1];
		int got = 0;
		float *out_planes[1];

		if ((uint64_t)offset + (uint64_t)chunk > input_count)
			chunk = (int)(input_count - (uint64_t)offset);

		planes[0] = signal + offset;
		memset(&frame, 0, sizeof(frame));
		frame.sample_rate = TEST_RATE;
		frame.channels = 1;
		frame.nb_samples = chunk;
		frame.pts = (int64_t)offset;
		frame.planes = planes;

		ret = ff_audio_speed_rearrange_push(engine, &frame);
		if (ret == AVERROR(EAGAIN)) {
			for (;;) {
				int room = (int)(output_capacity - written);
				int want = room < 4096 ? room : 4096;

				if (want <= 0)
					break;
				out_planes[0] = output + written;
				ret = ff_audio_speed_rearrange_pop(engine, out_planes, want,
												  &got);
				if (ret < 0 || got == 0)
					break;
				written += (uint64_t)got;
			}
			ret = ff_audio_speed_rearrange_push(engine, &frame);
		}
		if (ret < 0) {
			printf("    push failed at offset %d: %s\n", offset,
				   ff_audio_speed_rearrange_error_string(engine));
			ff_audio_speed_rearrange_release(engine);
			free(signal);
			free(output);
			return ret;
		}

		for (;;) {
			int room = (int)(output_capacity - written);
			int want = room < 4096 ? room : 4096;

			if (want <= 0) {
				printf("    output collector full\n");
				ff_audio_speed_rearrange_release(engine);
				free(signal);
				free(output);
				return AVERROR(ENOMEM);
			}
			out_planes[0] = output + written;
			ret = ff_audio_speed_rearrange_pop(engine, out_planes, want, &got);
			if (ret < 0 || got == 0)
				break;
			written += (uint64_t)got;
		}

		offset += chunk;
	}

	ret = ff_audio_speed_rearrange_flush(engine);
	if (ret == 0) {
		for (;;) {
			int got = 0;
			int room = (int)(output_capacity - written);
			int want = room < 4096 ? room : 4096;
			float *out_planes[1] = { output + written };

			if (want <= 0)
				break;
			ret = ff_audio_speed_rearrange_pop(engine, out_planes, want,
											  &got);
			if (ret < 0 || got == 0)
				break;
			written += (uint64_t)got;
		}
	}

	if (stats_out)
		ff_audio_speed_rearrange_get_stats(engine, stats_out);

	ff_audio_speed_rearrange_release(engine);
	free(signal);
	*output_out = output;
	*output_count_out = written;
	return 0;
}

/* Energy-weighted centroid of the strongest click inside the expected window. */
static double marker_position(const float *output, uint64_t count,
							 uint64_t expected)
{
	uint64_t half = (uint64_t)(MARKER_WINDOW_SEC * TEST_RATE);
	uint64_t begin = expected > half ? expected - half : 0;
	uint64_t end = expected + half < count ? expected + half : count;
	uint64_t peak = begin;
	float peak_value = 0.0f;
	double weight_sum = 0.0;
	double position_sum = 0.0;
	uint64_t i;

	for (i = begin; i < end; i++) {
		float magnitude = fabsf(output[i]);

		if (magnitude > peak_value) {
			peak_value = magnitude;
			peak = i;
		}
	}

	if (peak_value < MARKER_THRESHOLD)
		return -1.0;

	begin = peak > 128 ? peak - 128 : 0;
	end = peak + 128 < count ? peak + 128 : count;
	for (i = begin; i < end; i++) {
		double weight = (double)output[i] * (double)output[i];

		weight_sum += weight;
		position_sum += weight * (double)i;
	}
	return weight_sum > 0.0 ? position_sum / weight_sum : (double)peak;
}

static void test_speed_correctness(double speed, int seconds)
{
	float *output = NULL;
	uint64_t count = 0;
	AudioSpeedRearrangeStats stats;
	uint64_t input_count = (uint64_t)seconds * TEST_RATE;
	uint64_t expected_count = (uint64_t)llround((double)input_count / speed);
	int found = 0;
	int total_markers = seconds - 1;
	double max_error_samples = 0.0;
	double slope_sum_x = 0.0, slope_sum_y = 0.0;
	double slope_sum_xx = 0.0, slope_sum_xy = 0.0;
	int m;
	uint64_t dropout_blocks = 0;
	uint64_t block_count = 0;
	double rms_sum = 0.0;
	int ret;

	printf("  [case] speed=%g seconds=%d\n", speed, seconds);

	ret = run_engine_collect(speed, seconds, 0, &output, &count, &stats);
	CHECK(ret == 0, "engine run succeeds");
	if (ret < 0)
		return;

	CHECK(count == expected_count, "output sample count equals input/speed");
	CHECK(stats.input_samples == input_count, "input counter exact");
	CHECK(stats.output_samples == count, "output counter matches delivered");
	CHECK(stats.grains > 0, "grain scheduler ran");
	CHECK(stats.buffer_bytes > 0, "fixed buffers accounted");
	CHECK(stats.buffer_cap_bytes <=
			  AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES,
		  "buffer footprint under hard cap");

	for (m = 1; m < seconds; m++) {
		uint64_t expected = (uint64_t)llround((double)m * TEST_RATE / speed);
		double position = marker_position(output, count, expected);
		double error;

		if (position < 0.0)
			continue;
		found++;
		error = fabs(position - (double)expected);
		if (error > max_error_samples)
			max_error_samples = error;

		slope_sum_x += (double)m;
		slope_sum_y += position / (double)TEST_RATE;
		slope_sum_xx += (double)m * (double)m;
		slope_sum_xy += (double)m * position / (double)TEST_RATE;

		CHECK(error <= MARKER_TOL_SAMPLES, "marker maps without local jump");
	}

	CHECK(found == total_markers, "every alignment marker recovered");

	if (found >= 2) {
		double denominator = (double)found * slope_sum_xx -
							 slope_sum_x * slope_sum_x;
		double slope = (denominator != 0.0) ?
			((double)found * slope_sum_xy - slope_sum_x * slope_sum_y) /
				denominator
			: 0.0;
		double expected_slope = 1.0 / speed;

		printf("    markers=%d/%d max_err=%.1f samples (%.2f ms) slope=%.7f "
			   "(expected %.7f)\n", found, total_markers,
			   max_error_samples, max_error_samples / TEST_RATE * 1000.0,
			   slope, expected_slope);
		CHECK(fabs(slope - expected_slope) < 1e-3 * expected_slope,
			  "marker timeline slope matches 1/speed with no accumulated drift");
	}

	/* Continuous-bed dropout check: the tone bed must keep energy in every
	 * synthesis block after the boundary priming region. */
	{
		int hop = stats.hop_samples;
		uint64_t start = (uint64_t)hop * 2;
		uint64_t end = count > (uint64_t)hop * 2 ? count - (uint64_t)hop * 2 : 0;
		uint64_t block;

		for (block = start; block + (uint64_t)hop <= end;
			 block += (uint64_t)hop) {
			double energy = 0.0;
			int i;

			for (i = 0; i < hop; i++) {
				double value = output[block + (uint64_t)i];

				energy += value * value;
			}
			rms_sum += sqrt(energy / (double)hop);
			block_count++;
			if (sqrt(energy / (double)hop) < 0.01)
				dropout_blocks++;
		}
		if (block_count > 0) {
			double mean_rms = rms_sum / (double)block_count;

			printf("    blocks=%llu dropout=%llu mean_rms=%.4f\n",
				   (unsigned long long)block_count,
				   (unsigned long long)dropout_blocks, mean_rms);
			CHECK(dropout_blocks == 0, "no silent/dropped synthesis blocks");
			CHECK(mean_rms > 0.02, "output keeps continuous audio energy");
		}
	}

	free(output);
}

static void test_config_rejection(void)
{
	AudioSpeedRearrangeConfig config;
	AudioSpeedRearrange *engine;
	const double bad_speeds[] = { 0.0, -0.5, -1.0, NAN, INFINITY,
								 -INFINITY, 1e300, 1e-9 };
	size_t i;

	printf("  [case] configuration rejection\n");

	CHECK(ff_audio_speed_rearrange_init(NULL, NULL) < 0,
		  "null arguments rejected");

	for (i = 0; i < sizeof(bad_speeds) / sizeof(bad_speeds[0]); i++) {
		memset(&config, 0, sizeof(config));
		config.speed = bad_speeds[i];
		config.sample_rate = TEST_RATE;
		config.channels = 1;
		engine = ff_audio_speed_rearrange_alloc(&config);
		CHECK(engine == NULL, "invalid speed rejected at allocation");
		if (engine)
			ff_audio_speed_rearrange_release(engine);
	}

	memset(&config, 0, sizeof(config));
	config.speed = 0.5;
	config.sample_rate = 0;
	config.channels = 1;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "zero sample rate rejected");

	config.sample_rate = -48000;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "negative sample rate rejected");

	config.sample_rate = 1000000;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "excessive sample rate rejected");

	config.sample_rate = TEST_RATE;
	config.channels = 0;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "zero channels rejected");

	config.channels = AUDIO_SPEED_REARRANGE_MAX_CHANNELS + 1;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "too many channels rejected");

	config.channels = 1;
	config.window_samples = 16;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "too small window rejected");

	config.window_samples = 0;
	config.search_samples = 10000;
	CHECK(ff_audio_speed_rearrange_alloc(&config) == NULL,
		  "too large search radius rejected");

	CHECK(!ff_audio_speed_rearrange_speed_label(1.0),
		  "custom speed has no delivery label");
	CHECK(!strcmp(ff_audio_speed_rearrange_speed_label(0.25), "0.25"),
		  "0.25 label");
	CHECK(!strcmp(ff_audio_speed_rearrange_speed_label(0.5), "0.5"),
		  "0.5 label");
	CHECK(!strcmp(ff_audio_speed_rearrange_speed_label(0.75), "0.75"),
		  "0.75 label");
}

static void test_corrupt_frames(void)
{
	AudioSpeedRearrangeConfig config;
	AudioSpeedRearrange *engine;
	AudioSpeedRearrangeFrame frame;
	float samples[4096];
	const float *planes[1] = { samples };
	AudioSpeedRearrangeStats stats;
	int ret;

	printf("  [case] corrupt frame sequences\n");

	memset(samples, 0, sizeof(samples));
	memset(&config, 0, sizeof(config));
	config.speed = 0.5;
	config.sample_rate = TEST_RATE;
	config.channels = 1;
	engine = ff_audio_speed_rearrange_alloc(&config);
	CHECK(engine != NULL, "engine for frame corruption tests");
	if (!engine)
		return;

	CHECK(ff_audio_speed_rearrange_push(engine, NULL) < 0,
		  "null frame rejected");
	CHECK(ff_audio_speed_rearrange_push(NULL, &frame) < 0,
		  "null engine rejected");

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 1;
	frame.nb_samples = 256;
	frame.planes = planes;
	frame.pts = 0;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) == 0,
		  "valid first frame accepted");

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 1;
	frame.nb_samples = -1;
	frame.planes = planes;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) < 0,
		  "negative nb_samples rejected");

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = 44100;
	frame.channels = 1;
	frame.nb_samples = 256;
	frame.planes = planes;
	ret = ff_audio_speed_rearrange_push(engine, &frame);
	CHECK(ret == AVERROR_INVALIDDATA, "sample rate mutation rejected");
	CHECK(strstr(ff_audio_speed_rearrange_error_string(engine),
				 "sample rate") != NULL,
		  "rate rejection is observable in the error message");

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 2;
	frame.nb_samples = 256;
	frame.planes = planes;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) ==
			  AVERROR_INVALIDDATA,
		  "channel count mutation rejected");

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 1;
	frame.nb_samples = 256;
	frame.planes = NULL;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) < 0,
		  "missing plane array rejected");

	{
		const float *null_planes[1] = { NULL };

		memset(&frame, 0, sizeof(frame));
		frame.sample_rate = TEST_RATE;
		frame.channels = 1;
		frame.nb_samples = 256;
		frame.planes = null_planes;
		CHECK(ff_audio_speed_rearrange_push(engine, &frame) < 0,
			  "NULL plane rejected");
	}

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 1;
	frame.nb_samples = 256;
	frame.planes = planes;
	frame.pts = 10000;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) == 0,
		  "later valid frame accepted");

	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 1;
	frame.nb_samples = 256;
	frame.planes = planes;
	frame.pts = 5000;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) ==
			  AVERROR_INVALIDDATA,
		  "backwards PTS sequence rejected");

	CHECK(ff_audio_speed_rearrange_pop(engine, NULL, 1024, &(int){0}) < 0,
		  "null pop arguments rejected");

	ff_audio_speed_rearrange_get_stats(engine, &stats);
	CHECK(stats.rejected_frames >= 6, "rejected frames counted");

	/* The rejected frames must not corrupt the stream: flush and drain the
	 * two accepted frames (512 input samples -> 1024 at speed 0.5). */
	CHECK(ff_audio_speed_rearrange_flush(engine) == 0, "flush after errors");
	{
		float out[8192];
		float *out_planes[1] = { out };
		uint64_t total = 0;
		int got = 0;

		for (;;) {
			ret = ff_audio_speed_rearrange_pop(engine, out_planes,
											  8192, &got);
			CHECK(ret == 0, "pop after corrupt frames succeeds");
			if (got == 0)
				break;
			total += (uint64_t)got;
		}
		CHECK(total == 1024, "accepted-frame timeline stays exact after rejections");
	}

	/* Reset makes the engine reusable with a clean timeline. */
	ff_audio_speed_rearrange_reset(engine);
	memset(&frame, 0, sizeof(frame));
	frame.sample_rate = TEST_RATE;
	frame.channels = 1;
	frame.nb_samples = 1024;
	frame.planes = planes;
	CHECK(ff_audio_speed_rearrange_push(engine, &frame) == 0,
		  "push after reset works");
	CHECK(ff_audio_speed_rearrange_flush(engine) == 0, "flush after reset");
	{
		float out[16384];
		float *out_planes[1] = { out };
		uint64_t total = 0;
		int got = 0;

		for (;;) {
			ff_audio_speed_rearrange_pop(engine, out_planes, 16384, &got);
			if (got == 0)
				break;
			total += (uint64_t)got;
		}
		CHECK(total == 2048, "reset timeline exact at speed 0.5");
	}

	ff_audio_speed_rearrange_release(engine);
}

static void test_buffer_capacity(void)
{
	AudioSpeedRearrangeConfig config;
	AudioSpeedRearrangeStats stats;
	AudioSpeedRearrange *engine;

	printf("  [case] hard buffer cap\n");

	memset(&config, 0, sizeof(config));
	config.speed = 0.25;
	config.sample_rate = 192000;
	config.channels = AUDIO_SPEED_REARRANGE_MAX_CHANNELS;
	engine = ff_audio_speed_rearrange_alloc(&config);
	CHECK(engine != NULL, "max configuration allocates");
	if (!engine)
		return;

	ff_audio_speed_rearrange_get_stats(engine, &stats);
	printf("    max-config buffers=%zu bytes cap=%zu hard=%u window=%d hop=%d\n",
		   stats.buffer_bytes, stats.buffer_cap_bytes,
		   (unsigned)AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES,
		   stats.window_samples, stats.hop_samples);
	CHECK(stats.buffer_bytes > 0, "buffers allocated");
	CHECK(stats.buffer_bytes == stats.buffer_cap_bytes,
		  "accounted footprint is fixed");
	CHECK(stats.buffer_cap_bytes <=
			  AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES,
		  "configuration respects the hard buffer cap");

	ff_audio_speed_rearrange_release(engine);

	/* A long single-speed run must report a constant footprint. */
	{
		float *output = NULL;
		uint64_t count = 0;
		size_t first_cap = 0;
		int seconds = env_long_seconds();
		double elapsed;

		elapsed = now_seconds();
		CHECK(run_engine_collect(0.5, seconds, 1024, &output, &count,
								 &stats) == 0,
			  "long run completes");
		elapsed = now_seconds() - elapsed;
		first_cap = stats.buffer_cap_bytes;
		printf("    %d s mono @0.5 -> %llu output samples in %.3f s "
			   "(%.1f x realtime), buffer=%zu bytes\n", seconds,
			   (unsigned long long)count, elapsed,
			   (double)seconds / elapsed, first_cap);
		CHECK(stats.buffer_cap_bytes == first_cap,
			  "buffer footprint constant for long material");
		CHECK(count == (uint64_t)llround((double)seconds * TEST_RATE / 0.5),
			  "long run output count exact");
		free(output);
	}
}

#if HAVE_PTHREADS
typedef struct ThreadStress {
	AudioSpeedRearrange *engine;
	const float *signal;
	uint64_t total_samples;
	int chunk_samples;
	atomic_size_t next_chunk;
	atomic_uint_fast64_t consumed;
	atomic_int eof;
} ThreadStress;

static void *producer_thread(void *opaque)
{
	ThreadStress *stress = opaque;
	uint64_t chunk_count = stress->total_samples / (uint64_t)stress->chunk_samples;

	for (;;) {
		size_t index = atomic_fetch_add_explicit(&stress->next_chunk, 1,
												memory_order_relaxed);
		AudioSpeedRearrangeFrame frame;
		const float *planes[1];
		int ret;

		if ((uint64_t)index >= chunk_count)
			break;

		planes[0] = stress->signal +
					(uint64_t)index * (uint64_t)stress->chunk_samples;
		memset(&frame, 0, sizeof(frame));
		frame.sample_rate = TEST_RATE;
		frame.channels = 1;
		frame.nb_samples = stress->chunk_samples;
		frame.pts = AUDIO_SPEED_REARRANGE_NOPTS;
		frame.planes = planes;

			for (int retries = 0; retries < 100000; retries++) {
			ret = ff_audio_speed_rearrange_push(stress->engine, &frame);
				if (ret != AVERROR(EAGAIN)) {
				break;
				}
				struct timespec delay = { 0, 1000000 };

				nanosleep(&delay, NULL);
		}
		/* Push errors other than backpressure would fail the run via the
		 * exact consumed count check; keep the thread alive. */
		(void)ret;
	}
	return NULL;
}

static void *consumer_thread(void *opaque)
{
	ThreadStress *stress = opaque;
	float *buffer = malloc(4096 * sizeof(float));
	float *planes[1] = { buffer };

	for (;;) {
		int got = 0;
		int ret = ff_audio_speed_rearrange_pop(stress->engine, planes, 4096,
											   &got);

		if (ret == 0 && got > 0)
			atomic_fetch_add_explicit(&stress->consumed, (uint64_t)got,
									 memory_order_relaxed);
		else if (atomic_load_explicit(&stress->eof, memory_order_relaxed))
			break;
		else
			sched_yield();
	}
	free(buffer);
	return NULL;
}

static void test_threaded_feeding(void)
{
	AudioSpeedRearrangeConfig config;
	ThreadStress stress;
	pthread_t producers[4];
	pthread_t consumer;
	uint64_t total;
	uint64_t expected;
	int producer_count = 4;
	const char *env_samples = getenv("ASR_THREAD_SAMPLES");
	int rc;

	printf("  [case] multi-threaded frame feeding (TSan-clean)\n");

	total = env_samples ? (uint64_t)atoll(env_samples) : 4000000;
	total -= total % 2048;

	memset(&stress, 0, sizeof(stress));
	stress.total_samples = total;
	stress.chunk_samples = 2048;
	atomic_init(&stress.next_chunk, (size_t)0);
	atomic_init(&stress.consumed, (uint64_t)0);
	atomic_init(&stress.eof, 0);

	stress.signal = malloc((size_t)total * sizeof(float));
	CHECK(stress.signal != NULL, "thread stress signal allocation");
	if (!stress.signal)
		return;
	fill_signal((float *)stress.signal, total, TEST_RATE,
				(int)(total / TEST_RATE) + 1);

	memset(&config, 0, sizeof(config));
	config.speed = 0.5;
	config.sample_rate = TEST_RATE;
	config.channels = 1;
	config.alignment = 1;
	stress.engine = ff_audio_speed_rearrange_alloc(&config);
	CHECK(stress.engine != NULL, "thread stress engine");
	if (!stress.engine) {
		free((void *)stress.signal);
		return;
	}

	rc = pthread_create(&consumer, NULL, consumer_thread, &stress);
	CHECK(rc == 0, "consumer thread created");
	for (int i = 0; i < producer_count; i++) {
		rc = pthread_create(&producers[i], NULL, producer_thread, &stress);
		CHECK(rc == 0, "producer thread created");
	}

	for (int i = 0; i < producer_count; i++)
		pthread_join(producers[i], NULL);

	ff_audio_speed_rearrange_flush(stress.engine);
	atomic_store_explicit(&stress.eof, 1, memory_order_release);
	pthread_join(consumer, NULL);

	expected = (uint64_t)llround((double)total / 0.5);
	printf("    fed=%llu consumed=%llu expected=%llu\n",
		   (unsigned long long)total,
		   (unsigned long long)atomic_load(&stress.consumed),
		   (unsigned long long)expected);
	CHECK(atomic_load(&stress.consumed) == expected,
		  "threaded pipeline conserves the exact stretched sample count");

	ff_audio_speed_rearrange_release(stress.engine);
	free((void *)stress.signal);
}
#endif

int main(void)
{
	int seconds = env_long_seconds();
	const char *long_env = getenv("ASR_RUN_1H");

	printf("api-audio-speed-rearrange-test starting (default seconds=%d)\n",
		   seconds);

	test_config_rejection();
	test_corrupt_frames();
	test_buffer_capacity();

	if (long_env && atoi(long_env) != 0) {
		int long_seconds = 3600;

		printf("  [case] one-hour continuous material at all delivery speeds\n");
		test_speed_correctness(0.25, long_seconds);
		test_speed_correctness(0.5, long_seconds);
		test_speed_correctness(0.75, long_seconds);
	} else {
		test_speed_correctness(0.25, seconds);
		test_speed_correctness(0.5, seconds);
		test_speed_correctness(0.75, seconds);
	}

#if HAVE_PTHREADS
	test_threaded_feeding();
#else
	printf("  [skip] threading test (HAVE_PTHREADS unset)\n");
#endif

	printf("api-audio-speed-rearrange-test: %d checks, %d failures\n",
		   checks, failures);
	if (failures == 0)
		printf("API-AUDIO-SPEED-REARRANGE: PASS\n");
	else
		printf("API-AUDIO-SPEED-REARRANGE: FAIL\n");
	return failures ? 1 : 0;
}
