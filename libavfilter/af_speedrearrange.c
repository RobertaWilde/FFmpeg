/*
 * speedrearrange: pipeline wrapper for the bounded speed-change audio
 * rearrangement engine (audio_speed_rearrange.c).
 *
 * The filter accepts arbitrary PCM sample formats and channel layouts up to
 * the engine limit, converts to planar float for the grain scheduler and
 * converts the stretched result back to the negotiated output format.  The
 * output sample rate is unchanged; the longer/shorter sample count carries
 * the speed change and the output PTS is derived from the exact output
 * sample counter, so audio and video timelines stay aligned.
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

#include <float.h>
#include <math.h>
#include <string.h>

#include "libavutil/channel_layout.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/samplefmt.h"

#include "audio.h"
#include "avfilter.h"
#include "filters.h"
#include "formats.h"

#include "audio_speed_rearrange.h"

#define DRAIN_CHUNK_SAMPLES 4096

typedef struct SpeedRearrangeContext {
	const AVClass *class;

	double speed;
	int window_opt;
	int search_opt;
	int alignment;

	AudioSpeedRearrange engine;
	int engine_ready;

	int64_t start_pts;
	int have_start_pts;
	uint64_t samples_out;

	float *input_storage;
	size_t input_storage_floats;
	const float *input_planes[AUDIO_SPEED_REARRANGE_MAX_CHANNELS];

	float *output_storage;
	size_t output_storage_floats;
	float *output_planes[AUDIO_SPEED_REARRANGE_MAX_CHANNELS];
} SpeedRearrangeContext;

#define OFFSET(x) offsetof(SpeedRearrangeContext, x)
#define FLAGS (AV_OPT_FLAG_AUDIO_PARAM | AV_OPT_FLAG_FILTERING_PARAM)

static const AVOption speedrearrange_options[] = {
	{ "speed", "playback speed factor (0.25, 0.5 and 0.75 are the delivery speeds)",
	  OFFSET(speed), AV_OPT_TYPE_DOUBLE, { .dbl = 1.0 },
	  -1e300, 1e300, FLAGS },
	{ "window", "analysis window length in samples (0 = automatic)",
	  OFFSET(window_opt), AV_OPT_TYPE_INT, { .i64 = 0 }, 0,
	  AUDIO_SPEED_REARRANGE_MAX_WINDOW, FLAGS },
	{ "search", "waveform alignment radius in samples (0 = automatic)",
	  OFFSET(search_opt), AV_OPT_TYPE_INT, { .i64 = 0 }, 0,
	  AUDIO_SPEED_REARRANGE_MAX_SEARCH, FLAGS },
	{ "align", "enable waveform-similarity grain alignment",
	  OFFSET(alignment), AV_OPT_TYPE_BOOL, { .i64 = 1 }, 0, 1, FLAGS },
	{ NULL }
};

AVFILTER_DEFINE_CLASS(speedrearrange);

static const enum AVSampleFormat speedrearrange_formats[] = {
	AV_SAMPLE_FMT_U8,
	AV_SAMPLE_FMT_S16,
	AV_SAMPLE_FMT_S32,
	AV_SAMPLE_FMT_FLT,
	AV_SAMPLE_FMT_DBL,
	AV_SAMPLE_FMT_U8P,
	AV_SAMPLE_FMT_S16P,
	AV_SAMPLE_FMT_S32P,
	AV_SAMPLE_FMT_FLTP,
	AV_SAMPLE_FMT_DBLP,
	AV_SAMPLE_FMT_NONE
};

static int query_formats(const AVFilterContext *ctx,
						 AVFilterFormatsConfig **cfg_in,
						 AVFilterFormatsConfig **cfg_out)
{
	return ff_set_sample_formats_from_list2(ctx, cfg_in, cfg_out,
											speedrearrange_formats);
}

static int speedrearrange_config_props(AVFilterLink *inlink)
{
	AVFilterContext *ctx = inlink->dst;
	SpeedRearrangeContext *s = ctx->priv;
	AudioSpeedRearrangeConfig config;
	int ret;

	if (s->engine_ready)
		return 0;

	memset(&config, 0, sizeof(config));
	config.speed = s->speed;
	config.sample_rate = inlink->sample_rate;
	config.channels = inlink->ch_layout.nb_channels;
	config.window_samples = s->window_opt;
	config.search_samples = s->search_opt;
	config.alignment = s->alignment;

	ret = ff_audio_speed_rearrange_init(&s->engine, &config);
	if (ret < 0) {
		av_log(ctx, AV_LOG_ERROR,
			   "speedrearrange: cannot configure speed=%g at %d Hz, %d channels: %s\n",
			   s->speed, inlink->sample_rate, inlink->ch_layout.nb_channels,
			   ff_audio_speed_rearrange_error_string(&s->engine));
		return ret;
	}
	s->engine_ready = 1;

	av_log(ctx, AV_LOG_VERBOSE,
		   "speedrearrange: speed=%s (%g), %d Hz, %d channels, window=%d hop=%d search=%d\n",
		   ff_audio_speed_rearrange_speed_label(s->speed) ?
			   ff_audio_speed_rearrange_speed_label(s->speed) : "custom",
		   s->speed, inlink->sample_rate, inlink->ch_layout.nb_channels,
		   s->engine.window, s->engine.hop, s->engine.search);
	return 0;
}

static void speedrearrange_uninit(AVFilterContext *ctx)
{
	SpeedRearrangeContext *s = ctx->priv;

	if (s->engine_ready)
		ff_audio_speed_rearrange_free(&s->engine);
	s->engine_ready = 0;
	av_freep(&s->input_storage);
	s->input_storage_floats = 0;
	av_freep(&s->output_storage);
	s->output_storage_floats = 0;
}

static int ensure_float_storage(float **storage, size_t *capacity_floats,
								int channels, int samples)
{
	size_t needed = (size_t)channels * (size_t)samples;

	if (*capacity_floats >= needed)
		return 0;

	av_freep(storage);
	*storage = av_malloc_array(needed, sizeof(float));
	if (!*storage) {
		*capacity_floats = 0;
		return AVERROR(ENOMEM);
	}
	*capacity_floats = needed;
	return 0;
}

static float sample_to_float(const uint8_t *plane, enum AVSampleFormat fmt,
							 int index, int channels)
{
	switch (fmt) {
	case AV_SAMPLE_FMT_U8:
	case AV_SAMPLE_FMT_U8P:
		return ((float)((const uint8_t *)plane)[index] - 128) / 128.0f;
	case AV_SAMPLE_FMT_S16:
	case AV_SAMPLE_FMT_S16P:
		return (float)((const int16_t *)plane)[index] / 32768.0f;
	case AV_SAMPLE_FMT_S32:
	case AV_SAMPLE_FMT_S32P:
		return (float)((const int32_t *)plane)[index] / 2147483648.0f;
	case AV_SAMPLE_FMT_FLT:
	case AV_SAMPLE_FMT_FLTP:
		return ((const float *)plane)[index];
	case AV_SAMPLE_FMT_DBL:
	case AV_SAMPLE_FMT_DBLP:
		return (float)((const double *)plane)[index];
	default:
		return 0.0f;
	}
}

static void convert_frame_to_planar_float(const AVFrame *frame,
										 float *storage,
										 const float **planes, int channels)
{
	enum AVSampleFormat fmt = frame->format;
	int planar = av_sample_fmt_is_planar(fmt);
	int c, i;

	for (c = 0; c < channels; c++) {
		float *dst = storage + (size_t)c * frame->nb_samples;
		const uint8_t *src = planar ? frame->extended_data[c]
									 : frame->data[0];

		planes[c] = dst;
		if (planar) {
			for (i = 0; i < frame->nb_samples; i++)
				dst[i] = sample_to_float(src, fmt, i, channels);
		} else {
			for (i = 0; i < frame->nb_samples; i++)
				dst[i] = sample_to_float(src, fmt, i * channels + c,
										  channels);
		}
	}
}

static void float_to_sample(float value, uint8_t *dst,
						   enum AVSampleFormat fmt, int index, int channels)
{
	switch (fmt) {
	case AV_SAMPLE_FMT_U8:
	case AV_SAMPLE_FMT_U8P: {
		int v = (int)lrintf(value * 128.0f + 128.0f);
		((uint8_t *)dst)[index] = av_clip_uint8(v);
		break;
	}
	case AV_SAMPLE_FMT_S16:
	case AV_SAMPLE_FMT_S16P: {
		long v = lrintf(value * 32768.0f);
		((int16_t *)dst)[index] = av_clip_int16(v);
		break;
	}
	case AV_SAMPLE_FMT_S32:
	case AV_SAMPLE_FMT_S32P: {
		long v = lrintf(value * 2147483648.0f);
		((int32_t *)dst)[index] = av_clipl_int32((int64_t)v);
		break;
	}
	case AV_SAMPLE_FMT_FLT:
	case AV_SAMPLE_FMT_FLTP:
		((float *)dst)[index] = value;
		break;
	case AV_SAMPLE_FMT_DBL:
	case AV_SAMPLE_FMT_DBLP:
		((double *)dst)[index] = (double)value;
		break;
	default:
		break;
	}
}

static void convert_planar_float_to_frame(float *const *planes, int nb_samples,
										  AVFrame *out)
{
	enum AVSampleFormat fmt = out->format;
	int planar = av_sample_fmt_is_planar(fmt);
	int channels = out->ch_layout.nb_channels;
	int c, i;

	if (planar) {
		for (c = 0; c < channels; c++) {
			for (i = 0; i < nb_samples; i++)
				float_to_sample(planes[c][i], out->extended_data[c],
								fmt, i, channels);
		}
	} else {
		for (i = 0; i < nb_samples; i++) {
			for (c = 0; c < channels; c++)
				float_to_sample(planes[c][i], out->data[0],
								fmt, i * channels + c, channels);
		}
	}
}

static int drain_output(AVFilterContext *ctx)
{
	SpeedRearrangeContext *s = ctx->priv;
	AVFilterLink *outlink = ctx->outputs[0];
	int channels = outlink->ch_layout.nb_channels;
	enum AVSampleFormat out_fmt = outlink->format;
	int direct_float = out_fmt == AV_SAMPLE_FMT_FLTP ||
					   (out_fmt == AV_SAMPLE_FMT_FLT && channels == 1);

	for (;;) {
		AVFrame *out;
		int got = 0;
		int ret;
		int c;

		out = ff_get_audio_buffer(outlink, DRAIN_CHUNK_SAMPLES);
		if (!out)
			return AVERROR(ENOMEM);

		if (direct_float) {
			float *pop_planes[AUDIO_SPEED_REARRANGE_MAX_CHANNELS];

			if (out_fmt == AV_SAMPLE_FMT_FLTP) {
				for (c = 0; c < channels; c++)
					pop_planes[c] = (float *)out->extended_data[c];
			} else {
				pop_planes[0] = (float *)out->data[0];
			}

			ret = ff_audio_speed_rearrange_pop(&s->engine, pop_planes,
											   DRAIN_CHUNK_SAMPLES, &got);
			if (ret < 0) {
				av_frame_free(&out);
				return ret;
			}
			if (got == 0) {
				av_frame_free(&out);
				return 0;
			}
			out->nb_samples = got;
		} else {
			float *scratch_planes[AUDIO_SPEED_REARRANGE_MAX_CHANNELS];

			ret = ensure_float_storage(&s->output_storage,
									   &s->output_storage_floats, channels,
									   DRAIN_CHUNK_SAMPLES);
			if (ret < 0) {
				av_frame_free(&out);
				return ret;
			}
			for (c = 0; c < channels; c++)
				scratch_planes[c] =
					s->output_storage + (size_t)c * DRAIN_CHUNK_SAMPLES;

			ret = ff_audio_speed_rearrange_pop(&s->engine, scratch_planes,
											   DRAIN_CHUNK_SAMPLES, &got);
			if (ret < 0) {
				av_frame_free(&out);
				return ret;
			}
			if (got == 0) {
				av_frame_free(&out);
				return 0;
			}
			out->nb_samples = got;
			convert_planar_float_to_frame(scratch_planes, got, out);
		}

		out->sample_rate = outlink->sample_rate;

		if (s->have_start_pts && s->start_pts != AV_NOPTS_VALUE) {
			out->pts = s->start_pts +
				av_rescale_q((int64_t)s->samples_out,
							 (AVRational){ 1, outlink->sample_rate },
							 outlink->time_base);
		}

		s->samples_out += (uint64_t)got;

		ret = ff_filter_frame(outlink, out);
		if (ret < 0)
			return ret;
	}
}

static int speedrearrange_filter_frame(AVFilterLink *inlink, AVFrame *frame)
{
	AVFilterContext *ctx = inlink->dst;
	SpeedRearrangeContext *s = ctx->priv;
	AudioSpeedRearrangeFrame engine_frame;
	int channels = frame->ch_layout.nb_channels;
	int ret;

	if (!s->have_start_pts) {
		s->start_pts = frame->pts != AV_NOPTS_VALUE ?
			av_rescale_q(frame->pts, inlink->time_base,
						 ctx->outputs[0]->time_base) : AV_NOPTS_VALUE;
		s->have_start_pts = 1;
	}

	ret = ensure_float_storage(&s->input_storage,
							  &s->input_storage_floats, channels,
							  frame->nb_samples);
	if (ret < 0) {
		av_frame_free(&frame);
		return ret;
	}

	convert_frame_to_planar_float(frame, s->input_storage,
								  s->input_planes, channels);

	memset(&engine_frame, 0, sizeof(engine_frame));
	engine_frame.sample_rate = inlink->sample_rate;
	engine_frame.channels = channels;
	engine_frame.nb_samples = frame->nb_samples;
	engine_frame.pts = frame->pts != AV_NOPTS_VALUE ? frame->pts
													: AUDIO_SPEED_REARRANGE_NOPTS;
	engine_frame.planes = (const float *const *)s->input_planes;

	ret = ff_audio_speed_rearrange_push(&s->engine, &engine_frame);
	if (ret == AVERROR(EAGAIN)) {
		int drain_ret = drain_output(ctx);

		if (drain_ret < 0) {
			av_frame_free(&frame);
			return drain_ret;
		}
		ret = ff_audio_speed_rearrange_push(&s->engine, &engine_frame);
	}
	if (ret < 0) {
		av_log(ctx, AV_LOG_ERROR,
			   "speedrearrange rejected an input frame: %s\n",
			   ff_audio_speed_rearrange_error_string(&s->engine));
		av_frame_free(&frame);
		return ret;
	}

	av_frame_free(&frame);
	return drain_output(ctx);
}

static int speedrearrange_request_frame(AVFilterLink *outlink)
{
	AVFilterContext *ctx = outlink->src;
	SpeedRearrangeContext *s = ctx->priv;
	int ret = ff_request_frame(ctx->inputs[0]);

	if (ret == AVERROR_EOF) {
		int drain_ret;

		ff_audio_speed_rearrange_flush(&s->engine);
		drain_ret = drain_output(ctx);
		if (drain_ret < 0)
			return drain_ret;
		return AVERROR_EOF;
	}
	return ret;
}

static const AVFilterPad speedrearrange_inputs[] = {
	{
		.name         = "default",
		.type         = AVMEDIA_TYPE_AUDIO,
		.filter_frame = speedrearrange_filter_frame,
		.config_props = speedrearrange_config_props,
	},
};

static const AVFilterPad speedrearrange_outputs[] = {
	{
		.name          = "default",
		.type          = AVMEDIA_TYPE_AUDIO,
		.request_frame = speedrearrange_request_frame,
	},
};

const FFFilter ff_af_speedrearrange = {
	.p.name          = "speedrearrange",
	.p.description  = NULL_IF_CONFIG_SMALL(
		"Rearrange audio samples for continuous variable-speed playback "
		"(0.25x, 0.5x, 0.75x and custom positive speeds)."),
	.p.priv_class   = &speedrearrange_class,
	.p.flags        = AVFILTER_FLAG_SUPPORT_TIMELINE_GENERIC,
	.uninit         = speedrearrange_uninit,
	.priv_size      = sizeof(SpeedRearrangeContext),
	FILTER_QUERY_FUNC2(query_formats),
	FILTER_INPUTS(speedrearrange_inputs),
	FILTER_OUTPUTS(speedrearrange_outputs),
};
