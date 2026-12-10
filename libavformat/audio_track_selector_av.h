#ifndef AVFORMAT_AUDIO_TRACK_SELECTOR_AV_H
#define AVFORMAT_AUDIO_TRACK_SELECTOR_AV_H

#include "libavformat/avformat.h"

#include "audio_track_selector.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Map one FFmpeg audio stream to the bounded selector descriptor.  The
 * returned descriptor borrows metadata strings from st; it is only valid for
 * the duration of the ats_select() call while the AVFormatContext is alive.
 */
int ff_audio_track_selector_fill_stream(const AVStream *stream,
                                       ATSAudioTrack *track);

/*
 * Select an audio stream from an opened AVFormatContext.  Only audio streams
 * are mapped; if more than ATS_MAX_TRACKS audio streams are present, the
 * bounded selector rejects the request observably.  The context is only
 * read; concurrent calls on an immutable, fully opened context are safe with
 * distinct ATSelection outputs.
 */
int ff_audio_track_selector_select_avformat(AVFormatContext *format_context,
                                             const ATSPreferences *preferences,
                                             ATSelection *result);

/*
 * Convenience wrapper that also resolves the selected ATSAudioTrack.index
 * back to the AVStream pointer.  On ATS_OK *selected_stream is non-NULL.
 */
int ff_audio_track_selector_choose_stream(AVFormatContext *format_context,
                                          const ATSPreferences *preferences,
                                          AVStream **selected_stream,
                                          ATSelection *result);

#ifdef __cplusplus
}
#endif

#endif /* AVFORMAT_AUDIO_TRACK_SELECTOR_AV_H */
