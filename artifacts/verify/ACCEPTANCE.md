# Speed-rearrange component — acceptance evidence (UID 74606)

Deliverable: a pipeline-callable variable-speed audio rearrangement component
in the FFmpeg tree:

- Core engine (bounded, thread-safe WSOLA-like overlap-add):
  `libavfilter/audio_speed_rearrange.h`, `libavfilter/audio_speed_rearrange.c`
- Transcoding-pipeline filter wrapper: `libavfilter/af_speedrearrange.c`,
  registered as `speedrearrange` in `libavfilter/allfilters.c` and
  `libavfilter/Makefile`
- Native API/unit/stress test: `tests/api/api-audio-speed-rearrange-test.c`,
  wired into `tests/api/Makefile` and `tests/fate/api.mak`
- End-to-end acceptance + benchmark script (stdlib only):
  `tests/audio_speed_rearrange_check.py`
- FATE filter smoke targets: `fate-filter-speedrearrange-025/050/075`
  in `tests/fate/filter-audio.mak`
- User documentation: `doc/filters.texi` (`@section speedrearrange`);
  `Changelog` entry

Build used for all measurements: out-of-tree build at
`/home/dev/build-74606` from this source (`./configure --disable-doc
--disable-debug`, gcc 15, `-O3`).

## Requirement → evidence

| Requirement | Verification | Result |
| --- | --- | --- |
| Speeds 0.25 / 0.5 / 0.75 | C API test `test_speed_correctness`; Python E2E `check_speed`; FATE smoke targets | Output frames exactly `round(N/speed)`: 11,520,000 / 5,760,000 / 3,840,000 for 60 s @48 kHz |
| Continuous long material, no stutter | Synthesis-block RMS/dropout scan over 1 h at all speeds | 0 silent/dropped blocks across 1,199,996 + 599,996 + 399,996 blocks (`c-1h-final.log`) |
| No accumulated A/V drift | 3599 per-second markers per 1 h run; least-squares `t_out = slope*t_in` | slopes `4.0000000`, `2.0000000`, `1.3333333`; all 3599/3599 markers recovered; max local grain error 38.6 / 14.3 / 6.0 ms (identical at 4 s and 1 h → no growth) |
| Pipeline A/V alignment | Real transcode `testsrc2` video with `setpts` and marker audio with `speedrearrange` into MKV | Stream durations match exactly for 0.25→48.000 s, 0.5→24.000 s, 0.75→16.000 s; `v-a_delta = +0.000 s` (`av-integration.log`) |
| Zero / negative speed rejected observably | `test_config_rejection` (C) + Python `cli_rejection` | Engine returns `AVERROR(EINVAL)` with message; CLI exits non-zero and logs `invalid speed ... finite positive` for `speed=0`, `speed=-0.5`; `nan`/`inf` also rejected |
| Sample-rate mutation rejected | `test_corrupt_frames` feeds 44.1 kHz frame to a 48 kHz engine | `AVERROR_INVALIDDATA` + `sample rate changed ...` message; rejected counter incremented; later valid timeline still exact (512 in → 1024 out) |
| Corrupted frame sequences | NULL frame/planes, negative `nb_samples`, channel mutation, backwards PTS, NULL pop args | All rejected with negative codes, no crash; ASan+UBSan run clean (`asan-final.log`) |
| Hard buffer cap, O(1) memory | `AudioSpeedRearrangeStats.buffer_cap_bytes`; max config 32 ch @192 kHz + explicit windows | Cap enforced at init against `AUDIO_SPEED_REARRANGE_HARD_BUFFER_BYTES` (8 MiB); max-config footprint 3,682,304 B; footprint constant through the 1 h run (114,432 B stereo-ish mono config) |
| ≤ 1.2× existing implementation | `tests/audio_speed_rearrange_check.py` perf gate, median of 5 on 300 s mono @48 kHz vs `atempo` (0.25 uses the existing `atempo=0.5,atempo=0.5` chain because single-instance atempo range starts at 0.5) | Ratios ours/existing: 0.68 (0.25), 0.76 (0.5), 0.92 (0.75); gate threshold 1.2 (`audio-speed-rearrange-report.json`) |
| 1 h continuous + multi-threaded feeding, no data race | `ASR_RUN_1H=1` C suite; TSan stress with 4 producer threads + consumer, 20,000,000 samples | 10,886 checks, 0 failures (`c-1h-final.log`); TSan reports no race, exact consumed count 39,997,440 (`tsan-final.log`); ASan clean (`asan-final.log`) |
| FATE integration | `make fate-api-audio-speed-rearrange` and `make fate-filter-speedrearrange-{025,050,075}` | All targets exit 0 |

## Reproduce

```bash
# Build (out-of-tree)
mkdir -p /home/dev/build-74606 && cd /home/dev/build-74606
/home/dev/feedback/uid74606/configure --disable-doc --disable-debug
make -j16 ffmpeg ffprobe tests/api/api-audio-speed-rearrange-test

# FATE targets
make fate-api-audio-speed-rearrange
make fate-filter-speedrearrange-025 fate-filter-speedrearrange-050 fate-filter-speedrearrange-075

# Full end-to-end acceptance + perf + 1 h pipeline pass
cd /home/dev/feedback/uid74606
python3 tests/audio_speed_rearrange_check.py --duration 60 --runs 5 --long-hours 1 \
  --report artifacts/verify/audio-speed-rearrange-report.json

# One-hour component validation (all three speeds, 3599 markers each)
cd /home/dev/build-74606
ASR_RUN_1H=1 ASR_TEST_SECONDS=3600 ./tests/api/api-audio-speed-rearrange-test

# Sanitizers (direct engine+test build)
gcc -std=c17 -g -O1 -fsanitize=address,undefined -D_POSIX_C_SOURCE=200809L \
  -I/home/dev/feedback/uid74606 -I/home/dev/build-74606 \
  /home/dev/feedback/uid74606/tests/api/api-audio-speed-rearrange-test.c \
  /home/dev/feedback/uid74606/libavfilter/audio_speed_rearrange.c \
  /home/dev/build-74606/libavutil/libavutil.a -lm -lpthread -o /tmp/asr-asan
/tmp/asr-asan
gcc -std=c17 -g -O1 -fsanitize=thread -D_POSIX_C_SOURCE=200809L \
  -I/home/dev/feedback/uid74606 -I/home/dev/build-74606 \
  /home/dev/feedback/uid74606/tests/api/api-audio-speed-rearrange-test.c \
  /home/dev/feedback/uid74606/libavfilter/audio_speed_rearrange.c \
  /home/dev/build-74606/libavutil/libavutil.a -lm -lpthread -o /tmp/asr-tsan
ASR_THREAD_SAMPLES=20000000 /tmp/asr-tsan

# Pipeline usage for the editorial slowdown case
ffmpeg -i programme.mkv -vf setpts=2.0*PTS -af speedrearrange=speed=0.5 \
       -c:v mpeg4 -c:a pcm_s16le slow-half.mkv
```

## Notes on design

- Speed is the output/input playback-rate ratio (`0.5` → 2× samples, same
  sample rate); the engine is pitch-preserving WSOLA-like overlap-add with a
  bounded alignment search, Hann windows and overlap-normalised blocks.
- Analysis positions are absolute `round(grain_index * hop * speed)` values,
  so pacing error cannot accumulate; at flush the exact target count
  `round(input_samples / speed)` is delivered and boundary grains are
  zero-padded.
- Every public entry point takes an internal `AVMutex`; all buffers are fixed
  size and allocated once at init (no realloc/growth along the stream).
- The filter accepts packed/planar `u8/s16/s32/flt/dbl` and up to 32
  channels, converting to planar float internally and back to the negotiated
  output format; native float output frames are filled directly by `pop`.
