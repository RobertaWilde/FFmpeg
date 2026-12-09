#!/usr/bin/env python3
"""End-to-end check for tools/avsync_align.py.

The generator creates one white video marker and one audio click per second.
The video frames are generated on a 30 fps clock but fed to FFmpeg with
``-framerate 30000/1001``, which reproduces the increasing linear drift seen
after separately processing audio and video.  The check measures the marker
and click timestamps, aligns the files with tools/avsync_align.py, and
compares the stream-copy merge cost with a direct merge.

Example:

    FFMPEG=/path/to/ffmpeg FFPROBE=/path/to/ffprobe \\
        python3 tests/avsync_align_check.py --duration 60 --runs 3

For the one-hour model check, use a small picture and a work directory on a
filesystem with enough space:

    python3 tests/avsync_align_check.py --duration 3600 --width 16 \\
        --height 16 --runs 1 --work-dir /home/dev/avsync-74571/tmp
"""

from __future__ import annotations

import argparse
import array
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
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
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
    normal_v = bytes([96]) * chroma_size
    flash_v = bytes([128]) * chroma_size

    with yuv_path.open("wb") as output:
        for frame_index in range(frame_count):
            flash = frame_index in event_frames
            luma = 255 if flash else 40 + (frame_index % 16)
            output.write(bytes([luma]) * (width * height))
            output.write(neutral_chroma)
            output.write(flash_v if flash else normal_v)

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
                0.75 * envelope * math.sin(2 * math.pi * 1000 * offset / sample_rate)
                * 32767))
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
    offsets = [video_events[index] - audio_events[index] for index in range(count)]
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
    }


def benchmark(command: list[str], runs: int) -> dict[str, Any]:
    times: list[float] = []
    for _ in range(runs):
        started = time.perf_counter()
        result = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE)
        elapsed = time.perf_counter() - started
        if result.returncode != 0:
            raise RuntimeError(result.stderr[-2000:])
        times.append(elapsed)
    return {
        "runs": runs,
        "median_s": statistics.median(times),
        "min_s": min(times),
        "max_s": max(times),
        "times_s": times,
    }


def resolve_ffmpeg(value: str | None, env_name: str) -> str:
    resolved = value or os.environ.get(env_name) or shutil.which(env_name.lower())
    if not resolved or not Path(resolved).is_file():
        raise SystemExit(f"{env_name} executable is required; pass --{env_name.lower()}")
    return resolved


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duration", type=int, default=60)
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--width", type=int, default=128)
    parser.add_argument("--height", type=int, default=96)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--ffmpeg", default=None)
    parser.add_argument("--ffprobe", default=None)
    parser.add_argument("--tool", type=Path, default=ROOT / "tools" / "avsync_align.py")
    parser.add_argument("--report", type=Path,
                        default=ROOT / "artifacts" / "avsync-align-check.json")
    parser.add_argument("--work-dir", type=Path, default=None)
    parser.add_argument("--keep-work", action="store_true")
    args = parser.parse_args()

    if args.duration < 2 or args.fps <= 0 or args.width < 16 or args.height < 16:
        print("duration must be >= 2, fps positive, and picture >= 16x16", file=sys.stderr)
        return 2
    ffmpeg = resolve_ffmpeg(args.ffmpeg, "FFMPEG")
    ffprobe = resolve_ffmpeg(args.ffprobe, "FFPROBE")
    if not args.tool.is_file():
        print(f"alignment tool not found: {args.tool}", file=sys.stderr)
        return 2

    if args.work_dir:
        args.work_dir.mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix="avsync-check-", dir=args.work_dir))
    else:
        work = Path(tempfile.mkdtemp(prefix="avsync-check-"))
    try:
        yuv, wav = make_case(work, args.duration, args.fps,
                             args.width, args.height)
        drifted_video = work / "video-drift.mkv"
        audio_file = work / "audio-processed.mka"
        baseline_output = work / "merged-baseline.mkv"
        fixed_output = work / "merged-aligned.mkv"
        tool_report_path = work / "tool-report.json"
        baseline_measure_dir = work / "baseline-measure"
        fixed_measure_dir = work / "fixed-measure"
        baseline_measure_dir.mkdir()
        fixed_measure_dir.mkdir()

        encode_drifted_video(ffmpeg, yuv, drifted_video, args.width, args.height)
        encode_audio(ffmpeg, wav, audio_file)
        baseline_command = direct_merge_command(
            ffmpeg, drifted_video, audio_file, baseline_output)
        run_command(baseline_command)
        baseline_measure = measure_sync(
            ffmpeg, baseline_output, baseline_measure_dir,
            args.fps, args.duration)

        tool_command = [
            sys.executable, str(args.tool), "merge",
            "--video", str(drifted_video), "--audio", str(audio_file),
            "--output", str(fixed_output), "--correct", "auto",
            "--overwrite", "--ffmpeg-path", ffmpeg,
            "--ffprobe-path", ffprobe, "--report", str(tool_report_path),
        ]
        tool_result = run_command(tool_command)
        tool_data = json.loads(tool_report_path.read_text())
        fixed_measure = measure_sync(
            ffmpeg, fixed_output, fixed_measure_dir,
            args.fps, args.duration)
        selftest = json.loads(run_command([
            sys.executable, str(args.tool), "selftest"]).stdout)

        baseline_benchmark = benchmark(baseline_command, args.runs)
        aligned_benchmark = benchmark(tool_data["command"], args.runs)
        runtime_ratio = aligned_benchmark["median_s"] / baseline_benchmark["median_s"]

        baseline_frames = baseline_measure["max_abs_frames"] or 0.0
        fixed_frames = fixed_measure["max_abs_frames"] or 0.0
        passed = (
            baseline_measure["matched"] >= args.duration - 1
            and fixed_measure["matched"] >= args.duration - 1
            and baseline_frames > 1.0
            and fixed_frames <= 1.0
            and selftest.get("status") == "ok"
            and selftest.get("one_hour_linear_residual_frames_at_30fps") == 0.0
            and runtime_ratio <= 1.1
        )
        report = {
            "uid": "74571",
            "requirements": {
                "max_abs_deviation_frames": 1.0,
                "runtime_ratio_limit": 1.1,
                "one_hour_cumulative_drift_frames": 0.0,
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
            "alignment": tool_data["alignment"],
            "tool_timing": {
                "planning_elapsed_s": tool_data.get("plan_elapsed_s"),
                "copy_merge_elapsed_s": tool_data.get("elapsed_s"),
            },
            "selftest": selftest,
            "benchmark": {
                "baseline_copy": baseline_benchmark,
                "aligned_copy_with_itsscale": aligned_benchmark,
                "median_runtime_ratio": runtime_ratio,
            },
            "passed": passed,
        }
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")
        print(json.dumps({
            "report": str(args.report),
            "baseline_max_frames": baseline_frames,
            "aligned_max_frames": fixed_frames,
            "one_hour_linear_residual_frames": selftest.get(
                "one_hour_linear_residual_frames_at_30fps"),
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
