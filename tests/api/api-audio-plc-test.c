/*
 * Unit and boundary tests for the generic audio packet-loss concealment core.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libavcodec/audio_plc.h"

#define TEST_RATE       8000
#define TEST_SAMPLES    256
#define TEST_PERIOD     64
#define TEST_AMPLITUDE  12000

#define PERF_PACKETS         500
#define PERF_SAMPLES         96
#define PERF_ROUNDS          121
#define PERF_LIMIT_PERCENT   10.0

static int failures;
static int16_t tone_history[40 * TEST_SAMPLES];
static uint64_t performance_sink;
static int32_t performance_decoder_state[4];

#define CHECK(condition)                                                       \
	do {                                                                      \
		if (!(condition)) {                                                   \
			printf("    assertion failed: %s (%s:%d)\n",                        \
				   #condition, __FILE__, __LINE__);                            \
			failures++;                                                        \
		}                                                                      \
	} while (0)

static int16_t clip_int16(int32_t value)
{
	if (value > INT16_MAX)
		return INT16_MAX;
	if (value < INT16_MIN)
		return INT16_MIN;
	return (int16_t)value;
}

static int16_t tone_sample(size_t sample_index, int amplitude)
{
	double phase = 2.0 * 3.14159265358979323846 *
				   (double)(sample_index % TEST_PERIOD) / TEST_PERIOD;
	return clip_int16((int32_t)lround(sin(phase) * amplitude));
}

static int64_t absolute_sum(const int16_t *samples, int nb_samples)
{
	int64_t sum = 0;

	for (int i = 0; i < nb_samples; i++)
		sum += samples[i] < 0 ? -(int64_t)samples[i] : samples[i];
	return sum;
}

static int nonzero_samples(const int16_t *samples, int nb_samples)
{
	int count = 0;

	for (int i = 0; i < nb_samples; i++)
		count += samples[i] != 0;
	return count;
}

static int process_packet(AudioPlcEngine *engine, uint64_t index,
						  int64_t pts_us, int sample_rate, int channels,
						  int nb_samples, int lost, int16_t *samples)
{
	AudioPlcPacket packet;

	memset(&packet, 0, sizeof(packet));
	packet.index       = index;
	packet.pts_us      = pts_us;
	packet.sample_rate = sample_rate;
	packet.channels    = channels;
	packet.nb_samples  = nb_samples;
	packet.lost        = lost;
	packet.samples     = samples;
	return ff_audio_plc_process(engine, &packet);
}

static void fill_tone_history(int nb_packets)
{
	for (int packet = 0; packet < nb_packets; packet++) {
		for (int i = 0; i < TEST_SAMPLES; i++) {
			size_t sample_index = (size_t)packet * TEST_SAMPLES + i;
			tone_history[packet * TEST_SAMPLES + i] =
				tone_sample(sample_index, TEST_AMPLITUDE);
		}
	}
}

static void feed_tone_history(AudioPlcEngine *engine, int nb_packets,
							 uint64_t first_index)
{
	fill_tone_history(nb_packets);

	for (int packet = 0; packet < nb_packets; packet++) {
		int ret = process_packet(engine, first_index + packet,
								(int64_t)packet * TEST_SAMPLES * 1000000LL /
									TEST_RATE,
								TEST_RATE, 1, TEST_SAMPLES, 0,
								tone_history + packet * TEST_SAMPLES);
		CHECK(ret == 0);
	}
}

static void test_consecutive_ten_lost_packets(void)
{
	AudioPlcEngine engine;
	AudioPlcConfig config;
	int16_t lost[10][TEST_SAMPLES];
	int16_t extra_lost[TEST_SAMPLES];
	int start = failures;

	ff_audio_plc_config_default(&config);
	config.strength             = 1.0;
	config.max_lost_packets     = 10;
	config.pitch_min_period     = 32;
	config.pitch_max_period     = 1024;
	config.silence_threshold    = 64;
	config.enable_pitch         = 1;
	config.enable_prediction    = 1;

	CHECK(ff_audio_plc_init(&engine, &config) == 0);
	feed_tone_history(&engine, 40, 0);
	CHECK(engine.table.nb_rows == 40);
	CHECK(engine.table.nb_received == 40);

	memset(lost, 0, sizeof(lost));
	for (int packet = 0; packet < 10; packet++) {
		int ret = process_packet(&engine, 40 + packet,
								(int64_t)(40 + packet) * TEST_SAMPLES *
									1000000LL / TEST_RATE,
								TEST_RATE, 1, TEST_SAMPLES, 1,
								lost[packet]);
		CHECK(ret == 0);
	}

	CHECK(engine.table.nb_rows == 50);
	CHECK(engine.table.nb_lost == 10);
	CHECK(engine.table.nb_pitch == 10);
	CHECK(engine.consecutive_lost == 10);

	for (int packet = 0; packet < 10; packet++) {
		const AudioPlcRecord *row = &engine.table.rows[40 + packet];

		CHECK(row->packet_index == (uint64_t)(40 + packet));
		CHECK(row->lost == 1);
		CHECK(row->source == AUDIO_PLC_SOURCE_PITCH_PERIOD);
		CHECK(row->source != AUDIO_PLC_SOURCE_SILENCE);
		CHECK(row->pitch_period == TEST_PERIOD);
		CHECK(row->conceal_samples == TEST_SAMPLES);
		CHECK(row->conceal_duration_us == 32000);
		CHECK(row->strength_permille == 1000);
		CHECK(absolute_sum(lost[packet], TEST_SAMPLES) > 100000);
		CHECK(nonzero_samples(lost[packet], TEST_SAMPLES) > 200);
	}

	memset(extra_lost, 0, sizeof(extra_lost));
	CHECK(process_packet(&engine, 50, 0, TEST_RATE, 1, TEST_SAMPLES, 1,
						 extra_lost) == 0);
	CHECK(engine.consecutive_lost == 11);
	CHECK(engine.table.rows[50].source == AUDIO_PLC_SOURCE_SILENCE);
	CHECK(absolute_sum(extra_lost, TEST_SAMPLES) == 0);

	ff_audio_plc_free(&engine);
	printf("  boundary: ten consecutive lost packets ... %s\n",
		   failures == start ? "OK" : "FAIL");
}

static void test_first_packet_lost(void)
{
	AudioPlcEngine engine;
	AudioPlcConfig config;
	int16_t first_lost[TEST_SAMPLES];
	int16_t received[TEST_SAMPLES];
	int16_t second_lost[TEST_SAMPLES];
	int start = failures;

	ff_audio_plc_config_default(&config);
	CHECK(ff_audio_plc_init(&engine, &config) == 0);

	memset(first_lost, 0, sizeof(first_lost));
	CHECK(process_packet(&engine, 0, 0, TEST_RATE, 1, TEST_SAMPLES, 1,
						 first_lost) == 0);
	CHECK(engine.table.nb_rows == 1);
	CHECK(engine.table.nb_lost == 1);
	CHECK(engine.table.nb_silence == 1);
	CHECK(engine.table.rows[0].lost == 1);
	CHECK(engine.table.rows[0].source == AUDIO_PLC_SOURCE_SILENCE);
	CHECK(engine.table.rows[0].conceal_samples == TEST_SAMPLES);
	CHECK(engine.table.rows[0].conceal_duration_us == 32000);
	CHECK(absolute_sum(first_lost, TEST_SAMPLES) == 0);

	for (int i = 0; i < TEST_SAMPLES; i++)
		received[i] = tone_sample(i, TEST_AMPLITUDE);
	CHECK(process_packet(&engine, 1, 32000, TEST_RATE, 1, TEST_SAMPLES, 0,
						 received) == 0);
	CHECK(engine.table.nb_rows == 2);
	CHECK(engine.table.rows[1].source == AUDIO_PLC_SOURCE_NONE);
	CHECK(engine.consecutive_lost == 0);

	memset(second_lost, 0, sizeof(second_lost));
	CHECK(process_packet(&engine, 2, 64000, TEST_RATE, 1, TEST_SAMPLES, 1,
						 second_lost) == 0);
	CHECK(engine.table.nb_rows == 3);
	CHECK(engine.table.rows[2].source == AUDIO_PLC_SOURCE_PITCH_PERIOD);
	CHECK(nonzero_samples(second_lost, TEST_SAMPLES) > 200);

	ff_audio_plc_free(&engine);
	printf("  boundary: first packet lost ... %s\n",
		   failures == start ? "OK" : "FAIL");
}

static void test_silence_segment_loss(void)
{
	AudioPlcEngine engine;
	AudioPlcConfig config;
	int16_t room_tone[8 * TEST_SAMPLES];
	int16_t lost[TEST_SAMPLES];
	int start = failures;

	ff_audio_plc_config_default(&config);
	config.silence_threshold = 64;
	CHECK(ff_audio_plc_init(&engine, &config) == 0);

	for (size_t i = 0; i < sizeof(room_tone) / sizeof(room_tone[0]); i++)
		room_tone[i] = (int16_t)((i & 1) ? 18 : -18);

	for (int packet = 0; packet < 8; packet++) {
		CHECK(process_packet(&engine, packet,
							 (int64_t)packet * 32000,
							 TEST_RATE, 1, TEST_SAMPLES, 0,
							 room_tone + packet * TEST_SAMPLES) == 0);
	}
	CHECK(engine.last_mean_abs <= config.silence_threshold);

	memset(lost, 0, sizeof(lost));
	CHECK(process_packet(&engine, 8, 256000, TEST_RATE, 1, TEST_SAMPLES, 1,
						 lost) == 0);
	CHECK(engine.table.nb_rows == 9);
	CHECK(engine.table.rows[8].source == AUDIO_PLC_SOURCE_SILENCE);
	CHECK(engine.table.rows[8].conceal_duration_us == 32000);
	CHECK(engine.table.rows[8].mean_abs <= (uint32_t)config.silence_threshold);
	CHECK(absolute_sum(lost, TEST_SAMPLES) == 0);

	ff_audio_plc_free(&engine);
	printf("  boundary: loss inside silence ... %s\n",
		   failures == start ? "OK" : "FAIL");
}

static void test_interpolation_bounds_and_ring_wrap(void)
{
	AudioPlcEngine engine;
	AudioPlcConfig config;
	int16_t direct[TEST_SAMPLES];
	int16_t invalid[16];
	int16_t wrapped_lost[TEST_SAMPLES];
	int start = failures;

	ff_audio_plc_config_default(&config);
	CHECK(ff_audio_plc_init(&engine, &config) == 0);
	feed_tone_history(&engine, 18, 0);
	CHECK(engine.history_count == AUDIO_PLC_HISTORY_FRAMES);

	memset(direct, 0, sizeof(direct));
	CHECK(ff_audio_plc_pitch_fill(&engine, TEST_SAMPLES, 1, direct,
								  TEST_PERIOD, UINT64_MAX, 1000) == 0);
	CHECK(absolute_sum(direct, TEST_SAMPLES) > 100000);

	memset(invalid, 0x5a, sizeof(invalid));
	CHECK(ff_audio_plc_pitch_fill(&engine, (int)(sizeof(invalid) / sizeof(invalid[0])), 1,
								  invalid, AUDIO_PLC_HISTORY_FRAMES + 1,
								  0, 1000) == -ERANGE);
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
		CHECK(invalid[i] == 0);

	memset(invalid, 0x5a, sizeof(invalid));
	CHECK(ff_audio_plc_pitch_fill(&engine, (int)(sizeof(invalid) / sizeof(invalid[0])), 1,
								  invalid, 0, 0, 1000) == -ERANGE);
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
		CHECK(invalid[i] == 0);

	memset(wrapped_lost, 0, sizeof(wrapped_lost));
	CHECK(process_packet(&engine, 18, 0, TEST_RATE, 1, TEST_SAMPLES, 1,
						 wrapped_lost) == 0);
	CHECK(engine.table.rows[18].source == AUDIO_PLC_SOURCE_PITCH_PERIOD);
	CHECK(engine.table.rows[18].pitch_period == TEST_PERIOD);
	CHECK(nonzero_samples(wrapped_lost, TEST_SAMPLES) > 200);

	ff_audio_plc_free(&engine);
	printf("  boundary: interpolation out of bounds and ring wrap ... %s\n",
		   failures == start ? "OK" : "FAIL");
}

static void test_strength_control_and_forward_prediction(void)
{
	AudioPlcEngine full, half, zero, prediction;
	AudioPlcConfig config;
	int16_t full_out[TEST_SAMPLES];
	int16_t half_out[TEST_SAMPLES];
	int16_t zero_out[TEST_SAMPLES];
	int16_t prediction_out[TEST_SAMPLES];
	int64_t full_abs, half_abs, prediction_error = 0;
	double strength_ratio, mean_error;
	int start = failures;

	ff_audio_plc_config_default(&config);
	config.max_lost_packets = 10;

	config.strength = 1.0;
	CHECK(ff_audio_plc_init(&full, &config) == 0);
	feed_tone_history(&full, 20, 0);
	memset(full_out, 0, sizeof(full_out));
	CHECK(process_packet(&full, 20, 640000, TEST_RATE, 1, TEST_SAMPLES, 1,
						 full_out) == 0);
	CHECK(full.table.rows[20].strength_permille == 1000);
	full_abs = absolute_sum(full_out, TEST_SAMPLES);
	CHECK(full_abs > 100000);

	config.strength = 0.5;
	CHECK(ff_audio_plc_init(&half, &config) == 0);
	feed_tone_history(&half, 20, 0);
	memset(half_out, 0, sizeof(half_out));
	CHECK(process_packet(&half, 20, 640000, TEST_RATE, 1, TEST_SAMPLES, 1,
						 half_out) == 0);
	CHECK(half.table.rows[20].strength_permille == 500);
	half_abs = absolute_sum(half_out, TEST_SAMPLES);
	strength_ratio = (double)half_abs / (double)full_abs;
	CHECK(strength_ratio > 0.45 && strength_ratio < 0.55);

	config.strength = 0.0;
	CHECK(ff_audio_plc_init(&zero, &config) == 0);
	feed_tone_history(&zero, 20, 0);
	memset(zero_out, 0, sizeof(zero_out));
	CHECK(process_packet(&zero, 20, 640000, TEST_RATE, 1, TEST_SAMPLES, 1,
						 zero_out) == 0);
	CHECK(zero.table.rows[20].strength_permille == 0);
	CHECK(absolute_sum(zero_out, TEST_SAMPLES) == 0);

	AudioPlcEngine invalid;
	AudioPlcConfig invalid_config;
	ff_audio_plc_config_default(&invalid_config);
	invalid_config.strength = -0.01;
	CHECK(ff_audio_plc_init(&invalid, &invalid_config) == -EINVAL);
	invalid_config.strength = 1.01;
	CHECK(ff_audio_plc_init(&invalid, &invalid_config) == -EINVAL);

	ff_audio_plc_config_default(&config);
	config.enable_pitch      = 0;
	config.enable_prediction = 1;
	config.strength          = 1.0;
	CHECK(ff_audio_plc_init(&prediction, &config) == 0);
	feed_tone_history(&prediction, 20, 0);
	memset(prediction_out, 0, sizeof(prediction_out));
	CHECK(process_packet(&prediction, 20, 640000, TEST_RATE, 1,
						 TEST_SAMPLES, 1, prediction_out) == 0);
	CHECK(prediction.table.rows[20].source ==
		  AUDIO_PLC_SOURCE_FORWARD_PREDICTION);
	CHECK(nonzero_samples(prediction_out, TEST_SAMPLES) > 200);

	for (int i = 0; i < TEST_SAMPLES; i++) {
		int16_t expected = tone_sample(20 * TEST_SAMPLES + i,
									   TEST_AMPLITUDE);
		prediction_error += abs((int)prediction_out[i] - expected);
	}
	mean_error = (double)prediction_error / TEST_SAMPLES;
	printf("  forward prediction mean absolute error: %.2f samples\n",
		   mean_error);
	CHECK(mean_error < 1000.0);

	ff_audio_plc_free(&full);
	ff_audio_plc_free(&half);
	ff_audio_plc_free(&zero);
	ff_audio_plc_free(&prediction);
	printf("  strength and forward prediction ... %s\n",
		   failures == start ? "OK" : "FAIL");
}

static int64_t monotonic_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void perf_decode_packet(int16_t *destination, int packet_index)
{
	int32_t state0 = performance_decoder_state[0];
	int32_t state1 = performance_decoder_state[1];
	int32_t state2 = performance_decoder_state[2];
	int32_t state3 = performance_decoder_state[3];

	for (int i = 0; i < PERF_SAMPLES; i++) {
		int sample_index = packet_index * PERF_SAMPLES + i;
		uint32_t hash = (uint32_t)sample_index * 2654435761u;
		int32_t value = (int32_t)(hash >> 18) - 8192;
		int64_t filtered = (int64_t)state0 * 1103515245 +
						   (int64_t)state1 * 12345 +
						   (int64_t)state2 * 6789 +
						   (int64_t)state3 * 2654435761u +
						   (int64_t)value * 97;

		state3 = state2;
		state2 = state1;
		state1 = state0;
		state0 = (int32_t)(filtered >> 31);

		destination[i] = clip_int16((int32_t)(filtered >> 16));
		performance_sink += (uint64_t)(uint16_t)destination[i];
	}

	performance_decoder_state[0] = state0;
	performance_decoder_state[1] = state1;
	performance_decoder_state[2] = state2;
	performance_decoder_state[3] = state3;
}

static void perf_decode_reset(void)
{
	memset(performance_decoder_state, 0, sizeof(performance_decoder_state));
}

static void test_performance_gate(void)
{
	AudioPlcEngine engine;
	AudioPlcConfig config;
	static int16_t baseline_packets[PERF_PACKETS][PERF_SAMPLES];
	static int16_t plc_packets[PERF_PACKETS][PERF_SAMPLES];
	int64_t baseline_best = INT64_MAX;
	int64_t plc_best = INT64_MAX;
	double increment_percent;
	int start = failures;
	int ret = 0;

	ff_audio_plc_config_default(&config);
	config.strength = 1.0;
	CHECK(ff_audio_plc_init(&engine, &config) == 0);

	perf_decode_reset();
	for (int packet = 0; packet < PERF_PACKETS; packet++)
		perf_decode_packet(plc_packets[packet], packet);
	ff_audio_plc_reset(&engine);
	perf_decode_reset();
	for (int packet = 0; packet < PERF_PACKETS; packet++) {
		ret |= process_packet(&engine, packet, packet * 2000, 48000, 1,
							  PERF_SAMPLES, 0, plc_packets[packet]);
	}
	CHECK(ret == 0);
	ff_audio_plc_reset(&engine);

	for (int round = 0; round < PERF_ROUNDS; round++) {
		int64_t begin, end;

		perf_decode_reset();
		begin = monotonic_ns();
		for (int packet = 0; packet < PERF_PACKETS; packet++)
			perf_decode_packet(baseline_packets[packet], packet);
		end = monotonic_ns();
		if (end - begin < baseline_best)
			baseline_best = end - begin;

		ff_audio_plc_reset(&engine);
		perf_decode_reset();
		begin = monotonic_ns();
		for (int packet = 0; packet < PERF_PACKETS; packet++) {
			perf_decode_packet(plc_packets[packet], packet);
			ret |= process_packet(&engine, packet, packet * 2000, 48000, 1,
								 PERF_SAMPLES, 0, plc_packets[packet]);
		}
		end = monotonic_ns();
		if (end - begin < plc_best)
			plc_best = end - begin;
	}
	CHECK(ret == 0);

	increment_percent = ((double)plc_best - (double)baseline_best) *
						100.0 / (double)baseline_best;
	printf("baseline best=%.3f us/500 packets, plc best=%.3f us/500 "
		   "packets, increment=%.2f%% (limit %.2f%%)\n",
		   baseline_best / 1000.0, plc_best / 1000.0,
		   increment_percent, PERF_LIMIT_PERCENT);
	CHECK(performance_sink != 0);
	CHECK(increment_percent <= PERF_LIMIT_PERCENT);

	ff_audio_plc_free(&engine);
	printf("  performance: 500 packets per second overhead ... %s\n",
		   failures == start ? "OK" : "FAIL");
}

int main(void)
{
	printf("Testing FFmpeg audio packet-loss concealment.\n");
	test_consecutive_ten_lost_packets();
	test_first_packet_lost();
	test_silence_segment_loss();
	test_interpolation_bounds_and_ring_wrap();
	test_strength_control_and_forward_prediction();
	test_performance_gate();

	if (failures) {
		printf("audio_plc_test: %d check(s) failed\n", failures);
		return 1;
	}

	printf("audio_plc_test: all checks passed\n");
	return 0;
}
