#include "audio_track_selector_av.h"

#include <stdio.h>
#include <string.h>

#include "libavutil/dict.h"

int ff_audio_track_selector_fill_stream(const AVStream *stream,
                                       ATSAudioTrack *track)
{
    const AVDictionaryEntry *language_entry;
    const AVDictionaryEntry *title_entry;

    if (!stream || !track)
        return ATS_ERROR_NULL_ARGUMENT;

    memset(track, 0, sizeof(*track));
    track->index = stream->index;
    track->disposition = (uint32_t)stream->disposition;
    track->channels = stream->codecpar->ch_layout.nb_channels;
    track->sample_rate = stream->codecpar->sample_rate;
    track->bit_rate = stream->codecpar->bit_rate;

    language_entry = av_dict_get(stream->metadata, "language", NULL, 0);
    if (language_entry)
        track->language = language_entry->value;

    title_entry = av_dict_get(stream->metadata, "title", NULL, 0);
    if (title_entry)
        track->title = title_entry->value;

    return ATS_OK;
}

int ff_audio_track_selector_select_avformat(AVFormatContext *format_context,
                                             const ATSPreferences *preferences,
                                             ATSelection *result)
{
    ATSAudioTrack tracks[ATS_MAX_TRACKS];
    uint32_t audio_count = 0;
    unsigned int i;

    if (!format_context || !result)
        return ATS_ERROR_NULL_ARGUMENT;

    memset(result, 0, sizeof(*result));
    result->selected_ordinal = -1;
    result->selected_track_index = -1;
    result->matched_language_rank = -1;

    for (i = 0; i < format_context->nb_streams; i++) {
        if (format_context->streams[i]->codecpar->codec_type ==
            AVMEDIA_TYPE_AUDIO)
            audio_count++;
    }

    if (audio_count > ATS_MAX_TRACKS)
        return ats_select(NULL, audio_count, preferences, result);

    memset(tracks, 0, sizeof(tracks));
    audio_count = 0;
    for (i = 0; i < format_context->nb_streams; i++) {
        AVStream *stream = format_context->streams[i];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        if (ff_audio_track_selector_fill_stream(stream, &tracks[audio_count]) !=
            ATS_OK)
            return ATS_ERROR_NULL_ARGUMENT;
        audio_count++;
    }

    return ats_select(tracks, audio_count, preferences, result);
}

int ff_audio_track_selector_choose_stream(AVFormatContext *format_context,
                                          const ATSPreferences *preferences,
                                          AVStream **selected_stream,
                                          ATSelection *result)
{
    int status;
    int32_t selected_index;
    unsigned int i;

    if (!selected_stream)
        return ATS_ERROR_NULL_ARGUMENT;
    *selected_stream = NULL;

    status = ff_audio_track_selector_select_avformat(format_context,
                                                      preferences, result);
    if (status != ATS_OK)
        return status;

    selected_index = result->selected_track_index;
    for (i = 0; i < format_context->nb_streams; i++) {
        if (format_context->streams[i]->index == selected_index) {
            *selected_stream = format_context->streams[i];
            return ATS_OK;
        }
    }

    if (result) {
        result->status = ATS_ERROR_INVALID_TRACK;
        snprintf(result->diagnostic, sizeof(result->diagnostic),
                 "selector returned stream index %d not present in AVFormatContext",
                 selected_index);
        result->diagnostic[sizeof(result->diagnostic) - 1] = '\0';
    }
    return ATS_ERROR_INVALID_TRACK;
}
