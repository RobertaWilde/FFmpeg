#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavcodec/audio_plc.h"
#include "libavutil/channel_layout.h"
#include "libavutil/file_open.h"
#include "libavutil/log.h"
#include "libavutil/mathematics.h"
#include "libavutil/opt.h"
#include "libavutil/samplefmt.h"

#include "audio.h"
#include "avfilter.h"
#include "formats.h"
#include "filters.h"

typedef struct APLCContext {
	const AVClass *class;

	double strength;
	int max_lost_packets;
	int pitch_min;
	int pitch_max;
	int silence_threshold;
	int enable_pitch;
	int enable_prediction;
	int detect_gaps;
	char *marker_key;
	char *record_path;

	FILE *record;
	AudioPlcEngine plc;
	uint64_t packet_index;
	int packet_samples;
	int have_timing;
	int64_t next_pts_us;
} APLCContext;

#define OFFSET(x) offsetof(APLCContext, x)
#define FLAGS (AV_OPT_FLAG_AUDIO_PARAM | AV_OPT_FLAG_FILTERING_PARAM)

static const AVOption aplc_options[] = {
	{ "strength", "concealment strength from silence (0) to full interpolation (1)",
	  OFFSET(strength), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 }, 0.0, 1.0, FLAGS },
	{ "max_lost_packets", "maximum consecutive lost packets concealed before silence",
	  OFFSET(max_lost_packets), AV_OPT_TYPE_INT, { .i64 = AUDIO_PLC_DEFAULT_MAX_LOST_PACKETS },
	  1, 10000, FLAGS },
	{ "pitch_min", "minimum pitch period in samples",
	  OFFSET(pitch_min), AV_OPT_TYPE_INT, { .i64 = 32 }, 1, 2048, FLAGS },
	{ "pitch_max", "maximum pitch period in samples",
	  OFFSET(pitch_max), AV_OPT_TYPE_INT, { .i64 = 1024 }, 16, AUDIO_PLC_HISTORY_FRAMES, FLAGS },
	{ "silence_threshold", "mean absolute amplitude at or below which loss is silent",
	  OFFSET(silence_threshold), AV_OPT_TYPE_INT, { .i64 = 64 }, 0, INT16_MAX, FLAGS },
	{ "pitch", "enable pitch-period continuation",
	  OFFSET(enable_pitch), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, FLAGS },
	{ "prediction", "enable forward prediction fallback",
	  OFFSET(enable_prediction), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, FLAGS },
	{ "detect_gaps", "insert concealment for timestamp gaps from missing packets",
	  OFFSET(detect_gaps), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, FLAGS },
	{ "marker_key", "frame metadata key whose nonzero value marks an unusable packet",
	  OFFSET(marker_key), AV_OPT_TYPE_STRING, { .str = "lavfi.aplc.lost" }, 0, 0, FLAGS },
	{ "record", "write the packet-loss decision table as CSV",
	  OFFSET(record_path), AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, FLAGS },
	{ NULL }
};

AVFILTER_DEFINE_CLASS(aplc);

static int aplc_init(AVFilterContext *ctx)
{
	APLCContext *s = ctx->priv;
	AudioPlcConfig config;
	int ret;

	ff_audio_plc_config_default(&config);
	config.strength             = s->strength;
	config.max_lost_packets     = s->max_lost_packets;
	config.pitch_min_period     = s->pitch_min;
	config.pitch_max_period     = s->pitch_max;
	config.silence_threshold    = s->silence_threshold;
	config.enable_pitch         = s->enable_pitch;
	config.enable_prediction    = s->enable_prediction;

	ret = ff_audio_plc_init(&s->plc, &config);
	if (ret < 0)
		return ret;

	s->next_pts_us = AV_NOPTS_VALUE;

	if (s->record_path) {
		s->record = avpriv_fopen_utf8(s->record_path, "w");
		if (!s->record) {
			av_log(ctx, AV_LOG_ERROR, "Cannot open PLC record '%s': %s\n",
				   s->record_path, strerror(errno));
			ff_audio_plc_free(&s->plc);
			return AVERROR(errno);
		}

		fputs("packet_index,pts_us,lost,source,source_name,"
			  "conceal_samples,conceal_duration_us,pitch_period,"
			  "strength_permille,mean_abs\n", s->record);
	}

	return 0;
}

static void aplc_uninit(AVFilterContext *ctx)
{
	APLCContext *s = ctx->priv;

	if (s->record)
		fclose(s->record);
	ff_audio_plc_free(&s->plc);
}

static int query_formats(const AVFilterContext *ctx,
						 AVFilterFormatsConfig **cfg_in,
						 AVFilterFormatsConfig **cfg_out)
{
	static const enum AVSampleFormat sample_formats[] = {
		AV_SAMPLE_FMT_S16,
		AV_SAMPLE_FMT_NONE,
	};

	return ff_set_sample_formats_from_list2(ctx, cfg_in, cfg_out, sample_formats);
}

static int64_t pts_to_us(AVFilterLink *link, int64_t pts)
{
	if (pts == AV_NOPTS_VALUE)
		return AV_NOPTS_VALUE;
	return av_rescale_q(pts, link->time_base, (AVRational){ 1, 1000000 });
}

static int64_t samples_to_us(int nb_samples, int sample_rate)
{
	return av_rescale_rnd(nb_samples, 1000000, sample_rate, AV_ROUND_NEAR_INF);
}

static void write_record_row(APLCContext *s, const AudioPlcRecord *row)
{
	if (!s->record)
		return;

	fprintf(s->record,
			"%" PRIu64 ",%" PRId64 ",%d,%d,%s,%d,%" PRId64
			",%d,%d,%u\n",
			row->packet_index,
			row->pts_us,
			row->lost,
			row->source,
			ff_audio_plc_source_name(row->source),
			row->conceal_samples,
			row->conceal_duration_us,
			row->pitch_period,
			row->strength_permille,
			row->mean_abs);
}

static int process_packet(AVFilterContext *ctx, AVFilterLink *inlink,
						  int64_t pts_us, int lost, int nb_samples,
						  int channels, int16_t *samples)
{
	APLCContext *s = ctx->priv;
	AudioPlcPacket packet = { 0 };
	const AudioPlcRecord *row;
	int ret;

	packet.index       = s->packet_index++;
	packet.pts_us      = pts_us;
	packet.sample_rate = inlink->sample_rate;
	packet.channels    = channels;
	packet.nb_samples  = nb_samples;
	packet.lost        = lost;
	packet.samples     = samples;

	ret = ff_audio_plc_process(&s->plc, &packet);
	if (ret < 0)
		return ret;

	row = &s->plc.table.rows[s->plc.table.nb_rows - 1];
	write_record_row(s, row);
	ff_audio_plc_table_clear(&s->plc);

	return 0;
}

static int insert_gap_packets(AVFilterContext *ctx, AVFilterLink *inlink,
							  int64_t current_pts_us)
{
	APLCContext *s = ctx->priv;
	AVFilterLink *outlink = ctx->outputs[0];
	int packet_samples = s->packet_samples > 0 ? s->packet_samples : 1024;
	int64_t expected_pts, delta_us, gap_samples, gap_pts, packet_duration_us;
	int missing_packets, i, ret;

	if (!s->detect_gaps || !s->have_timing || current_pts_us == AV_NOPTS_VALUE)
		return 0;

	expected_pts = s->next_pts_us;
	if (current_pts_us <= expected_pts)
		return 0;

	delta_us = current_pts_us - expected_pts;
	gap_samples = av_rescale_q(delta_us,
								(AVRational){ 1, 1000000 },
								(AVRational){ 1, inlink->sample_rate });
	missing_packets = (int)(gap_samples / packet_samples);
	if (missing_packets <= 0)
		return 0;
	if (missing_packets > s->max_lost_packets)
		missing_packets = s->max_lost_packets;

	av_log(ctx, AV_LOG_DEBUG,
		   "Inserted %d PLC packet(s) for a %" PRId64 "-sample PTS gap\n",
		   missing_packets, gap_samples);

	gap_pts = expected_pts;
	packet_duration_us = samples_to_us(packet_samples, inlink->sample_rate);

	for (i = 0; i < missing_packets; i++) {
		AVFrame *gap = ff_get_audio_buffer(outlink, packet_samples);
		if (!gap)
			return AVERROR(ENOMEM);

		gap->pts = av_rescale_q(gap_pts,
								(AVRational){ 1, 1000000 },
								outlink->time_base);

		ret = process_packet(ctx, inlink, gap_pts, 1, packet_samples,
							 inlink->ch_layout.nb_channels,
							 (int16_t *)gap->data[0]);
		if (ret < 0) {
			av_frame_free(&gap);
			return ret;
		}

		ret = ff_filter_frame(outlink, gap);
		if (ret < 0)
			return ret;

		gap_pts += packet_duration_us;
	}

	return 0;
}

static int filter_frame(AVFilterLink *inlink, AVFrame *frame)
{
	AVFilterContext *ctx = inlink->dst;
	APLCContext *s = ctx->priv;
	AVDictionaryEntry *marker;
	int64_t pts_us = pts_to_us(inlink, frame->pts);
	int lost = 0;
	int ret;

	marker = av_dict_get(frame->metadata, s->marker_key, NULL, 0);
	if (marker && marker->value && strtol(marker->value, NULL, 10) != 0)
		lost = 1;

	ret = insert_gap_packets(ctx, inlink, pts_us);
	if (ret < 0) {
		av_frame_free(&frame);
		return ret;
	}

	if (lost) {
		ret = av_frame_make_writable(frame);
		if (ret < 0) {
			av_frame_free(&frame);
			return ret;
		}
	}

	ret = process_packet(ctx, inlink, pts_us, lost, frame->nb_samples,
						 inlink->ch_layout.nb_channels,
						 (int16_t *)frame->data[0]);
	if (ret < 0) {
		av_frame_free(&frame);
		return ret;
	}

	ret = ff_filter_frame(ctx->outputs[0], frame);
	if (ret < 0)
		return ret;

	if (pts_us != AV_NOPTS_VALUE) {
		s->next_pts_us = pts_us +
						 samples_to_us(frame->nb_samples, inlink->sample_rate);
		s->packet_samples = frame->nb_samples;
		s->have_timing = 1;
	}

	return 0;
}

static const AVFilterPad aplc_inputs[] = {
	{
		.name         = "default",
		.type         = AVMEDIA_TYPE_AUDIO,
		.filter_frame = filter_frame,
	},
};

const FFFilter ff_af_aplc = {
	.p.name        = "aplc",
	.p.description = NULL_IF_CONFIG_SMALL("Conceal audio packet loss using forward prediction and pitch continuation."),
	.p.priv_class  = &aplc_class,
	.p.flags       = AVFILTER_FLAG_SUPPORT_TIMELINE_GENERIC,
	.init          = aplc_init,
	.uninit        = aplc_uninit,
	.priv_size     = sizeof(APLCContext),
	FILTER_QUERY_FUNC2(query_formats),
	FILTER_INPUTS(aplc_inputs),
	FILTER_OUTPUTS(ff_audio_default_filterpad),
};
