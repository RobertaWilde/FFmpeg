/*
 * Packet-loss concealment decisions and interpolation for audio decoding.
 */

#ifndef AVCODEC_AUDIO_PLC_H
#define AVCODEC_AUDIO_PLC_H

#include <stddef.h>
#include <stdint.h>

#define AUDIO_PLC_DEFAULT_MAX_LOST_PACKETS 10
#define AUDIO_PLC_HISTORY_FRAMES           4096
#define AUDIO_PLC_PREDICTOR_ORDER          4

enum AudioPlcSource {
	AUDIO_PLC_SOURCE_NONE = 0,
	AUDIO_PLC_SOURCE_FORWARD_PREDICTION = 1,
	AUDIO_PLC_SOURCE_PITCH_PERIOD = 2,
	AUDIO_PLC_SOURCE_SILENCE = 3,
};

typedef struct AudioPlcConfig {
	double strength;
	int max_lost_packets;
	int pitch_min_period;
	int pitch_max_period;
	int silence_threshold;
	int enable_pitch;
	int enable_prediction;
} AudioPlcConfig;

typedef struct AudioPlcPacket {
	uint64_t index;
	int64_t pts_us;
	int sample_rate;
	int channels;
	int nb_samples;
	int lost;
	int16_t *samples;
} AudioPlcPacket;

typedef struct AudioPlcRecord {
	uint64_t packet_index;
	int64_t pts_us;
	int64_t duration_us;
	int lost;
	int source;
	int conceal_samples;
	int64_t conceal_duration_us;
	int pitch_period;
	int strength_permille;
	uint32_t mean_abs;
} AudioPlcRecord;

typedef struct AudioPlcTable {
	AudioPlcRecord *rows;
	size_t nb_rows;
	size_t capacity;
	uint64_t nb_received;
	uint64_t nb_lost;
	uint64_t nb_pitch;
	uint64_t nb_prediction;
	uint64_t nb_silence;
} AudioPlcTable;

typedef struct AudioPlcEngine {
	AudioPlcConfig config;
	int strength_q;
	int sample_rate;
	int channels;
	int16_t *history;
	int16_t *predictor_state;
	int32_t predictor_coef[AUDIO_PLC_PREDICTOR_ORDER];
	size_t history_count;
	size_t history_head;
	uint64_t packets_processed;
	uint64_t consecutive_lost;
	uint64_t concealed_frames;
	int pitch_period;
	int pitch_confidence_q;
	int run_analyzed;
	int run_source;
	int predictor_ready;
	int64_t last_mean_abs;
	AudioPlcTable table;
} AudioPlcEngine;

void ff_audio_plc_config_default(AudioPlcConfig *config);
int ff_audio_plc_init(AudioPlcEngine *engine, const AudioPlcConfig *config);
void ff_audio_plc_reset(AudioPlcEngine *engine);
void ff_audio_plc_free(AudioPlcEngine *engine);
void ff_audio_plc_table_clear(AudioPlcEngine *engine);
const char *ff_audio_plc_source_name(int source);

int ff_audio_plc_process(AudioPlcEngine *engine, AudioPlcPacket *packet);

int ff_audio_plc_pitch_fill(AudioPlcEngine *engine,
							int nb_samples, int channels,
							int16_t *output, int period,
							uint64_t phase_offset, int strength_q);

#endif /* AVCODEC_AUDIO_PLC_H */
