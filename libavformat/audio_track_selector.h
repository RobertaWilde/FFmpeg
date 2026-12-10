#ifndef AVFORMAT_AUDIO_TRACK_SELECTOR_H
#define AVFORMAT_AUDIO_TRACK_SELECTOR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bounded, reentrant audio track selection for players and demuxer
 * integrations.
 *
 * The selector is a pure decision function: it only reads the caller-owned
 * track and preference arrays, performs no allocation and keeps no global
 * mutable state.  The same immutable inputs may therefore be used from any
 * number of threads without synchronization.  A player normally fills
 * ATSAudioTrack from AVStream fields and calls ats_select() once after the
 * stream list is ready; the optional FFmpeg adapter in
 * audio_track_selector_av.h performs that mapping.
 */

#define ATS_API_VERSION_MAJOR 1
#define ATS_API_VERSION_MINOR 0

/* Hard limits for the decision state.  They are enforced before any scan and
 * keep both stack usage and worst-case work bounded independently of a
 * malicious or malformed container. */
#define ATS_MAX_TRACKS                512u
#define ATS_MAX_LANGUAGE_PREFERENCES  16u
#define ATS_MAX_LANGUAGE_TAG_LENGTH   32u
#define ATS_MAX_DIAGNOSTIC_LENGTH     160u

/* Disposition bits use the same numeric values as AV_DISPOSITION_* so the
 * FFmpeg adapter can pass st->disposition directly.  Unknown bits are ignored. */
#define ATS_DISPOSITION_DEFAULT           (1u << 0)
#define ATS_DISPOSITION_DUB               (1u << 1)
#define ATS_DISPOSITION_ORIGINAL          (1u << 2)
#define ATS_DISPOSITION_COMMENT           (1u << 3)
#define ATS_DISPOSITION_LYRICS            (1u << 4)
#define ATS_DISPOSITION_KARAOKE            (1u << 5)
#define ATS_DISPOSITION_FORCED            (1u << 6)
#define ATS_DISPOSITION_HEARING_IMPAIRED  (1u << 7)
#define ATS_DISPOSITION_VISUAL_IMPAIRED    (1u << 8)

typedef enum ATSStatus {
    ATS_OK                          = 0,
    ATS_ERROR_NULL_ARGUMENT         = -1,
    ATS_ERROR_INVALID_ARGUMENT      = -2,
    ATS_ERROR_TOO_MANY_TRACKS       = -3,
    ATS_ERROR_TOO_MANY_LANGUAGES    = -4,
    ATS_ERROR_NO_AUDIO_TRACK        = -5,
    ATS_ERROR_INVALID_INDEX         = -6,
    ATS_ERROR_INVALID_TRACK         = -7,
    ATS_ERROR_INVALID_PREFERENCES   = -8
} ATSStatus;

typedef enum ATSCommentaryPolicy {
    /* Prefer programme tracks.  Commentary is used only as a last-resort
     * fallback when no usable non-commentary track exists. */
    ATS_COMMENTARY_AUTO = 0,
    /* Commentary is eligible, but an otherwise equal programme track wins. */
    ATS_COMMENTARY_ALLOW = 1,
    /* The user explicitly asked for commentary and it may outrank programme. */
    ATS_COMMENTARY_PREFER = 2,
    /* Commentary tracks are never automatic candidates.  An explicit track
     * ordinal still represents a direct user choice. */
    ATS_COMMENTARY_EXCLUDE = 3
} ATSCommentaryPolicy;

typedef enum ATSIndexMode {
    /* ATSPreferences.preferred_index is a zero-based position in the
     * ATSAudioTrack array passed to ats_select(). */
    ATS_INDEX_ORDINAL = 0,
    /* ATSPreferences.preferred_index matches ATSAudioTrack.index, usually
     * AVStream.index.  A missing id is treated as a missing track and the
     * selector falls back observably instead of dereferencing anything. */
    ATS_INDEX_TRACK_ID = 1
} ATSIndexMode;

typedef enum ATSDecisionReason {
    ATS_REASON_NONE = 0,
    ATS_REASON_EXPLICIT_INDEX,
    ATS_REASON_REQUESTED_TRACK_MISSING,
    ATS_REASON_PREFERRED_LANGUAGE,
    ATS_REASON_LANGUAGE_FALLBACK_MAIN,
    ATS_REASON_DEFAULT_DISPOSITION,
    ATS_REASON_FIRST_VALID_MAIN,
    ATS_REASON_COMMENTARY_PREFERRED,
    ATS_REASON_COMMENTARY_FALLBACK,
    ATS_REASON_DUPLICATE_DETERMINISTIC
} ATSDecisionReason;

typedef enum ATSResultFlag {
    ATS_RESULT_SELECTED            = 1u << 0,
    ATS_RESULT_FALLBACK            = 1u << 1,
    ATS_RESULT_LANGUAGE_MATCH       = 1u << 2,
    ATS_RESULT_COMMENTARY          = 1u << 3,
    ATS_RESULT_DUPLICATE_PRESENT   = 1u << 4,
    ATS_RESULT_REQUESTED_ID_MISSING = 1u << 5,
    ATS_RESULT_INVALID_LANGUAGE    = 1u << 6,
    ATS_RESULT_INVALID_PREFERENCE  = 1u << 7
} ATSResultFlag;

typedef struct ATSAudioTrack {
    /* Stable player/container track identifier, normally AVStream.index.
     * Negative values mean that no stable id is available. */
    int32_t index;

    /* NUL-terminated language tag, e.g. "eng", "zh-CN" or "zh_Hans".
     * NULL and "" mean unknown.  The selector validates and normalizes it
     * without trusting the tag as an index or pointer. */
    const char *language;

    /* Optional human-readable title/name for diagnostics; may be NULL. */
    const char *title;

    /* ATS_DISPOSITION_* bitmask. */
    uint32_t disposition;

    /* Audio usability fields.  Tracks with non-positive channel count or
     * sample rate are skipped by automatic selection. */
    int32_t channels;
    int32_t sample_rate;

    /* Optional nominal bit rate in bits/s; zero means unknown. */
    int64_t bit_rate;
} ATSAudioTrack;

typedef struct ATSPreferences {
    /* Set to sizeof(ATSPreferences) by ATS_PREFERENCES_INIT.  Zero is also
     * accepted for callers using zero-initialized configuration. */
    int32_t struct_size;

    /* Ordered preferred language tags, highest priority first.  The array
     * and strings are owned by the caller and remain valid during the call. */
    const char *const *languages;
    uint32_t nb_languages;

    /* -1 means no explicit index.  Any other value is interpreted according
     * to index_mode. */
    int32_t preferred_index;
    uint32_t index_mode;
    uint32_t commentary_policy;

    /* Reserved for future policy flags; initialize to zero. */
    uint32_t reserved;
} ATSPreferences;

#define ATS_PREFERENCES_INIT { \
    (int32_t)sizeof(ATSPreferences), NULL, 0u, -1, \
    (uint32_t)ATS_INDEX_ORDINAL, (uint32_t)ATS_COMMENTARY_AUTO, 0u \
}

typedef struct ATSelection {
    /* ATS_OK or a negative ATSStatus error code. */
    int32_t status;

    /* Selected position in the input array, or -1 when no track was selected. */
    int32_t selected_ordinal;

    /* Selected ATSAudioTrack.index, or -1. */
    int32_t selected_track_index;

    /* ATSDecisionReason value. */
    uint32_t reason;
    uint32_t result_flags;

    uint32_t considered_tracks;
    uint32_t eligible_tracks;
    uint32_t invalid_tracks;
    uint32_t invalid_language_tags;
    uint32_t duplicate_tracks;
    uint32_t invalid_preferences;

    /* Zero-based position in preferences of the matched language, or -1. */
    int32_t matched_language_rank;

    /* Normalized language of the selected track when available. */
    char selected_language[ATS_MAX_LANGUAGE_TAG_LENGTH + 1u];

    /* Human-readable, NUL-terminated diagnostic suitable for logs/UI. */
    char diagnostic[ATS_MAX_DIAGNOSTIC_LENGTH + 1u];
} ATSelection;

/* Return a static string for an ATSStatus code. */
const char *ats_status_string(int status);

/* Return a static string for an ATSDecisionReason value. */
const char *ats_reason_string(unsigned reason);

/*
 * Select one audio track.
 *
 * On ATS_OK, result->selected_ordinal is valid and all diagnostics describe
 * why it was chosen.  On a rejected request the function returns a negative
 * code and fills result->status/diagnostic when result is non-NULL; no out
 * of bounds access or allocation is performed.
 *
 * The function is reentrant and thread-safe for concurrent calls with
 * distinct ATSelection outputs and immutable shared inputs.
 */
int ats_select(const ATSAudioTrack *tracks, uint32_t nb_tracks,
               const ATSPreferences *preferences, ATSelection *result);

#ifdef __cplusplus
}
#endif

#endif /* AVFORMAT_AUDIO_TRACK_SELECTOR_H */
