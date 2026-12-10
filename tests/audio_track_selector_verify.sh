#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

echo "[1/2] Whitespace check"
git diff --check

echo "[2/2] Standalone checks plus FFmpeg API/FATE integration"
export ATS_CHECK_WORKDIR="${ATS_CHECK_WORKDIR:-/tmp/audio-track-selector-check}"
if [[ "${ATS_SKIP_FFMPEG:-0}" != "1" ]]; then
  BUILD_DIR="${ATS_FFMPEG_BUILD_DIR:-/tmp/audio-track-selector-ffmpeg-build}"
  if [[ ! -f "$BUILD_DIR/Makefile" ]]; then
    mkdir -p "$BUILD_DIR"
    ln -sfn "$ROOT" "$BUILD_DIR/src"
    (
      cd "$BUILD_DIR"
      ./src/configure \
        --disable-doc \
        --disable-debug \
        --disable-programs \
        --disable-everything \
        --enable-avformat \
        --enable-avcodec \
        --enable-avutil \
        --enable-swresample \
        --enable-demuxer=matroska \
        --enable-decoder=pcm_s16le \
        --enable-protocol=file
    )
  fi
  export ATS_FFMPEG_BUILD_DIR="$BUILD_DIR"
  if [[ -n "${ATS_FIXTURE_MKV:-}" && -f "$ATS_FIXTURE_MKV" ]]; then
    export ATS_FIXTURE_MKV
  elif [[ -f /tmp/uid76681-ats/fixture.mkv ]]; then
    export ATS_FIXTURE_MKV=/tmp/uid76681-ats/fixture.mkv
  fi
else
  echo "ATS_SKIP_FFMPEG=1; skipped FFmpeg integration"
fi

python3 tests/audio_track_selector_check.py

echo "AUDIO_TRACK_SELECTOR_VERIFY_OK"
