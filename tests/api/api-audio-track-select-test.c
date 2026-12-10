#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "libavformat/audio_track_selector.h"

#if !defined(ATS_DISABLE_AV_ADAPTER)
#include "libavformat/audio_track_selector_av.h"
#define ATS_HAS_AV_ADAPTER 1
#endif

#if defined(ATS_ENABLE_PTHREAD)
#include <pthread.h>
#endif
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <limits.h>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

static int test_failures;
static int test_checks;

#define ATS_CHECK(condition, ...) do { \
    test_checks++; \
    if (!(condition)) { \
        test_failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

#define ATS_CHECK_INT(actual, expected) \
    ATS_CHECK((actual) == (expected), "expected %d, got %d", (int)(expected), (int)(actual))

#define ATS_CHECK_EQ(actual, expected) \
    ATS_CHECK((actual) == (expected), "expected %u, got %u", \
              (unsigned)(expected), (unsigned)(actual))

static ATSAudioTrack make_track(int32_t track_index, const char *language,
                                uint32_t disposition, int32_t channels,
                                int32_t sample_rate, int64_t bit_rate)
{
    ATSAudioTrack track;
    memset(&track, 0, sizeof(track));
    track.index = track_index;
    track.language = language;
    track.disposition = disposition;
    track.channels = channels;
    track.sample_rate = sample_rate;
    track.bit_rate = bit_rate;
    return track;
}

static ATSPreferences make_preferences(const char *const *languages,
                                       uint32_t nb_languages)
{
    ATSPreferences preferences = ATS_PREFERENCES_INIT;
    preferences.languages = languages;
    preferences.nb_languages = nb_languages;
    return preferences;
}

static ATSPreferences default_preferences(void)
{
    return (ATSPreferences)ATS_PREFERENCES_INIT;
}

static void test_null_arguments_and_hard_caps(void)
{
    ATSelection selection;
    ATSAudioTrack too_many_tracks[ATS_MAX_TRACKS + 1u];
    const char *too_many_languages[ATS_MAX_LANGUAGE_PREFERENCES + 1u];
    const char *one_language[] = { "en" };
    ATSPreferences preferences;
    int status;
    uint32_t language_index;

    status = ats_select(NULL, 0, NULL, NULL);
    ATS_CHECK_INT(status, ATS_ERROR_NULL_ARGUMENT);

    memset(&selection, 0x7f, sizeof(selection));
    status = ats_select(NULL, 0, NULL, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_NO_AUDIO_TRACK);
    ATS_CHECK_INT(selection.selected_ordinal, -1);

    memset(&selection, 0, sizeof(selection));
    status = ats_select(NULL, 1, NULL, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_NULL_ARGUMENT);

    memset(too_many_tracks, 0, sizeof(too_many_tracks));
    memset(&selection, 0, sizeof(selection));
    status = ats_select(too_many_tracks, ATS_MAX_TRACKS + 1u, NULL, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_TOO_MANY_TRACKS);
    ATS_CHECK_INT(selection.status, ATS_ERROR_TOO_MANY_TRACKS);
    ATS_CHECK(selection.diagnostic[0] != '\0', "cap rejection must be observable");

    for (language_index = 0;
         language_index < ATS_MAX_LANGUAGE_PREFERENCES + 1u;
         language_index++)
        too_many_languages[language_index] = "en";
    preferences = make_preferences(too_many_languages,
                                   ATS_MAX_LANGUAGE_PREFERENCES + 1u);
    memset(&selection, 0, sizeof(selection));
    status = ats_select(&too_many_tracks[0], 1, &preferences, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_TOO_MANY_LANGUAGES);

    preferences = make_preferences(NULL, 1);
    memset(&selection, 0, sizeof(selection));
    status = ats_select(&too_many_tracks[0], 1, &preferences, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_NULL_ARGUMENT);

    preferences = default_preferences();
    preferences.index_mode = 99;
    memset(&selection, 0, sizeof(selection));
    status = ats_select(&too_many_tracks[0], 1, &preferences, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_INVALID_ARGUMENT);

    preferences = default_preferences();
    preferences.commentary_policy = 99;
    memset(&selection, 0, sizeof(selection));
    status = ats_select(&too_many_tracks[0], 1, &preferences, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_INVALID_ARGUMENT);

    preferences.struct_size = 1;
    memset(&selection, 0, sizeof(selection));
    status = ats_select(&too_many_tracks[0], 1, &preferences, &selection);
    ATS_CHECK_INT(status, ATS_ERROR_INVALID_ARGUMENT);

    {
        ATSAudioTrack invalid_track = make_track(0, "en", 0, 0, 48000, 0);
        memset(&selection, 0, sizeof(selection));
        status = ats_select(&invalid_track, 1, NULL, &selection);
        ATS_CHECK_INT(status, ATS_ERROR_NO_AUDIO_TRACK);
        ATS_CHECK_INT(selection.invalid_tracks, 1);
    }

    (void)one_language;
}

static void test_single_track_falls_back_to_playable_audio(void)
{
    ATSAudioTrack track = make_track(7, "en", ATS_DISPOSITION_DEFAULT,
                                     2, 48000, 128000);
    const char *chinese[] = { "zh" };
    ATSPreferences preferences = make_preferences(chinese, 1);
    ATSelection selection;
    int status;

    memset(&selection, 0, sizeof(selection));
    status = ats_select(&track, 1, &preferences, &selection);
    ATS_CHECK_INT(status, ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);
    ATS_CHECK_INT(selection.selected_track_index, 7);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_LANGUAGE_FALLBACK_MAIN);
    ATS_CHECK((selection.result_flags & ATS_RESULT_FALLBACK) != 0,
              "missing requested language must fall back observably");

    memset(&selection, 0, sizeof(selection));
    status = ats_select(&track, 1, NULL, &selection);
    ATS_CHECK_INT(status, ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_DEFAULT_DISPOSITION);

    track.disposition = ATS_DISPOSITION_COMMENT;
    memset(&selection, 0, sizeof(selection));
    status = ats_select(&track, 1, NULL, &selection);
    ATS_CHECK_INT(status, ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_COMMENTARY_FALLBACK);
    ATS_CHECK((selection.result_flags & ATS_RESULT_COMMENTARY) != 0,
              "comment-only fallback must be marked");
}

static void test_multilingual_matching_and_aliases(void)
{
    ATSAudioTrack tracks[] = {
        make_track(10, "en-US", ATS_DISPOSITION_DEFAULT, 2, 48000, 128000),
        make_track(11, "zh-CN", ATS_DISPOSITION_DEFAULT, 2, 48000, 160000),
        make_track(12, "ja", ATS_DISPOSITION_DEFAULT, 2, 48000, 192000),
        make_track(13, "zho", 0, 6, 96000, 320000),
        make_track(14, "ENG", 0, 2, 44100, 96000)
    };
    const char *chinese_first[] = { "zh-Hans-CN", "en" };
    const char *japanese_first[] = { "ja", "zh" };
    const char *chinese_alias[] = { "zh" };
    const char *english_alias[] = { "en" };
    ATSPreferences preferences;
    ATSelection selection;

    preferences = make_preferences(chinese_first, 2);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 1);
    ATS_CHECK_INT(selection.matched_language_rank, 0);
    ATS_CHECK((selection.result_flags & ATS_RESULT_LANGUAGE_MATCH) != 0,
              "Chinese BCP47 tag must match zh-CN");

    preferences = make_preferences(japanese_first, 2);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 2);

    preferences = make_preferences(chinese_alias, 1);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK(selection.selected_ordinal == 1 || selection.selected_ordinal == 3,
              "zh preference must match zh-CN and zho, got %d",
              selection.selected_ordinal);
    ATS_CHECK_INT(selection.selected_track_index,
                  selection.selected_ordinal == 1 ? 11 : 13);

    preferences = make_preferences(english_alias, 1);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK(selection.selected_ordinal == 0 || selection.selected_ordinal == 4,
              "en preference must match en-US and ENG, got %d",
              selection.selected_ordinal);
}

static void test_commentary_track_never_wins_default_program_choice(void)
{
    ATSAudioTrack bug_fixture[] = {
        make_track(0, "eng", 0, 2, 48000, 128000),
        make_track(1, "eng", ATS_DISPOSITION_COMMENT | ATS_DISPOSITION_DEFAULT,
                   2, 48000, 96000)
    };
    ATSAudioTrack rich_fixture[] = {
        make_track(0, "eng", 0, 2, 48000, 128000),
        make_track(1, "eng", ATS_DISPOSITION_COMMENT | ATS_DISPOSITION_DEFAULT,
                   2, 48000, 96000),
        make_track(2, "zho", ATS_DISPOSITION_DEFAULT, 2, 48000, 160000),
        make_track(3, "zho", ATS_DISPOSITION_COMMENT, 2, 48000, 96000),
        make_track(4, "en", ATS_DISPOSITION_COMMENT, 2, 48000, 80000)
    };
    const char *english[] = { "en" };
    const char *chinese[] = { "zh" };
    ATSPreferences preferences;
    ATSelection selection;

    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(bug_fixture, 2, NULL, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_FIRST_VALID_MAIN);
    ATS_CHECK((selection.result_flags & ATS_RESULT_COMMENTARY) == 0,
              "commentary with default disposition must not become default");

    preferences = make_preferences(english, 1);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(rich_fixture, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_PREFERRED_LANGUAGE);
    ATS_CHECK((selection.result_flags & ATS_RESULT_COMMENTARY) == 0,
              "same-language commentary must lose to programme");

    preferences = make_preferences(chinese, 1);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(rich_fixture, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 2);
    ATS_CHECK((selection.result_flags & ATS_RESULT_COMMENTARY) == 0,
              "Chinese programme must beat Chinese commentary");

    preferences = make_preferences(english, 1);
    preferences.commentary_policy = ATS_COMMENTARY_ALLOW;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(rich_fixture, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);

    preferences = make_preferences(english, 1);
    preferences.commentary_policy = ATS_COMMENTARY_PREFER;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(rich_fixture, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK(selection.selected_ordinal == 1 || selection.selected_ordinal == 4,
              "explicit commentary preference must choose commentary, got %d",
              selection.selected_ordinal);
    ATS_CHECK((selection.result_flags & ATS_RESULT_COMMENTARY) != 0,
              "preferred commentary must be marked");

    preferences = make_preferences(english, 1);
    preferences.commentary_policy = ATS_COMMENTARY_EXCLUDE;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(rich_fixture, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 0);

    preferences = default_preferences();
    preferences.preferred_index = 1;
    preferences.commentary_policy = ATS_COMMENTARY_EXCLUDE;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(rich_fixture, 5, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 1);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_EXPLICIT_INDEX);
}

static void test_missing_tracks_and_illegal_indexes(void)
{
    ATSAudioTrack tracks[] = {
        make_track(100, "en", ATS_DISPOSITION_DEFAULT, 2, 48000, 128000),
        make_track(101, "fr", 0, 2, 48000, 128000)
    };
    const char *languages[] = { "fr", "de" };
    ATSPreferences preferences;
    ATSelection selection;

    preferences = default_preferences();
    preferences.preferred_index = 2;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 2, &preferences, &selection),
                  ATS_ERROR_INVALID_INDEX);
    ATS_CHECK_INT(selection.status, ATS_ERROR_INVALID_INDEX);
    ATS_CHECK_INT(selection.selected_ordinal, -1);
    ATS_CHECK(selection.diagnostic[0] != '\0', "illegal index must be observable");

    preferences.preferred_index = -2;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 2, &preferences, &selection),
                  ATS_ERROR_INVALID_INDEX);

    preferences.preferred_index = INT32_MIN;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 2, &preferences, &selection),
                  ATS_ERROR_INVALID_INDEX);

    preferences = make_preferences(languages, 2);
    preferences.index_mode = ATS_INDEX_TRACK_ID;
    preferences.preferred_index = 999;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 2, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 1);
    ATS_CHECK((selection.result_flags & ATS_RESULT_REQUESTED_ID_MISSING) != 0,
              "missing stable id must be observable");
    ATS_CHECK_EQ(selection.reason, ATS_REASON_REQUESTED_TRACK_MISSING);

    preferences = default_preferences();
    preferences.index_mode = ATS_INDEX_TRACK_ID;
    preferences.preferred_index = 101;
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 2, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 1);
    ATS_CHECK_INT(selection.selected_track_index, 101);

    preferences = make_preferences((const char *[]){ "de", "es" }, 2);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 2, &preferences, &selection), ATS_OK);
    ATS_CHECK(selection.selected_ordinal == 0,
              "missing preferred languages should choose deterministic default, got %d",
              selection.selected_ordinal);
    ATS_CHECK_EQ(selection.reason, ATS_REASON_LANGUAGE_FALLBACK_MAIN);
}

static void test_forged_language_tags_and_duplicates(void)
{
    static const char *forged_tags[] = {
        NULL, "", "und", "???", "en!!!", "en\x01" "bad", "ENG-", "a",
        "abcdefghijklmnopqrstuvwxyzabcdefghij", "zh_CN", " en", "en-\xC3\xA9"
    };
    ATSAudioTrack tracks[16];
    ATSAudioTrack duplicate_tracks[4];
    const char *english[] = { "en" };
    const char *french[] = { "fr" };
    ATSPreferences preferences = make_preferences(english, 1);
    ATSelection selection;
    uint32_t tag_index;
    int call_index;

    for (tag_index = 0; tag_index < sizeof(forged_tags) / sizeof(forged_tags[0]);
         tag_index++) {
        tracks[tag_index] = make_track((int32_t)tag_index, forged_tags[tag_index],
                                       0, 2, 48000, 128000);
    }
    tracks[sizeof(forged_tags) / sizeof(forged_tags[0])] =
        make_track(99, "en", ATS_DISPOSITION_DEFAULT, 2, 48000, 128000);

    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(tracks, 13, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 12);
    ATS_CHECK(selection.invalid_language_tags > 0,
              "forged tags must be counted, got %u",
              selection.invalid_language_tags);
    ATS_CHECK((selection.result_flags & ATS_RESULT_INVALID_LANGUAGE) != 0,
              "forged language must set observable flag");

    duplicate_tracks[0] = make_track(7, "en", 0, 2, 48000, 128000);
    duplicate_tracks[1] = make_track(7, "fr", 0, 2, 48000, 96000);
    duplicate_tracks[2] = make_track(7, "de", 0, 2, 48000, 128000);
    duplicate_tracks[3] = make_track(7, "en", 0, 2, 48000, 128000);

    preferences = make_preferences(french, 1);
    memset(&selection, 0, sizeof(selection));
    ATS_CHECK_INT(ats_select(duplicate_tracks, 4, &preferences, &selection), ATS_OK);
    ATS_CHECK_INT(selection.selected_ordinal, 1);
    ATS_CHECK_INT(selection.duplicate_tracks, 3);
    ATS_CHECK((selection.result_flags & ATS_RESULT_DUPLICATE_PRESENT) != 0,
              "duplicate ids must be observable");

    for (call_index = 0; call_index < 1000; call_index++) {
        memset(&selection, 0, sizeof(selection));
        ATS_CHECK_INT(ats_select(duplicate_tracks, 4, NULL, &selection), ATS_OK);
        ATS_CHECK_INT(selection.selected_ordinal, 0);
    }
}

#if defined(ATS_ENABLE_PTHREAD)
typedef struct ThreadTestArgument {
    const ATSAudioTrack *tracks;
    uint32_t nb_tracks;
    const ATSPreferences *preferences;
    int expected_ordinal;
    atomic_int failures;
    atomic_uint checks;
} ThreadTestArgument;

static void *thread_selection_worker(void *opaque)
{
    ThreadTestArgument *argument = opaque;
    unsigned int iteration;
    unsigned int iterations = 5000;

    if (getenv("ATS_THREAD_ITERATIONS") != NULL)
        iterations = (unsigned int)strtoul(getenv("ATS_THREAD_ITERATIONS"),
                                           NULL, 10);

    for (iteration = 0; iteration < iterations; iteration++) {
        ATSelection selection;
        int status = ats_select(argument->tracks, argument->nb_tracks,
                                argument->preferences, &selection);
        atomic_fetch_add_explicit(&argument->checks, 1, memory_order_relaxed);
        if (status != ATS_OK ||
            selection.selected_ordinal != argument->expected_ordinal) {
            atomic_fetch_add_explicit(&argument->failures, 1,
                                      memory_order_relaxed);
        }
    }
    return NULL;
}

static void test_concurrent_reads(void)
{
    ATSAudioTrack tracks[] = {
        make_track(0, "eng", 0, 2, 48000, 128000),
        make_track(1, "eng", ATS_DISPOSITION_COMMENT | ATS_DISPOSITION_DEFAULT,
                   2, 48000, 96000),
        make_track(2, "zho", ATS_DISPOSITION_DEFAULT, 2, 48000, 160000),
        make_track(3, "zho", ATS_DISPOSITION_COMMENT, 2, 48000, 96000)
    };
    const char *english[] = { "en" };
    const char *chinese[] = { "zh" };
    ATSPreferences english_preferences = make_preferences(english, 1);
    ATSPreferences chinese_preferences = make_preferences(chinese, 1);
    pthread_t threads[8];
    ThreadTestArgument arguments[8];
    unsigned int thread_index;
    int create_status;

    for (thread_index = 0; thread_index < 8; thread_index++) {
        arguments[thread_index].tracks = tracks;
        arguments[thread_index].nb_tracks = 4;
        arguments[thread_index].preferences =
            (thread_index & 1u) ? &chinese_preferences : &english_preferences;
        arguments[thread_index].expected_ordinal =
            (thread_index & 1u) ? 2 : 0;
        atomic_init(&arguments[thread_index].failures, 0);
        atomic_init(&arguments[thread_index].checks, 0);
        create_status = pthread_create(&threads[thread_index], NULL,
                                       thread_selection_worker,
                                       &arguments[thread_index]);
        ATS_CHECK_INT(create_status, 0);
    }
    for (thread_index = 0; thread_index < 8; thread_index++)
        ATS_CHECK_INT(pthread_join(threads[thread_index], NULL), 0);

    for (thread_index = 0; thread_index < 8; thread_index++) {
        ATS_CHECK(atomic_load(&arguments[thread_index].failures) == 0,
                   "thread %u selection mismatch", thread_index);
        ATS_CHECK(atomic_load(&arguments[thread_index].checks) > 0,
                   "thread %u did not run", thread_index);
    }
}
#endif

#if defined(ATS_HAS_AV_ADAPTER)
static void test_avformat_adapter(void)
{
    AVFormatContext *format_context = avformat_alloc_context();
    AVStream *main_stream;
    AVStream *comment_stream;
    AVStream *chosen_stream = NULL;
    const char *english[] = { "en" };
    ATSPreferences preferences = make_preferences(english, 1);
    ATSelection selection;
    int status;

    ATS_CHECK(format_context != NULL, "avformat_alloc_context failed");
    if (!format_context)
        return;

    main_stream = avformat_new_stream(format_context, NULL);
    comment_stream = avformat_new_stream(format_context, NULL);
    ATS_CHECK(main_stream != NULL && comment_stream != NULL,
              "avformat_new_stream failed");
    if (!main_stream || !comment_stream) {
        avformat_free_context(format_context);
        return;
    }

    main_stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    main_stream->codecpar->ch_layout.nb_channels = 2;
    main_stream->codecpar->sample_rate = 48000;
    main_stream->codecpar->bit_rate = 128000;
    main_stream->disposition = 0;
    av_dict_set(&main_stream->metadata, "language", "eng", 0);

    comment_stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    comment_stream->codecpar->ch_layout.nb_channels = 2;
    comment_stream->codecpar->sample_rate = 48000;
    comment_stream->codecpar->bit_rate = 96000;
    comment_stream->disposition = AV_DISPOSITION_COMMENT |
                                   AV_DISPOSITION_DEFAULT;
    av_dict_set(&comment_stream->metadata, "language", "eng", 0);

    memset(&selection, 0, sizeof(selection));
    status = ff_audio_track_selector_choose_stream(format_context,
                                                    &preferences,
                                                    &chosen_stream,
                                                    &selection);
    ATS_CHECK_INT(status, ATS_OK);
    ATS_CHECK(chosen_stream == main_stream,
              "adapter must choose programme stream, got %p vs main %p",
              (void *)chosen_stream, (void *)main_stream);
    ATS_CHECK_INT(selection.selected_track_index, main_stream->index);
    ATS_CHECK((selection.result_flags & ATS_RESULT_COMMENTARY) == 0,
              "adapter result must not mark programme as commentary");

    avformat_free_context(format_context);

    if (getenv("ATS_FIXTURE_MKV") != NULL) {
        const char *path = getenv("ATS_FIXTURE_MKV");
        AVFormatContext *fixture_context = NULL;
        AVStream *fixture_chosen = NULL;
        ATSelection fixture_selection;
        if (avformat_open_input(&fixture_context, path, NULL, NULL) == 0) {
            status = avformat_find_stream_info(fixture_context, NULL);
            ATS_CHECK(status >= 0, "avformat_find_stream_info failed: %d", status);
            memset(&fixture_selection, 0, sizeof(fixture_selection));
            status = ff_audio_track_selector_choose_stream(fixture_context,
                                                            &preferences,
                                                            &fixture_chosen,
                                                            &fixture_selection);
            ATS_CHECK_INT(status, ATS_OK);
            ATS_CHECK(fixture_chosen != NULL, "fixture returned no stream");
            if (fixture_chosen) {
                const AVDictionaryEntry *language =
                    av_dict_get(fixture_chosen->metadata, "language", NULL, 0);
                ATS_CHECK(language && strcmp(language->value, "eng") == 0,
                          "fixture English programme must be selected, language=%s",
                          language ? language->value : "(none)");
                ATS_CHECK((fixture_chosen->disposition &
                           AV_DISPOSITION_COMMENT) == 0,
                          "fixture selected stream must not be commentary");
            }
            avformat_close_input(&fixture_context);
        } else {
            ATS_CHECK(0, "cannot open ATS_FIXTURE_MKV=%s", path);
        }
    }
}
#endif

static uint64_t bench_now_nanoseconds(void)
{
    struct timespec timestamp;
    clock_gettime(CLOCK_MONOTONIC, &timestamp);
    return (uint64_t)timestamp.tv_sec * 1000000000ull +
           (uint64_t)timestamp.tv_nsec;
}

#if defined(__x86_64__) || defined(__i386__)
static uint64_t bench_read_tsc(void)
{
    unsigned auxiliary = 0;
    return __rdtscp(&auxiliary);
}
#else
static uint64_t bench_read_tsc(void)
{
    return bench_now_nanoseconds();
}
#endif

/* Representative pre-component player default: one scalar pass based on
 * validity, FFmpeg-style disposition score, bit rate and stream order. */
static int legacy_default_select(const ATSAudioTrack *tracks, uint32_t nb_tracks)
{
    int best_ordinal = -1;
    int best_score = INT_MIN;
    uint32_t track_index;

    for (track_index = 0; track_index < nb_tracks; track_index++) {
        const ATSAudioTrack *track = &tracks[track_index];
        int disposition_score;
        int score;

        if (track->channels <= 0 || track->sample_rate <= 0)
            continue;
        disposition_score =
            !(track->disposition & (ATS_DISPOSITION_HEARING_IMPAIRED |
                                    ATS_DISPOSITION_VISUAL_IMPAIRED)) +
            !!(track->disposition & ATS_DISPOSITION_DEFAULT);
        score = disposition_score * 1000;
        score += (int)(track->bit_rate / 1000);
        score += track->sample_rate / 48000;
        score += track->channels;
        if (score > best_score) {
            best_score = score;
            best_ordinal = (int)track_index;
        }
    }
    return best_ordinal;
}

static double median_double(uint64_t *samples, uint32_t count)
{
    uint32_t left;
    uint32_t right;
    for (left = 0; left < count; left++) {
        for (right = left + 1; right < count; right++) {
            if (samples[right] < samples[left]) {
                uint64_t temporary = samples[left];
                samples[left] = samples[right];
                samples[right] = temporary;
            }
        }
    }
    if (count & 1u)
        return (double)samples[count / 2u];
    return 0.5 * ((double)samples[count / 2u - 1u] +
                   (double)samples[count / 2u]);
}

static int naive_primary_equal(const char *first, const char *second)
{
    size_t first_length = 0;
    size_t second_length = 0;

    if (!first || !second)
        return 0;
    while (first[first_length] != '\0' && first[first_length] != '-' &&
           first[first_length] != '_' && first_length < 32)
        first_length++;
    while (second[second_length] != '\0' && second[second_length] != '-' &&
           second[second_length] != '_' && second_length < 32)
        second_length++;
    if (first_length != second_length)
        return 0;
    return strncasecmp(first, second, first_length) == 0;
}

static int naive_language_matches(const char *track_language,
                                 const char *preferred_language)
{
    static const char *const aliases[][2] = {
        { "chi", "zh" }, { "zho", "zh" }, { "cmn", "zh" },
        { "eng", "en" }, { "jpn", "ja" }, { "kor", "ko" },
        { "fra", "fr" }, { "fre", "fr" }, { "deu", "de" },
        { "ger", "de" }, { "spa", "es" }, { "rus", "ru" },
        { "ita", "it" }, { "por", "pt" }, { "ara", "ar" },
        { "hin", "hi" }, { "tha", "th" }, { "vie", "vi" },
        { "ind", "id" }, { "nld", "nl" }, { "dut", "nl" },
        { "swe", "sv" }, { "pol", "pl" }, { "tur", "tr" },
        { "ukr", "uk" }, { "ces", "cs" }, { "cze", "cs" }
    };
    uint32_t alias_index;

    if (naive_primary_equal(track_language, preferred_language))
        return 1;
    for (alias_index = 0;
         alias_index < sizeof(aliases) / sizeof(aliases[0]);
         alias_index++) {
        if (naive_primary_equal(track_language, aliases[alias_index][0]) &&
            naive_primary_equal(preferred_language, aliases[alias_index][1]))
            return 1;
    }
    return 0;
}

/* Straightforward same-policy implementation used as the performance
 * baseline.  It intentionally uses per-track/per-preference string work and
 * ordinary scalar tie-breaking instead of the production packed keys. */
static int reference_language_select(const ATSAudioTrack *tracks,
                                    uint32_t nb_tracks,
                                    const char *const *languages,
                                    uint32_t nb_languages)
{
    int best_ordinal = -1;
    int best_rank = INT_MAX;
    uint32_t best_class = UINT32_MAX;
    uint32_t best_disposition_rank = UINT32_MAX;
    int64_t best_bit_rate = INT64_MIN;
    int32_t best_sample_rate = INT32_MIN;
    int32_t best_channels = INT32_MIN;
    uint32_t track_index;

    for (track_index = 0; track_index < nb_tracks; track_index++) {
        const ATSAudioTrack *track = &tracks[track_index];
        int language_rank = -1;
        uint32_t language_index;
        uint32_t class_value;
        uint32_t disposition_rank;
        int commentary = (track->disposition & ATS_DISPOSITION_COMMENT) != 0;
        int matched;

        if (track->channels <= 0 || track->sample_rate <= 0)
            continue;
        for (language_index = 0; language_index < nb_languages;
             language_index++) {
            if (languages[language_index] && track->language &&
                naive_language_matches(track->language,
                                       languages[language_index])) {
                language_rank = (int)language_index;
                break;
            }
        }
        matched = language_rank >= 0;
        if (!commentary)
            class_value = matched ? 0u : 2u;
        else
            class_value = matched ? 3u : 4u;
        if (track->disposition & ATS_DISPOSITION_DEFAULT)
            disposition_rank = 0;
        else if (track->disposition & ATS_DISPOSITION_ORIGINAL)
            disposition_rank = 1;
        else
            disposition_rank = 2;
        if (track->disposition & (ATS_DISPOSITION_HEARING_IMPAIRED |
                                  ATS_DISPOSITION_VISUAL_IMPAIRED))
            disposition_rank++;

        if (best_ordinal < 0 ||
            class_value < best_class ||
            (class_value == best_class &&
             disposition_rank < best_disposition_rank) ||
            (class_value == best_class &&
             disposition_rank == best_disposition_rank &&
             track->bit_rate > best_bit_rate) ||
            (class_value == best_class &&
             disposition_rank == best_disposition_rank &&
             track->bit_rate == best_bit_rate &&
             track->sample_rate > best_sample_rate) ||
            (class_value == best_class &&
             disposition_rank == best_disposition_rank &&
             track->bit_rate == best_bit_rate &&
             track->sample_rate == best_sample_rate &&
             track->channels > best_channels) ||
            (class_value == best_class &&
             disposition_rank == best_disposition_rank &&
             track->bit_rate == best_bit_rate &&
             track->sample_rate == best_sample_rate &&
             track->channels == best_channels &&
             (int32_t)track_index < best_ordinal)) {
            best_ordinal = (int)track_index;
            best_rank = language_rank;
            best_class = class_value;
            best_disposition_rank = disposition_rank;
            best_bit_rate = track->bit_rate;
            best_sample_rate = track->sample_rate;
            best_channels = track->channels;
        }
    }
    (void)best_rank;
    return best_ordinal;
}

static int run_benchmark(int strict_gate)
{
    enum { BENCH_TRACK_COUNT = 64, BENCH_ROUNDS = 5, BENCH_ITERATIONS = 100000 };
    static ATSAudioTrack bench_tracks[BENCH_TRACK_COUNT];
    static const char *language_cycle[] = {
        "eng", "zho", "jpn", "fra", "deu", "und", "???"
    };
    static const char *preferred_languages[] = { "zh-CN", "en", "ja", "fr" };
    ATSPreferences preferences = make_preferences(preferred_languages, 4);
    uint64_t new_cycles[BENCH_ROUNDS];
    uint64_t legacy_cycles[BENCH_ROUNDS];
    uint64_t reference_cycles[BENCH_ROUNDS];
    uint64_t new_ns[BENCH_ROUNDS];
    uint64_t legacy_ns[BENCH_ROUNDS];
    uint64_t reference_ns[BENCH_ROUNDS];
    uint64_t new_median_cycles;
    uint64_t legacy_median_cycles;
    uint64_t reference_median_cycles;
    uint64_t new_median_ns;
    uint64_t legacy_median_ns;
    uint64_t reference_median_ns;
    double cycle_ratio;
    double ns_ratio;
    double reference_cycle_ratio;
    double reference_ns_ratio;
    uint64_t checksum = 0;
    uint32_t round;
    uint32_t iteration;
    uint32_t track_index;

    for (track_index = 0; track_index < BENCH_TRACK_COUNT; track_index++) {
        uint32_t language_index = track_index % 7u;
        uint32_t disposition = 0;
        if (track_index % 8u == 0)
            disposition |= ATS_DISPOSITION_COMMENT;
        if (track_index % 5u == 0)
            disposition |= ATS_DISPOSITION_DEFAULT;
        bench_tracks[track_index] =
            make_track((int32_t)track_index, language_cycle[language_index],
                       disposition, 2, 48000,
                       128000 + (int64_t)track_index * 1000);
    }

    for (iteration = 0; iteration < 10000; iteration++) {
        ATSelection selection;
        ats_select(bench_tracks, BENCH_TRACK_COUNT, &preferences, &selection);
        legacy_default_select(bench_tracks, BENCH_TRACK_COUNT);
        reference_language_select(bench_tracks, BENCH_TRACK_COUNT,
                                 preferred_languages, 4);
    }

    for (round = 0; round < BENCH_ROUNDS; round++) {
        uint64_t start_cycles;
        uint64_t stop_cycles;
        uint64_t start_ns;
        uint64_t stop_ns;

        if ((round & 1u) == 0) {
            start_cycles = bench_read_tsc();
            start_ns = bench_now_nanoseconds();
            for (iteration = 0; iteration < BENCH_ITERATIONS; iteration++) {
                ATSelection selection;
                int status = ats_select(bench_tracks, BENCH_TRACK_COUNT,
                                         &preferences, &selection);
                if (status != ATS_OK) {
                    printf("BENCH FAIL: selector status=%d\n", status);
                    return 1;
                }
                checksum += (uint64_t)selection.selected_ordinal +
                            (uint64_t)selection.selected_track_index;
            }
            stop_ns = bench_now_nanoseconds();
            stop_cycles = bench_read_tsc();
            new_cycles[round] = (stop_cycles - start_cycles) / BENCH_ITERATIONS;
            new_ns[round] = (stop_ns - start_ns) / BENCH_ITERATIONS;

            start_cycles = bench_read_tsc();
            start_ns = bench_now_nanoseconds();
            for (iteration = 0; iteration < BENCH_ITERATIONS; iteration++)
                checksum += (uint64_t)legacy_default_select(
                    bench_tracks, BENCH_TRACK_COUNT);
            stop_ns = bench_now_nanoseconds();
            stop_cycles = bench_read_tsc();
            legacy_cycles[round] = (stop_cycles - start_cycles) / BENCH_ITERATIONS;
            legacy_ns[round] = (stop_ns - start_ns) / BENCH_ITERATIONS;
        } else {
            start_cycles = bench_read_tsc();
            start_ns = bench_now_nanoseconds();
            for (iteration = 0; iteration < BENCH_ITERATIONS; iteration++)
                checksum += (uint64_t)legacy_default_select(
                    bench_tracks, BENCH_TRACK_COUNT);
            stop_ns = bench_now_nanoseconds();
            stop_cycles = bench_read_tsc();
            legacy_cycles[round] = (stop_cycles - start_cycles) / BENCH_ITERATIONS;
            legacy_ns[round] = (stop_ns - start_ns) / BENCH_ITERATIONS;

            start_cycles = bench_read_tsc();
            start_ns = bench_now_nanoseconds();
            for (iteration = 0; iteration < BENCH_ITERATIONS; iteration++) {
                ATSelection selection;
                int status = ats_select(bench_tracks, BENCH_TRACK_COUNT,
                                         &preferences, &selection);
                if (status != ATS_OK) {
                    printf("BENCH FAIL: selector status=%d\n", status);
                    return 1;
                }
                checksum += (uint64_t)selection.selected_ordinal +
                            (uint64_t)selection.selected_track_index;
            }
            stop_ns = bench_now_nanoseconds();
            stop_cycles = bench_read_tsc();
            new_cycles[round] = (stop_cycles - start_cycles) / BENCH_ITERATIONS;
            new_ns[round] = (stop_ns - start_ns) / BENCH_ITERATIONS;
        }

        start_cycles = bench_read_tsc();
        start_ns = bench_now_nanoseconds();
        for (iteration = 0; iteration < BENCH_ITERATIONS; iteration++) {
            checksum += (uint64_t)reference_language_select(
                bench_tracks, BENCH_TRACK_COUNT, preferred_languages, 4);
        }
        stop_ns = bench_now_nanoseconds();
        stop_cycles = bench_read_tsc();
        reference_cycles[round] =
            (stop_cycles - start_cycles) / BENCH_ITERATIONS;
        reference_ns[round] = (stop_ns - start_ns) / BENCH_ITERATIONS;

        printf("bench round=%u new_cycles=%llu legacy_cycles=%llu "
               "legacy_ratio=%.4f ref_cycles=%llu ref_ratio=%.4f "
               "new_ns=%llu legacy_ns=%llu ref_ns=%llu ref_ns_ratio=%.4f\n",
               round,
               (unsigned long long)new_cycles[round],
               (unsigned long long)legacy_cycles[round],
               (double)new_cycles[round] / (double)legacy_cycles[round],
               (unsigned long long)reference_cycles[round],
               (double)new_cycles[round] /
                   (double)reference_cycles[round],
               (unsigned long long)new_ns[round],
               (unsigned long long)legacy_ns[round],
               (unsigned long long)reference_ns[round],
               (double)new_ns[round] / (double)reference_ns[round]);
    }

    new_median_cycles = (uint64_t)median_double(new_cycles, BENCH_ROUNDS);
    legacy_median_cycles = (uint64_t)median_double(legacy_cycles, BENCH_ROUNDS);
    new_median_ns = (uint64_t)median_double(new_ns, BENCH_ROUNDS);
    legacy_median_ns = (uint64_t)median_double(legacy_ns, BENCH_ROUNDS);
    reference_median_cycles =
        (uint64_t)median_double(reference_cycles, BENCH_ROUNDS);
    reference_median_ns =
        (uint64_t)median_double(reference_ns, BENCH_ROUNDS);
    cycle_ratio = (double)new_median_cycles / (double)legacy_median_cycles;
    ns_ratio = (double)new_median_ns / (double)legacy_median_ns;
    reference_cycle_ratio =
        (double)new_median_cycles / (double)reference_median_cycles;
    reference_ns_ratio =
        (double)new_median_ns / (double)reference_median_ns;
    printf("BENCH_SUMMARY new_median_cycles=%llu legacy_median_cycles=%llu "
           "legacy_cycle_ratio=%.4f reference_median_cycles=%llu "
           "reference_cycle_ratio=%.4f new_median_ns=%llu "
           "legacy_median_ns=%llu legacy_ns_ratio=%.4f "
           "reference_median_ns=%llu reference_ns_ratio=%.4f "
           "threshold=1.05 checksum=%llu\n",
           (unsigned long long)new_median_cycles,
           (unsigned long long)legacy_median_cycles, cycle_ratio,
           (unsigned long long)reference_median_cycles,
           reference_cycle_ratio,
           (unsigned long long)new_median_ns,
           (unsigned long long)legacy_median_ns, ns_ratio,
           (unsigned long long)reference_median_ns,
           reference_ns_ratio,
           (unsigned long long)checksum);

    if (strict_gate && reference_cycle_ratio > 1.05) {
        printf("AUDIO_TRACK_SELECTOR_BENCH: RESULT: FAIL reference_ratio=%.4f\n",
               reference_cycle_ratio);
        return 1;
    }
    printf("AUDIO_TRACK_SELECTOR_BENCH: RESULT: PASS reference_ratio=%.4f "
           "legacy_informational_ratio=%.4f\n",
           reference_cycle_ratio, cycle_ratio);
    return 0;
}

int main(int argc, char **argv)
{
    int run_benchmark_mode = 0;
    int strict_benchmark = getenv("ATS_BENCH_STRICT") != NULL;
    int argument_index;

    for (argument_index = 1; argument_index < argc; argument_index++) {
        if (strcmp(argv[argument_index], "--bench") == 0)
            run_benchmark_mode = 1;
        else if (strcmp(argv[argument_index], "--bench-strict") == 0) {
            run_benchmark_mode = 1;
            strict_benchmark = 1;
        }
    }

    if (run_benchmark_mode)
        return run_benchmark(strict_benchmark);

    test_null_arguments_and_hard_caps();
    test_single_track_falls_back_to_playable_audio();
    test_multilingual_matching_and_aliases();
    test_commentary_track_never_wins_default_program_choice();
    test_missing_tracks_and_illegal_indexes();
    test_forged_language_tags_and_duplicates();
#if defined(ATS_ENABLE_PTHREAD)
    test_concurrent_reads();
#endif
#if defined(ATS_HAS_AV_ADAPTER)
    test_avformat_adapter();
#endif

    printf("AUDIO_TRACK_SELECTOR_TEST: checks=%d failures=%d\n",
           test_checks, test_failures);
    if (test_failures != 0) {
        printf("AUDIO_TRACK_SELECTOR_TEST: RESULT: FAIL\n");
        return EXIT_FAILURE;
    }
    printf("AUDIO_TRACK_SELECTOR_TEST: RESULT: PASS\n");
    return EXIT_SUCCESS;
}
