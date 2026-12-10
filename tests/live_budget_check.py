#!/usr/bin/env python3
"""Acceptance checks for live-stream bitrate budgeting.

The checks exercise the MPEG encoder's cbr_padding option and the MPEG-TS
omit_null_packets flag with the regular ffmpeg CLI:

* a static scene must not consume the constant-bitrate budget;
* a moving scene must stay within the budget;
* decoded quality must not regress;
* a long run must not show increasing bandwidth;
* decoded frames and timestamps must match the source timeline.
"""

import argparse
import csv
import os
import subprocess
import sys
import tempfile
from pathlib import Path


STATIC_SOURCE = (
    "color=s={w}x{h}:r=25:d={d},format=yuv420p,"
    "drawbox=x={x}:y={y}:w={bw}:h={bh}:c=white:t=fill"
)
MOTION_SOURCE = "testsrc2=s={w}x{h}:r=25:d={d},format=yuv420p"


def source(kind, width, height, duration):
    if kind == "static":
        return STATIC_SOURCE.format(
            w=width,
            h=height,
            d=duration,
            x=width // 3,
            y=height // 3,
            bw=max(width // 3, 2),
            bh=max(height // 3, 2),
        )
    return MOTION_SOURCE.format(w=width, h=height, d=duration)


def run(cmd, *, capture=False):
    result = subprocess.run(
        cmd,
        check=True,
        text=True,
        stdout=subprocess.PIPE if capture else subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    return result.stdout + result.stderr if capture else ""


def bitrate(path, duration):
    return os.path.getsize(path) * 8 / duration


def psnr(ffmpeg, encoded, source_url):
    text = run(
        [
            ffmpeg,
            "-hide_banner",
            "-loglevel",
            "info",
            "-f",
            "mpegvideo",
            "-i",
            encoded,
            "-f",
            "lavfi",
            "-i",
            source_url,
            "-lavfi",
            "[0:v][1:v]psnr",
            "-c:v",
            "rawvideo",
            "-f",
            "null",
            "-",
        ],
        capture=True,
    )
    try:
        return float(text.rsplit("average:", 1)[1].split()[0])
    except (IndexError, ValueError):
        raise RuntimeError(f"could not parse PSNR from:\n{text}")


def encode(ffmpeg, source_url, output, budget, *, live, muxrate=None):
    budget = int(budget)
    cmd = [
        ffmpeg,
        "-hide_banner",
        "-loglevel",
        "error",
        "-y",
        "-f",
        "lavfi",
        "-i",
        source_url,
        "-c:v",
        "mpeg2video",
        "-b:v",
        str(budget),
        "-minrate",
        str(budget),
        "-maxrate",
        str(budget),
        "-bufsize",
        str(budget * 2),
        "-qmin",
        "2",
        "-qmax",
        "31",
        "-g",
        "50",
    ]
    cmd += ["-cbr_padding", "0" if live else "1"]
    if muxrate is None:
        cmd += ["-f", "mpeg2video", output]
    else:
        if live:
            cmd += ["-mpegts_flags", "+omit_null_packets"]
        cmd += ["-muxrate", str(muxrate), "-f", "mpegts", output]
    run(cmd)


def read_packets(ffprobe, path):
    text = run(
        [
            ffprobe,
            "-hide_banner",
            "-loglevel",
            "error",
            "-show_entries",
            "packet=pts_time,size",
            "-of",
            "csv=p=0",
            path,
        ],
        capture=True,
    )
    packets = []
    for row in csv.reader(text.splitlines()):
        if len(row) != 2 or not row[0] or row[0] in ("N/A", "nan"):
            continue
        packets.append((float(row[0]), int(row[1])))
    return packets


def window_rate(packets, start, end):
    total = sum(size for pts, size in packets if start <= pts < end)
    return total * 8 / (end - start)


def check_static_and_motion(ffmpeg, work, duration):
    checks = []
    for kind in ("static", "motion"):
        src = source(kind, 640, 360, duration)
        base = work / f"{kind}-base.m2v"
        live = work / f"{kind}-live.m2v"

        encode(ffmpeg, src, str(base), 2_000_000, live=False)
        encode(ffmpeg, src, str(live), 2_000_000, live=True)

        base_rate = bitrate(base, duration)
        live_rate = bitrate(live, duration)
        base_psnr = psnr(ffmpeg, str(base), src)
        live_psnr = psnr(ffmpeg, str(live), src)
        checks.append((kind, base_rate, live_rate, base_psnr, live_psnr))

        if kind == "static":
            assert live_rate <= 0.60 * base_rate, (
                f"static bandwidth not reduced: {live_rate:.0f} vs {base_rate:.0f}"
            )
        assert live_rate <= 1.05 * 2_000_000, (
            f"{kind} bandwidth above budget: {live_rate:.0f}"
        )
        assert live_psnr + 0.01 >= base_psnr, (
            f"{kind} quality regressed: {live_psnr:.3f} vs {base_psnr:.3f}"
        )

    print("static/motion bandwidth and quality:")
    for kind, base_rate, live_rate, base_psnr, live_psnr in checks:
        print(
            f"  {kind:6s} {base_rate / 1000:8.1f} -> {live_rate / 1000:8.1f} kbit/s, "
            f"PSNR {base_psnr:.3f} -> {live_psnr:.3f} dB"
        )


def check_mpegts(ffmpeg, work, duration):
    src = source("static", 640, 360, duration)
    base = work / "static-muxrate.ts"
    live = work / "static-muxrate-live.ts"

    encode(ffmpeg, src, str(base), 2_000_000, live=False, muxrate=2_000_000)
    encode(ffmpeg, src, str(live), 2_000_000, live=True, muxrate=2_000_000)

    base_rate = bitrate(base, duration)
    live_rate = bitrate(live, duration)
    assert live_rate <= 0.60 * base_rate, (
        f"MPEG-TS static bandwidth not reduced: {live_rate:.0f} vs {base_rate:.0f}"
    )
    print(
        f"MPEG-TS static muxrate {base_rate / 1000:.1f} -> "
        f"{live_rate / 1000:.1f} kbit/s"
    )


def check_long_run(ffmpeg, ffprobe, work, seconds):
    width, height = 160, 90
    src = source("static", width, height, seconds)
    output = work / "long-static.ts"
    budget = 400_000
    encode(ffmpeg, src, str(output), budget, live=True, muxrate=budget)

    packets = read_packets(ffprobe, str(output))
    assert packets, "no packets in long-run output"
    expected_frames = seconds * 25
    assert len(packets) == expected_frames, (
        f"frame count changed: {len(packets)} != {expected_frames}"
    )
    assert all(b[0] > a[0] for a, b in zip(packets, packets[1:])), (
        "packet timestamps are not monotonic"
    )

    first = window_rate(packets, 0, min(60, seconds))
    last_start = max(seconds - 60, 0)
    last = window_rate(packets, last_start, seconds)
    assert last <= 1.05 * first, (
        f"bandwidth climbs over the long run: {first:.0f} -> {last:.0f}"
    )
    assert last <= 1.05 * budget, (
        f"long-run bandwidth above budget: {last:.0f} > {budget}"
    )
    print(
        f"long run  {first / 1000:.1f} -> {last / 1000:.1f} kbit/s over "
        f"{seconds / 3600:.1f} h, frames={len(packets)}"
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ffmpeg", default=os.environ.get("FFMPEG", "ffmpeg"))
    parser.add_argument("--ffprobe", default=os.environ.get("FFPROBE", "ffprobe"))
    parser.add_argument("--long-seconds", type=int, default=7200)
    args = parser.parse_args()

    if not Path(args.ffmpeg).exists():
        raise SystemExit(f"ffmpeg not found: {args.ffmpeg}")

    ffmpeg = str(Path(args.ffmpeg).resolve())
    ffprobe = str(
        Path(args.ffprobe).resolve()
        if Path(args.ffprobe).exists()
        else Path(ffmpeg).with_name("ffprobe")
    )

    with tempfile.TemporaryDirectory(prefix="live-budget-") as tmp:
        work = Path(tmp)
        check_static_and_motion(ffmpeg, work, 10)
        check_mpegts(ffmpeg, work, 10)
        check_long_run(ffmpeg, ffprobe, work, args.long_seconds)

    print("LIVE_BUDGET_OK")


if __name__ == "__main__":
    main()
