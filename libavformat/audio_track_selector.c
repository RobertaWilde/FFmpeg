#include "audio_track_selector.h"

#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ATS_ID_TABLE_SIZE 1024u
#define ATS_LANG_RANK_NONE (-1)

typedef struct ATSLangKey {
    uint32_t packed;
    uint8_t length;
    uint8_t valid;
    uint8_t neutral;
} ATSLangKey;

typedef struct ATSCandidate {
    int32_t ordinal;
    int32_t language_rank;
    uint32_t role_class;
    uint32_t disposition_rank;
    int64_t bit_rate;
    int32_t sample_rate;
    int32_t channels;
    int is_commentary;
} ATSCandidate;

static int ats_ascii_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int ats_is_alpha_ascii(int c)
{
    c = ats_ascii_lower(c);
    return c >= 'a' && c <= 'z';
}

#define ATS_LETTER_VALUE(letter) \
    ((uint32_t)(letter) - (uint32_t)'a' + 1u)
#define ATS_PACK2(first, second) \
    ((ATS_LETTER_VALUE(first) << 5) | ATS_LETTER_VALUE(second))
#define ATS_PACK3(first, second, third) \
    ((((ATS_LETTER_VALUE(first) << 5) | ATS_LETTER_VALUE(second)) << 5) | \
     ATS_LETTER_VALUE(third))

static size_t ats_bounded_length(const char *text, size_t limit)
{
    size_t length = 0;
    while (length < limit && text[length] != '\0')
        length++;
    return length;
}

static void ats_copy_tag(char *destination, size_t destination_size,
                         const char *source)
{
    size_t length = 0;

    if (destination_size == 0)
        return;
    destination[0] = '\0';
    if (!source)
        return;
    while (length + 1 < destination_size &&
           length < ATS_MAX_LANGUAGE_TAG_LENGTH && source[length] != '\0') {
        destination[length] = source[length];
        length++;
    }
    destination[length] = '\0';
}

static void ats_set_diagnostic(ATSelection *result, const char *format, ...)
{
    va_list arguments;

    if (!result)
        return;
    va_start(arguments, format);
    vsnprintf(result->diagnostic, sizeof(result->diagnostic), format, arguments);
    va_end(arguments);
    result->diagnostic[sizeof(result->diagnostic) - 1] = '\0';
}

static uint32_t ats_pack_letters(const char *token, size_t length)
{
    uint32_t key = 0;
    size_t i;

    for (i = 0; i < length; i++)
        key = (key << 5) | (uint32_t)(ats_ascii_lower((unsigned char)token[i]) - 'a' + 1);
    return key;
}

static uint32_t ats_pack_three(char first, char second, char third)
{
    uint32_t key = (uint32_t)(ats_ascii_lower((unsigned char)first) - 'a' + 1);
    key = (key << 5) | (uint32_t)(ats_ascii_lower((unsigned char)second) - 'a' + 1);
    key = (key << 5) | (uint32_t)(ats_ascii_lower((unsigned char)third) - 'a' + 1);
    return key | (3u << 24);
}

static uint32_t ats_language_key_for_primary(const char *primary, size_t length)
{
    uint32_t raw = ats_pack_letters(primary, length);

    if (length == 2) {
        switch (raw) {
        case ATS_PACK2('z', 'h'): return ats_pack_three('z', 'h', 'o');
        case ATS_PACK2('e', 'n'): return ats_pack_three('e', 'n', 'g');
        case ATS_PACK2('j', 'a'): return ats_pack_three('j', 'p', 'n');
        case ATS_PACK2('k', 'o'): return ats_pack_three('k', 'o', 'r');
        case ATS_PACK2('f', 'r'): return ats_pack_three('f', 'r', 'a');
        case ATS_PACK2('d', 'e'): return ats_pack_three('d', 'e', 'u');
        case ATS_PACK2('e', 's'): return ats_pack_three('s', 'p', 'a');
        case ATS_PACK2('r', 'u'): return ats_pack_three('r', 'u', 's');
        case ATS_PACK2('i', 't'): return ats_pack_three('i', 't', 'a');
        case ATS_PACK2('p', 't'): return ats_pack_three('p', 'o', 'r');
        case ATS_PACK2('a', 'r'): return ats_pack_three('a', 'r', 'a');
        case ATS_PACK2('h', 'i'): return ats_pack_three('h', 'i', 'n');
        case ATS_PACK2('t', 'h'): return ats_pack_three('t', 'h', 'a');
        case ATS_PACK2('v', 'i'): return ats_pack_three('v', 'i', 'e');
        case ATS_PACK2('i', 'd'): return ats_pack_three('i', 'n', 'd');
        case ATS_PACK2('n', 'l'): return ats_pack_three('n', 'l', 'd');
        case ATS_PACK2('s', 'v'): return ats_pack_three('s', 'w', 'e');
        case ATS_PACK2('p', 'l'): return ats_pack_three('p', 'o', 'l');
        case ATS_PACK2('t', 'r'): return ats_pack_three('t', 'u', 'r');
        case ATS_PACK2('u', 'k'): return ats_pack_three('u', 'k', 'r');
        case ATS_PACK2('c', 's'): return ats_pack_three('c', 'e', 's');
        case ATS_PACK2('d', 'a'): return ats_pack_three('d', 'a', 'n');
        case ATS_PACK2('f', 'i'): return ats_pack_three('f', 'i', 'n');
        case ATS_PACK2('n', 'o'): return ats_pack_three('n', 'o', 'r');
        case ATS_PACK2('r', 'o'): return ats_pack_three('r', 'o', 'n');
        case ATS_PACK2('e', 'l'): return ats_pack_three('e', 'l', 'l');
        case ATS_PACK2('h', 'e'): return ats_pack_three('h', 'e', 'b');
        case ATS_PACK2('m', 's'): return ats_pack_three('m', 's', 'a');
        case ATS_PACK2('c', 'a'): return ats_pack_three('c', 'a', 't');
        case ATS_PACK2('h', 'r'): return ats_pack_three('h', 'r', 'v');
        case ATS_PACK2('h', 'u'): return ats_pack_three('h', 'u', 'n');
        case ATS_PACK2('s', 'k'): return ats_pack_three('s', 'l', 'k');
        case ATS_PACK2('s', 'l'): return ats_pack_three('s', 'l', 'v');
        case ATS_PACK2('b', 'g'): return ats_pack_three('b', 'u', 'l');
        case ATS_PACK2('s', 'r'): return ats_pack_three('s', 'r', 'p');
        default: return raw | (2u << 24);
        }
    }
    if (length == 3) {
        switch (raw) {
        case ATS_PACK3('c', 'h', 'i'): return ats_pack_three('z', 'h', 'o');
        case ATS_PACK3('c', 'm', 'n'): return ats_pack_three('z', 'h', 'o');
        case ATS_PACK3('f', 'r', 'e'): return ats_pack_three('f', 'r', 'a');
        case ATS_PACK3('g', 'e', 'r'): return ats_pack_three('d', 'e', 'u');
        case ATS_PACK3('d', 'u', 't'): return ats_pack_three('n', 'l', 'd');
        case ATS_PACK3('c', 'z', 'e'): return ats_pack_three('c', 'e', 's');
        case ATS_PACK3('r', 'u', 'm'): return ats_pack_three('r', 'o', 'n');
        case ATS_PACK3('g', 'r', 'e'): return ats_pack_three('e', 'l', 'l');
        case ATS_PACK3('m', 'a', 'y'): return ats_pack_three('m', 's', 'a');
        case ATS_PACK3('s', 'l', 'o'): return ats_pack_three('s', 'l', 'k');
        default: return raw | (3u << 24);
        }
    }

    {
        uint32_t hash = 2166136261u;
        size_t i;
        for (i = 0; i < length; i++) {
            hash ^= (uint32_t)ats_ascii_lower((unsigned char)primary[i]);
            hash *= 16777619u;
        }
        return hash | 0x80000000u;
    }
}

static void ats_parse_language(const char *tag, ATSLangKey *key)
{
    size_t total_length;
    size_t primary_length = 0;
    size_t i;

    memset(key, 0, sizeof(*key));
    key->valid = 1;

    if (!tag || tag[0] == '\0') {
        key->neutral = 1;
        return;
    }

    total_length = ats_bounded_length(tag, ATS_MAX_LANGUAGE_TAG_LENGTH + 1u);
    if (total_length > ATS_MAX_LANGUAGE_TAG_LENGTH) {
        key->valid = 0;
        return;
    }

    while (primary_length < total_length) {
        char current = tag[primary_length];
        if (current == '-' || current == '_')
            break;
        if (!ats_is_alpha_ascii((unsigned char)current)) {
            key->valid = 0;
            return;
        }
        primary_length++;
    }

    if (primary_length < 2 || primary_length > 8) {
        key->valid = 0;
        return;
    }

    for (i = primary_length; i < total_length; i++) {
        char current = tag[i];
        if (!((current >= 'A' && current <= 'Z') ||
              (current >= 'a' && current <= 'z') ||
              (current >= '0' && current <= '9') ||
              current == '-' || current == '_')) {
            key->valid = 0;
            return;
        }
    }

    {
        char primary[16];
        for (i = 0; i < primary_length; i++)
            primary[i] = (char)ats_ascii_lower((unsigned char)tag[i]);
        primary[primary_length] = '\0';

        if (strcmp(primary, "und") == 0 || strcmp(primary, "undefined") == 0 ||
            strcmp(primary, "unknown") == 0 || strcmp(primary, "none") == 0) {
            key->neutral = 1;
            return;
        }
    }

    key->packed = ats_language_key_for_primary(tag, primary_length);
    key->length = (uint8_t)primary_length;
}

static int ats_language_rank(const ATSLangKey *track_language,
                             const ATSLangKey *preferences,
                             uint32_t nb_preferences)
{
    uint32_t i;

    for (i = 0; i < nb_preferences; i++) {
        if (!preferences[i].valid)
            continue;
        if (preferences[i].neutral) {
            if (track_language->valid && track_language->neutral)
                return (int)i;
        } else if (track_language->valid && !track_language->neutral &&
                   track_language->packed == preferences[i].packed) {
            return (int)i;
        }
    }
    return ATS_LANG_RANK_NONE;
}

static uint32_t ats_identifier_hash(int32_t identifier)
{
    uint32_t value = (uint32_t)identifier;
    value ^= value >> 16;
    value *= 0x7feb352dU;
    value ^= value >> 15;
    value *= 0x846ca68bU;
    value ^= value >> 16;
    return value;
}

static uint32_t ats_count_duplicate_identifiers(const ATSAudioTrack *tracks,
                                               uint32_t nb_tracks,
                                               int32_t *identifier_slots,
                                               uint8_t *identifier_used)
{
    uint32_t duplicates = 0;
    uint32_t i;

    memset(identifier_used, 0, ATS_ID_TABLE_SIZE);

    for (i = 0; i < nb_tracks; i++) {
        uint32_t slot;

        if (tracks[i].index < 0)
            continue;
        slot = ats_identifier_hash(tracks[i].index) &
               (ATS_ID_TABLE_SIZE - 1u);
        while (identifier_used[slot] && identifier_slots[slot] != tracks[i].index)
            slot = (slot + 1u) & (ATS_ID_TABLE_SIZE - 1u);
        if (identifier_used[slot]) {
            duplicates++;
        } else {
            identifier_used[slot] = 1;
            identifier_slots[slot] = tracks[i].index;
        }
    }
    return duplicates;
}

static int ats_track_usable(const ATSAudioTrack *track)
{
    return track && track->channels > 0 && track->sample_rate > 0;
}

static uint32_t ats_disposition_rank(uint32_t disposition)
{
    uint32_t rank;

    if (disposition & ATS_DISPOSITION_DEFAULT)
        rank = 0;
    else if (disposition & ATS_DISPOSITION_ORIGINAL)
        rank = 1;
    else
        rank = 2;
    if (disposition & (ATS_DISPOSITION_HEARING_IMPAIRED |
                       ATS_DISPOSITION_VISUAL_IMPAIRED))
        rank++;
    return rank;
}

static uint32_t ats_role_class(const ATSAudioTrack *track, int language_rank,
                               uint32_t policy)
{
    int commentary = (track->disposition & ATS_DISPOSITION_COMMENT) != 0;
    int matched = language_rank != ATS_LANG_RANK_NONE;

    switch (policy) {
    case ATS_COMMENTARY_ALLOW:
        if (!commentary)
            return matched ? 0u : 2u;
        return matched ? 1u : 3u;
    case ATS_COMMENTARY_PREFER:
        if (commentary)
            return matched ? 0u : 2u;
        return matched ? 1u : 3u;
    case ATS_COMMENTARY_AUTO:
    default:
        if (!commentary)
            return matched ? 0u : 2u;
        return matched ? 3u : 4u;
    }
}

static int ats_candidate_better(const ATSCandidate *candidate,
                                const ATSCandidate *best)
{
    if (candidate->role_class != best->role_class)
        return candidate->role_class < best->role_class;
    if (candidate->disposition_rank != best->disposition_rank)
        return candidate->disposition_rank < best->disposition_rank;
    if (candidate->bit_rate != best->bit_rate)
        return candidate->bit_rate > best->bit_rate;
    if (candidate->sample_rate != best->sample_rate)
        return candidate->sample_rate > best->sample_rate;
    if (candidate->channels != best->channels)
        return candidate->channels > best->channels;
    return candidate->ordinal < best->ordinal;
}

static void ats_fill_selected(ATSelection *result, const ATSAudioTrack *track,
                               uint32_t ordinal, unsigned reason,
                               int language_rank, uint32_t flags)
{
    result->status = ATS_OK;
    result->selected_ordinal = (int32_t)ordinal;
    result->selected_track_index = track->index;
    result->reason = (uint32_t)reason;
    result->result_flags |= ATS_RESULT_SELECTED | flags;
    result->matched_language_rank = language_rank;
    ats_copy_tag(result->selected_language, sizeof(result->selected_language),
                 track->language);
}

const char *ats_status_string(int status)
{
    switch (status) {
    case ATS_OK:                       return "OK";
    case ATS_ERROR_NULL_ARGUMENT:      return "null argument";
    case ATS_ERROR_INVALID_ARGUMENT:   return "invalid argument";
    case ATS_ERROR_TOO_MANY_TRACKS:   return "too many tracks";
    case ATS_ERROR_TOO_MANY_LANGUAGES: return "too many language preferences";
    case ATS_ERROR_NO_AUDIO_TRACK:    return "no usable audio track";
    case ATS_ERROR_INVALID_INDEX:      return "invalid track index";
    case ATS_ERROR_INVALID_TRACK:     return "selected track is not usable";
    case ATS_ERROR_INVALID_PREFERENCES: return "invalid preferences";
    default:                           return "unknown status";
    }
}

const char *ats_reason_string(unsigned reason)
{
    switch (reason) {
    case ATS_REASON_NONE:                       return "none";
    case ATS_REASON_EXPLICIT_INDEX:              return "explicit-index";
    case ATS_REASON_REQUESTED_TRACK_MISSING:    return "requested-track-missing";
    case ATS_REASON_PREFERRED_LANGUAGE:         return "preferred-language";
    case ATS_REASON_LANGUAGE_FALLBACK_MAIN:     return "language-fallback-main";
    case ATS_REASON_DEFAULT_DISPOSITION:       return "default-disposition";
    case ATS_REASON_FIRST_VALID_MAIN:            return "first-valid-main";
    case ATS_REASON_COMMENTARY_PREFERRED:       return "commentary-preferred";
    case ATS_REASON_COMMENTARY_FALLBACK:        return "commentary-fallback";
    case ATS_REASON_DUPLICATE_DETERMINISTIC:   return "duplicate-deterministic";
    default:                                    return "unknown-reason";
    }
}

int ats_select(const ATSAudioTrack *tracks, uint32_t nb_tracks,
               const ATSPreferences *preferences, ATSelection *result)
{
    ATSPreferences default_preferences;
    ATSLangKey preference_languages[ATS_MAX_LANGUAGE_PREFERENCES];
    ATSLangKey track_languages[ATS_MAX_TRACKS];
    int32_t identifier_slots[ATS_ID_TABLE_SIZE];
    uint8_t identifier_used[ATS_ID_TABLE_SIZE];
    ATSCandidate best;
    uint32_t i;
    uint32_t valid_preference_count = 0;
    int has_valid_preferences = 0;
    int requested_id_missing = 0;
    int have_best = 0;
    int status;

    if (!result)
        return ATS_ERROR_NULL_ARGUMENT;

    memset(result, 0, sizeof(*result));
    result->status = ATS_ERROR_INVALID_ARGUMENT;
    result->selected_ordinal = -1;
    result->selected_track_index = -1;
    result->matched_language_rank = -1;

    if (nb_tracks != 0 && !tracks) {
        status = ATS_ERROR_NULL_ARGUMENT;
        result->status = status;
        ats_set_diagnostic(result, "track array is NULL while nb_tracks=%u", nb_tracks);
        return status;
    }
    if (nb_tracks > ATS_MAX_TRACKS) {
        status = ATS_ERROR_TOO_MANY_TRACKS;
        result->status = status;
        result->considered_tracks = nb_tracks;
        ats_set_diagnostic(result,
                           "nb_tracks=%u exceeds hard cap %u; request rejected",
                           nb_tracks, (unsigned)ATS_MAX_TRACKS);
        return status;
    }

    if (!preferences) {
        memset(&default_preferences, 0, sizeof(default_preferences));
        default_preferences.struct_size = (int32_t)sizeof(default_preferences);
        default_preferences.preferred_index = -1;
        default_preferences.index_mode = (uint32_t)ATS_INDEX_ORDINAL;
        default_preferences.commentary_policy = (uint32_t)ATS_COMMENTARY_AUTO;
        preferences = &default_preferences;
    } else if (preferences->struct_size != 0 &&
               preferences->struct_size < (int32_t)sizeof(ATSPreferences)) {
        status = ATS_ERROR_INVALID_ARGUMENT;
        result->status = status;
        ats_set_diagnostic(result, "ATSPreferences.struct_size is too small");
        return status;
    }

    if (preferences->nb_languages > ATS_MAX_LANGUAGE_PREFERENCES) {
        status = ATS_ERROR_TOO_MANY_LANGUAGES;
        result->status = status;
        ats_set_diagnostic(result,
                           "nb_languages=%u exceeds hard cap %u",
                           preferences->nb_languages,
                           (unsigned)ATS_MAX_LANGUAGE_PREFERENCES);
        return status;
    }
    if (preferences->nb_languages != 0 && !preferences->languages) {
        status = ATS_ERROR_NULL_ARGUMENT;
        result->status = status;
        ats_set_diagnostic(result, "language preference array is NULL");
        return status;
    }
    if (preferences->index_mode > (uint32_t)ATS_INDEX_TRACK_ID ||
        preferences->commentary_policy > (uint32_t)ATS_COMMENTARY_EXCLUDE) {
        status = ATS_ERROR_INVALID_ARGUMENT;
        result->status = status;
        ats_set_diagnostic(result, "invalid index mode or commentary policy");
        return status;
    }

    result->considered_tracks = nb_tracks;

    for (i = 0; i < preferences->nb_languages; i++) {
        if (!preferences->languages[i]) {
            result->invalid_preferences++;
            result->result_flags |= ATS_RESULT_INVALID_PREFERENCE;
            continue;
        }
        ats_parse_language(preferences->languages[i], &preference_languages[i]);
        if (!preference_languages[i].valid) {
            result->invalid_preferences++;
            result->result_flags |= ATS_RESULT_INVALID_PREFERENCE;
        } else {
            valid_preference_count++;
            has_valid_preferences = 1;
        }
    }

    for (i = 0; i < nb_tracks; i++) {
        ats_parse_language(tracks[i].language, &track_languages[i]);
        if (!track_languages[i].valid) {
            result->invalid_language_tags++;
            result->result_flags |= ATS_RESULT_INVALID_LANGUAGE;
        }
        if (!ats_track_usable(&tracks[i]))
            result->invalid_tracks++;
    }

    result->duplicate_tracks =
        ats_count_duplicate_identifiers(tracks, nb_tracks,
                                       identifier_slots, identifier_used);
    if (result->duplicate_tracks != 0)
        result->result_flags |= ATS_RESULT_DUPLICATE_PRESENT;

    if (preferences->index_mode == (uint32_t)ATS_INDEX_ORDINAL &&
        preferences->preferred_index != -1) {
        int32_t requested = preferences->preferred_index;

        if (requested < 0 || (uint32_t)requested >= nb_tracks) {
            status = ATS_ERROR_INVALID_INDEX;
            result->status = status;
            ats_set_diagnostic(result,
                               "ordinal index %d is outside [0,%u); rejected",
                               requested, nb_tracks ? nb_tracks - 1u : 0u);
            return status;
        }
        if (!ats_track_usable(&tracks[requested])) {
            status = ATS_ERROR_INVALID_TRACK;
            result->status = status;
            ats_set_diagnostic(result,
                               "explicit ordinal %d has invalid audio parameters",
                               requested);
            return status;
        }
        ats_fill_selected(result, &tracks[requested], (uint32_t)requested,
                          ATS_REASON_EXPLICIT_INDEX, -1, 0);
        return ATS_OK;
    }

    if (preferences->index_mode == (uint32_t)ATS_INDEX_TRACK_ID &&
        preferences->preferred_index != -1) {
        int32_t requested_id = preferences->preferred_index;
        int32_t requested_ordinal = -1;

        for (i = 0; i < nb_tracks; i++) {
            if (tracks[i].index == requested_id) {
                requested_ordinal = (int32_t)i;
                break;
            }
        }
        if (requested_ordinal >= 0) {
            if (!ats_track_usable(&tracks[requested_ordinal])) {
                status = ATS_ERROR_INVALID_TRACK;
                result->status = status;
                ats_set_diagnostic(result,
                                   "requested track id %d is not usable",
                                   requested_id);
                return status;
            }
            ats_fill_selected(result, &tracks[requested_ordinal],
                              (uint32_t)requested_ordinal,
                              ATS_REASON_EXPLICIT_INDEX, -1, 0);
            return ATS_OK;
        }
        requested_id_missing = 1;
        result->result_flags |= ATS_RESULT_REQUESTED_ID_MISSING;
        ats_set_diagnostic(result,
                           "requested track id %d is absent; using bounded fallback",
                           requested_id);
    }

    for (i = 0; i < nb_tracks; i++) {
        ATSCandidate candidate;
        int language_rank;

        if (!ats_track_usable(&tracks[i]))
            continue;
        if ((tracks[i].disposition & ATS_DISPOSITION_COMMENT) &&
            preferences->commentary_policy == (uint32_t)ATS_COMMENTARY_EXCLUDE)
            continue;

        result->eligible_tracks++;
        language_rank = ats_language_rank(&track_languages[i],
                                           preference_languages,
                                           preferences->nb_languages);
        candidate.ordinal = (int32_t)i;
        candidate.language_rank = language_rank;
        candidate.role_class = ats_role_class(&tracks[i], language_rank,
                                               preferences->commentary_policy);
        candidate.disposition_rank = ats_disposition_rank(tracks[i].disposition);
        candidate.bit_rate = tracks[i].bit_rate;
        candidate.sample_rate = tracks[i].sample_rate;
        candidate.channels = tracks[i].channels;
        candidate.is_commentary =
            (tracks[i].disposition & ATS_DISPOSITION_COMMENT) != 0;

        if (!have_best || ats_candidate_better(&candidate, &best)) {
            best = candidate;
            have_best = 1;
        }
    }

    if (!have_best) {
        status = ATS_ERROR_NO_AUDIO_TRACK;
        result->status = status;
        ats_set_diagnostic(result,
                           "no eligible audio track among %u considered "
                           "(invalid=%u, policy=%u)",
                           nb_tracks, result->invalid_tracks,
                           preferences->commentary_policy);
        return status;
    }

    {
        const ATSAudioTrack *selected = &tracks[best.ordinal];
        unsigned reason;
        uint32_t flags = 0;

        if (requested_id_missing) {
            reason = ATS_REASON_REQUESTED_TRACK_MISSING;
            flags |= ATS_RESULT_FALLBACK;
        } else if (best.language_rank != ATS_LANG_RANK_NONE) {
            if (best.is_commentary &&
                preferences->commentary_policy == (uint32_t)ATS_COMMENTARY_PREFER)
                reason = ATS_REASON_COMMENTARY_PREFERRED;
            else
                reason = ATS_REASON_PREFERRED_LANGUAGE;
            flags |= ATS_RESULT_LANGUAGE_MATCH;
        } else if (best.is_commentary) {
            reason = ATS_REASON_COMMENTARY_FALLBACK;
            flags |= ATS_RESULT_FALLBACK;
        } else if (has_valid_preferences) {
            reason = ATS_REASON_LANGUAGE_FALLBACK_MAIN;
            flags |= ATS_RESULT_FALLBACK;
        } else if (ats_disposition_rank(selected->disposition) == 0) {
            reason = ATS_REASON_DEFAULT_DISPOSITION;
        } else {
            reason = ATS_REASON_FIRST_VALID_MAIN;
        }

        if (best.is_commentary)
            flags |= ATS_RESULT_COMMENTARY;

        ats_fill_selected(result, selected, (uint32_t)best.ordinal, reason,
                          best.language_rank, flags);
        if (requested_id_missing)
            result->result_flags |= ATS_RESULT_REQUESTED_ID_MISSING |
                                    ATS_RESULT_FALLBACK;
    }

    return ATS_OK;
}
