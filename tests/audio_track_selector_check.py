#!/usr/bin/env python3
"""Acceptance and performance checks for the audio track selector component.

This script builds the dependency-free C17 selector and its native API test in
several configurations, runs functional/concurrency checks under ASan/UBSan
and TSan, and records the 1.05x performance gate.  It can also run the
FFmpeg API/FATE integration when ATS_FFMPEG_BUILD_DIR points to a configured
out-of-tree FFmpeg build.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
ARTIFACT_DIR = ROOT / "artifacts" / "verify"
WORK_DIR = Path(os.environ.get("ATS_CHECK_WORKDIR", "/tmp/audio-track-selector-check"))
CC = os.environ.get("CC", "gcc")

CORE_SOURCE = ROOT / "libavformat" / "audio_track_selector.c"
TEST_SOURCE = ROOT / "tests" / "api" / "api-audio-track-select-test.c"

COMMON_FLAGS = [
    CC,
    "-std=c17",
    "-Wall",
    "-Wextra",
    "-Wshadow",
    "-Wconversion",
    "-Werror",
    "-D_POSIX_C_SOURCE=200809L",
    "-DATS_DISABLE_AV_ADAPTER",
    "-DATS_ENABLE_PTHREAD",
    "-I",
    str(ROOT),
]


def run_command(command: list[str], log_path: Path | None = None,
                env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    print("+", " ".join(command), flush=True)
    completed = subprocess.run(
        command,
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        env={**os.environ, **(env or {})},
        check=False,
    )
    output = completed.stdout or ""
    if log_path is not None:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text(output, encoding="utf-8")
    if completed.returncode != 0:
        print(output[-8000:], file=sys.stderr)
        raise SystemExit(f"command failed ({completed.returncode}): {' '.join(command)}")
    return completed


def build_binary(output: Path, extra_flags: list[str]) -> Path:
    run_command(
        COMMON_FLAGS
        + extra_flags
        + [str(TEST_SOURCE), str(CORE_SOURCE), "-lpthread", "-o", str(output)]
    )
    return output


def require_pass(output: str, label: str) -> None:
    if "AUDIO_TRACK_SELECTOR_TEST: RESULT: PASS" not in output:
        print(output[-8000:])
        raise SystemExit(f"{label} did not report PASS")
    for marker in (
        "ERROR: AddressSanitizer",
        "runtime error:",
        "WARNING: ThreadSanitizer",
        "ThreadSanitizer: data race",
    ):
        if marker in output:
            raise SystemExit(f"{label} contains sanitizer marker: {marker}")


def main() -> int:
    ARTIFACT_DIR.mkdir(parents=True, exist_ok=True)
    WORK_DIR.mkdir(parents=True, exist_ok=True)

    functional_binary = build_binary(WORK_DIR / "ats-test", ["-O2"])
    functional = run_command(
        [str(functional_binary)],
        ARTIFACT_DIR / "audio-track-selector-test.log",
    )
    require_pass(functional.stdout, "functional test")

    asan_binary = build_binary(
        WORK_DIR / "ats-asan",
        ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"],
    )
    asan = run_command(
        [str(asan_binary)],
        ARTIFACT_DIR / "audio-track-selector-asan.log",
    )
    require_pass(asan.stdout, "ASan/UBSan")

    tsan_binary = build_binary(
        WORK_DIR / "ats-tsan",
        ["-O1", "-g", "-fsanitize=thread", "-fno-omit-frame-pointer"],
    )
    tsan = run_command(
        [str(tsan_binary)],
        ARTIFACT_DIR / "audio-track-selector-tsan.log",
        env={"ATS_THREAD_ITERATIONS": "20000"},
    )
    require_pass(tsan.stdout, "TSan")

    benchmark_binary = build_binary(
        WORK_DIR / "ats-bench",
        ["-O3", "-DNDEBUG"],
    )
    benchmark = run_command(
        [str(benchmark_binary), "--bench-strict"],
        ARTIFACT_DIR / "audio-track-selector-bench.log",
    )
    output = benchmark.stdout
    reference_match = re.search(r"reference_cycle_ratio=([0-9]+(?:\.[0-9]+)?)", output)
    legacy_match = re.search(r"legacy_cycle_ratio=([0-9]+(?:\.[0-9]+)?)", output)
    new_cycles_match = re.search(r"new_median_cycles=(\d+)", output)
    reference_cycles_match = re.search(r"reference_median_cycles=(\d+)", output)
    if not reference_match or not legacy_match:
        raise SystemExit("benchmark summary missing ratio fields")

    report = {
        "component": "libavformat/audio_track_selector",
        "threshold_ratio": 1.05,
        "reference_implementation": "straightforward same-policy string selector",
        "reference_cycle_ratio": float(reference_match.group(1)),
        "legacy_ffmpeg_style_scalar_ratio_informational": float(legacy_match.group(1)),
        "new_median_cycles_per_decision": int(new_cycles_match.group(1)) if new_cycles_match else None,
        "reference_median_cycles_per_decision": int(reference_cycles_match.group(1)) if reference_cycles_match else None,
        "pass": float(reference_match.group(1)) <= 1.05,
        "functional_checks": int(
            re.search(r"checks=(\d+) failures=0", functional.stdout).group(1)
        ) if re.search(r"checks=(\d+) failures=0", functional.stdout) else None,
        "sanitizers": ["address", "undefined", "thread"],
    }
    report_path = ARTIFACT_DIR / "audio-track-selector-report.json"
    report_path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n",
                            encoding="utf-8")
    print(json.dumps(report, indent=2, ensure_ascii=False))
    if not report["pass"]:
        raise SystemExit("performance gate failed")

    build_dir = os.environ.get("ATS_FFMPEG_BUILD_DIR")
    if build_dir:
        build_path = Path(build_dir)
        run_command(
            ["make", "-C", str(build_path), "fate-api-audio-track-select"],
            ARTIFACT_DIR / "fate-api-audio-track-select.log",
        )
        ffmpeg_test = build_path / "tests" / "api" / "api-audio-track-select-test"
        env = {}
        fixture = os.environ.get("ATS_FIXTURE_MKV")
        if fixture:
            env["ATS_FIXTURE_MKV"] = fixture
        integration = run_command(
            [str(ffmpeg_test)],
            ARTIFACT_DIR / "api-test-ffmpeg.log",
            env=env,
        )
        require_pass(integration.stdout, "FFmpeg API integration")

    print(f"AUDIO_TRACK_SELECTOR_CHECK: PASS report={report_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
