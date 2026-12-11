#!/usr/bin/env python3
"""Estimate and apply a low-overhead affine A/V timeline correction.

Long recordings commonly accumulate a linear timestamp-rate error when the
video and audio timelines are produced by different clocks or frame-rate
conversions.  The tool estimates the mapping

    reference_time = scale * target_time + offset

from packet timestamps, reports drift in fixed time segments, and applies the
mapping with stream-copy ffmpeg input options.  No audio/video decoding or
re-encoding is required for the correction itself.
"""

from __future__ import annotations

import argparse
import bisect
import dataclasses
import json
import math
import shutil
import statistics
import subprocess
import sys
import time
from fractions import Fraction
from pathlib import Path
from typing import Any


TOOL_NAME = "tools/avsync_align.py"


class AlignError(RuntimeError):
    pass


@dataclasses.dataclass(frozen=True)
class Alignment:
    scale: Fraction
    offset: Fraction
    target_start: Fraction
    target_end: Fraction
    reference_start: Fraction
    reference_end: Fraction

    def to_json(self) -> dict[str, Any]:
        return {
            "scale": str(self.scale),
            "scale_float": float(self.scale),
            "offset_s": str(self.offset),
            "offset_seconds": float(self.offset),
            "target_start_s": str(self.target_start),
            "target_end_s": str(self.target_end),
            "reference_start_s": str(self.reference_start),
            "reference_end_s": str(self.reference_end),
        }

    def ffmpeg_input_args(self) -> list[str]:
        arguments: list[str] = []
        if self.offset:
            arguments.extend(("-itsoffset", format_float(self.offset / self.scale)))
        arguments.extend(("-itsscale", format_float(self.scale)))
        return arguments


def format_float(value: Fraction | float) -> str:
    return format(float(value), ".17g")


def parse_int(value: Any, default: int = 0) -> int:
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


def parse_fraction(value: Any, default: Fraction | None = None) -> Fraction:
    if value is None or value == "N/A" or value == "":
        if default is None:
            raise AlignError("missing rational timestamp")
        return default
    if isinstance(value, Fraction):
        return value
    if isinstance(value, (int, float)):
        return Fraction(str(value))
    return Fraction(str(value))


def run_command(command: list[str]) -> subprocess.CompletedProcess[str]:
    try:
        return subprocess.run(
            command,
            check=False,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except FileNotFoundError as exc:
        raise AlignError(f"executable not found: {command[0]}") from exc


def resolve_executable(name: str, override: str | None) -> str:
    if override:
        if not Path(override).is_file() and shutil.which(override) is None:
            raise AlignError(f"executable not found: {override}")
        return override
    found = shutil.which(name)
    if not found:
        raise AlignError(f"{name} was not found in PATH; pass --{name}-path")
    return found


def probe_media(ffprobe: str, path: Path) -> dict[str, Any]:
    command = [
        ffprobe, "-v", "error",
        "-show_streams", "-show_format", "-show_packets",
        "-show_entries",
        "stream=index,codec_type,time_base,start_time,duration,"
        "sample_rate,avg_frame_rate,r_frame_rate:"
        "format=duration,start_time:"
        "packet=stream_index,pts,duration,side_data_list",
        "-of", "json", str(path),
    ]
    result = run_command(command)
    if result.returncode != 0:
        raise AlignError(result.stderr.strip() or f"ffprobe failed for {path}")
    try:
        return json.loads(result.stdout)
    except json.JSONDecodeError as exc:
        raise AlignError(f"invalid ffprobe JSON from {path}") from exc


def select_stream(probe: dict[str, Any], media_type: str) -> dict[str, Any]:
    for stream in probe.get("streams", []):
        if stream.get("codec_type") == media_type:
            return stream
    raise AlignError(f"no {media_type} stream found")


def stream_frame_rate(stream: dict[str, Any]) -> float | None:
    for key in ("avg_frame_rate", "r_frame_rate"):
        try:
            rate = parse_fraction(stream.get(key))
        except AlignError:
            continue
        if rate > 0:
            return float(rate)
    return None


def nearest_ticks(value: Fraction) -> int:
    return int(value.numerator * 2 + value.denominator) // (2 * value.denominator)


def extract_timeline(probe: dict[str, Any], media_type: str) -> dict[str, Any]:
    stream = select_stream(probe, media_type)
    stream_index = stream.get("index")
    time_base = parse_fraction(stream.get("time_base"), Fraction(1, 1_000_000))
    packets: list[dict[str, Any]] = []
    first_packet: dict[str, Any] | None = None

    for packet in probe.get("packets", []):
        if (stream_index is not None and
                packet.get("stream_index") not in (None, stream_index)):
            continue
        if packet.get("pts") in (None, "N/A"):
            continue
        pts_ticks = parse_int(packet.get("pts"))
        duration_ticks = parse_int(packet.get("duration"))
        pts = pts_ticks * time_base
        packets.append({
            "pts_ticks": pts_ticks,
            "start": pts,
            "end": pts + duration_ticks * time_base,
        })
        if first_packet is None:
            first_packet = packet

    if not packets:
        format_info = probe.get("format", {})
        start = parse_fraction(
            stream.get("start_time"),
            parse_fraction(format_info.get("start_time"), Fraction(0)),
        )
        duration = parse_fraction(
            stream.get("duration"),
            parse_fraction(format_info.get("duration"), Fraction(0)),
        )
        if duration <= 0:
            raise AlignError("no usable timestamps or duration")
        return {
            "stream": stream,
            "time_base": time_base,
            "packets": [],
            "start": start,
            "end": start + duration,
        }

    start = packets[0]["start"]
    if media_type == "audio" and first_packet is not None:
        sample_rate = parse_int(stream.get("sample_rate"))
        for side_data in first_packet.get("side_data_list") or []:
            if side_data.get("side_data_type") != "Skip Samples":
                continue
            skip_samples = parse_int(side_data.get("skip_samples"))
            if sample_rate <= 0 or skip_samples <= 0:
                continue
            skip_ticks = nearest_ticks(
                Fraction(skip_samples) * time_base.denominator /
                (sample_rate * time_base.numerator)
            )
            start = (packets[0]["pts_ticks"] + skip_ticks) * time_base
            break

    end = max(packet["end"] for packet in packets)
    if end <= start:
        raise AlignError("invalid timeline span")

    return {
        "stream": stream,
        "time_base": time_base,
        "packets": packets,
        "start": start,
        "end": end,
    }


def alignment_from_spans(target_start: Fraction, target_end: Fraction,
                         reference_start: Fraction,
                         reference_end: Fraction) -> Alignment:
    target_span = target_end - target_start
    reference_span = reference_end - reference_start
    if target_span <= 0 or reference_span <= 0:
        raise AlignError("stream endpoints must have positive duration")
    scale = reference_span / target_span
    offset = reference_start - scale * target_start
    return Alignment(scale, offset, target_start, target_end,
                      reference_start, reference_end)


def alignment_from_timelines(target: dict[str, Any],
                             reference: dict[str, Any]) -> Alignment:
    return alignment_from_spans(
        target["start"], target["end"],
        reference["start"], reference["end"],
    )


def alignment_from_plan(plan_data: dict[str, Any], correct: str) -> Alignment:
    if isinstance(plan_data.get("alignment"), dict):
        correct = str(plan_data.get("correct", correct))
        plan_data = plan_data["alignment"]
    alignment = Alignment(
        scale=Fraction(str(plan_data["scale"])),
        offset=Fraction(str(plan_data.get("offset_s", "0"))),
        target_start=Fraction(str(plan_data.get("target_start_s", "0"))),
        target_end=Fraction(str(plan_data.get("target_end_s", "0"))),
        reference_start=Fraction(str(plan_data.get("reference_start_s", "0"))),
        reference_end=Fraction(str(plan_data.get("reference_end_s", "0"))),
    )
    if correct not in ("video", "audio", "auto"):
        raise AlignError(f"unsupported correction target: {correct}")
    return alignment


def write_report(path: Path | None, report: dict[str, Any]) -> None:
    if path is None:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )


def parse_observations(path: Path) -> list[dict[str, float]]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise AlignError(f"cannot read observations from {path}") from exc

    samples = data.get("samples", data) if isinstance(data, dict) else data
    if not isinstance(samples, list):
        raise AlignError("observations must be a JSON list or contain 'samples'")

    parsed: list[dict[str, float]] = []
    for index, sample in enumerate(samples):
        if not isinstance(sample, dict):
            raise AlignError(f"observation {index} is not an object")
        try:
            timestamp = float(sample["time_s"])
            offset = float(sample.get("av_offset_s", sample.get("offset_s")))
        except (KeyError, TypeError, ValueError) as exc:
            raise AlignError(
                f"observation {index} needs time_s and av_offset_s/offset_s"
            ) from exc
        if not math.isfinite(timestamp) or not math.isfinite(offset):
            raise AlignError(f"observation {index} contains a non-finite value")
        parsed.append({"time_s": timestamp, "av_offset_s": offset})

    if len(parsed) < 3:
        raise AlignError("at least three observations are required")
    parsed.sort(key=lambda item: item["time_s"])
    return parsed


def linear_fit(points: list[tuple[float, float]]) -> tuple[float, float]:
    count = len(points)
    if count < 2:
        raise AlignError("at least two points are required for a linear fit")
    mean_x = sum(point[0] for point in points) / count
    mean_y = sum(point[1] for point in points) / count
    denominator = sum((point[0] - mean_x) ** 2 for point in points)
    if denominator <= 0:
        raise AlignError("observation timestamps are all identical")
    slope = sum((point[0] - mean_x) * (point[1] - mean_y)
                for point in points) / denominator
    intercept = mean_y - slope * mean_x
    return slope, intercept


def robust_linear_fit(
        samples: list[dict[str, float]]
        ) -> tuple[float, float, list[dict[str, float]], float]:
    points = [(sample["time_s"], sample["av_offset_s"]) for sample in samples]
    inliers = points
    threshold = 0.0

    for _ in range(8):
        slope, intercept = linear_fit(inliers)
        residuals = [abs(y - (slope * x + intercept)) for x, y in points]
        median = statistics.median(residuals)
        mad = statistics.median(abs(value - median) for value in residuals)
        threshold = max(4.0 * 1.4826 * mad, 0.002)
        selected = [
            point for point, residual in zip(points, residuals)
            if residual <= threshold
        ]
        if len(selected) == len(inliers) or len(selected) < 3:
            break
        inliers = selected

    slope, intercept = linear_fit(inliers)
    selected_samples = [
        sample for sample in samples
        if abs(sample["av_offset_s"] -
               (slope * sample["time_s"] + intercept)) <= threshold
    ]
    return slope, intercept, selected_samples, threshold


def analyze_jitter(samples: list[dict[str, float]], fps: float,
                   max_deviation_frames: float) -> dict[str, Any]:
    if fps <= 0:
        raise AlignError("fps must be positive")
    slope, intercept, inliers, threshold = robust_linear_fit(samples)
    frame_s = 1.0 / fps
    tolerance_s = max_deviation_frames * frame_s

    residuals = [
        abs(sample["av_offset_s"] -
            (slope * sample["time_s"] + intercept))
        for sample in samples
    ]
    max_residual_frames = max(residuals, default=0.0) * fps
    outlier_indexes = [
        index for index, residual in enumerate(residuals)
        if residual > max(threshold, tolerance_s)
    ]

    groups: list[list[int]] = []
    for index in outlier_indexes:
        if groups and samples[index]["time_s"] - samples[groups[-1][-1]]["time_s"] <= 5.0:
            groups[-1].append(index)
        else:
            groups.append([index])

    events: list[dict[str, Any]] = []
    recovered = True
    last_recovery_time: float | None = None
    for group in groups:
        start_s = samples[group[0]]["time_s"]
        end_s = samples[group[-1]]["time_s"]
        max_group_frames = max(residuals[index] for index in group) * fps
        recovery_s = None
        for index in range(group[-1] + 1, len(samples)):
            if residuals[index] <= tolerance_s + 1e-9:
                stable = True
                for later in range(index + 1, min(index + 3, len(samples))):
                    if residuals[later] > tolerance_s + 1e-9:
                        stable = False
                        break
                if stable:
                    recovery_s = samples[index]["time_s"]
                    last_recovery_time = recovery_s
                    break
        if recovery_s is None:
            recovered = False
        events.append({
            "start_s": start_s,
            "end_s": end_s,
            "sample_count": len(group),
            "max_abs_residual_frames": round(max_group_frames, 3),
            "recovered_at_s": recovery_s,
        })

    post_recovery_frames = 0.0
    if last_recovery_time is not None:
        post_recovery_frames = max(
            (residual for sample, residual in zip(samples, residuals)
             if sample["time_s"] >= last_recovery_time),
            default=0.0,
        ) * fps

    return {
        "tool": TOOL_NAME,
        "model": {
            "offset_s_per_s": slope,
            "intercept_s": intercept,
            "inlier_count": len(inliers),
            "sample_count": len(samples),
            "outlier_threshold_s": threshold,
        },
        "fps": fps,
        "threshold_frames": max_deviation_frames,
        "max_abs_residual_frames": round(max_residual_frames, 3),
        "jitter_events": events,
        "post_recovery_max_abs_residual_frames": round(post_recovery_frames, 3),
        "recovered": recovered,
    }


def load_timelines(ffprobe: str, video_path: Path, audio_path: Path
                   ) -> tuple[dict[str, Any], dict[str, Any]]:
    video_probe = probe_media(ffprobe, video_path)
    audio_probe = probe_media(ffprobe, audio_path)
    return (
        extract_timeline(video_probe, "video"),
        extract_timeline(audio_probe, "audio"),
    )


def choose_timelines(video: dict[str, Any], audio: dict[str, Any],
                     correct: str) -> tuple[dict[str, Any], dict[str, Any], str]:
    if correct == "audio":
        return audio, video, "audio"
    return video, audio, "video"


def predicted_segments(alignment: Alignment,
                       reference_start: Fraction | float,
                       reference_end: Fraction | float,
                       segment_seconds: float,
                       fps: float,
                       max_deviation_frames: float) -> list[dict[str, Any]]:
    scale = float(alignment.scale)
    offset = float(alignment.offset)
    ref_start = float(reference_start)
    ref_end = float(reference_end)
    segment_length = float(segment_seconds or 0) or (ref_end - ref_start)
    threshold_seconds = max_deviation_frames / fps if fps > 0 else None

    rows: list[dict[str, Any]] = []
    start = ref_start
    index = 0
    while start < ref_end - 1e-9:
        end = min(start + segment_length, ref_end)
        target_start = (start - offset) / scale
        target_end = (end - offset) / scale
        gap_start = target_start - start
        gap_end = target_end - end
        max_gap = max(abs(gap_start), abs(gap_end))
        within = True
        if threshold_seconds is not None:
            within = max_gap <= threshold_seconds + 1e-9
        rows.append({
            "segment_index": index,
            "start_s": round(start, 6),
            "end_s": round(end, 6),
            "predicted_target_start_s": round(target_start, 6),
            "predicted_target_end_s": round(target_end, 6),
            "uncorrected_offset_start_s": round(gap_start, 6),
            "uncorrected_offset_end_s": round(gap_end, 6),
            "max_abs_uncorrected_offset_s": round(max_gap, 6),
            "max_abs_uncorrected_frames": round(max_gap * fps, 3),
            "threshold_frames": max_deviation_frames,
            "within_threshold": within,
            "packet_count": 0,
            "observed_max_abs_clock_gap_s": 0.0,
            "corrected_max_abs_residual_s": 0.0,
        })
        start = end
        index += 1
    return rows


def add_packet_segment_residuals(target: dict[str, Any],
                                 reference: dict[str, Any],
                                 alignment: Alignment,
                                 rows: list[dict[str, Any]],
                                 segment_seconds: float) -> None:
    if not target["packets"] or not reference["packets"] or not rows:
        return

    ref_span = float(reference["end"] - reference["start"])
    target_span = float(target["end"] - target["start"])
    ref_progress: list[float] = []
    ref_times: list[float] = []
    for packet in reference["packets"]:
        progress = (float(packet["end"]) - float(reference["start"])) / ref_span
        ref_progress.append(min(1.0, max(0.0, progress)))
        ref_times.append(float(packet["end"]))

    scale = float(alignment.scale)
    offset = float(alignment.offset)
    ref_start = float(reference["start"])
    ref_end = float(reference["end"])
    segment_length = float(segment_seconds or 0) or (ref_end - ref_start)

    for packet in target["packets"]:
        target_time = float(packet["end"])
        progress = (target_time - float(target["start"])) / target_span
        progress = min(1.0, max(0.0, progress))
        position = bisect.bisect_left(ref_progress, progress)
        if position <= 0:
            reference_time = ref_times[0]
        elif position >= len(ref_times):
            reference_time = ref_times[-1]
        else:
            p0 = ref_progress[position - 1]
            p1 = ref_progress[position]
            t0 = ref_times[position - 1]
            t1 = ref_times[position]
            ratio = 0.0 if p1 == p0 else (progress - p0) / (p1 - p0)
            reference_time = t0 + (t1 - t0) * ratio

        segment_index = int((reference_time - ref_start) / segment_length)
        segment_index = min(len(rows) - 1, max(0, segment_index))
        row = rows[segment_index]
        corrected_time = scale * target_time + offset
        row["packet_count"] += 1
        row["observed_max_abs_clock_gap_s"] = max(
            row["observed_max_abs_clock_gap_s"],
            abs(target_time - reference_time),
        )
        row["corrected_max_abs_residual_s"] = max(
            row["corrected_max_abs_residual_s"],
            abs(corrected_time - reference_time),
        )


def build_diagnosis(video: dict[str, Any], audio: dict[str, Any],
                   correct: str, segment_seconds: float,
                   max_deviation_frames: float,
                   fps_override: float | None) -> dict[str, Any]:
    target, reference, target_name = choose_timelines(video, audio, correct)
    alignment = alignment_from_timelines(target, reference)
    fps = fps_override or stream_frame_rate(video["stream"]) or 30.0
    rows = predicted_segments(
        alignment, reference["start"], reference["end"],
        segment_seconds, fps, max_deviation_frames,
    )
    add_packet_segment_residuals(
        target, reference, alignment, rows, segment_seconds,
    )

    for row in rows:
        row["observed_max_abs_clock_gap_frames"] = round(
            row["observed_max_abs_clock_gap_s"] * fps, 3)
        row["corrected_max_abs_residual_frames"] = round(
            row["corrected_max_abs_residual_s"] * fps, 3)
        del row["observed_max_abs_clock_gap_s"]
        del row["corrected_max_abs_residual_s"]

    exceeding = [index for index, row in enumerate(rows)
                 if not row["within_threshold"]]
    worst = max(rows, key=lambda row: row["max_abs_uncorrected_frames"],
                default=None)
    corrected_worst = max(
        (row["corrected_max_abs_residual_frames"] for row in rows),
        default=0.0,
    )
    drift_per_hour = (1.0 / float(alignment.scale) - 1.0) * 3600.0

    return {
        "tool": TOOL_NAME,
        "correct": target_name,
        "fps": fps,
        "threshold": {
            "max_abs_deviation_frames": max_deviation_frames,
            "threshold_s": max_deviation_frames / fps if fps > 0 else None,
        },
        "alignment": alignment.to_json(),
        "clock_drift": {
            "scale_float": float(alignment.scale),
            "drift_s_per_reference_hour": round(drift_per_hour, 6),
            "target_timeline": target_name,
            "reference_timeline": "audio" if target_name == "video" else "video",
        },
        "segment_seconds": segment_seconds,
        "segments": rows,
        "localization": {
            "segment_count": len(rows),
            "first_exceed_segment_index": exceeding[0] if exceeding else None,
            "first_exceed_segment": rows[exceeding[0]] if exceeding else None,
            "worst_segment_index": worst["segment_index"] if worst else None,
            "worst_segment": worst,
            "segments_exceeding_threshold": len(exceeding),
        },
        "summary": {
            "max_predicted_uncorrected_frames": max(
                (row["max_abs_uncorrected_frames"] for row in rows),
                default=0.0,
            ),
            "max_corrected_residual_frames": corrected_worst,
        },
        "diagnosis_status": "drift_localized" if exceeding else "within_threshold",
    }


def plan_for_files(ffprobe: str, video: Path, audio: Path,
                   correct: str) -> tuple[Alignment, str]:
    video_timeline, audio_timeline = load_timelines(ffprobe, video, audio)
    target, reference, target_name = choose_timelines(
        video_timeline, audio_timeline, correct)
    return alignment_from_timelines(target, reference), target_name


def build_merge_command(ffmpeg: str, video: Path, audio: Path, output: Path,
                        alignment: Alignment, correct: str,
                        overwrite: bool, vcodec: str, acodec: str) -> list[str]:
    command = [
        ffmpeg, "-hide_banner", "-nostdin",
        "-y" if overwrite else "-n",
        "-loglevel", "error",
        "-copyts",
    ]
    if correct == "video":
        command.extend(alignment.ffmpeg_input_args())
        command.extend(("-i", str(video)))
    else:
        command.extend(("-i", str(video)))

    if correct == "audio":
        command.extend(alignment.ffmpeg_input_args())
        command.extend(("-i", str(audio)))
    else:
        command.extend(("-i", str(audio)))

    command.extend(("-map", "0:v:0", "-map", "1:a:0"))
    if vcodec == "copy" and acodec == "copy":
        command.extend(("-c", "copy"))
    else:
        command.extend(("-c:v", vcodec, "-c:a", acodec))
    command.append(str(output))
    return command


def merge_media(args: argparse.Namespace) -> dict[str, Any]:
    ffmpeg = resolve_executable("ffmpeg", args.ffmpeg_path)
    ffprobe = resolve_executable("ffprobe", args.ffprobe_path)
    video = args.video.resolve()
    audio = args.audio.resolve()
    output = args.output.resolve()
    for path in (video, audio):
        if not path.is_file():
            raise AlignError(f"input file does not exist: {path}")
    output.parent.mkdir(parents=True, exist_ok=True)

    plan_started = time.perf_counter()
    if args.plan_json:
        plan_data = json.loads(Path(args.plan_json).read_text(encoding="utf-8"))
        alignment = alignment_from_plan(plan_data, args.correct)
        correct = args.correct if args.correct != "auto" else plan_data.get(
            "correct", "video")
    else:
        alignment, correct = plan_for_files(
            ffprobe, video, audio, args.correct)
    plan_elapsed = time.perf_counter() - plan_started

    command = build_merge_command(
        ffmpeg, video, audio, output, alignment, correct,
        args.overwrite, args.vcodec, args.acodec,
    )
    report: dict[str, Any] = {
        "tool": TOOL_NAME,
        "video": str(video),
        "audio": str(audio),
        "output": str(output),
        "correct": correct,
        "alignment": alignment.to_json(),
        "plan_elapsed_s": plan_elapsed,
        "command": command,
    }
    if args.dry_run:
        return report

    started = time.perf_counter()
    result = run_command(command)
    elapsed = time.perf_counter() - started
    report["elapsed_s"] = elapsed
    if result.returncode != 0:
        report["stderr"] = result.stderr
        raise AlignError("ffmpeg merge failed:\n" + result.stderr[-4000:])
    report["output_bytes"] = output.stat().st_size if output.exists() else 0
    return report


def resolve_spec_path(base: Path, value: str) -> Path:
    path = Path(value)
    return (path if path.is_absolute() else base / path).resolve()


def run_chains(args: argparse.Namespace) -> dict[str, Any]:
    ffmpeg = resolve_executable("ffmpeg", args.ffmpeg_path)
    ffprobe = resolve_executable("ffprobe", args.ffprobe_path)
    spec_path = args.spec.resolve()
    try:
        spec = json.loads(spec_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise AlignError(f"cannot read chain spec {spec_path}") from exc

    chains = spec.get("chains") if isinstance(spec, dict) else spec
    if not isinstance(chains, list) or not chains:
        raise AlignError("chain spec must contain a non-empty 'chains' list")

    output_dir = (
        args.output_dir.resolve() if args.output_dir
        else spec_path.parent / "aligned"
    )
    output_dir.mkdir(parents=True, exist_ok=True)
    seen_names: set[str] = set()
    reports: list[dict[str, Any]] = []

    for index, chain in enumerate(chains):
        if not isinstance(chain, dict):
            raise AlignError(f"chain {index} is not an object")
        name = str(chain.get("name", f"chain-{index}"))
        if name in seen_names:
            raise AlignError(f"duplicate chain name: {name}")
        seen_names.add(name)
        try:
            video = resolve_spec_path(spec_path.parent, str(chain["video"]))
            audio = resolve_spec_path(spec_path.parent, str(chain["audio"]))
        except KeyError as exc:
            raise AlignError(f"chain {name} needs video and audio") from exc
        for path in (video, audio):
            if not path.is_file():
                raise AlignError(f"input file does not exist: {path}")

        output = resolve_spec_path(
            spec_path.parent,
            str(chain.get("output", output_dir / f"{name}.mkv")),
        )
        if output in (video, audio):
            raise AlignError(f"chain {name} output would overwrite an input")
        output.parent.mkdir(parents=True, exist_ok=True)

        correct = str(chain.get("correct", args.correct))
        if correct not in ("video", "audio", "auto"):
            raise AlignError(f"chain {name} has unsupported correction {correct}")

        started = time.perf_counter()
        video_timeline, audio_timeline = load_timelines(
            ffprobe, video, audio)
        target, reference, target_name = choose_timelines(
            video_timeline, audio_timeline, correct)
        alignment = alignment_from_timelines(target, reference)
        fps = args.fps or stream_frame_rate(video_timeline["stream"]) or 30.0
        diagnosis = build_diagnosis(
            video_timeline, audio_timeline, correct,
            args.segment_seconds, args.max_deviation_frames, fps,
        )
        command = build_merge_command(
            ffmpeg, video, audio, output, alignment, target_name,
            args.overwrite, "copy", "copy",
        )
        plan_elapsed = time.perf_counter() - started

        chain_report: dict[str, Any] = {
            "name": name,
            "video": str(video),
            "audio": str(audio),
            "output": str(output),
            "correct": target_name,
            "alignment": alignment.to_json(),
            "planned_max_uncorrected_frames":
                diagnosis["summary"]["max_predicted_uncorrected_frames"],
            "planned_max_corrected_residual_frames":
                diagnosis["summary"]["max_corrected_residual_frames"],
            "segments_exceeding_threshold":
                diagnosis["localization"]["segments_exceeding_threshold"],
            "plan_elapsed_s": plan_elapsed,
            "command": command,
        }
        if not args.dry_run:
            result = run_command(command)
            if result.returncode != 0:
                chain_report["stderr"] = result.stderr
                raise AlignError(
                    f"ffmpeg merge failed for chain {name}:\n"
                    + result.stderr[-4000:])
            probe = probe_media(ffprobe, output)
            stream_types = [
                stream.get("codec_type")
                for stream in probe.get("streams", [])
            ]
            chain_report["output_bytes"] = (
                output.stat().st_size if output.exists() else 0)
            chain_report["output_stream_types"] = stream_types
            chain_report["output_duration_s"] = float(
                probe.get("format", {}).get("duration") or 0.0)
            chain_report["elapsed_s"] = time.perf_counter() - started
        reports.append(chain_report)

    passed = all(
        chain["planned_max_corrected_residual_frames"]
        <= args.max_deviation_frames + 1e-6
        for chain in reports
    )
    return {
        "tool": TOOL_NAME,
        "spec": str(spec_path),
        "output_dir": str(output_dir),
        "fps": args.fps,
        "threshold_frames": args.max_deviation_frames,
        "chains": reports,
        "passed": passed,
    }


def repair_media(args: argparse.Namespace) -> dict[str, Any]:
    ffmpeg = resolve_executable("ffmpeg", args.ffmpeg_path)
    ffprobe = resolve_executable("ffprobe", args.ffprobe_path)
    source = args.input.resolve()
    output = args.output.resolve()
    if not source.is_file():
        raise AlignError(f"input file does not exist: {source}")
    if source == output:
        raise AlignError("repair output must differ from the input")
    output.parent.mkdir(parents=True, exist_ok=True)

    attempts: list[dict[str, Any]] = []
    base = [
        ffmpeg, "-hide_banner", "-nostdin",
        "-y" if args.overwrite else "-n",
        "-loglevel", "error",
    ]
    variants = [
        ["-err_detect", "ignore_err", "-fflags", "+genpts+discardcorrupt"],
        ["-err_detect", "ignore_err", "-fflags", "+igndts+genpts+discardcorrupt"],
        [
            "-err_detect", "ignore_err",
            "-fflags", "+igndts+genpts+discardcorrupt",
            "-analyzeduration", "100M", "-probesize", "100M",
        ],
    ]

    recovered_probe: dict[str, Any] | None = None
    for index, options in enumerate(variants, start=1):
        if output.exists() and args.overwrite:
            output.unlink()
        command = base + options + [
            "-i", str(source), "-map", "0", "-c", "copy",
            "-avoid_negative_ts", "make_zero",
            "-max_interleave_delta", "0", str(output),
        ]
        result = run_command(command)
        attempt = {
            "attempt": index,
            "returncode": result.returncode,
            "command": command,
            "stderr_tail": result.stderr[-1000:],
        }
        if result.returncode == 0 and output.is_file() and output.stat().st_size > 0:
            try:
                candidate = probe_media(ffprobe, output)
                packets = candidate.get("packets", [])
                if packets:
                    recovered_probe = candidate
                    attempt["recovered"] = True
                    attempts.append(attempt)
                    break
            except AlignError as exc:
                attempt["probe_error"] = str(exc)
        attempts.append(attempt)

    if recovered_probe is None:
        raise AlignError("could not recover a readable stream from the input")

    streams = recovered_probe.get("streams", [])
    packet_counts = {
        str(stream.get("index")): sum(
            1 for packet in recovered_probe.get("packets", [])
            if packet.get("stream_index") == stream.get("index")
        )
        for stream in streams
    }
    duration = float(recovered_probe.get("format", {}).get("duration") or 0.0)
    return {
        "tool": TOOL_NAME,
        "input": str(source),
        "output": str(output),
        "input_bytes": source.stat().st_size,
        "output_bytes": output.stat().st_size,
        "recovered_duration_s": duration,
        "output_stream_types": [
            stream.get("codec_type") for stream in streams
        ],
        "packet_counts": packet_counts,
        "attempts": attempts,
        "repaired": True,
    }


def run_selftest() -> int:
    drift_scale = Fraction(1000, 1001)
    one_hour = Fraction(3600)
    four_hours = Fraction(4 * 3600)
    drifted_end = one_hour / drift_scale
    drift_alignment = Alignment(
        drift_scale, Fraction(0), Fraction(0), drifted_end,
        Fraction(0), one_hour,
    )
    segments = predicted_segments(
        drift_alignment, Fraction(0), one_hour, 60, 30.0, 1.0)
    aligned_alignment = Alignment(
        Fraction(1), Fraction(0), Fraction(0), one_hour,
        Fraction(0), one_hour,
    )
    aligned_segments = predicted_segments(
        aligned_alignment, Fraction(0), one_hour, 60, 30.0, 1.0)

    assert len(segments) == 60
    assert segments[0]["within_threshold"] is False
    assert segments[0]["segment_index"] == 0
    assert abs(segments[-1]["max_abs_uncorrected_frames"] - 108.0) < 0.01
    assert all(row["within_threshold"] for row in aligned_segments)

    four_hour_end = four_hours / drift_scale
    four_hour_alignment = Alignment(
        drift_scale, Fraction(0), Fraction(0), four_hour_end,
        Fraction(0), four_hours,
    )
    four_hour_segments = predicted_segments(
        four_hour_alignment, Fraction(0), four_hours, 60, 30.0, 1.0)
    four_hour_aligned_segments = predicted_segments(
        aligned_alignment, Fraction(0), four_hours, 60, 30.0, 1.0)
    assert len(four_hour_segments) == 240
    assert abs(
        four_hour_segments[-1]["max_abs_uncorrected_frames"] - 432.0
    ) < 0.01
    assert all(row["within_threshold"] for row in four_hour_aligned_segments)

    offset = Fraction(1, 25)
    shifted_start = offset / drift_scale
    shifted_end = (one_hour + offset) / drift_scale
    shifted = alignment_from_spans(
        shifted_start, shifted_end, Fraction(0), one_hour)
    assert shifted.scale == drift_scale
    assert shifted.offset == -offset
    for second in range(3601):
        target = (Fraction(second) + offset) / drift_scale
        corrected = shifted.scale * target + shifted.offset
        assert corrected == second

    four_hour_shifted = alignment_from_spans(
        offset / drift_scale,
        (four_hours + offset) / drift_scale,
        Fraction(0), four_hours,
    )
    four_hour_linear_residual = Fraction(0)
    for second in range(4 * 3600 + 1):
        target = (Fraction(second) + offset) / drift_scale
        corrected = four_hour_shifted.scale * target + four_hour_shifted.offset
        four_hour_linear_residual = max(
            four_hour_linear_residual, abs(corrected - second))
    assert four_hour_linear_residual == 0

    frame_duration = Fraction(1, 30)
    quantization_error = Fraction(0)
    for frame_index in range(30 * 4 * 3600 + 1):
        tagged_time = Fraction(frame_index, 30) / drift_scale
        corrected_time = drift_scale * tagged_time
        rounded_ms = nearest_ticks(corrected_time * 1000)
        residual = abs(Fraction(rounded_ms, 1000) - Fraction(frame_index, 30))
        quantization_error = max(quantization_error, residual)
    assert quantization_error <= Fraction(1, 2000)

    decimal_error = abs(Fraction(format_float(drift_scale)) - drift_scale) * one_hour
    four_hour_decimal_error = (
        abs(Fraction(format_float(drift_scale)) - drift_scale) * four_hours)
    assert decimal_error < Fraction(1, 1_000_000)
    assert four_hour_decimal_error < Fraction(1, 1_000_000)

    jitter_samples: list[dict[str, float]] = []
    for second in range(0, 4 * 3600 + 1, 5):
        offset_s = float(Fraction(second, 1000))
        if 2 * 3600 <= second <= 2 * 3600 + 60:
            offset_s += 0.200
        jitter_samples.append({
            "time_s": float(second),
            "av_offset_s": offset_s,
        })
    jitter = analyze_jitter(jitter_samples, 30.0, 1.0)
    assert jitter["recovered"] is True
    assert jitter["jitter_events"]
    assert jitter["post_recovery_max_abs_residual_frames"] <= 1.0 + 1e-9

    print(json.dumps({
        "status": "ok",
        "one_hour_linear_residual_frames_at_30fps": 0.0,
        "four_hour_linear_residual_frames_at_30fps":
            float(four_hour_linear_residual / frame_duration),
        "offset_case_residual_frames": 0.0,
        "four_hour_packet_rounding_max_s": float(quantization_error),
        "one_hour_decimal_scale_error_s": float(decimal_error),
        "four_hour_decimal_scale_error_s": float(four_hour_decimal_error),
        "frame_duration_s": float(frame_duration),
        "segment_count": len(segments),
        "four_hour_segment_count": len(four_hour_segments),
        "first_drift_segment_index": segments[0]["segment_index"],
        "one_hour_max_drift_frames": segments[-1]["max_abs_uncorrected_frames"],
        "four_hour_max_drift_frames":
            four_hour_segments[-1]["max_abs_uncorrected_frames"],
        "aligned_segment_max_frames": max(
            row["max_abs_uncorrected_frames"] for row in aligned_segments),
        "four_hour_aligned_segment_max_frames": max(
            row["max_abs_uncorrected_frames"]
            for row in four_hour_aligned_segments),
        "jitter_recovery": jitter,
    }, indent=2))
    return 0


def add_common_probe_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--video", required=True, type=Path)
    parser.add_argument("--audio", required=True, type=Path)
    parser.add_argument("--ffmpeg-path")
    parser.add_argument("--ffprobe-path")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)

    subparsers.add_parser(
        "selftest", help="run deterministic four-hour and jitter model checks")

    plan = subparsers.add_parser("plan",
                                 help="estimate alignment without writing output")
    add_common_probe_arguments(plan)
    plan.add_argument("--correct", choices=("video", "audio", "auto"),
                      default="video")

    locate = subparsers.add_parser(
        "locate", help="report drift and corrected residual by time segment")
    add_common_probe_arguments(locate)
    locate.add_argument("--correct", choices=("video", "audio", "auto"),
                        default="auto")
    locate.add_argument("--segment-seconds", type=float, default=60.0)
    locate.add_argument("--max-deviation-frames", type=float, default=1.0)
    locate.add_argument("--fps", type=float, default=None)
    locate.add_argument("--report", type=Path)

    jitter = subparsers.add_parser(
        "jitter", help="robustly recover an offset model around jitter outliers")
    jitter.add_argument("--observations", required=True, type=Path)
    jitter.add_argument("--fps", type=float, default=30.0)
    jitter.add_argument("--max-deviation-frames", type=float, default=1.0)
    jitter.add_argument("--report", type=Path)

    merge = subparsers.add_parser(
        "merge", help="align and stream-copy merge two files")
    add_common_probe_arguments(merge)
    merge.add_argument("--output", required=True, type=Path)
    merge.add_argument("--correct", choices=("video", "audio", "auto"),
                       default="auto")
    merge.add_argument("--plan-json", type=Path)
    merge.add_argument("--vcodec", default="copy")
    merge.add_argument("--acodec", default="copy")
    merge.add_argument("--overwrite", action="store_true")
    merge.add_argument("--dry-run", action="store_true")
    merge.add_argument("--report", type=Path)

    chains = subparsers.add_parser(
        "chains", help="align recording, push and replay chains from a JSON spec")
    chains.add_argument("--spec", required=True, type=Path)
    chains.add_argument("--output-dir", type=Path)
    chains.add_argument("--correct", choices=("video", "audio", "auto"),
                        default="video")
    chains.add_argument("--segment-seconds", type=float, default=60.0)
    chains.add_argument("--max-deviation-frames", type=float, default=1.0)
    chains.add_argument("--fps", type=float, default=None)
    chains.add_argument("--ffmpeg-path")
    chains.add_argument("--ffprobe-path")
    chains.add_argument("--overwrite", action="store_true")
    chains.add_argument("--dry-run", action="store_true")
    chains.add_argument("--report", type=Path)

    repair = subparsers.add_parser(
        "repair", help="salvage an interrupted recording with a stream-copy remux")
    repair.add_argument("--input", required=True, type=Path)
    repair.add_argument("--output", required=True, type=Path)
    repair.add_argument("--ffmpeg-path")
    repair.add_argument("--ffprobe-path")
    repair.add_argument("--overwrite", action="store_true")
    repair.add_argument("--report", type=Path)

    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.command == "selftest":
            return run_selftest()

        if args.command == "jitter":
            samples = parse_observations(args.observations.resolve())
            report = analyze_jitter(
                samples, args.fps, args.max_deviation_frames)
            write_report(args.report, report)
            print(json.dumps(report, indent=2, ensure_ascii=False))
            return 0 if report["recovered"] else 1

        ffprobe = resolve_executable("ffprobe", args.ffprobe_path)
        if args.command == "plan":
            alignment, correct = plan_for_files(
                ffprobe, args.video.resolve(), args.audio.resolve(),
                args.correct)
            print(json.dumps({
                "correct": correct,
                "alignment": alignment.to_json(),
            }, indent=2, ensure_ascii=False))
            return 0

        if args.command == "locate":
            started = time.perf_counter()
            video_timeline, audio_timeline = load_timelines(
                ffprobe, args.video.resolve(), args.audio.resolve())
            report = build_diagnosis(
                video_timeline, audio_timeline, args.correct,
                args.segment_seconds, args.max_deviation_frames, args.fps)
            report["elapsed_s"] = time.perf_counter() - started
            output = json.dumps(report, indent=2, ensure_ascii=False)
            if args.report:
                args.report.parent.mkdir(parents=True, exist_ok=True)
                args.report.write_text(output + "\n", encoding="utf-8")
            print(output)
            return 0

        if args.command == "chains":
            report = run_chains(args)
            write_report(args.report, report)
            print(json.dumps(report, indent=2, ensure_ascii=False))
            return 0 if report["passed"] else 1

        if args.command == "repair":
            report = repair_media(args)
            write_report(args.report, report)
            print(json.dumps(report, indent=2, ensure_ascii=False))
            return 0

        report = merge_media(args)
        output = json.dumps(report, indent=2, ensure_ascii=False)
        write_report(args.report, report)
        print(output)
        return 0
    except AlignError as exc:
        print(f"avsync_align: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
