#!/usr/bin/env python3
"""Align independently processed audio and video timelines.

Separate audio and video processing can leave the two files with different
clock rates.  A nominal 30 fps sequence tagged as 30000/1001 is the common
case: the error is a constant rate ratio and therefore grows linearly with
time.  This tool estimates one affine mapping

    reference_time = scale * target_time + offset

from packet timestamps, accounts for audio Skip Samples priming, and applies
the mapping with ffmpeg input timestamp options.  The default merge keeps both
streams in copy mode, so alignment does not require decoding or encoding.

The tool can also consume an explicit plan produced by `plan` or by external
synchronization markers through `merge --plan-json`.
"""

from __future__ import annotations

import argparse
import dataclasses
import json
import shutil
import subprocess
import sys
import time
from fractions import Fraction
from pathlib import Path
from typing import Any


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
        args: list[str] = []
        if self.offset:
            offset_before_scale = self.offset / self.scale
            args.extend(("-itsoffset", format_float(offset_before_scale)))
        args.extend(("-itsscale", format_float(self.scale)))
        return args


def format_float(value: Fraction | float) -> str:
    return format(float(value), ".17g")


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
        "stream=index,codec_type,time_base,start_time,duration,sample_rate,"
        "r_frame_rate,avg_frame_rate,nb_frames:"
        "format=duration,start_time:"
        "packet=pts,duration,side_data_list",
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


def nearest_ticks(value: Fraction) -> int:
    return int(value.numerator * 2 + value.denominator) // (2 * value.denominator)


def packet_span(path: Path, media_type: str,
                probe: dict[str, Any]) -> tuple[Fraction, Fraction]:
    stream = select_stream(probe, media_type)
    packets = probe.get("packets", [])
    time_base = Fraction(str(stream.get("time_base", "1/1000000")))
    timed: list[tuple[Fraction, Fraction]] = []
    first_packet: dict[str, Any] | None = None
    for packet in packets:
        pts_text = packet.get("pts")
        if pts_text in (None, "N/A"):
            continue
        pts = Fraction(int(pts_text)) * time_base
        duration = Fraction(int(packet.get("duration") or 0)) * time_base
        timed.append((pts, duration))
        if first_packet is None:
            first_packet = packet

    if not timed:
        format_info = probe.get("format", {})
        start_text = stream.get("start_time") or format_info.get("start_time") or "0"
        duration_text = stream.get("duration") or format_info.get("duration") or "0"
        start = Fraction(str(start_text))
        end = start + Fraction(str(duration_text))
        if end <= start:
            raise AlignError(f"no usable timestamps in {path}")
        return start, end

    start = timed[0][0]
    end = max(pts + duration for pts, duration in timed)

    if media_type == "audio" and first_packet is not None:
        sample_rate = int(stream.get("sample_rate") or 0)
        for side_data in first_packet.get("side_data_list") or []:
            if side_data.get("side_data_type") != "Skip Samples":
                continue
            skip_samples = int(side_data.get("skip_samples") or 0)
            if sample_rate <= 0 or skip_samples <= 0:
                continue
            skip_ticks = nearest_ticks(
                Fraction(skip_samples) * time_base.denominator
                / (sample_rate * time_base.numerator)
            )
            start = (int(first_packet["pts"]) + skip_ticks) * time_base

    if end <= start:
        raise AlignError(f"invalid timeline span for {path}: {start}..{end}")
    return start, end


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


def plan_for_files(ffprobe: str, video: Path, audio: Path,
                    correct: str) -> tuple[Alignment, str]:
    video_probe = probe_media(ffprobe, video)
    audio_probe = probe_media(ffprobe, audio)
    video_start, video_end = packet_span(video, "video", video_probe)
    audio_start, audio_end = packet_span(audio, "audio", audio_probe)

    if correct in ("video", "auto"):
        alignment = alignment_from_spans(
            video_start, video_end, audio_start, audio_end)
        return alignment, "video"
    if correct == "audio":
        alignment = alignment_from_spans(
            audio_start, audio_end, video_start, video_end)
        return alignment, "audio"
    raise AlignError(f"unsupported correction target: {correct}")


def alignment_from_plan(plan_data: dict[str, Any], correct: str) -> tuple[Alignment, str]:
    if isinstance(plan_data.get("alignment"), dict):
        correct = plan_data.get("correct", correct)
        plan_data = plan_data["alignment"]
    alignment = Alignment(
        scale=Fraction(plan_data["scale"]),
        offset=Fraction(plan_data.get("offset_s", "0")),
        target_start=Fraction(plan_data.get("target_start_s", "0")),
        target_end=Fraction(plan_data.get("target_end_s", "0")),
        reference_start=Fraction(plan_data.get("reference_start_s", "0")),
        reference_end=Fraction(plan_data.get("reference_end_s", "0")),
    )
    if correct == "auto":
        correct = "video"
    if correct not in ("video", "audio"):
        raise AlignError(f"unsupported correction target: {correct}")
    return alignment, correct


def build_merge_command(ffmpeg: str, video: Path, audio: Path, output: Path,
                        alignment: Alignment, correct: str,
                        overwrite: bool, vcodec: str, acodec: str) -> list[str]:
    command = [
        ffmpeg, "-hide_banner", "-nostdin",
        "-y" if overwrite else "-n",
        "-loglevel", "error",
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
    video = Path(args.video).resolve()
    audio = Path(args.audio).resolve()
    output = Path(args.output).resolve()
    for path in (video, audio):
        if not path.is_file():
            raise AlignError(f"input file does not exist: {path}")
    output.parent.mkdir(parents=True, exist_ok=True)

    plan_started = time.perf_counter()
    if args.plan_json:
        plan_data = json.loads(Path(args.plan_json).read_text())
        alignment, correct = alignment_from_plan(plan_data, args.correct)
    else:
        alignment, correct = plan_for_files(
            ffprobe, video, audio, args.correct)
    plan_elapsed = time.perf_counter() - plan_started

    command = build_merge_command(
        ffmpeg, video, audio, output, alignment, correct,
        args.overwrite, args.vcodec, args.acodec)
    report: dict[str, Any] = {
        "tool": "tools/avsync_align.py",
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


def selftest() -> int:
    drift_scale = Fraction(1000, 1001)
    one_hour = Fraction(3600)

    alignment = alignment_from_spans(
        Fraction(0), one_hour / drift_scale, Fraction(0), one_hour)
    assert alignment.scale == drift_scale
    assert alignment.offset == 0

    linear_residual = Fraction(0)
    for second in range(3601):
        target = Fraction(second) / drift_scale
        corrected = alignment.scale * target + alignment.offset
        linear_residual = max(linear_residual, abs(corrected - second))
    assert linear_residual == 0

    offset_seconds = Fraction(1, 25)
    shifted_start = offset_seconds / drift_scale
    shifted_end = (one_hour + offset_seconds) / drift_scale
    shifted = alignment_from_spans(
        shifted_start, shifted_end, Fraction(0), one_hour)
    assert shifted.scale == drift_scale
    assert shifted.offset == -offset_seconds
    for second in range(3601):
        target = (Fraction(second) + offset_seconds) / drift_scale
        corrected = shifted.scale * target + shifted.offset
        assert abs(corrected - second) == 0

    frame_duration = Fraction(1, 30)
    quantization_error = Fraction(0)
    for frame_index in range(30 * 3600 + 1):
        tagged_time = Fraction(frame_index, 30) / drift_scale
        corrected_time = drift_scale * tagged_time
        rounded_ms = nearest_ticks(corrected_time * 1000)
        residual = abs(Fraction(rounded_ms, 1000) - Fraction(frame_index, 30))
        quantization_error = max(quantization_error, residual)
    assert quantization_error <= Fraction(1, 2000)

    encoded_scale = Fraction(format_float(drift_scale))
    decimal_error_at_one_hour = abs((encoded_scale - drift_scale) * one_hour)
    assert decimal_error_at_one_hour < Fraction(1, 1_000_000)

    print(json.dumps({
        "status": "ok",
        "one_hour_linear_residual_frames_at_30fps": float(linear_residual / frame_duration),
        "offset_case_residual_frames": 0.0,
        "one_hour_packet_rounding_max_s": float(quantization_error),
        "one_hour_decimal_scale_error_s": float(decimal_error_at_one_hour),
        "frame_duration_s": float(frame_duration),
    }, indent=2))
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)

    subparsers.add_parser("selftest", help="run deterministic one-hour model checks")

    plan = subparsers.add_parser("plan", help="estimate alignment without writing output")
    plan.add_argument("--video", required=True, type=Path)
    plan.add_argument("--audio", required=True, type=Path)
    plan.add_argument("--correct", choices=("video", "audio", "auto"), default="video")
    plan.add_argument("--ffmpeg-path")
    plan.add_argument("--ffprobe-path")

    merge = subparsers.add_parser("merge", help="align and stream-copy merge two files")
    merge.add_argument("--video", required=True, type=Path)
    merge.add_argument("--audio", required=True, type=Path)
    merge.add_argument("--output", required=True, type=Path)
    merge.add_argument("--correct", choices=("video", "audio", "auto"), default="auto")
    merge.add_argument("--plan-json", type=Path)
    merge.add_argument("--ffmpeg-path")
    merge.add_argument("--ffprobe-path")
    merge.add_argument("--vcodec", default="copy")
    merge.add_argument("--acodec", default="copy")
    merge.add_argument("--overwrite", action="store_true")
    merge.add_argument("--dry-run", action="store_true")
    merge.add_argument("--report", type=Path)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.command == "selftest":
            return selftest()
        if args.command == "plan":
            ffprobe = resolve_executable("ffprobe", args.ffprobe_path)
            alignment, correct = plan_for_files(
                ffprobe, args.video.resolve(), args.audio.resolve(), args.correct)
            print(json.dumps({"correct": correct, "alignment": alignment.to_json()},
                             indent=2))
            return 0
        if args.command == "merge":
            report = merge_media(args)
            if args.report:
                args.report.parent.mkdir(parents=True, exist_ok=True)
                args.report.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")
            print(json.dumps(report, indent=2, ensure_ascii=False))
            return 0
    except AlignError as exc:
        print(f"avsync_align: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
