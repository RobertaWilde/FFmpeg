#!/usr/bin/env python3
"""End-to-end check for tools/avsync_align.py.

The generator creates one white video marker and one audio click per second.
Video frames are generated on a 30 fps clock but fed to FFmpeg with
``-framerate 30000/1001``, reproducing a constant-rate clock mismatch that
grows linearly with recording time.  The checker measures marker and click
timestamps, groups the resulting offsets into time segments, aligns the files
with tools/avsync_align.py, and compares stream-copy merge cost with a direct
merge.

Example:

    FFMPEG=/home/dev/build-80376/ffmpeg \
    FFPROBE=/home/dev/build-80376/ffprobe \
    python3 tests/avsync_align_check.py --duration 60 --segment-seconds 10

For the one-hour model and media chain:

    python3 tests/avsync_align_check.py --duration 3600 --width 16 \
        --height 16 --runs 1 --segment-seconds 60 \
        --work-dir /home/dev/build-80376/check-work \
        --report artifacts/verify/avsync-align-1h.json
"""

from __future__ import annotations

import argparse
import array
import csv
import json
import math
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path
from typing import Any


ROOT = Path(__file__).resolve().parents[1]


def run_command(command: list[str]) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        command, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode != 0:
        raise RuntimeError(
            f"command failed ({result.returncode}): {' '.join(command)}\n"
            f"{result.stderr[-4000:]}")
    return result


def make_case(work: Path, duration: int, fps: int, width: int,
              height: int, sample_rate: int = 48000) -> tuple[Path, Path]:
    frame_count = duration * fps
    event_frames = {second * fps for second in range(duration)}
    yuv_path = work / "markers.yuv"
    wav_path = work / "clicks.wav"
    chroma_size = (width // 2) * (height // 2)
    neutral_chroma = bytes([128]) * chroma_size
    flash_chroma = bytes([128]) * chroma_size
    normal_chroma = bytes([96]) * chroma_size

    with yuv_path.open("wb") as output:
        for frame_index in range(frame_count):
            flash = frame_index in event_frames
            luma = 255 if flash else 40 + (frame_index % 16)
            output.write(bytes([luma]) * (width * height))
            output.write(neutral_chroma)
            output.write(flash_chroma if flash else normal_chroma)

    samples = array.array("h", [0]) * (duration * sample_rate)
    click_length = int(0.025 * sample_rate)
    for second in range(duration):
        start = second * sample_rate
        for offset in range(click_length):
            index = start + offset
            if index >= len(samples):
                break
            envelope = math.exp(-offset / (0.004 * sample_rate))
            value = int(round(
                0.75 * envelope *
                math.sin(2 * math.pi * 1000 * offset / sample_rate) * 32767))
            samples[index] = max(-32768, min(32767, samples[index] + value))

    with wave.open(str(wav_path), "wb") as output:
        output.setnchannels(1)
        output.setsampwidth(2)
        output.setframerate(sample_rate)
        output.writeframes(samples.tobytes())

    return yuv_path, wav_path


def encode_drifted_video(ffmpeg: str, yuv: Path, output: Path,
                         width: int, height: int) -> None:
    run_command([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pixel_format", "yuv420p",
        "-video_size", f"{width}x{height}",
        "-framerate", "30000/1001",
        "-i", str(yuv), "-an", "-c:v", "ffv1",
        "-fps_mode", "passthrough", str(output),
    ])


def encode_audio(ffmpeg: str, wav: Path, output: Path) -> None:
    run_command([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-i", str(wav), "-c:a", "aac", "-ar", "48000",
        "-b:a", "96k", "-f", "matroska", str(output),
    ])


def direct_merge_command(ffmpeg: str, video: Path, audio: Path,
                         output: Path) -> list[str]:
    return [
        ffmpeg, "-hide_banner", "-nostdin", "-y", "-loglevel", "error",
        "-i", str(video), "-i", str(audio),
        "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", str(output),
    ]


def detect_video_events(ffmpeg: str, media: Path, work: Path) -> list[float]:
    metadata = work / "video-metadata.txt"
    raw_video = work / "decoded-video.yuv"
    run_command([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-i", str(media),
        "-vf", f"signalstats,metadata=mode=print:file={metadata}",
        "-an", "-pix_fmt", "yuv420p", "-f", "rawvideo", str(raw_video),
    ])

    frames: list[tuple[int, float, float]] = []
    frame_number = 0
    pts_time: float | None = None
    for line in metadata.read_text(errors="replace").splitlines():
        match = re.search(r"frame:\s*(\d+)\s+pts:\s*\S+\s+pts_time:(\S+)", line)
        if match:
            frame_number = int(match.group(1))
            pts_time = float(match.group(2))
            continue
        match = re.search(r"lavfi\.signalstats\.YAVG=([0-9.]+)", line)
        if match and pts_time is not None:
            frames.append((frame_number, pts_time, float(match.group(1))))
            pts_time = None

    if not frames:
        raise RuntimeError("no signalstats video frames")
    brightness = sorted(value for _, _, value in frames)
    background = brightness[len(brightness) // 2]
    threshold = max(180.0, background + 80.0)
    hits = [(number, pts, value) for number, pts, value in frames
            if value >= threshold]
    groups: list[list[tuple[int, float, float]]] = []
    for hit in hits:
        if not groups or hit[0] > groups[-1][-1][0] + 1:
            groups.append([hit])
        else:
            groups[-1].append(hit)
    return [max(group, key=lambda item: item[2])[1] for group in groups]


def detect_audio_events(ffmpeg: str, media: Path, work: Path,
                        sample_rate: int = 48000) -> list[float]:
    wav_path = work / "decoded-audio.wav"
    run_command([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-i", str(media), "-map", "0:a:0", "-ac", "1",
        "-ar", str(sample_rate), "-f", "wav", str(wav_path),
    ])
    with wave.open(str(wav_path), "rb") as handle:
        data = handle.readframes(handle.getnframes())
    samples = array.array("h")
    samples.frombytes(data)
    if sys.byteorder != "little":
        samples.byteswap()

    window_samples = int(0.005 * sample_rate)
    energies: list[tuple[float, float]] = []
    for start in range(0, max(0, len(samples) - window_samples), window_samples):
        window = samples[start:start + window_samples]
        rms = math.sqrt(sum(value * value for value in window) / len(window))
        energies.append((start / sample_rate, rms))

    peak = max((rms for _, rms in energies), default=0.0)
    threshold = max(1000.0, peak * 0.45)
    events: list[float] = []
    last_group_end = -10
    for index, (_, energy) in enumerate(energies):
        if energy < threshold or index <= last_group_end + 3:
            continue
        end = min(index + 5, len(energies))
        best = max(range(index, end), key=lambda item: energies[item][1])
        events.append(energies[best][0])
        last_group_end = best
    return events


def measure_sync(ffmpeg: str, media: Path, work: Path,
                 fps: int, expected_events: int) -> dict[str, Any]:
    video_events = detect_video_events(ffmpeg, media, work)
    audio_events = detect_audio_events(ffmpeg, media, work)
    count = min(len(video_events), len(audio_events), expected_events)
    offsets = [video_events[index] - audio_events[index]
                for index in range(count)]
    reference_times = audio_events[:count]
    max_abs = max((abs(value) for value in offsets), default=None)
    slope = None
    if count >= 2:
        slope = (offsets[-1] - offsets[0]) / (count - 1)
    return {
        "video_events": len(video_events),
        "audio_events": len(audio_events),
        "matched": count,
        "first_offset_s": offsets[0] if offsets else None,
        "last_offset_s": offsets[-1] if offsets else None,
        "max_abs_offset_s": max_abs,
        "max_abs_frames": None if max_abs is None else max_abs * fps,
        "linear_slope_s_per_event": slope,
        "offsets_s": offsets,
        "reference_times_s": reference_times,
    }


def build_event_segments(offsets: list[float], reference_times: list[float],
                         segment_seconds: float, fps: int,
                         threshold_frames: float) -> list[dict[str, Any]]:
    groups: dict[int, list[tuple[float, float]]] = {}
    for offset, reference_time in zip(offsets, reference_times):
        index = (int(reference_time // segment_seconds)
                 if segment_seconds > 0 else 0)
        groups.setdefault(index, []).append((reference_time, offset))

    rows: list[dict[str, Any]] = []
    for index in sorted(groups):
        items = groups[index]
        segment_offsets = [offset for _, offset in items]
        max_abs_offset = max(abs(offset) for offset in segment_offsets)
        slope = None
        if len(items) >= 2:
            slope = ((segment_offsets[-1] - segment_offsets[0]) /
                     (len(items) - 1))
        max_frames = max_abs_offset * fps
        rows.append({
            "segment_index": index,
            "start_s": round(index * segment_seconds, 3),
            "end_s": round((index + 1) * segment_seconds, 3),
            "event_count": len(items),
            "first_offset_s": round(segment_offsets[0], 6),
            "last_offset_s": round(segment_offsets[-1], 6),
            "max_abs_offset_s": round(max_abs_offset, 6),
            "max_abs_frames": round(max_frames, 3),
            "slope_s_per_event": None if slope is None else round(slope, 8),
            "threshold_frames": threshold_frames,
            "within_threshold": max_frames <= threshold_frames + 1e-9,
        })
    return rows


def segment_summary(rows: list[dict[str, Any]]) -> dict[str, Any]:
    exceeding = [row for row in rows if not row["within_threshold"]]
    worst = max(rows, key=lambda row: row["max_abs_frames"], default=None)
    return {
        "segment_count": len(rows),
        "exceeding_count": len(exceeding),
        "first_exceed_segment": exceeding[0] if exceeding else None,
        "worst_segment": worst,
    }


def write_segment_csv(path: Path,
                      chain_rows: dict[str, list[dict[str, Any]]]) -> None:
    fieldnames = [
        "chain", "segment_index", "start_s", "end_s", "event_count",
        "first_offset_s", "last_offset_s", "max_abs_offset_s",
        "max_abs_frames", "slope_s_per_event", "threshold_frames",
        "within_threshold",
    ]
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames,
                                extrasaction="ignore")
        writer.writeheader()
        for chain, rows in chain_rows.items():
            for row in rows:
                writer.writerow({"chain": chain, **row})


def time_command(command: list[str]) -> float:
    started = time.perf_counter()
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    elapsed = time.perf_counter() - started
    if result.returncode != 0:
        raise RuntimeError(result.stderr[-2000:])
    return elapsed


def benchmark_pair(baseline_command: list[str],
                   aligned_command: list[str],
                   runs: int) -> dict[str, dict[str, Any]]:
    for command in (baseline_command, aligned_command):
        time_command(command)

    baseline_times: list[float] = []
    aligned_times: list[float] = []
    for index in range(runs):
        if index % 2 == 0:
            baseline_times.append(time_command(baseline_command))
            aligned_times.append(time_command(aligned_command))
        else:
            aligned_times.append(time_command(aligned_command))
            baseline_times.append(time_command(baseline_command))

    def stats(times: list[float]) -> dict[str, Any]:
        return {
            "runs": runs,
            "median_s": statistics.median(times),
            "min_s": min(times),
            "max_s": max(times),
            "times_s": times,
            "paired_alternating": True,
            "warmup_runs": 1,
        }

    return {
        "baseline_copy": stats(baseline_times),
        "aligned_copy_with_itsscale": stats(aligned_times),
        "pair_ratios_aligned_over_baseline": [
            aligned / baseline
            for aligned, baseline in zip(aligned_times, baseline_times)
            if baseline > 0
        ],
        "median_paired_runtime_ratio": statistics.median([
            aligned / baseline
            for aligned, baseline in zip(aligned_times, baseline_times)
            if baseline > 0
        ]),
    }


def resolve_executable(value: str | None, env_name: str) -> str:
    resolved = value or os.environ.get(env_name) or shutil.which(
        env_name.lower())
    if not resolved or not Path(resolved).is_file():
        raise SystemExit(
            f"{env_name} executable is required; pass --{env_name.lower()}")
    return resolved


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duration", type=int, default=60)
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--width", type=int, default=128)
    parser.add_argument("--height", type=int, default=96)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--segment-seconds", type=float, default=60.0)
    parser.add_argument("--threshold-frames", type=float, default=1.0)
    parser.add_argument("--ffmpeg", default=None)
    parser.add_argument("--ffprobe", default=None)
    parser.add_argument("--tool", type=Path,
                        default=ROOT / "tools" / "avsync_align.py")
    parser.add_argument("--report", type=Path,
                        default=ROOT / "artifacts" / "avsync-align-check.json")
    parser.add_argument("--segment-csv", type=Path, default=None)
    parser.add_argument("--work-dir", type=Path, default=None)
    parser.add_argument("--keep-work", action="store_true")
    args = parser.parse_args()

    if (args.duration < 2 or args.fps <= 0 or args.width < 16 or
            args.height < 16 or args.segment_seconds <= 0 or
            args.threshold_frames <= 0 or args.runs < 1):
        print("invalid check arguments", file=sys.stderr)
        return 2
    ffmpeg = resolve_executable(args.ffmpeg, "FFMPEG")
    ffprobe = resolve_executable(args.ffprobe, "FFPROBE")
    if not args.tool.is_file():
        print(f"alignment tool not found: {args.tool}", file=sys.stderr)
        return 2

    if args.work_dir:
        args.work_dir.mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix="avsync-check-", dir=args.work_dir))
    else:
        work = Path(tempfile.mkdtemp(prefix="avsync-check-"))

    try:
        yuv_path, wav_path = make_case(
            work, args.duration, args.fps, args.width, args.height)
        drifted_video = work / "video-drift.mkv"
        audio_file = work / "audio-processed.mka"
        baseline_output = work / "merged-baseline.mkv"
        fixed_output = work / "merged-aligned.mkv"
        tool_report_path = work / "tool-report.json"
        tool_locate_path = work / "tool-locate.json"
        baseline_measure_dir = work / "baseline-measure"
        fixed_measure_dir = work / "fixed-measure"
        baseline_measure_dir.mkdir()
        fixed_measure_dir.mkdir()

        encode_drifted_video(
            ffmpeg, yuv_path, drifted_video, args.width, args.height)
        encode_audio(ffmpeg, wav_path, audio_file)

        baseline_command = direct_merge_command(
            ffmpeg, drifted_video, audio_file, baseline_output)
        run_command(baseline_command)
        baseline_measure = measure_sync(
            ffmpeg, baseline_output, baseline_measure_dir,
            args.fps, args.duration)
        baseline_offsets = baseline_measure.pop("offsets_s")
        baseline_reference_times = baseline_measure.pop("reference_times_s")
        baseline_segments = build_event_segments(
            baseline_offsets, baseline_reference_times,
            args.segment_seconds, args.fps, args.threshold_frames)

        tool_command = [
            sys.executable, str(args.tool), "merge",
            "--video", str(drifted_video), "--audio", str(audio_file),
            "--output", str(fixed_output), "--correct", "auto",
            "--overwrite", "--ffmpeg-path", ffmpeg,
            "--ffprobe-path", ffprobe, "--report", str(tool_report_path),
        ]
        run_command(tool_command)
        tool_data = json.loads(tool_report_path.read_text(encoding="utf-8"))

        fixed_measure = measure_sync(
            ffmpeg, fixed_output, fixed_measure_dir,
            args.fps, args.duration)
        aligned_offsets = fixed_measure.pop("offsets_s")
        aligned_reference_times = fixed_measure.pop("reference_times_s")
        aligned_segments = build_event_segments(
            aligned_offsets, aligned_reference_times,
            args.segment_seconds, args.fps, args.threshold_frames)

        locate_command = [
            sys.executable, str(args.tool), "locate",
            "--video", str(drifted_video), "--audio", str(audio_file),
            "--correct", "auto",
            "--segment-seconds", str(args.segment_seconds),
            "--max-deviation-frames", str(args.threshold_frames),
            "--fps", str(args.fps),
            "--ffmpeg-path", ffmpeg,
            "--ffprobe-path", ffprobe,
            "--report", str(tool_locate_path),
        ]
        run_command(locate_command)
        tool_locate = json.loads(tool_locate_path.read_text(encoding="utf-8"))

        selftest = json.loads(run_command([
            sys.executable, str(args.tool), "selftest"]).stdout)

        benchmarks = benchmark_pair(
            baseline_command, tool_data["command"], args.runs)
        baseline_benchmark = benchmarks["baseline_copy"]
        aligned_benchmark = benchmarks["aligned_copy_with_itsscale"]
        runtime_ratio = (aligned_benchmark["median_s"] /
                         baseline_benchmark["median_s"])
        paired_ratio = benchmarks["median_paired_runtime_ratio"]

        segment_csv = (args.segment_csv or
                       args.report.with_name(args.report.stem +
                                             ".segments.csv"))
        write_segment_csv(segment_csv, {
            "baseline": baseline_segments,
            "aligned": aligned_segments,
        })
        tool_locate_report = args.report.with_name(
            args.report.stem + ".tool-locate.json")
        tool_locate_report.parent.mkdir(parents=True, exist_ok=True)
        tool_locate_report.write_text(
            json.dumps(tool_locate, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")

        baseline_summary = segment_summary(baseline_segments)
        aligned_summary = segment_summary(aligned_segments)
        baseline_frames = baseline_measure["max_abs_frames"] or 0.0
        aligned_frames = fixed_measure["max_abs_frames"] or 0.0
        matched_ok = (baseline_measure["matched"] >= args.duration - 1 and
                      fixed_measure["matched"] >= args.duration - 1)
        reproduction_ok = (baseline_frames > args.threshold_frames and
                           baseline_summary["exceeding_count"] > 0)
        alignment_ok = (aligned_frames <= args.threshold_frames + 1e-6 and
                        aligned_summary["exceeding_count"] == 0)
        tool_localization_ok = (
            tool_locate.get("diagnosis_status") == "drift_localized" and
            tool_locate["localization"]["first_exceed_segment_index"]
            is not None)
        selftest_ok = (
            selftest.get("status") == "ok" and
            selftest.get("one_hour_linear_residual_frames_at_30fps") == 0.0)
        overhead_ok = runtime_ratio <= 1.1
        passed = (matched_ok and reproduction_ok and alignment_ok and
                  tool_localization_ok and selftest_ok and overhead_ok)

        report = {
            "uid": "80376",
            "requirements": {
                "max_abs_deviation_frames": args.threshold_frames,
                "runtime_ratio_limit": 1.1,
                "one_hour_cumulative_drift": "linear model residual 0 frames",
                "segment_localization": f"{args.segment_seconds:g}s bins",
            },
            "case": {
                "duration_s": args.duration,
                "fps": args.fps,
                "width": args.width,
                "height": args.height,
                "drift": "30 fps-generated frames tagged as 30000/1001",
                "workdir": str(work),
            },
            "baseline": baseline_measure,
            "aligned": fixed_measure,
            "segments": {
                "segment_seconds": args.segment_seconds,
                "csv": str(segment_csv),
                "baseline": baseline_summary,
                "aligned": aligned_summary,
                "baseline_rows": baseline_segments,
                "aligned_rows": aligned_segments,
            },
            "tool_diagnosis": {
                "report": str(tool_locate_report),
                "diagnosis_status": tool_locate.get("diagnosis_status"),
                "localization": tool_locate.get("localization"),
                "summary": tool_locate.get("summary"),
                "clock_drift": tool_locate.get("clock_drift"),
            },
            "alignment": tool_data["alignment"],
            "tool_timing": {
                "planning_elapsed_s": tool_data.get("plan_elapsed_s"),
                "copy_merge_elapsed_s": tool_data.get("elapsed_s"),
                "locate_elapsed_s": tool_locate.get("elapsed_s"),
            },
            "selftest": selftest,
            "benchmark": {
                **benchmarks,
                "median_runtime_ratio": runtime_ratio,
                "paired_median_runtime_ratio": paired_ratio,
            },
            "checks": {
                "matched": matched_ok,
                "baseline_reproduces_drift": reproduction_ok,
                "aligned_within_threshold": alignment_ok,
                "segment_localization": tool_localization_ok,
                "selftest": selftest_ok,
                "overhead_within_1_1x": overhead_ok,
            },
            "passed": passed,
        }
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(
            json.dumps(report, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")
        print(json.dumps({
            "report": str(args.report),
            "segment_csv": str(segment_csv),
            "baseline_max_frames": baseline_frames,
            "aligned_max_frames": aligned_frames,
            "baseline_first_exceed_segment":
                baseline_summary["first_exceed_segment"],
            "aligned_exceeding_segments":
                aligned_summary["exceeding_count"],
            "tool_first_exceed_segment":
                tool_locate["localization"]["first_exceed_segment_index"],
            "one_hour_linear_residual_frames":
                selftest.get("one_hour_linear_residual_frames_at_30fps"),
            "median_runtime_ratio": runtime_ratio,
            "alignment_scale": tool_data["alignment"]["scale"],
            "passed": passed,
            "workdir": str(work),
        }, indent=2, ensure_ascii=False))
        return 0 if passed else 1
    finally:
        if args.keep_work:
            print(f"work directory retained: {work}", file=sys.stderr)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
