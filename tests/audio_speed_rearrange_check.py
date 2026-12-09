#!/usr/bin/env python3
"""End-to-end acceptance checks for the ``speedrearrange`` audio component.

The component under test is the FFmpeg filter ``speedrearrange`` backed by the
bounded, thread-safe engine in ``libavfilter/audio_speed_rearrange.c``.

This script verifies, through the real transcoding pipeline (the built
``ffmpeg`` CLI):

* the three delivery speeds 0.25, 0.5 and 0.75 produce exactly the expected
  sample count / duration;
* periodic alignment markers keep the exact ``t_out = t_in / speed`` timeline
  (linear-fit slope) with bounded local grain error, i.e. no accumulated
  audio/video drift and no dropped synthesis blocks;
* zero / negative / NaN speeds are rejected observably (non-zero exit and an
  error message);
* processing time stays within 1.2x of the existing ``atempo`` implementation
  (chained ``atempo=0.5,atempo=0.5`` for the 0.25 case, which atempo cannot
  express in a single instance);
* optionally runs the native C API test and a one-hour pipeline pass.

Only the Python standard library is used.  A JSON report is written and the
process exits non-zero when any gate fails.
"""

from __future__ import annotations

import argparse
import array
import json
import math
import os
import statistics
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD = Path("/home/dev/build-74606")
RATE = 48000
MARKER_INTERVAL = 1
MARKER_BURST = 16
MARKER_AMP = 0.85
BED_AMP = 0.12
MARKER_THRESHOLD = 0.30
MARKER_WINDOW_SEC = 0.10
LOCAL_TOL_SAMPLES = 4000
SLOPE_TOL_REL = 1e-3
PERF_RATIO_LIMIT = 1.2


def resolve_binary(env_name: str, arg: str | None, default_name: str) -> str:
    if arg:
        return arg
    env_value = os.environ.get(env_name)
    if env_value:
        return env_value
    candidate = DEFAULT_BUILD / default_name
    if candidate.exists():
        return str(candidate)
    return default_name


def run_cmd(cmd: list[str], timeout: float | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
        check=False,
    )


def make_marker_wav(path: Path, seconds: int) -> None:
    """Write a mono 48 kHz s16 signal: 220 Hz bed plus a click each second."""
    total = seconds * RATE
    samples = array.array("h", [0]) * total

    for i in range(total):
        value = BED_AMP * math.sin(2.0 * math.pi * 220.0 * i / RATE)
        samples[i] = max(-32768, min(32767, int(round(value * 32767.0))))

    for marker in range(1, seconds):
        base = marker * RATE
        for k in range(MARKER_BURST):
            index = base + k
            if index >= total:
                continue
            envelope = 1.0 - k / MARKER_BURST
            click = MARKER_AMP * envelope * (1.0 if k % 2 == 0 else -1.0)
            samples[index] = max(
                -32768, min(32767, samples[index] + int(round(click * 32767.0)))
            )

    with wave.open(str(path), "wb") as writer:
        writer.setnchannels(1)
        writer.setsampwidth(2)
        writer.setframerate(RATE)
        writer.writeframes(samples.tobytes())


def wav_frame_count(path: Path) -> tuple[int, int]:
    with wave.open(str(path), "rb") as reader:
        return reader.getnframes(), reader.getframerate()


def decode_mono_f32(ffmpeg: str, path: Path) -> array.array:
    proc = subprocess.run(
        [
            ffmpeg,
            "-hide_banner",
            "-loglevel",
            "error",
            "-y",
            "-i",
            str(path),
            "-ac",
            "1",
            "-ar",
            str(RATE),
            "-f",
            "f32le",
            "-",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=600,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"decode failed for {path}: {proc.stderr.decode(errors='replace')[-2000:]}"
        )
    data = array.array("f")
    data.frombytes(proc.stdout)
    if sys.byteorder != "little":
        data.byteswap()
    return data


def marker_centroid(samples: array.array, expected: int) -> float | None:
    half = int(MARKER_WINDOW_SEC * RATE)
    begin = max(0, expected - half)
    end = min(len(samples), expected + half)

    peak = begin
    peak_value = 0.0
    for i in range(begin, end):
        magnitude = abs(samples[i])
        if magnitude > peak_value:
            peak_value = magnitude
            peak = i

    if peak_value < MARKER_THRESHOLD:
        return None

    begin = max(0, peak - 128)
    end = min(len(samples), peak + 128)
    weight_sum = 0.0
    position_sum = 0.0
    for i in range(begin, end):
        weight = float(samples[i]) * float(samples[i])
        weight_sum += weight
        position_sum += weight * i
    return position_sum / weight_sum if weight_sum > 0.0 else float(peak)


def longest_quiet_run(samples: array.array, threshold: float,
                      begin: int = 0, end: int | None = None) -> int:
    longest = 0
    current = 0
    if end is None:
        end = len(samples)
    for i in range(begin, end):
        value = samples[i]
        if abs(value) < threshold:
            current += 1
            longest = max(longest, current)
        else:
            current = 0
    return longest


def analyze_output(samples: array.array, seconds: int, speed: float) -> dict:
    detected: list[tuple[int, float]] = []
    max_error = 0.0

    for marker in range(1, seconds):
        expected = int(round(marker * RATE / speed))
        position = marker_centroid(samples, expected)
        if position is None:
            continue
        detected.append((marker, position / RATE))
        max_error = max(max_error, abs(position - expected))

    slope = 0.0
    if len(detected) >= 2:
        count = len(detected)
        mean_x = sum(m for m, _ in detected) / count
        mean_y = sum(t for _, t in detected) / count
        numerator = sum((m - mean_x) * (t - mean_y) for m, t in detected)
        denominator = sum((m - mean_x) ** 2 for m, _ in detected)
        slope = numerator / denominator if denominator else 0.0

    rms = math.sqrt(sum(float(v) * float(v) for v in samples) / max(1, len(samples)))
    # Exclude the first/last 50 ms: the Hann grain envelope gives the stream
    # a short natural fade-in/out at the material boundaries.  The continuity
    # gate targets internal dropouts (the "frame-skip stutter" complaint).
    boundary = RATE // 20
    quiet_run_interior = longest_quiet_run(
        samples, 0.003, boundary, max(boundary, len(samples) - boundary))
    quiet_run_all = longest_quiet_run(samples, 0.003)

    return {
        "markers_found": len(detected),
        "markers_expected": seconds - 1,
        "max_local_error_samples": round(max_error, 1),
        "max_local_error_ms": round(max_error / RATE * 1000.0, 2),
        "timeline_slope": round(slope, 7),
        "expected_slope": round(1.0 / speed, 7),
        "rms": round(rms, 5),
        "longest_quiet_run_interior_samples": quiet_run_interior,
        "longest_quiet_run_all_samples": quiet_run_all,
        "output_samples": len(samples),
    }


def check_speed(ffmpeg: str, source_wav: Path, workdir: Path,
                seconds: int, speed: float) -> dict:
    output_wav = workdir / f"e2e-{speed:g}.wav"
    cmd = [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(source_wav),
        "-af", f"speedrearrange=speed={speed:g}",
        "-c:a", "pcm_s16le",
        str(output_wav),
    ]
    started = time.perf_counter()
    proc = run_cmd(cmd, timeout=900)
    elapsed = time.perf_counter() - started

    result: dict = {
        "speed": speed,
        "cli_elapsed_s": round(elapsed, 4),
        "exit_code": proc.returncode,
        "stderr_tail": proc.stderr[-800:],
        "passed": False,
    }
    if proc.returncode != 0:
        return result

    frames, rate = wav_frame_count(output_wav)
    expected_frames = int(round(seconds * RATE / speed))
    result["output_frames"] = frames
    result["expected_frames"] = expected_frames
    result["duration_error_samples"] = frames - expected_frames

    samples = decode_mono_f32(ffmpeg, output_wav)
    analysis = analyze_output(samples, seconds, speed)
    result["analysis"] = analysis

    slope_error = abs(analysis["timeline_slope"] - 1.0 / speed)
    gates = {
        "exact_duration": abs(frames - expected_frames) <= 2,
        "all_markers": analysis["markers_found"] == analysis["markers_expected"],
        "local_marker_tolerance": analysis["max_local_error_samples"] <= LOCAL_TOL_SAMPLES,
        "no_slope_drift": slope_error <= SLOPE_TOL_REL * (1.0 / speed),
        "continuous_energy": analysis["rms"] > 0.02,
        "no_internal_quiet_gap":
            analysis["longest_quiet_run_interior_samples"] <= 512,
    }
    result["gates"] = gates
    result["passed"] = all(gates.values())
    return result


def ensure_perf_source(ffmpeg: str, path: Path, seconds: int = 300) -> None:
    if path.exists() and path.stat().st_size > 1_000_000:
        return
    proc = run_cmd([
        ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "lavfi", "-i", f"sine=frequency=300:sample_rate={RATE}:duration={seconds}",
        "-ac", "1", "-c:a", "pcm_s16le", str(path),
    ], timeout=600)
    if proc.returncode != 0:
        raise RuntimeError(f"perf source generation failed: {proc.stderr[-2000:]}")


def time_filter(ffmpeg: str, source: Path, af: str, runs: int) -> dict:
    timings = []
    last_stderr = ""
    for _ in range(runs):
        started = time.perf_counter()
        proc = run_cmd([
            ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
            "-i", str(source), "-af", af,
            "-c:a", "pcm_f32le", "-f", "null", "-",
        ], timeout=900)
        timings.append(time.perf_counter() - started)
        last_stderr = proc.stderr[-500:]
        if proc.returncode != 0:
            return {"ok": False, "stderr": last_stderr, "timings": timings}
    return {"ok": True, "timings": timings, "median_s": round(statistics.median(timings), 4)}


def perf_benchmark(ffmpeg: str, workdir: Path, rates: list[float], runs: int) -> dict:
    source = workdir / "perf-300s.wav"
    ensure_perf_source(ffmpeg, source)

    baselines = {
        0.25: "atempo=0.5,atempo=0.5",
        0.5: "atempo=0.5",
        0.75: "atempo=0.75",
    }
    report = {}
    all_passed = True
    for speed in rates:
        baseline_af = baselines.get(speed, f"atempo={speed:g}")
        baseline = time_filter(ffmpeg, source, baseline_af, runs)
        ours = time_filter(ffmpeg, source, f"speedrearrange=speed={speed:g}", runs)
        entry = {"baseline_filter": baseline_af, "baseline": baseline, "ours": ours}
        if baseline.get("ok") and ours.get("ok"):
            ratio = ours["median_s"] / baseline["median_s"]
            entry["ratio_ours_over_existing"] = round(ratio, 4)
            entry["within_1_2x"] = ratio <= PERF_RATIO_LIMIT
            all_passed = all_passed and entry["within_1_2x"]
        else:
            entry["within_1_2x"] = False
            all_passed = False
        report[f"{speed:g}"] = entry
    report["passed"] = all_passed
    report["limit"] = PERF_RATIO_LIMIT
    return report


def cli_rejection(ffmpeg: str, source_wav: Path) -> dict:
    cases = [
        ("zero", "speedrearrange=speed=0", "finite positive"),
        ("negative", "speedrearrange=speed=-0.5", "finite positive"),
        ("nan", "speedrearrange=speed=nan", None),
    ]
    report = {}
    all_passed = True
    for label, af, expect in cases:
        proc = run_cmd([
            ffmpeg, "-hide_banner", "-y", "-i", str(source_wav),
            "-af", af, "-f", "null", "-",
        ], timeout=120)
        observable = proc.returncode != 0
        message_ok = expect is None or expect in proc.stderr
        passed = observable and message_ok
        all_passed = all_passed and passed
        report[label] = {
            "exit_code": proc.returncode,
            "rejected_observably": observable,
            "message_contains": expect,
            "message_ok": message_ok,
            "stderr_tail": proc.stderr[-600:],
            "passed": passed,
        }
    report["passed"] = all_passed
    return report


def run_api_test(api_bin: str | None) -> dict:
    if not api_bin:
        return {"skipped": True}
    path = Path(api_bin)
    if not path.exists():
        return {"skipped": True, "reason": f"missing {api_bin}"}
    started = time.perf_counter()
    proc = subprocess.run([str(path)], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, timeout=3600, check=False)
    output = proc.stdout or ""
    return {
        "binary": str(path),
        "exit_code": proc.returncode,
        "elapsed_s": round(time.perf_counter() - started, 2),
        "passed": proc.returncode == 0 and "API-AUDIO-SPEED-REARRANGE: PASS" in output,
        "summary": next((line for line in output.splitlines()
                         if "checks," in line), ""),
        "tail": output[-1500:],
    }


def long_pipeline(ffmpeg: str, hours: float, speed: float) -> dict:
    seconds = int(hours * 3600)
    started = time.perf_counter()
    proc = run_cmd([
        ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "lavfi", "-i",
        f"sine=frequency=440:sample_rate={RATE}:duration={seconds}",
        "-af", f"speedrearrange=speed={speed:g}",
        "-c:a", "pcm_f32le", "-f", "null", "-",
    ], timeout=seconds * 4 + 600)
    elapsed = time.perf_counter() - started
    return {
        "hours": hours,
        "speed": speed,
        "exit_code": proc.returncode,
        "elapsed_s": round(elapsed, 2),
        "realtime_factor_input": round(seconds / max(elapsed, 1e-6), 1),
        "stderr_tail": proc.stderr[-800:],
        "passed": proc.returncode == 0,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default=None)
    parser.add_argument("--duration", type=int, default=60,
                        help="marker material length in seconds for E2E checks")
    parser.add_argument("--rates", default="0.25,0.5,0.75")
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--report", default=str(
        REPO_ROOT / "artifacts" / "verify" / "audio-speed-rearrange-report.json"))
    parser.add_argument("--api-test", default=None)
    parser.add_argument("--long-hours", type=float, default=0.0)
    parser.add_argument("--skip-perf", action="store_true")
    parser.add_argument("--skip-api", action="store_true")
    args = parser.parse_args()

    ffmpeg = resolve_binary("FFMPEG", args.ffmpeg, "ffmpeg")
    api_bin = None if args.skip_api else resolve_binary(
        "ASR_API_TEST", args.api_test,
        "tests/api/api-audio-speed-rearrange-test")
    if api_bin == "tests/api/api-audio-speed-rearrange-test":
        api_bin = str(DEFAULT_BUILD / api_bin)

    rates = [float(item) for item in args.rates.split(",") if item.strip()]
    report: dict = {
        "tool": "tests/audio_speed_rearrange_check.py",
        "ffmpeg": ffmpeg,
        "duration_seconds": args.duration,
        "rates": rates,
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
    }
    failures: list[str] = []

    with tempfile.TemporaryDirectory(prefix="asr-e2e-") as temp_dir:
        workdir = Path(temp_dir)
        source_wav = workdir / f"markers-{args.duration}s.wav"
        print(f"[1/5] generating {args.duration}s marker source: {source_wav}")
        make_marker_wav(source_wav, args.duration)

        print("[2/5] end-to-end speed checks")
        speed_results = {}
        for speed in rates:
            print(f"  - speed={speed:g}")
            result = check_speed(ffmpeg, source_wav, workdir,
                                 args.duration, speed)
            speed_results[f"{speed:g}"] = result
            if not result.get("passed"):
                failures.append(f"speed {speed:g} failed: {result.get('gates')}")
                print(f"    FAIL gates={result.get('gates')} "
                      f"analysis={result.get('analysis')} stderr={result.get('stderr_tail')[-300:]}")
            else:
                analysis = result["analysis"]
                print(f"    OK frames={result['output_frames']} "
                      f"markers={analysis['markers_found']}/{analysis['markers_expected']} "
                      f"max_err={analysis['max_local_error_ms']}ms "
                      f"slope={analysis['timeline_slope']} "
                      f"interior_quiet={analysis['longest_quiet_run_interior_samples']}")
        report["speed_checks"] = speed_results

        print("[3/5] observable rejection of invalid speeds")
        rejection = cli_rejection(ffmpeg, source_wav)
        report["rejection"] = rejection
        print(f"  rejection passed={rejection['passed']}")
        if not rejection["passed"]:
            failures.append("CLI rejection cases failed")

        if not args.skip_perf:
            print(f"[4/5] performance vs existing atempo (median of {args.runs})")
            perf = perf_benchmark(ffmpeg, workdir, rates, args.runs)
            report["performance"] = perf
            for label, entry in perf.items():
                if label in ("passed", "limit"):
                    continue
                ratio = entry.get("ratio_ours_over_existing")
                print(f"  speed={label}: ours={entry['ours'].get('median_s')}s "
                      f"existing={entry['baseline'].get('median_s')}s "
                      f"ratio={ratio} limit={PERF_RATIO_LIMIT} "
                      f"ok={entry.get('within_1_2x')}")
            if not perf.get("passed"):
                failures.append("performance gate (>1.2x vs atempo)")
        else:
            report["performance"] = {"skipped": True}

        print("[5/5] native API test")
        api_report = run_api_test(api_bin)
        report["api_test"] = api_report
        if api_report.get("skipped"):
            print(f"  skipped: {api_report.get('reason', '')}")
        else:
            print(f"  exit={api_report['exit_code']} {api_report['summary']} "
                  f"passed={api_report['passed']}")
            if not api_report["passed"]:
                failures.append("native API test failed")

        if args.long_hours > 0:
            print(f"[extra] {args.long_hours}h pipeline run at speed=0.5")
            long_report = long_pipeline(ffmpeg, args.long_hours, 0.5)
            report["long_pipeline"] = long_report
            print(f"  exit={long_report['exit_code']} elapsed={long_report['elapsed_s']}s "
                  f"realtime_factor={long_report['realtime_factor_input']}")
            if not long_report["passed"]:
                failures.append("long pipeline run failed")

    report["passed"] = not failures
    report["failures"] = failures

    report_path = Path(args.report)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, indent=2, ensure_ascii=False))
    print(f"\nreport written to {report_path}")
    if failures:
        print("RESULT: FAIL")
        for failure in failures:
            print(f"  - {failure}")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
