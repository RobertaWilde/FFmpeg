/*
 * Low-overhead packet-loss concealment: bounded pitch-period continuation
 * and fourth-order forward prediction with an explicit per-packet table.
 */

#include "audio_plc.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PLC_PITCH_ANALYSIS_FRAMES 768
#define PLC_PREDICTOR_ANALYSIS_FRAMES AUDIO_PLC_HISTORY_FRAMES
#define PLC_PITCH_CONFIDENCE_Q 600
#define PLC_STRENGTH_MAX_Q 1000

#define PLC_MIN(a, b) ((a) < (b) ? (a) : (b))

static int16_t plc_clip16(int64_t value)
{
	if (value > INT16_MAX)
		return INT16_MAX;
	if (value < INT16_MIN)
		return INT16_MIN;
	return (int16_t)value;
}

void ff_audio_plc_config_default(AudioPlcConfig *config)
{
	if (!config)
		return;

	config->strength             = 1.0;
	config->max_lost_packets     = AUDIO_PLC_DEFAULT_MAX_LOST_PACKETS;
	config->pitch_min_period     = 32;
	config->pitch_max_period     = 1024;
	config->silence_threshold    = 64;
	config->enable_pitch         = 1;
	config->enable_prediction    = 1;
}

static int config_validate(const AudioPlcConfig *config)
{
	if (!config)
		return -EINVAL;
	if (config->strength != config->strength ||
		config->strength < 0.0 || config->strength > 1.0)
		return -EINVAL;
	if (config->max_lost_packets < 1 || config->max_lost_packets > 10000)
		return -EINVAL;
	if (config->pitch_min_period < 1 ||
		config->pitch_max_period > AUDIO_PLC_HISTORY_FRAMES ||
		config->pitch_min_period > config->pitch_max_period)
		return -EINVAL;
	if (config->silence_threshold < 0 || config->silence_threshold > INT16_MAX)
		return -EINVAL;
	if (config->enable_pitch != 0 && config->enable_pitch != 1)
		return -EINVAL;
	if (config->enable_prediction != 0 && config->enable_prediction != 1)
		return -EINVAL;

	return 0;
}

int ff_audio_plc_init(AudioPlcEngine *engine, const AudioPlcConfig *config)
{
	AudioPlcConfig local_config;
	int ret;

	if (!engine)
		return -EINVAL;

	if (!config) {
		ff_audio_plc_config_default(&local_config);
		config = &local_config;
	}

	ret = config_validate(config);
	if (ret < 0)
		return ret;

	memset(engine, 0, sizeof(*engine));
	engine->config     = *config;
	engine->strength_q = (int)(config->strength * PLC_STRENGTH_MAX_Q + 0.5);
	if (engine->strength_q < 0)
		engine->strength_q = 0;
	if (engine->strength_q > PLC_STRENGTH_MAX_Q)
		engine->strength_q = PLC_STRENGTH_MAX_Q;

	return 0;
}

void ff_audio_plc_reset(AudioPlcEngine *engine)
{
	if (!engine)
		return;

	engine->history_count     = 0;
	engine->history_head      = 0;
	engine->packets_processed = 0;
	engine->consecutive_lost  = 0;
	engine->concealed_frames  = 0;
	engine->pitch_period      = 0;
	engine->pitch_confidence_q = 0;
	engine->run_analyzed      = 0;
	engine->run_source        = AUDIO_PLC_SOURCE_NONE;
	engine->predictor_ready   = 0;
	engine->last_mean_abs     = 0;
	memset(engine->predictor_coef, 0, sizeof(engine->predictor_coef));
	if (engine->predictor_state && engine->channels > 0)
		memset(engine->predictor_state, 0,
			   (size_t)engine->channels * AUDIO_PLC_PREDICTOR_ORDER *
			   sizeof(*engine->predictor_state));

	engine->table.nb_rows      = 0;
	engine->table.nb_received  = 0;
	engine->table.nb_lost      = 0;
	engine->table.nb_pitch     = 0;
	engine->table.nb_prediction = 0;
	engine->table.nb_silence   = 0;
}

void ff_audio_plc_free(AudioPlcEngine *engine)
{
	if (!engine)
		return;

	free(engine->table.rows);
	free(engine->history);
	free(engine->predictor_state);
	memset(engine, 0, sizeof(*engine));
}

void ff_audio_plc_table_clear(AudioPlcEngine *engine)
{
	if (engine)
		engine->table.nb_rows = 0;
}

const char *ff_audio_plc_source_name(int source)
{
	switch (source) {
	case AUDIO_PLC_SOURCE_FORWARD_PREDICTION:
		return "forward_prediction";
	case AUDIO_PLC_SOURCE_PITCH_PERIOD:
		return "pitch_period";
	case AUDIO_PLC_SOURCE_SILENCE:
		return "silence";
	case AUDIO_PLC_SOURCE_NONE:
		return "none";
	default:
		return "unknown";
	}
}

static int table_append(AudioPlcTable *table, AudioPlcRecord **row)
{
	size_t new_capacity;
	AudioPlcRecord *new_rows;

	if (table->nb_rows == table->capacity) {
		new_capacity = table->capacity ? table->capacity * 2 : 64;
		if (new_capacity < table->capacity ||
			new_capacity > SIZE_MAX / sizeof(*table->rows))
			return -ENOMEM;

		new_rows = realloc(table->rows,
						   new_capacity * sizeof(*table->rows));
		if (!new_rows)
			return -ENOMEM;
		table->rows     = new_rows;
		table->capacity = new_capacity;
	}

	*row = &table->rows[table->nb_rows++];
	memset(*row, 0, sizeof(**row));
	return 0;
}

static int ensure_format(AudioPlcEngine *engine, const AudioPlcPacket *packet)
{
	size_t history_size;
	size_t state_size;

	if (packet->sample_rate <= 0 || packet->sample_rate > 384000 ||
		packet->channels <= 0 || packet->channels > 1024 ||
		packet->nb_samples <= 0)
		return -EINVAL;
	if (packet->nb_samples > INT_MAX / packet->channels)
		return -EINVAL;
	if (engine->channels &&
		(engine->sample_rate != packet->sample_rate ||
		 engine->channels != packet->channels))
		return -EINVAL;

	if (!engine->history) {
		history_size = (size_t)AUDIO_PLC_HISTORY_FRAMES * packet->channels;
		state_size   = (size_t)packet->channels * AUDIO_PLC_PREDICTOR_ORDER;
		engine->history = calloc(history_size, sizeof(*engine->history));
		engine->predictor_state = calloc(state_size,
										 sizeof(*engine->predictor_state));
		if (!engine->history || !engine->predictor_state) {
			free(engine->history);
			free(engine->predictor_state);
			engine->history = NULL;
			engine->predictor_state = NULL;
			return -ENOMEM;
		}
		engine->sample_rate = packet->sample_rate;
		engine->channels    = packet->channels;
	}

	return 0;
}

static int64_t packet_duration_us(int nb_samples, int sample_rate)
{
	return ((int64_t)nb_samples * 1000000LL + sample_rate / 2) / sample_rate;
}

static const int16_t *history_frame(const AudioPlcEngine *engine,
								   size_t logical_index)
{
	size_t physical_index =
		(engine->history_head + logical_index) % AUDIO_PLC_HISTORY_FRAMES;
	return engine->history + physical_index * engine->channels;
}

static void history_append(AudioPlcEngine *engine, const int16_t *samples,
						  int nb_frames, int channels)
{
	size_t write_frame;
	size_t first_frames;

	if ((size_t)nb_frames >= AUDIO_PLC_HISTORY_FRAMES) {
		const int16_t *latest =
			samples + (size_t)(nb_frames - AUDIO_PLC_HISTORY_FRAMES) * channels;
		memcpy(engine->history, latest,
			   (size_t)AUDIO_PLC_HISTORY_FRAMES * channels *
			   sizeof(*engine->history));
		engine->history_count = AUDIO_PLC_HISTORY_FRAMES;
		engine->history_head  = 0;
		return;
	}

	write_frame = (engine->history_head + engine->history_count) %
				  AUDIO_PLC_HISTORY_FRAMES;
	first_frames = (size_t)nb_frames < AUDIO_PLC_HISTORY_FRAMES - write_frame
				 ? (size_t)nb_frames
				 : AUDIO_PLC_HISTORY_FRAMES - write_frame;

	memcpy(engine->history + write_frame * channels, samples,
		   first_frames * channels * sizeof(*engine->history));
	if ((size_t)nb_frames > first_frames) {
		memcpy(engine->history, samples + first_frames * channels,
			   (size_t)(nb_frames - first_frames) * channels *
			   sizeof(*engine->history));
	}

	engine->history_count += (size_t)nb_frames;
	if (engine->history_count > AUDIO_PLC_HISTORY_FRAMES) {
		size_t dropped = engine->history_count - AUDIO_PLC_HISTORY_FRAMES;
		engine->history_head =
			(engine->history_head + dropped) % AUDIO_PLC_HISTORY_FRAMES;
		engine->history_count = AUDIO_PLC_HISTORY_FRAMES;
	}
}

static int64_t recent_mean_abs(const AudioPlcEngine *engine)
{
	size_t frames = PLC_MIN(engine->history_count, 512);
	size_t start_logical = engine->history_count - frames;
	int64_t abs_sum = 0;
	size_t sample_count = 0;

	for (size_t frame = 0; frame < frames; frame++) {
		const int16_t *samples = history_frame(engine, start_logical + frame);
		for (int channel = 0; channel < engine->channels; channel++) {
			int32_t value = samples[channel];
			abs_sum += value < 0 ? -(int64_t)value : value;
			sample_count++;
		}
	}

	return sample_count ? abs_sum / (int64_t)sample_count : 0;
}

static int estimate_pitch(AudioPlcEngine *engine)
{
	size_t count = engine->history_count;
	int min_period = engine->config.pitch_min_period;
	int max_period = (int)PLC_MIN((size_t)engine->config.pitch_max_period,
								   count - 1);
	size_t analysis_frames = PLC_MIN(count, PLC_PITCH_ANALYSIS_FRAMES);
	size_t base;
	int best_period = 0;
	double best_confidence = 0.0;

	engine->pitch_period = 0;
	engine->pitch_confidence_q = 0;

	if (count < (size_t)min_period + 8 || min_period > max_period)
		return 0;

	base = count - analysis_frames;

	for (int period = min_period; period <= max_period; period++) {
		int64_t correlation = 0;
		int64_t energy_current = 0;
		int64_t energy_delayed = 0;

		for (size_t n = (size_t)period; n < analysis_frames; n++) {
			const int16_t *current = history_frame(engine, base + n);
			const int16_t *delayed =
				history_frame(engine, base + n - (size_t)period);
			int32_t x = current[0];
			int32_t y = delayed[0];

			correlation += (int64_t)x * y;
			energy_current += (int64_t)x * x;
			energy_delayed += (int64_t)y * y;
		}

		if (energy_current == 0 || energy_delayed == 0)
			continue;

		double confidence =
			(double)correlation /
			sqrt((double)energy_current * (double)energy_delayed);
		if (confidence < 0.0)
			confidence = 0.0;

		if (best_period == 0 ||
			confidence > best_confidence + 0.0005 ||
			(confidence >= best_confidence - 0.0005 &&
			 period < best_period)) {
			best_confidence = confidence;
			best_period = period;
		}
	}

	engine->pitch_confidence_q =
		(int)(best_confidence * 1000.0 + 0.5);
	if (engine->pitch_confidence_q > 1000)
		engine->pitch_confidence_q = 1000;

	if (best_confidence >=
		(double)PLC_PITCH_CONFIDENCE_Q / 1000.0)
		engine->pitch_period = best_period;

	return engine->pitch_period;
}

int ff_audio_plc_pitch_fill(AudioPlcEngine *engine,
							int nb_samples, int channels,
							int16_t *output, int period,
							uint64_t phase_offset, int strength_q)
{
	int gain;

	if (!engine || !output || nb_samples <= 0 || channels <= 0 ||
		channels != engine->channels)
		return -EINVAL;
	if (period <= 0 || (size_t)period > engine->history_count ||
		!engine->history) {
		memset(output, 0, (size_t)nb_samples * channels * sizeof(*output));
		return -ERANGE;
	}

	gain = strength_q;
	if (gain < 0)
		gain = 0;
	if (gain > PLC_STRENGTH_MAX_Q)
		gain = PLC_STRENGTH_MAX_Q;

	for (int sample = 0; sample < nb_samples; sample++) {
		uint64_t phase = phase_offset + (uint64_t)sample;
		size_t logical = engine->history_count - (size_t)period +
						 (size_t)(phase % (uint64_t)period);
		const int16_t *source = history_frame(engine, logical);
		int16_t *destination = output + (size_t)sample * channels;

		for (int channel = 0; channel < channels; channel++) {
			int64_t scaled = (int64_t)source[channel] * gain /
							 PLC_STRENGTH_MAX_Q;
			destination[channel] = plc_clip16(scaled);
		}
	}

	return 0;
}

static int predictor_analyze(AudioPlcEngine *engine)
{
	enum { ORDER = AUDIO_PLC_PREDICTOR_ORDER };
	size_t count = engine->history_count;
	size_t analysis_frames = PLC_MIN(count, PLC_PREDICTOR_ANALYSIS_FRAMES);
	size_t base = count - analysis_frames;
	double gram[ORDER][ORDER] = {{0}};
	double right_hand_side[ORDER] = {0};
	double matrix[ORDER][ORDER + 1];
	double solution[ORDER] = {0};

	if (count < (size_t)ORDER + 1 || analysis_frames <= (size_t)ORDER)
		return -EINVAL;

	for (size_t frame = (size_t)ORDER; frame < analysis_frames; frame++) {
		double target = (double)history_frame(engine, base + frame)[0];
		double predictors[ORDER];

		for (int order = 0; order < ORDER; order++)
			predictors[order] =
				(double)history_frame(engine, base + frame - 1 -
									   (size_t)order)[0];

		for (int first = 0; first < ORDER; first++) {
			right_hand_side[first] += predictors[first] * target;
			for (int second = 0; second < ORDER; second++)
				gram[first][second] +=
					predictors[first] * predictors[second];
		}
	}

	for (int order = 0; order < ORDER; order++) {
		gram[order][order] += 1.0;
		for (int column = 0; column < ORDER; column++)
			matrix[order][column] = gram[order][column];
		matrix[order][ORDER] = right_hand_side[order];
	}

	for (int column = 0; column < ORDER; column++) {
		int pivot = column;
		double pivot_magnitude = fabs(matrix[column][column]);

		for (int row = column + 1; row < ORDER; row++) {
			double magnitude = fabs(matrix[row][column]);
			if (magnitude > pivot_magnitude) {
				pivot_magnitude = magnitude;
				pivot = row;
			}
		}
		if (pivot_magnitude < 1.0e-12)
			return -EINVAL;
		if (pivot != column) {
			for (int column_index = column; column_index <= ORDER;
				 column_index++) {
				double temporary = matrix[column][column_index];
				matrix[column][column_index] = matrix[pivot][column_index];
				matrix[pivot][column_index] = temporary;
			}
		}

		for (int row = column + 1; row < ORDER; row++) {
			double factor = matrix[row][column] / matrix[column][column];
			for (int column_index = column; column_index <= ORDER;
				 column_index++)
				matrix[row][column_index] -=
					factor * matrix[column][column_index];
		}
	}

	for (int row = ORDER - 1; row >= 0; row--) {
		double sum = matrix[row][ORDER];
		for (int column = row + 1; column < ORDER; column++)
			sum -= matrix[row][column] * solution[column];
		solution[row] = sum / matrix[row][row];
	}

	for (int order = 0; order < ORDER; order++) {
		double q16 = solution[order] * 65536.0;
		if (q16 > INT32_MAX)
			q16 = INT32_MAX;
		if (q16 < INT32_MIN)
			q16 = INT32_MIN;
		engine->predictor_coef[order] = (int32_t)q16;
	}

	for (int channel = 0; channel < engine->channels; channel++) {
		int16_t *state =
			engine->predictor_state +
			(size_t)channel * AUDIO_PLC_PREDICTOR_ORDER;
		for (int order = 0; order < AUDIO_PLC_PREDICTOR_ORDER; order++) {
			const int16_t *frame =
				history_frame(engine, count - 1 - (size_t)order);
			state[order] = frame[channel];
		}
	}

	engine->predictor_ready = 1;
	return 0;
}

static void forward_prediction_fill(AudioPlcEngine *engine,
									AudioPlcPacket *packet)
{
	const int gain = engine->strength_q;

	for (int sample = 0; sample < packet->nb_samples; sample++) {
		int16_t *destination = packet->samples +
							   (size_t)sample * packet->channels;

		for (int channel = 0; channel < packet->channels; channel++) {
			int16_t *state =
				engine->predictor_state +
				(size_t)channel * AUDIO_PLC_PREDICTOR_ORDER;
			int64_t sum = 0;
			int32_t predicted;
			int64_t scaled;

			for (int order = 0; order < AUDIO_PLC_PREDICTOR_ORDER; order++)
				sum += (int64_t)engine->predictor_coef[order] * state[order];

			predicted = plc_clip16(sum / 65536);
			scaled = (int64_t)predicted * gain / PLC_STRENGTH_MAX_Q;
			destination[channel] = plc_clip16(scaled);

			for (int order = AUDIO_PLC_PREDICTOR_ORDER - 1; order > 0;
				 order--)
				state[order] = state[order - 1];
			state[0] = (int16_t)predicted;
		}
	}
}

static void silence_fill(AudioPlcPacket *packet)
{
	memset(packet->samples, 0,
		   (size_t)packet->nb_samples * packet->channels *
		   sizeof(*packet->samples));
}

static void analyze_loss_run(AudioPlcEngine *engine)
{
	engine->run_analyzed = 1;
	engine->pitch_period = estimate_pitch(engine);
	engine->predictor_ready = predictor_analyze(engine) == 0;

	if (engine->config.enable_pitch && engine->pitch_period > 0)
		engine->run_source = AUDIO_PLC_SOURCE_PITCH_PERIOD;
	else if (engine->config.enable_prediction && engine->predictor_ready)
		engine->run_source = AUDIO_PLC_SOURCE_FORWARD_PREDICTION;
	else
		engine->run_source = AUDIO_PLC_SOURCE_SILENCE;
}

int ff_audio_plc_process(AudioPlcEngine *engine, AudioPlcPacket *packet)
{
	AudioPlcRecord *row;
	int ret;
	int source;

	if (!engine || !packet)
		return -EINVAL;

	ret = ensure_format(engine, packet);
	if (ret < 0)
		return ret;
	if (packet->sample_rate != engine->sample_rate ||
		packet->channels != engine->channels || !packet->samples)
		return -EINVAL;

	ret = table_append(&engine->table, &row);
	if (ret < 0)
		return ret;

	row->packet_index       = packet->index;
	row->pts_us             = packet->pts_us;
	row->duration_us        = packet_duration_us(packet->nb_samples,
												 packet->sample_rate);
	row->lost               = packet->lost ? 1 : 0;
	row->strength_permille  = engine->strength_q;
	engine->packets_processed++;

	if (!packet->lost) {
		history_append(engine, packet->samples, packet->nb_samples,
					   packet->channels);
		engine->consecutive_lost = 0;
		engine->concealed_frames = 0;
		engine->pitch_period     = 0;
		engine->pitch_confidence_q = 0;
		engine->run_analyzed     = 0;
		engine->run_source       = AUDIO_PLC_SOURCE_NONE;
		engine->predictor_ready  = 0;

		row->source    = AUDIO_PLC_SOURCE_NONE;
		engine->table.nb_received++;
		return 0;
	}

	engine->table.nb_lost++;
	engine->consecutive_lost++;
	row->conceal_samples     = packet->nb_samples;
	row->conceal_duration_us = row->duration_us;
	if (engine->history_count > 0)
		engine->last_mean_abs = recent_mean_abs(engine);
	row->mean_abs            = (uint32_t)engine->last_mean_abs;

	if (engine->history_count == 0 ||
		engine->last_mean_abs <= engine->config.silence_threshold ||
		engine->consecutive_lost >
			(uint64_t)engine->config.max_lost_packets) {
		source = AUDIO_PLC_SOURCE_SILENCE;
		silence_fill(packet);
	} else {
		if (!engine->run_analyzed)
			analyze_loss_run(engine);

		source = engine->run_source;
		if (source == AUDIO_PLC_SOURCE_PITCH_PERIOD) {
			ret = ff_audio_plc_pitch_fill(
				engine, packet->nb_samples, packet->channels,
				packet->samples, engine->pitch_period,
				engine->concealed_frames, engine->strength_q);
			if (ret < 0) {
				if (engine->config.enable_prediction &&
					engine->predictor_ready) {
					forward_prediction_fill(engine, packet);
					source = AUDIO_PLC_SOURCE_FORWARD_PREDICTION;
				} else {
					silence_fill(packet);
					source = AUDIO_PLC_SOURCE_SILENCE;
				}
			}
		} else if (source == AUDIO_PLC_SOURCE_FORWARD_PREDICTION) {
			if (!engine->predictor_ready) {
				silence_fill(packet);
				source = AUDIO_PLC_SOURCE_SILENCE;
			} else {
				forward_prediction_fill(engine, packet);
			}
		} else {
			silence_fill(packet);
		}
	}

	engine->concealed_frames += (uint64_t)packet->nb_samples;
	row->source = source;
	row->pitch_period = source == AUDIO_PLC_SOURCE_PITCH_PERIOD
					  ? engine->pitch_period : 0;

	switch (source) {
	case AUDIO_PLC_SOURCE_PITCH_PERIOD:
		engine->table.nb_pitch++;
		break;
	case AUDIO_PLC_SOURCE_FORWARD_PREDICTION:
		engine->table.nb_prediction++;
		break;
	default:
		engine->table.nb_silence++;
		break;
	}

	return 0;
}
