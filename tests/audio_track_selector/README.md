# Audio track selector component (UID 76681)

A bounded, reentrant C17 audio-track selection component for players and
FFmpeg-based demuxer integrations. It fixes the failure where a commentary
track with a default disposition or favourable tie-break is selected instead
of the programme audio, leaving the user with no normal soundtrack.

## Files

- `libavformat/audio_track_selector.h`: dependency-free public decision API,
  descriptors, preferences, result diagnostics and hard limits.
- `libavformat/audio_track_selector.c`: validation, language normalization,
  deterministic scoring, duplicate detection and selection implementation.
- `libavformat/audio_track_selector_av.h` and
  `libavformat/audio_track_selector_av.c`: `AVStream` / `AVFormatContext`
  adapter for FFmpeg players.
- `tests/api/api-audio-track-select-test.c`: functional, adversarial,
  concurrency, FFmpeg adapter and benchmark tests.
- `tests/audio_track_selector_check.py`: strict build, ASan/UBSan, TSan and
  performance gate orchestration; writes
  `artifacts/verify/audio-track-selector-report.json`.
- `tests/audio_track_selector_verify.sh`: one-command standalone and FFmpeg
  integration verification.
- Build/FATE wiring: `libavformat/Makefile`, `tests/api/Makefile`,
  `tests/fate/api.mak`.

## Player call

The core only reads caller-owned arrays and performs no allocation or global
mutation. The same immutable inputs can be queried concurrently.

```c
#include "libavformat/audio_track_selector.h"

ATSAudioTrack tracks[8];
/* Fill tracks[i].index, language, disposition, channels and sample_rate
 * from the player's demuxer/stream model. */

const char *preferred_languages[] = { "zh-CN", "en" };
ATSPreferences preferences = ATS_PREFERENCES_INIT;
preferences.languages = preferred_languages;
preferences.nb_languages = 2;
/* preferences.commentary_policy = ATS_COMMENTARY_AUTO; */

ATSelection selection;
int status = ats_select(tracks, 8, &preferences, &selection);
if (status != ATS_OK) {
    /* selection.diagnostic and selection.status are observable. */
    return status;
}

/* selection.selected_ordinal is the input-array position;
 * selection.selected_track_index is the stable player/container id. */
player_select_audio_track(selection.selected_track_index);
```

For an opened FFmpeg `AVFormatContext`:

```c
#include "libavformat/audio_track_selector_av.h"

AVStream *selected = NULL;
ATSelection selection;
int status = ff_audio_track_selector_choose_stream(
    format_context, &preferences, &selected, &selection);
if (status == ATS_OK)
    stream_component_open(video_state, selected->index);
```

A player with an existing `-ast`/track specifier should keep that explicit
choice first. For automatic startup, replace the audio
`av_find_best_stream(..., AVMEDIA_TYPE_AUDIO, ...)` call with the adapter and
fall back to `av_find_best_stream` if the selector returns an error.

## Selection semantics

1. An explicit ordinal (`ATS_INDEX_ORDINAL`) is a direct user choice. A
   negative value other than `-1` or an index outside the array returns
   `ATS_ERROR_INVALID_INDEX`; no selection is produced.
2. A stable track id (`ATS_INDEX_TRACK_ID`) is matched against
   `ATSAudioTrack.index`, normally `AVStream.index`. A missing id is a
   missing-track fallback condition: the selector chooses the best available
   track and sets `ATS_RESULT_REQUESTED_ID_MISSING` /
   `ATS_REASON_REQUESTED_TRACK_MISSING`.
3. Ordered language preferences win before quality tie-breaks. Matching is
   case-insensitive, uses the primary BCP 47/ISO tag before `-` or `_`, and
   understands common ISO 639-1/639-2 aliases such as `zh`/`zho`/`chi` and
   `en`/`eng`.
4. The default `ATS_COMMENTARY_AUTO` policy always ranks usable programme
   tracks above commentary tracks. In the regression fixture, an English
   programme with no default disposition beats an English commentary carrying
   `AV_DISPOSITION_COMMENT | AV_DISPOSITION_DEFAULT`; this is the exact
   default-selection failure described in the task.
5. `ATS_COMMENTARY_ALLOW` permits commentary but an equal-language programme
   still wins. `ATS_COMMENTARY_PREFER` expresses an explicit user request for
   commentary. `ATS_COMMENTARY_EXCLUDE` removes commentary from automatic
   candidates; an explicit ordinal still honours direct manual selection.
6. Deterministic tie-breaks are disposition/default/original and accessibility
   flags, then bit rate, sample rate, channel count and finally input ordinal.
   Duplicate stable ids are counted and the earliest deterministic candidate
   wins.
7. Tracks with non-positive channel count or sample rate are skipped. If no
   eligible track remains, `ats_select()` returns `ATS_ERROR_NO_AUDIO_TRACK`.
   A single playable track is selected even when the requested language is
   absent, with `ATS_RESULT_FALLBACK` and a reason such as
   `ATS_REASON_LANGUAGE_FALLBACK_MAIN`. A commentary-only file uses the
   commentary as a last resort and marks it with `ATS_RESULT_COMMENTARY`.

## Adversarial input and bounds

- Hard caps: `ATS_MAX_TRACKS = 512`,
  `ATS_MAX_LANGUAGE_PREFERENCES = 16`,
  `ATS_MAX_LANGUAGE_TAG_LENGTH = 32`.
- More tracks or preferences return dedicated errors before scanning.
- NULL arrays/results, NULL preference entries, malformed language tags,
  control characters, oversized tags, duplicate ids and invalid audio
  parameters are counted in `ATSelection` and/or returned as error codes.
- The core has no `malloc`/`free`, no global mutable state and no lock. Its
  fixed stack state is bounded by the caps; the FFmpeg adapter maps at most
  512 audio streams into a fixed stack array.
- Concurrent calls with distinct `ATSelection` outputs and shared immutable
  inputs are race-free; the native stress test uses eight threads and is run
  under ThreadSanitizer.

## Verification

```bash
# Dependency-free functional, ASan/UBSan, TSan and performance gate
python3 tests/audio_track_selector_check.py

# Full wrapper, including an out-of-tree minimal FFmpeg API/FATE build
./tests/audio_track_selector_verify.sh

# In an existing configured FFmpeg build
make -C /path/to/build fate-api-audio-track-select
/path/to/build/tests/api/api-audio-track-select-test
```

The performance benchmark compares the production one-pass packed-key
selector with a straightforward same-policy string comparator. The gate is
`reference_cycle_ratio <= 1.05`; the recorded run is far below the threshold.
The benchmark also prints an FFmpeg-style scalar scorer as informational data;
that scorer intentionally does not implement language ordering or commentary
policy and is not the same-workload baseline.

A real four-audio-track Matroska fixture was generated with FFmpeg containing
English and Chinese programme tracks, an English default-commentary track and
a forged `en!!!x` commentary tag. The FFmpeg adapter test opens it with
`ATS_FIXTURE_MKV=/path/to/fixture.mkv` and asserts that the English programme
stream is selected and is not a commentary stream.
