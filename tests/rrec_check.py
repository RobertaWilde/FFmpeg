#!/usr/bin/env python3
"""End-to-end checks for the FFmpeg RREC robust recording container.

The checker uses the freshly built ffmpeg/ffprobe binaries and real encoded
audio/video.  It independently parses the RREC framing and compact indexes,
exercises crash/truncation recovery, process locking, low-space degradation
and measures the muxing overhead against the Matroska baseline.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
try:
    import resource
except ImportError:  # pragma: no cover - non-POSIX FATE hosts
    resource = None
import shutil
import signal
import statistics
import struct
import subprocess
import sys
import time
import traceback

ROOT = pathlib.Path(__file__).resolve().parents[1]
MAGIC = b"RREC0001"
TAG_HEADER = b"RRHD"
TAG_STREAM = b"RSTM"
TAG_BLOCK = b"RBLK"
TAG_PACKET = b"RPKT"
TAG_INDEX = b"RIDX"
TAG_TRAILER = b"REND"
TRAILER_CLEAN = 1
TRAILER_CONTINUED = 2
TRAILER_SPACE_STOP = 4


class CheckFailure(RuntimeError):
    pass


def default_binary(name: str) -> str:
    env_name = "FFMPEG" if name == "ffmpeg" else "FFPROBE"
    value = os.environ.get(env_name)
    if value:
        return value
    candidate = ROOT / name
    if candidate.exists():
        return str(candidate)
    return shutil.which(name) or name


def run_command(command: list[str], timeout: int = 180, check: bool = True,
                env: dict | None = None, preexec_fn=None) -> subprocess.CompletedProcess:
    try:
        result = subprocess.run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
            env=env,
            preexec_fn=preexec_fn,
        )
    except subprocess.TimeoutExpired as exc:
        output = (exc.stdout or "") + (exc.stderr or "")
        raise CheckFailure(f"command timed out after {timeout}s: {' '.join(command)}\n{output}")

    if check and result.returncode != 0:
        raise CheckFailure(
            f"command failed ({result.returncode}): {' '.join(command)}\n"
            f"STDOUT:\n{result.stdout[-4000:]}\nSTDERR:\n{result.stderr[-8000:]}"
        )
    return result


def ffprobe_json(ffprobe: str, path: pathlib.Path, extra: list[str] | None = None) -> dict:
    command = [ffprobe, "-v", "error"]
    if extra:
        command.extend(extra)
    command.extend(["-of", "json", str(path)])
    result = run_command(command, timeout=120)
    return json.loads(result.stdout)


def assert_decode(ffmpeg: str, path: pathlib.Path, timeout: int = 300) -> None:
    result = run_command(
        [ffmpeg, "-v", "error", "-xerror", "-i", str(path),
         "-c:v", "mpeg4", "-c:a", "aac", "-f", "null", "-"],
        timeout=timeout,
        check=False,
    )
    if result.returncode != 0:
        raise CheckFailure(f"decode failed for {path}: {result.stderr[-8000:]}")


def repair_to_rrec(ffmpeg: str, source: pathlib.Path, target: pathlib.Path) -> subprocess.CompletedProcess:
    return run_command(
        [ffmpeg, "-y", "-v", "error", "-i", str(source),
         "-map", "0", "-c", "copy", "-f", "rrec", str(target)],
        timeout=300,
        check=False,
    )


def lock_is_held(lock_path: pathlib.Path) -> bool | None:
    try:
        import fcntl
    except ImportError:
        return None
    descriptor = os.open(lock_path, os.O_RDWR | os.O_CREAT, 0o600)
    try:
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return True
        fcntl.flock(descriptor, fcntl.LOCK_UN)
        return False
    finally:
        os.close(descriptor)


def record_command(ffmpeg: str, output: pathlib.Path, duration: float = 6,
                   width: int = 160, height: int = 120, fps: int = 25,
                   audio: bool = True, video_codec: str = "mpeg4",
                   audio_codec: str = "aac", checkpoint: int = 16,
                   mux_options: list[str] | None = None,
                   realtime: bool = False, video_bitrate: str | None = None) -> list[str]:
    command = [ffmpeg, "-y", "-hide_banner", "-loglevel", "info"]
    if realtime:
        command.append("-re")
    command.extend([
        "-f", "lavfi",
        "-i", f"testsrc2=size={width}x{height}:rate={fps}:duration={duration}",
    ])
    if audio:
        command.extend([
            "-f", "lavfi",
            "-i", f"sine=frequency=440:sample_rate=8000:duration={duration}",
        ])
    command.extend(["-map", "0:v:0"])
    if audio:
        command.extend(["-map", "1:a:0", "-c:a", audio_codec])
        if audio_codec == "aac":
            command.extend(["-b:a", "32k", "-ar", "8000", "-ac", "1"])
    command.extend(["-c:v", video_codec])
    if video_bitrate:
        command.extend(["-b:v", video_bitrate])
    elif video_codec == "mpeg4":
        command.extend(["-q:v", "12", "-g", str(fps)])
    command.extend(["-f", "rrec", "-checkpoint_packets", str(checkpoint)])
    if mux_options:
        command.extend(mux_options)
    command.append(str(output))
    return command


def parse_rrec(path: pathlib.Path) -> dict:
    """Parse RREC framing and validate compact index offsets."""
    info: dict = {
        "path": str(path),
        "magic_ok": False,
        "streams": [],
        "packets": [],
        "packet_count": 0,
        "index_entry_count": 0,
        "blocks": [],
        "index_records": [],
        "trailer": None,
        "errors": [],
    }
    packet_by_offset: dict[int, dict] = {}
    indexed_offsets: set[int] = set()

    with path.open("rb") as handle:
        magic = handle.read(8)
        info["magic_ok"] = magic == MAGIC
        if not info["magic_ok"]:
            info["errors"].append("bad RREC magic")
            return info

        while True:
            tag_offset = handle.tell()
            tag = handle.read(4)
            if not tag:
                break
            if len(tag) != 4:
                info["errors"].append(f"truncated tag at {tag_offset}")
                break
            length_bytes = handle.read(8)
            if len(length_bytes) != 8:
                info["errors"].append(f"truncated record length at {tag_offset}")
                break
            record_size = struct.unpack("<Q", length_bytes)[0]
            if record_size > (1 << 62):
                info["errors"].append(f"implausible record size {record_size} at {tag_offset}")
                break

            if tag == TAG_STREAM:
                payload = handle.read(record_size)
                if len(payload) != record_size:
                    info["errors"].append("truncated stream descriptor")
                    break
                values = struct.unpack_from("<IIIIIIIIIIIQqII", payload, 0)
                (stream_index, codec_type, codec_id, codec_tag, tb_num, tb_den,
                 width, height, sample_rate, channels, layout_order, layout_mask,
                 bit_rate, bits_per_sample, extradata_size) = values
                info["streams"].append({
                    "index": stream_index,
                    "codec_type": codec_type,
                    "codec_id": codec_id,
                    "codec_tag": codec_tag,
                    "time_base": [tb_num, tb_den],
                    "width": width,
                    "height": height,
                    "sample_rate": sample_rate,
                    "channels": channels,
                    "layout_order": layout_order,
                    "layout_mask": layout_mask,
                    "bit_rate": bit_rate,
                    "bits_per_coded_sample": bits_per_sample,
                    "extradata_size": extradata_size,
                })
            elif tag == TAG_BLOCK:
                payload = handle.read(record_size)
                if len(payload) != record_size or record_size < 16:
                    info["errors"].append("truncated block record")
                    break
                block_id, session_id = struct.unpack_from("<QQ", payload, 0)
                info["blocks"].append({
                    "tag_offset": tag_offset,
                    "block_id": block_id,
                    "session_id": session_id,
                })

            elif tag == TAG_PACKET:
                header = handle.read(36)
                if len(header) != 36:
                    info["errors"].append(f"truncated packet header at {tag_offset}")
                    break
                stream_index, flags = struct.unpack_from("<II", header, 0)
                pts, dts, duration = struct.unpack_from("<qqq", header, 8)
                data_size = struct.unpack_from("<I", header, 32)[0]
                expected_size = 40 + data_size
                if record_size != expected_size:
                    info["errors"].append(
                        f"packet length mismatch at {tag_offset}: record={record_size} "
                        f"expected={expected_size}"
                    )
                packet = {
                    "offset": tag_offset,
                    "stream": stream_index,
                    "flags": flags,
                    "pts": pts,
                    "dts": dts,
                    "duration": duration,
                    "size": data_size,
                }
                info["packets"].append(packet)
                info["packet_count"] += 1
                packet_by_offset[tag_offset] = packet
                handle.seek(data_size + 4, os.SEEK_CUR)

            elif tag == TAG_INDEX:
                payload = handle.read(record_size)
                if len(payload) != record_size or record_size < 4:
                    info["errors"].append("truncated index record")
                    break
                count = struct.unpack_from("<I", payload, 0)[0]
                entries = []
                offset = 4
                for _ in range(count):
                    if offset + 20 > len(payload):
                        info["errors"].append("index entry out of bounds")
                        break
                    stream_index, flags, data_size = struct.unpack_from("<III", payload, offset)
                    packet_offset = struct.unpack_from("<Q", payload, offset + 12)[0]
                    offset += 20
                    entry = {
                        "stream": stream_index,
                        "flags": flags,
                        "size": data_size,
                        "offset": packet_offset,
                    }
                    entries.append(entry)
                    indexed_offsets.add(packet_offset)
                    info["index_entry_count"] += 1
                info["index_records"].append({"tag_offset": tag_offset, "count": count, "entries": entries})

            elif tag == TAG_TRAILER:
                payload = handle.read(record_size)
                if len(payload) != record_size or record_size < 28:
                    info["errors"].append("truncated trailer record")
                    break
                version, flags = struct.unpack_from("<II", payload, 0)
                session_id, total_packets, block_count = struct.unpack_from("<QQI", payload, 8)
                offset = 28
                trailer_blocks = []
                for _ in range(block_count):
                    if offset + 28 > len(payload):
                        info["errors"].append("trailer block directory out of bounds")
                        break
                    block_id, block_offset, index_offset = struct.unpack_from("<QQQ", payload, offset)
                    packet_count = struct.unpack_from("<I", payload, offset + 24)[0]
                    offset += 28
                    trailer_blocks.append({
                        "block_id": block_id,
                        "block_offset": block_offset,
                        "index_offset": index_offset,
                        "packet_count": packet_count,
                    })
                next_url = ""
                if offset + 4 <= len(payload):
                    next_length = struct.unpack_from("<I", payload, offset)[0]
                    offset += 4
                    if offset + next_length <= len(payload):
                        next_url = payload[offset:offset + next_length].decode("utf-8", "replace")
                info["trailer"] = {
                    "version": version,
                    "flags": flags,
                    "session_id": session_id,
                    "total_packets": total_packets,
                    "blocks": trailer_blocks,
                    "next_url": next_url,
                }
            else:
                handle.seek(record_size, os.SEEK_CUR)

        for index_record in info["index_records"]:
            for entry in index_record["entries"]:
                packet = packet_by_offset.get(entry["offset"])
                if packet is None:
                    info["errors"].append(f"index points to missing packet offset {entry['offset']}")
                    continue
                for field in ("stream", "flags", "size"):
                    if packet[field] != entry[field]:
                        info["errors"].append(
                            f"index field {field} mismatch at {entry['offset']}: "
                            f"index={entry[field]} packet={packet[field]}"
                        )
                handle.seek(entry["offset"])
                located_tag = handle.read(4)
                located_length = handle.read(8)
                if located_tag != TAG_PACKET:
                    info["errors"].append(f"index offset {entry['offset']} does not point to RPKT")
                elif len(located_length) == 8:
                    actual_size = struct.unpack("<Q", located_length)[0]
                    if actual_size != 40 + entry["size"]:
                        info["errors"].append(f"index offset {entry['offset']} has wrong record length")

        missing_indexes = set(packet_by_offset) - indexed_offsets
        if info["trailer"] is not None and not missing_indexes:
            if info["trailer"]["total_packets"] != info["packet_count"]:
                info["errors"].append("trailer packet count does not match parsed packets")
            if len(info["trailer"]["blocks"]) != len(info["blocks"]):
                info["errors"].append("trailer block count does not match block records")
            block_tag_offsets = {block["tag_offset"]: block for block in info["blocks"]}
            index_tag_offsets = {record["tag_offset"]: record for record in info["index_records"]}
            for trailer_block in info["trailer"]["blocks"]:
                block = block_tag_offsets.get(trailer_block["block_offset"])
                index_record = index_tag_offsets.get(trailer_block["index_offset"])
                if block is None:
                    info["errors"].append("trailer references missing block offset")
                elif block["block_id"] != trailer_block["block_id"]:
                    info["errors"].append("trailer block id mismatch")
                if index_record is None:
                    info["errors"].append("trailer references missing index offset")
                elif index_record["count"] != trailer_block["packet_count"]:
                    info["errors"].append("trailer block packet count does not match RIDX")
        elif missing_indexes:
            info["recovered_unindexed_packets"] = len(missing_indexes)

    return info


def assert_clean_index(path: pathlib.Path) -> dict:
    parsed = parse_rrec(path)
    if not parsed["magic_ok"]:
        raise CheckFailure(f"{path}: bad magic")
    if parsed["errors"]:
        raise CheckFailure(f"{path}: index validation errors: {parsed['errors'][:10]}")
    if parsed["trailer"] is None:
        raise CheckFailure(f"{path}: missing clean trailer/master index")
    if parsed["packet_count"] == 0 or parsed["index_entry_count"] == 0:
        raise CheckFailure(f"{path}: empty packet/index stream")
    return parsed


class CheckSuite:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.ffmpeg = args.ffmpeg or default_binary("ffmpeg")
        self.ffprobe = args.ffprobe or default_binary("ffprobe")
        self.work = pathlib.Path(args.work_dir).resolve()
        self.work.mkdir(parents=True, exist_ok=True)
        self.results: list[dict] = []
        self.started = time.time()

    def check(self, name: str, function):
        started = time.perf_counter()
        try:
            detail = function() or {}
            result = {"name": name, "status": "pass", "seconds": round(time.perf_counter() - started, 3), "detail": detail}
            print(f"PASS {name} ({result['seconds']}s) {json.dumps(detail, ensure_ascii=False)[:500]}")
        except Exception as exc:
            result = {
                "name": name,
                "status": "fail",
                "seconds": round(time.perf_counter() - started, 3),
                "error": str(exc),
                "traceback": traceback.format_exc(),
            }
            print(f"FAIL {name}: {exc}")
        self.results.append(result)
        return result

    def write_report(self, report_path: pathlib.Path):
        report = {
            "uid": "82167",
            "ffmpeg": self.ffmpeg,
            "ffprobe": self.ffprobe,
            "work_dir": str(self.work),
            "elapsed_seconds": round(time.time() - self.started, 3),
            "passed": sum(item["status"] == "pass" for item in self.results),
            "failed": sum(item["status"] == "fail" for item in self.results),
            "results": self.results,
        }
        report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
        print(f"REPORT {report_path} passed={report['passed']} failed={report['failed']}")
        return report

    def test_basic_roundtrip(self):
        directory = self.work / "basic"
        directory.mkdir(exist_ok=True)
        output = directory / "recording.rrec"
        command = record_command(self.ffmpeg, output, duration=6, checkpoint=16)
        recorded = run_command(command, timeout=180)
        if "rrec muxer AVOptions" in recorded.stderr:
            raise CheckFailure("RREC options were not accepted")

        probe = ffprobe_json(self.ffprobe, output, ["-show_format", "-show_streams"])
        types = {stream.get("codec_type"): stream for stream in probe["streams"]}
        if "video" not in types or "audio" not in types:
            raise CheckFailure(f"missing streams: {[s.get('codec_type') for s in probe['streams']]}")
        if types["video"].get("codec_name") != "mpeg4":
            raise CheckFailure(f"unexpected video codec {types['video'].get('codec_name')}")
        if types["audio"].get("codec_name") != "aac":
            raise CheckFailure(f"unexpected audio codec {types['audio'].get('codec_name')}")
        assert_decode(self.ffmpeg, output)
        parsed = assert_clean_index(output)

        copied = directory / "copied.rrec"
        copy_result = repair_to_rrec(self.ffmpeg, output, copied)
        if copy_result.returncode != 0:
            raise CheckFailure(f"rrec-to-rrec copy failed: {copy_result.stderr[-8000:]}")
        copied_info = assert_clean_index(copied)

        mkv = directory / "recording.mkv"
        run_command([self.ffmpeg, "-y", "-v", "error", "-i", str(output), "-c", "copy", str(mkv)])
        mkv_probe = ffprobe_json(self.ffprobe, mkv, ["-show_entries", "format=duration,size"])
        if float(mkv_probe["format"].get("duration", 0)) < 5.5:
            raise CheckFailure("remuxed Matroska duration is too short")

        return {
            "rrec_bytes": output.stat().st_size,
            "packets": parsed["packet_count"],
            "index_entries": parsed["index_entry_count"],
            "blocks": len(parsed["blocks"]),
            "copied_packets": copied_info["packet_count"],
            "mkv_duration": mkv_probe["format"].get("duration"),
        }

    def test_crash_and_truncation_recovery(self):
        directory = self.work / "recovery"
        directory.mkdir(exist_ok=True)
        crashed = directory / "killed.rrec"
        log_path = directory / "kill-record.log"
        command = record_command(
            self.ffmpeg, crashed, duration=30, checkpoint=8, realtime=True,
            width=160, height=120, fps=25,
        )
        log_handle = log_path.open("wb")
        process = subprocess.Popen(command, stdout=log_handle, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        try:
            deadline = time.time() + 15
            while time.time() < deadline:
                if crashed.exists() and crashed.stat().st_size > 20000 and process.poll() is None:
                    break
                time.sleep(0.05)
            if process.poll() is not None:
                log_handle.close()
                raise CheckFailure(f"recorder exited before crash test: {log_path.read_text(errors='replace')[-4000:]}")
            time.sleep(1.0)
            process.kill()
            return_code = process.wait(timeout=10)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
            log_handle.close()

        if return_code != -9:
            raise CheckFailure(f"expected SIGKILL (-9), got {return_code}")
        if not crashed.exists() or crashed.stat().st_size == 0:
            raise CheckFailure("crash produced no file")

        probe = ffprobe_json(self.ffprobe, crashed, ["-count_packets", "-show_streams"])
        packet_counts = {}
        for stream in probe["streams"]:
            count = int(stream.get("nb_read_packets", 0))
            packet_counts[stream.get("codec_type")] = count
        if packet_counts.get("video", 0) < 10:
            raise CheckFailure(f"too few recovered video packets after kill: {packet_counts}")
        assert_decode(self.ffmpeg, crashed, timeout=180)

        repaired = directory / "killed-repaired.rrec"
        repair = repair_to_rrec(self.ffmpeg, crashed, repaired)
        if repair.returncode != 0:
            raise CheckFailure(f"repair after SIGKILL failed: {repair.stderr[-8000:]}")
        repaired_info = assert_clean_index(repaired)
        assert_decode(self.ffmpeg, repaired)

        source_clean = self.work / "basic" / "recording.rrec"
        truncated = directory / "truncated.rrec"
        shutil.copyfile(source_clean, truncated)
        original_size = truncated.stat().st_size
        with truncated.open("r+b") as handle:
            handle.truncate(int(original_size * 0.67))
        ffprobe_json(self.ffprobe, truncated)
        truncated_repaired = directory / "truncated-repaired.rrec"
        repair_trunc = repair_to_rrec(self.ffmpeg, truncated, truncated_repaired)
        if repair_trunc.returncode != 0:
            raise CheckFailure(f"repair after truncation failed: {repair_trunc.stderr[-8000:]}")
        trunc_info = assert_clean_index(truncated_repaired)
        assert_decode(self.ffmpeg, truncated_repaired)

        crash_index = parse_rrec(crashed)
        return {
            "killed_bytes": crashed.stat().st_size,
            "recovered_packet_counts": packet_counts,
            "repaired_packets": repaired_info["packet_count"],
            "truncated_original_bytes": original_size,
            "truncated_repaired_packets": trunc_info["packet_count"],
            "crash_index_errors": crash_index["errors"][:5],
            "crash_unindexed_packets": crash_index.get("recovered_unindexed_packets", 0),
        }

    def test_concurrent_writers(self):
        concurrency_root = self.work / "concurrency"
        concurrency_root.mkdir(parents=True, exist_ok=True)
        directory = concurrency_root / f"run-{os.getpid()}-{time.time_ns()}"
        directory.mkdir()
        first = directory / "distinct-1.rrec"
        second = directory / "distinct-2.rrec"
        processes = []
        logs = []
        for index, output in enumerate((first, second)):
            log = (directory / f"distinct-{index}.log").open("wb")
            logs.append(log)
            command = record_command(self.ffmpeg, output, duration=4, checkpoint=32)
            processes.append(subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL))
        return_codes = [process.wait(timeout=180) for process in processes]
        for log in logs:
            log.close()
        if any(code != 0 for code in return_codes):
            raise CheckFailure(f"distinct concurrent recordings failed: {return_codes}")
        first_info = assert_clean_index(first)
        second_info = assert_clean_index(second)

        shared = directory / "shared.rrec"
        holder_log_path = directory / "shared-holder.log"
        holder_log = holder_log_path.open("wb")
        holder_command = record_command(
            self.ffmpeg, shared, duration=6, checkpoint=64, realtime=True,
            width=320, height=240, fps=25,
        )
        holder = subprocess.Popen(holder_command, stdout=holder_log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        lock_path = directory / "shared.rrec.lock"
        try:
            deadline = time.time() + 15
            lock_confirmed = False
            while time.time() < deadline:
                if holder.poll() is not None:
                    break
                held = lock_is_held(lock_path) if lock_path.exists() else False
                file_ready = shared.exists() and shared.stat().st_size > 0
                if file_ready and (held is True or held is None):
                    lock_confirmed = True
                    break
                time.sleep(0.02)
            if holder.poll() is not None:
                raise CheckFailure(f"lock holder exited early: {holder_log_path.read_text(errors='replace')[-4000:]}")
            if not lock_confirmed:
                raise CheckFailure("lock holder did not acquire the RREC lock before the contender")

            contender = directory / "shared.rrec"
            contender_command = record_command(self.ffmpeg, contender, duration=1, checkpoint=64)
            contention = run_command(contender_command, timeout=60, check=False)
            if contention.returncode == 0:
                raise CheckFailure("second writer to the same RREC path succeeded; lock did not protect the file")
            combined = contention.stdout + contention.stderr
            if "lock" not in combined.lower() and "Resource temporarily unavailable" not in combined:
                raise CheckFailure(f"contender failed for an unrelated reason: {combined[-4000:]}")

            holder_code = holder.wait(timeout=30)
        finally:
            if holder.poll() is None:
                holder.terminate()
                try:
                    holder.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    holder.kill()
                    holder.wait(timeout=10)
            holder_log.close()

        if holder_code != 0:
            raise CheckFailure(f"lock holder failed after contention: {holder_code}")
        shared_info = assert_clean_index(shared)

        after_lock = directory / "after-lock.rrec"
        run_command(record_command(self.ffmpeg, after_lock, duration=1, checkpoint=16), timeout=120)
        assert_clean_index(after_lock)
        return {
            "distinct_packets": [first_info["packet_count"], second_info["packet_count"]],
            "same_path_contender_rc": contention.returncode,
            "shared_packets": shared_info["packet_count"],
            "lock_reused_after_exit": after_lock.stat().st_size > 0,
        }

    def test_rlimit_write_failure(self):
        directory = self.work / "disk-rlimit"
        directory.mkdir(exist_ok=True)
        output = directory / "rlimit.rrec"

        if resource is None or not hasattr(signal, "SIGXFSZ"):
            return {"skipped": "RLIMIT_FSIZE/SIGXFSZ is unavailable on this platform"}

        def limit_file_size():
            resource.setrlimit(resource.RLIMIT_FSIZE, (262144, 262144))
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)

        command = record_command(
            self.ffmpeg, output, duration=20, checkpoint=8,
            mux_options=["-reserve_bytes", "0"], width=160, height=120,
        )
        result = run_command(command, timeout=120, check=False, preexec_fn=limit_file_size)
        if result.returncode == 0:
            raise CheckFailure("expected RLIMIT_FSIZE to make recording fail")
        if not output.exists() or output.stat().st_size == 0:
            raise CheckFailure("write-limit failure left no recoverable file")

        probe = ffprobe_json(self.ffprobe, output, ["-count_packets", "-show_streams"])
        video_packets = sum(int(stream.get("nb_read_packets", 0))
                            for stream in probe["streams"] if stream.get("codec_type") == "video")
        repaired = directory / "rlimit-repaired.rrec"
        repair = repair_to_rrec(self.ffmpeg, output, repaired)
        if repair.returncode != 0:
            raise CheckFailure(f"repair after write limit failed: {repair.stderr[-8000:]}")
        repaired_info = assert_clean_index(repaired)
        return {
            "process_rc": result.returncode,
            "bytes": output.stat().st_size,
            "video_packets_recovered": video_packets,
            "repaired_packets": repaired_info["packet_count"],
        }

    def test_performance_overhead(self, fate: bool = False):
        if fate:
            return {"skipped": "FATE mode runs functional checks; use --long/normal for benchmark"}
        directory = self.work / "performance"
        directory.mkdir(exist_ok=True)
        source = directory / "perf-source.mkv"
        run_command([
            self.ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=60",
            "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=44100:duration=60",
            "-map", "0:v:0", "-map", "1:a:0",
            "-c:v", "mpeg4", "-q:v", "8", "-g", "25",
            "-c:a", "aac", "-b:a", "64k", "-ar", "44100", "-ac", "2",
            str(source),
        ], timeout=300)

        baseline = directory / "baseline.mkv"
        robust = directory / "robust.rrec"
        mux_commands = {
            "matroska_copy": [self.ffmpeg, "-y", "-v", "error", "-i", str(source), "-c", "copy", str(baseline)],
            "rrec_copy": [self.ffmpeg, "-y", "-v", "error", "-i", str(source), "-c", "copy",
                          "-f", "rrec", "-checkpoint_packets", "256", str(robust)],
        }
        samples = {name: [] for name in mux_commands}
        pairs = 5
        for pair in range(pairs):
            for name, command in mux_commands.items():
                started = time.perf_counter()
                result = run_command(command, timeout=300, check=False)
                elapsed = time.perf_counter() - started
                if result.returncode != 0:
                    raise CheckFailure(f"benchmark {name} failed: {result.stderr[-4000:]}")
                samples[name].append(round(elapsed, 4))

        base_median = statistics.median(samples["matroska_copy"])
        rrec_median = statistics.median(samples["rrec_copy"])
        time_ratio = rrec_median / base_median
        byte_ratio = robust.stat().st_size / baseline.stat().st_size
        if time_ratio > 1.10:
            raise CheckFailure(f"RREC mux time ratio {time_ratio:.4f} exceeds 1.10")
        if byte_ratio > 1.10:
            raise CheckFailure(f"RREC byte ratio {byte_ratio:.4f} exceeds 1.10")

        record_samples = {"matroska_record": [], "rrec_record": []}
        for pair in range(3):
            base_record = directory / f"record-baseline-{pair}.mkv"
            rrec_record = directory / f"record-rrec-{pair}.rrec"
            base_cmd = [
                self.ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=20",
                "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=8000:duration=20",
                "-map", "0:v:0", "-map", "1:a:0",
                "-c:v", "mpeg4", "-q:v", "10", "-g", "25",
                "-c:a", "aac", "-b:a", "32k", "-ar", "8000", "-ac", "1",
                "-f", "matroska", str(base_record),
            ]
            rrec_cmd = record_command(self.ffmpeg, rrec_record, duration=20, width=320, height=240,
                                      fps=25, checkpoint=256)
            for name, command in (("matroska_record", base_cmd), ("rrec_record", rrec_cmd)):
                started = time.perf_counter()
                result = run_command(command, timeout=300, check=False)
                elapsed = time.perf_counter() - started
                if result.returncode != 0:
                    raise CheckFailure(f"end-to-end benchmark {name} failed: {result.stderr[-4000:]}")
                record_samples[name].append(round(elapsed, 4))

        record_base_median = statistics.median(record_samples["matroska_record"])
        record_rrec_median = statistics.median(record_samples["rrec_record"])
        record_ratio = record_rrec_median / record_base_median
        if record_ratio > 1.10:
            raise CheckFailure(f"end-to-end recording time ratio {record_ratio:.4f} exceeds 1.10")

        performance = {
            "mux_copy_samples_seconds": samples,
            "mux_copy_median_seconds": {"matroska": base_median, "rrec": rrec_median},
            "mux_copy_time_ratio": round(time_ratio, 4),
            "bytes": {"matroska": baseline.stat().st_size, "rrec": robust.stat().st_size},
            "byte_ratio": round(byte_ratio, 4),
            "end_to_end_samples_seconds": record_samples,
            "end_to_end_median_seconds": {
                "matroska": record_base_median,
                "rrec": record_rrec_median,
            },
            "end_to_end_time_ratio": round(record_ratio, 4),
            "threshold": 1.10,
        }
        (directory / "performance.json").write_text(json.dumps(performance, ensure_ascii=False, indent=2) + "\n")
        return performance

    def run_fast_suite(self, fate: bool = False, with_tmpfs: bool = False):
        self.check("basic-roundtrip-index", self.test_basic_roundtrip)
        self.check("crash-kill-and-truncation-repair", self.test_crash_and_truncation_recovery)
        self.check("concurrent-writers-and-lock", self.test_concurrent_writers)
        self.check("write-limit-recovery", self.test_rlimit_write_failure)
        self.check("performance-overhead", lambda: self.test_performance_overhead(fate=fate))
        if with_tmpfs:
            self.check("tmpfs-enospc-degradation", self.run_tmpfs_wrapper)

    def run_long_four_hours(self):
        directory = self.work / "long-4h"
        directory.mkdir(exist_ok=True)
        output = directory / "recording-4h.rrec"
        command = [
            self.ffmpeg, "-y", "-hide_banner", "-loglevel", "info",
            "-f", "lavfi", "-i", "testsrc2=size=32x32:rate=1:duration=14400",
            "-f", "lavfi", "-i", "sine=frequency=880:sample_rate=8000:duration=14400",
            "-map", "0:v:0", "-map", "1:a:0",
            "-c:v", "mpeg4", "-q:v", "20", "-g", "1",
            "-c:a", "aac", "-b:a", "8k", "-ar", "8000", "-ac", "1",
            "-f", "rrec", "-checkpoint_packets", "256", str(output),
        ]
        started = time.perf_counter()
        recorded = run_command(command, timeout=1800)
        generation_seconds = time.perf_counter() - started
        parsed = assert_clean_index(output)
        probe = ffprobe_json(self.ffprobe, output, ["-count_packets", "-show_streams"])
        counts = {stream.get("codec_type"): int(stream.get("nb_read_packets", 0))
                  for stream in probe["streams"]}

        by_stream: dict[int, list[dict]] = {}
        for packet in parsed["packets"]:
            by_stream.setdefault(packet["stream"], []).append(packet)
        timeline = {}
        monotonic = True
        for stream in parsed["streams"]:
            packets = by_stream.get(stream["index"], [])
            previous_dts = None
            for packet in packets:
                if previous_dts is not None and packet["dts"] < previous_dts:
                    monotonic = False
                    break
                previous_dts = packet["dts"]
            num, den = stream["time_base"]
            last = packets[-1]["dts"] if packets else 0
            duration_seconds = last * num / den if den else 0
            timeline[stream["codec_type"]] = {
                "packets": len(packets),
                "last_dts": last,
                "time_base": [num, den],
                "estimated_seconds": round(duration_seconds, 3),
            }
        if not monotonic:
            raise CheckFailure("4h packet DTS timeline is not monotonic")
        for media_type, values in timeline.items():
            if values["estimated_seconds"] < 14399:
                raise CheckFailure(f"4h {media_type} timeline only reaches {values['estimated_seconds']}s")

        assert_decode(self.ffmpeg, output, timeout=900)
        result = {
            "generation_seconds": round(generation_seconds, 2),
            "bytes": output.stat().st_size,
            "parsed_packets": parsed["packet_count"],
            "ffprobe_packet_counts": counts,
            "index_entries": parsed["index_entry_count"],
            "blocks": len(parsed["blocks"]),
            "timeline": timeline,
            "monotonic_dts": monotonic,
        }
        (directory / "long-4h-report.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
        return result

    def run_tmpfs_wrapper(self):
        mount_root = self.work / "tmpfs-mount"
        mount_root.mkdir(exist_ok=True)
        script = pathlib.Path(__file__).resolve()
        report_path = self.work / "disk" / "disk-report.json"
        report_path.parent.mkdir(exist_ok=True)
        command = [
            "unshare", "-rm", "sh", "-c",
            'mount -t tmpfs -o size=2m,mode=0755 rrec-rrec "$1" && '
            'exec "$2" "$3" --disk-case --mount-dir "$1" --ffmpeg "$4" --ffprobe "$5" '
            '--work-dir "$6" --report "$7"',
            "sh", str(mount_root), sys.executable, str(script),
            self.ffmpeg, self.ffprobe, str(self.work / "disk"), str(report_path),
        ]
        result = run_command(command, timeout=180, check=False)
        if result.returncode != 0:
            raise CheckFailure(f"tmpfs wrapper failed: {result.stderr[-8000:]}")
        report = json.loads(report_path.read_text())
        if report["failed"]:
            raise CheckFailure(f"tmpfs disk cases failed: {json.dumps(report['results'], ensure_ascii=False)[:4000]}")
        return {"disk_report": str(report_path), "passed": report["passed"]}

    def run_disk_case(self, mount_dir: pathlib.Path):
        directory = self.work / "disk-case"
        directory.mkdir(parents=True, exist_ok=True)
        mount_dir.mkdir(parents=True, exist_ok=True)
        for child in mount_dir.iterdir():
            if child.is_file() or child.is_symlink():
                child.unlink()

        stop_output = mount_dir / "space-stop.rrec"
        stop_command = record_command(
            self.ffmpeg, stop_output, duration=60, checkpoint=8,
            video_bitrate="2M",
            mux_options=["-reserve_bytes", "131072"],
        )
        stop_result = run_command(stop_command, timeout=180, check=False)
        if stop_result.returncode == 0:
            raise CheckFailure("low-space stop unexpectedly returned success")
        stop_parsed = parse_rrec(stop_output)
        if stop_parsed["trailer"] is None or not (stop_parsed["trailer"]["flags"] & TRAILER_SPACE_STOP):
            raise CheckFailure("primary file was not cleanly finalized with space-stop marker")
        ffprobe_json(self.ffprobe, stop_output)
        stop_repaired = directory / "space-stop-repaired.rrec"
        stop_repair = repair_to_rrec(self.ffmpeg, stop_output, stop_repaired)
        if stop_repair.returncode != 0:
            raise CheckFailure(f"space-stop repair failed: {stop_repair.stderr[-8000:]}")
        stop_repair_info = assert_clean_index(stop_repaired)
        stop_output.unlink(missing_ok=True)
        (mount_dir / "space-stop.rrec.lock").unlink(missing_ok=True)

        primary = mount_dir / "fallback-primary.rrec"
        fallback = directory / "fallback-continuation.rrec"
        fallback_command = record_command(
            self.ffmpeg, primary, duration=30, checkpoint=16, video_bitrate="1M",
            mux_options=["-reserve_bytes", "65536", "-fallback", str(fallback)],
        )
        fallback_result = run_command(fallback_command, timeout=240, check=False)
        if fallback_result.returncode != 0:
            raise CheckFailure(f"fallback continuation failed: {fallback_result.stderr[-8000:]}")
        primary_info = assert_clean_index(primary)
        fallback_info = assert_clean_index(fallback)
        if not primary_info["trailer"]["next_url"] or pathlib.Path(primary_info["trailer"]["next_url"]).name != fallback.name:
            raise CheckFailure("primary trailer does not reference the fallback continuation")
        ffprobe_json(self.ffprobe, primary)
        ffprobe_json(self.ffprobe, fallback)
        assert_decode(self.ffmpeg, primary)
        assert_decode(self.ffmpeg, fallback)

        reference = directory / "reference.rrec"
        reference_command = record_command(self.ffmpeg, reference, duration=30, checkpoint=16)
        run_command(reference_command, timeout=240)
        reference_info = assert_clean_index(reference)
        combined_packets = primary_info["packet_count"] + fallback_info["packet_count"]
        if combined_packets != reference_info["packet_count"]:
            raise CheckFailure(
                f"fallback split lost packet count: combined={combined_packets} "
                f"reference={reference_info['packet_count']}"
            )
        combined_by_stream: dict[int, list[int]] = {}
        for part_info in (primary_info, fallback_info):
            for packet in part_info["packets"]:
                combined_by_stream.setdefault(packet["stream"], []).append(packet["dts"])
        for stream_index, timestamps in combined_by_stream.items():
            if any(later < earlier for earlier, later in zip(timestamps, timestamps[1:])):
                raise CheckFailure(f"stream {stream_index} DTS order across primary/fallback is not monotonic")

        return {
            "space_stop_packets": stop_parsed["packet_count"],
            "space_stop_repaired_packets": stop_repair_info["packet_count"],
            "fallback_primary_packets": primary_info["packet_count"],
            "fallback_continuation_packets": fallback_info["packet_count"],
            "reference_packets": reference_info["packet_count"],
            "combined_packets": combined_packets,
        }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default="")
    parser.add_argument("--ffprobe", default="")
    parser.add_argument("--work-dir", default=str(ROOT / "artifacts" / "rrec-verify"))
    parser.add_argument("--report", default="")
    parser.add_argument("--fate", action="store_true", help="skip long performance benchmark")
    parser.add_argument("--with-tmpfs", action="store_true", help="run privileged-ish tmpfs ENOSPC cases via unshare")
    parser.add_argument("--long", action="store_true", help="run the real four-hour timeline check")
    parser.add_argument("--disk-case", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--mount-dir", default="", help=argparse.SUPPRESS)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    suite = CheckSuite(args)
    report_path = pathlib.Path(args.report) if args.report else suite.work / "rrec-check-report.json"

    if args.disk_case:
        mount_dir = pathlib.Path(args.mount_dir or (suite.work / "tmpfs-mount"))
        result = suite.check("tmpfs-enospc-and-fallback", lambda: suite.run_disk_case(mount_dir))
        report = suite.write_report(report_path)
        return 0 if report["failed"] == 0 and result["status"] == "pass" else 1

    if args.long:
        result = suite.check("real-four-hour-timeline", suite.run_long_four_hours)
        report = suite.write_report(report_path)
        return 0 if report["failed"] == 0 and result["status"] == "pass" else 1

    suite.run_fast_suite(fate=args.fate, with_tmpfs=args.with_tmpfs)
    report = suite.write_report(report_path)
    return 0 if report["failed"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
