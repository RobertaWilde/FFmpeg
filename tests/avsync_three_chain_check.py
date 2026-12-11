#!/usr/bin/env python3
"""End-to-end check for recording, push and replay A/V synchronization.

The test creates one live source with a linear clock-rate error and applies
three intentionally different A/V offsets:

    record:  0 ms
    push:   +250 ms
    replay: -150 ms

It then aligns every chain with tools/avsync_align.py, checks that all three
are within one video frame, measures the recording+push runtime budget,
exercises network-jitter recovery, runs the four-hour model, and repairs a
truncated recording.

Example:

    FFMPEG=/path/to/ffmpeg FFPROBE=/path/to/ffprobe \
        python3 tests/avsync_three_chain_check.py \
        --duration 60 --runs 3 \
        --report artifacts/verify/avsync-three-chain.json
"""

from __future__ import annotations

import argparse
import json
import shutil
import statistics
import sys
import tempfile
from pathlib import Path
from typing import Any

from avsync_align_check import (
    ROOT,
    build_event_segments,
    encode_audio,
    encode_drifted_video,
    make_case,
    measure_sync,
    resolve_executable,
    run_command,
    segment_summary,
    time_command,
    write_segment_csv,
)


def write_json(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        json.dumps(data, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )


def shift_stream(ffmpeg: str, source: Path, output: Path,
                 offset_s: float) -> Path:
    command = [
        ffmpeg, "-hide_banner", "-nostdin", "-y", "-loglevel", "error",
        "-itsoffset", format(offset_s, ".17g"),
        "-i", str(source), "-map", "0", "-c", "copy", str(output),
    ]
    run_command(command)
    return output


def chain_merge_command(ffmpeg: str, video: Path, audio: Path,
                        output: Path) -> list[str]:
    return [
        ffmpeg, "-hide_banner", "-nostdin", "-y", "-loglevel", "error",
        "-copyts", "-i", str(video), "-i", str(audio),
        "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", str(output),
    ]


def run_tool(tool: Path, arguments: list[str]) -> dict[str, Any]:
    result = run_command([sys.executable, str(tool), *arguments])
    try:
        return json.loads(result.stdout)
    except json.JSONDecodeError as exc:
        raise RuntimeError(
            f"tool returned invalid JSON: {result.stdout[-2000:]}") from exc


def probe_duration(ffprobe: str, path: Path) -> float:
    result = run_command([
        ffprobe, "-v", "error", "-show_entries", "format=duration",
        "-of", "default=noprint_wrappers=1:nokey=1", str(path),
    ])
    try:
        return float(result.stdout.strip())
    except ValueError:
        return 0.0


def probe_audio_start(ffprobe: str, path: Path) -> float:
    result = run_command([
        ffprobe, "-v", "error", "-select_streams", "a:0",
        "-show_entries", "stream=start_time",
        "-of", "default=noprint_wrappers=1:nokey=1", str(path),
    ])
    try:
        return float(result.stdout.strip())
    except ValueError:
        return 0.0


def probe_format_start(ffprobe: str, path: Path) -> float:
    result = run_command([
        ffprobe, "-v", "error", "-show_entries", "format=start_time",
        "-of", "default=noprint_wrappers=1:nokey=1", str(path),
    ])
    try:
        return float(result.stdout.strip())
    except ValueError:
        return 0.0


def adjust_offsets_for_container_start(measurement: dict[str, Any],
                                   audio_start: float, format_start: float,
                                   fps: int) -> None:
    correction = format_start - audio_start
    offsets = [value + correction for value in measurement["offsets_s"]]
    measurement["offsets_s"] = offsets
    if offsets:
        measurement["first_offset_s"] = offsets[0]
        measurement["last_offset_s"] = offsets[-1]
        measurement["max_abs_offset_s"] = max(abs(value) for value in offsets)
        measurement["max_abs_frames"] = (
            measurement["max_abs_offset_s"] * fps)
    else:
        measurement["first_offset_s"] = None
        measurement["last_offset_s"] = None
        measurement["max_abs_offset_s"] = None
        measurement["max_abs_frames"] = None


def time_command_group(commands: list[list[str]]) -> float:
    return sum(time_command(command) for command in commands)


def benchmark_groups(baseline: list[list[str]], aligned: list[list[str]],
                     runs: int) -> dict[str, Any]:
    for command in baseline + aligned:
        time_command(command)

    baseline_times: list[float] = []
    aligned_times: list[float] = []
    for index in range(runs):
        if index % 2 == 0:
            baseline_times.append(time_command_group(baseline))
            aligned_times.append(time_command_group(aligned))
        else:
            aligned_times.append(time_command_group(aligned))
            baseline_times.append(time_command_group(baseline))

    ratios = [
        aligned_s / baseline_s
        for aligned_s, baseline_s in zip(aligned_times, baseline_times)
        if baseline_s > 0
    ]
    return {
        "runs": runs,
        "baseline_record_plus_push": {
            "median_s": statistics.median(baseline_times),
            "min_s": min(baseline_times),
            "max_s": max(baseline_times),
            "times_s": baseline_times,
        },
        "aligned_record_plus_push": {
            "median_s": statistics.median(aligned_times),
            "min_s": min(aligned_times),
            "max_s": max(aligned_times),
            "times_s": aligned_times,
        },
        "paired_ratios": ratios,
        "median_paired_ratio": statistics.median(ratios),
    }


def chain_offsets(measurement: dict[str, Any]) -> list[float]:
    return measurement["offsets_s"]


def cross_chain_spread(chains: dict[str, dict[str, Any]]) -> dict[str, Any]:
    values = {name: chain_offsets(chain) for name, chain in chains.items()}
    count = min(len(offsets) for offsets in values.values())
    spreads = [
        max(values[name][index] for name in values) -
        min(values[name][index] for name in values)
        for index in range(count)
    ]
    return {
        "matched_events": count,
        "max_abs_spread_s": max((abs(value) for value in spreads), default=0.0),
        "max_abs_spread_ms": max((abs(value) for value in spreads), default=0.0)
        * 1000.0,
        "initial_spread_ms":
            max(abs(values[name][0] - values[first][0])
                for name in values for first in values)
            * 1000.0 if count else None,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duration", type=int, default=60)
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--width", type=int, default=128)
    parser.add_argument("--height", type=int, default=96)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--segment-seconds", type=float, default=10.0)
    parser.add_argument("--threshold-frames", type=float, default=1.0)
    parser.add_argument("--ffmpeg", default=None)
    parser.add_argument("--ffprobe", default=None)
    parser.add_argument("--tool", type=Path,
                        default=ROOT / "tools" / "avsync_align.py")
    parser.add_argument("--report", type=Path,
                        default=ROOT / "artifacts" / "avsync-three-chain.json")
    parser.add_argument("--work-dir", type=Path, default=None)
    parser.add_argument("--keep-work", action="store_true")
    args = parser.parse_args()

    if (args.duration < 3 or args.fps <= 0 or args.width < 16 or
            args.height < 16 or args.runs < 1 or
            args.segment_seconds <= 0 or args.threshold_frames <= 0):
        print("invalid check arguments", file=sys.stderr)
        return 2
    ffmpeg = resolve_executable(args.ffmpeg, "FFMPEG")
    ffprobe = resolve_executable(args.ffprobe, "FFPROBE")
    if not args.tool.is_file():
        print(f"alignment tool not found: {args.tool}", file=sys.stderr)
        return 2

    if args.work_dir:
        args.work_dir.mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix="avsync-three-", dir=args.work_dir))
    else:
        work = Path(tempfile.mkdtemp(prefix="avsync-three-"))

    try:
        yuv_path, wav_path = make_case(
            work, args.duration, args.fps, args.width, args.height)
        video = work / "video-drift.mkv"
        audio = work / "audio.mka"
        encode_drifted_video(
            ffmpeg, yuv_path, video, args.width, args.height)
        encode_audio(ffmpeg, wav_path, audio)

        push_video = shift_stream(
            ffmpeg, video, work / "video-push.mkv", 0.250)
        replay_audio = shift_stream(
            ffmpeg, audio, work / "audio-replay.mkv", 0.150)
        chain_inputs = {
            "record": (video, audio),
            "push": (push_video, audio),
            "replay": (video, replay_audio),
        }

        baseline_dir = work / "baseline"
        aligned_dir = work / "aligned"
        baseline_dir.mkdir()
        aligned_dir.mkdir()
        baseline_outputs = {
            name: baseline_dir / f"{name}.mkv"
            for name in chain_inputs
        }
        baseline_commands = {
            name: chain_merge_command(
                ffmpeg, source_video, source_audio,
                baseline_outputs[name])
            for name, (source_video, source_audio) in chain_inputs.items()
        }
        for name in chain_inputs:
            run_command(baseline_commands[name])

        baseline_measure: dict[str, dict[str, Any]] = {}
        baseline_segments: dict[str, list[dict[str, Any]]] = {}
        for name, output in baseline_outputs.items():
            measure_dir = baseline_dir / f"measure-{name}"
            measure_dir.mkdir()
            measurement = measure_sync(
                ffmpeg, output, measure_dir, args.fps, args.duration)
            adjust_offsets_for_container_start(
                measurement, probe_audio_start(ffprobe, output),
                probe_format_start(ffprobe, output), args.fps)
            offsets = measurement.pop("offsets_s")
            references = measurement.pop("reference_times_s")
            measurement["offsets_s"] = offsets
            measurement["reference_times_s"] = references
            baseline_measure[name] = measurement
            baseline_segments[name] = build_event_segments(
                offsets, references, args.segment_seconds,
                args.fps, args.threshold_frames)

        spec_path = work / "chains.json"
        tool_report_path = work / "chains-report.json"
        spec = {
            "chains": [
                {
                    "name": name,
                    "video": str(source_video),
                    "audio": str(source_audio),
                    "output": str(aligned_dir / f"{name}.mkv"),
                }
                for name, (source_video, source_audio) in chain_inputs.items()
            ]
        }
        write_json(spec_path, spec)
        tool_data = run_tool(args.tool, [
            "chains", "--spec", str(spec_path),
            "--output-dir", str(aligned_dir),
            "--segment-seconds", str(args.segment_seconds),
            "--max-deviation-frames", str(args.threshold_frames),
            "--fps", str(args.fps),
            "--ffmpeg-path", ffmpeg,
            "--ffprobe-path", ffprobe,
            "--overwrite",
            "--report", str(tool_report_path),
        ])

        aligned_measure: dict[str, dict[str, Any]] = {}
        aligned_segments: dict[str, list[dict[str, Any]]] = {}
        for name in chain_inputs:
            output = aligned_dir / f"{name}.mkv"
            measure_dir = aligned_dir / f"measure-{name}"
            measure_dir.mkdir()
            measurement = measure_sync(
                ffmpeg, output, measure_dir, args.fps, args.duration)
            adjust_offsets_for_container_start(
                measurement, probe_audio_start(ffprobe, output),
                probe_format_start(ffprobe, output), args.fps)
            offsets = measurement.pop("offsets_s")
            references = measurement.pop("reference_times_s")
            measurement["offsets_s"] = offsets
            measurement["reference_times_s"] = references
            aligned_measure[name] = measurement
            aligned_segments[name] = build_event_segments(
                offsets, references, args.segment_seconds,
                args.fps, args.threshold_frames)

        spread = cross_chain_spread({
            name: {
                "offsets_s": baseline_measure[name]["offsets_s"],
            }
            for name in baseline_measure
        })

        jitter_path = work / "jitter-observations.json"
        jitter_samples = []
        for second in range(0, 4 * 3600 + 1, 5):
            offset_s = second / 1000.0
            if 2 * 3600 <= second <= 2 * 3600 + 60:
                offset_s += 0.200
            jitter_samples.append({
                "time_s": float(second),
                "av_offset_s": offset_s,
            })
        write_json(jitter_path, {"samples": jitter_samples})
        jitter_report_path = work / "jitter-report.json"
        jitter_data = run_tool(args.tool, [
            "jitter", "--observations", str(jitter_path),
            "--fps", str(args.fps),
            "--max-deviation-frames", str(args.threshold_frames),
            "--report", str(jitter_report_path),
        ])

        record_aligned = aligned_dir / "record.mkv"
        broken = work / "interrupted.mkv"
        full_size = record_aligned.stat().st_size
        with record_aligned.open("rb") as source, broken.open("wb") as target:
            target.write(source.read(max(1, full_size * 60 // 100)))
        repaired = work / "repaired.mkv"
        repaired_report_path = work / "repair-report.json"
        repair_data = run_tool(args.tool, [
            "repair", "--input", str(broken), "--output", str(repaired),
            "--ffmpeg-path", ffmpeg, "--ffprobe-path", ffprobe,
            "--overwrite", "--report", str(repaired_report_path),
        ])
        repair_measure_dir = work / "repair-measure"
        repair_measure_dir.mkdir()
        repair_measure = measure_sync(
            ffmpeg, repaired, repair_measure_dir, args.fps, args.duration)
        adjust_offsets_for_container_start(
            repair_measure, probe_audio_start(ffprobe, repaired),
            probe_format_start(ffprobe, repaired), args.fps)
        repair_offsets = repair_measure.pop("offsets_s")
        repair_references = repair_measure.pop("reference_times_s")
        repair_segments = build_event_segments(
            repair_offsets, repair_references, args.segment_seconds,
            args.fps, args.threshold_frames)
        repair_measure["offsets_s"] = repair_offsets
        repair_measure["reference_times_s"] = repair_references
        repaired_duration = probe_duration(ffprobe, repaired)

        selftest = run_tool(args.tool, ["selftest"])

        aligned_by_name = {
            chain["name"]: chain for chain in tool_data["chains"]
        }
        budget = benchmark_groups(
            [baseline_commands["record"], baseline_commands["push"]],
            [aligned_by_name["record"]["command"],
             aligned_by_name["push"]["command"]],
            args.runs,
        )
        budget_ratio = budget["median_paired_ratio"]

        aligned_frames = {
            name: aligned_measure[name]["max_abs_frames"] or 0.0
            for name in aligned_measure
        }
        aligned_summaries = {
            name: segment_summary(aligned_segments[name])
            for name in aligned_segments
        }
        baseline_frames = {
            name: baseline_measure[name]["max_abs_frames"] or 0.0
            for name in baseline_measure
        }
        matched_ok = all(
            aligned_measure[name]["matched"] >= args.duration - 2
            for name in aligned_measure
        )
        all_chains_ok = all(
            aligned_frames[name] <= args.threshold_frames + 1e-6 and
            aligned_summaries[name]["exceeding_count"] == 0
            for name in aligned_frames
        )
        repair_ok = (
            repair_data.get("repaired") is True
            and repair_measure["matched"] >= max(2, int(repaired_duration * 0.8))
            and (repair_measure["max_abs_frames"] or 0.0)
            <= args.threshold_frames + 1e-6
            and segment_summary(repair_segments)["exceeding_count"] == 0
        )
        jitter_ok = (
            jitter_data.get("recovered") is True
            and jitter_data.get("jitter_events")
            and jitter_data.get("post_recovery_max_abs_residual_frames", 99.0)
            <= args.threshold_frames + 1e-6
        )
        four_hour_ok = (
            selftest.get("status") == "ok"
            and selftest.get("four_hour_linear_residual_frames_at_30fps") == 0.0
            and selftest.get("four_hour_aligned_segment_max_frames") == 0.0
        )
        spread_ok = 0.350 <= spread["max_abs_spread_s"] <= 0.450
        budget_ok = budget_ratio <= 1.2 + 1e-9
        tool_ok = tool_data.get("passed") is True

        all_ok = (
            matched_ok and all_chains_ok and repair_ok and jitter_ok and
            four_hour_ok and spread_ok and budget_ok and tool_ok
        )

        segment_csv = args.report.with_name(args.report.stem + ".segments.csv")
        write_segment_csv(segment_csv, {
            **{f"baseline-{name}": rows
               for name, rows in baseline_segments.items()},
            **{f"aligned-{name}": rows
               for name, rows in aligned_segments.items()},
            "repaired": repair_segments,
        })

        report = {
            "uid": "82147",
            "requirements": {
                "chains": ["record", "push", "replay"],
                "max_abs_deviation_frames": args.threshold_frames,
                "record_plus_push_overhead_limit": 1.2,
                "network_jitter_recovery": True,
                "continuous_hours": 4,
                "interrupted_file_repair": True,
            },
            "case": {
                "duration_s": args.duration,
                "fps": args.fps,
                "width": args.width,
                "height": args.height,
                "injected_offsets_ms": {
                    "record": 0,
                    "push": 250,
                    "replay": -150,
                },
                "drift": "30 fps frames tagged as 30000/1001",
                "workdir": str(work),
            },
            "baseline": {
                name: {
                    "max_abs_frames": baseline_frames[name],
                    "first_offset_s": baseline_measure[name]["first_offset_s"],
                    "last_offset_s": baseline_measure[name]["last_offset_s"],
                    "segments": segment_summary(baseline_segments[name]),
                }
                for name in baseline_measure
            },
            "aligned": {
                name: {
                    "max_abs_frames": aligned_frames[name],
                    "first_offset_s": aligned_measure[name]["first_offset_s"],
                    "last_offset_s": aligned_measure[name]["last_offset_s"],
                    "matched": aligned_measure[name]["matched"],
                    "segments": aligned_summaries[name],
                }
                for name in aligned_measure
            },
            "cross_chain": spread,
            "tool": tool_data,
            "jitter": jitter_data,
            "repair": {
                "tool_report": repair_data,
                "repaired_duration_s": repaired_duration,
                "measure": repair_measure,
                "segments": segment_summary(repair_segments),
            },
            "selftest": selftest,
            "budget": {
                **budget,
                "record_plus_push_ratio": budget_ratio,
            },
            "checks": {
                "matched_events": matched_ok,
                "three_chains_within_one_frame": all_chains_ok,
                "cross_chain_spread_about_400ms": spread_ok,
                "record_plus_push_within_1_2x": budget_ok,
                "jitter_recovery": jitter_ok,
                "four_hour_model": four_hour_ok,
                "interrupted_file_repair": repair_ok,
                "tool_pass": tool_ok,
            },
            "passed": all_ok,
        }
        write_json(args.report, report)
        print(json.dumps({
            "report": str(args.report),
            "segment_csv": str(segment_csv),
            "baseline_max_frames": baseline_frames,
            "aligned_max_frames": aligned_frames,
            "cross_chain_spread_ms": spread["max_abs_spread_ms"],
            "record_plus_push_ratio": budget_ratio,
            "jitter_recovered": jitter_data.get("recovered"),
            "four_hour_residual_frames":
                selftest.get("four_hour_linear_residual_frames_at_30fps"),
            "repair_duration_s": repaired_duration,
            "repair_max_frames": repair_measure["max_abs_frames"],
            "passed": all_ok,
            "workdir": str(work),
        }, indent=2, ensure_ascii=False))
        return 0 if all_ok else 1
    finally:
        if args.keep_work:
            print(f"work directory retained: {work}", file=sys.stderr)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
