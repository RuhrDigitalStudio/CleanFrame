#!/usr/bin/env python3
"""Run both actual ARM renderer binaries in one counterbalanced A72 RAM guest.

No display, V4L2, fbdev, network, disks or physical devices. Timed C code writes
and verifies an allocated RAM framebuffer. QEMU TCG throughput is not TV FPS.
SPDX-License-Identifier: MIT
"""
import argparse
import gzip
import hashlib
import importlib.util
import json
import math
from pathlib import Path
import re
import stat
import statistics
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
WORKSPACE = ROOT.parent
SPEC = importlib.util.spec_from_file_location("cf_renderer_pack", ROOT / "tools/pack_debian.py")
PACK = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PACK)
KERNEL_SHA = "84b9c190bb4589c4a9527e3191fec051f9f115e88f0a3e8afae96ba0dfb4dfef"
CASES = {1: (1920, 1080, 1920, 1080), 2: (3840, 2160, 3840, 2160),
         3: (1920, 1080, 3840, 2160), 4: (3840, 2160, 1920, 1080)}


def sha(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def plan(passes, compare_half_output=False):
    result = []
    cases = [4] if compare_half_output else [1, 2, 3]
    for pass_id in range(passes):
        variants = ["baseline", "candidate"] if pass_id % 2 == 0 else ["candidate", "baseline"]
        for case in cases if pass_id % 2 == 0 else reversed(cases):
            for variant in variants:
                item = {"id": len(result), "pass": pass_id, "variant": variant, "case": case}
                if compare_half_output:
                    item["half_output"] = variant == "candidate"
                result.append(item)
    return result


def unique(pairs):
    result = {}
    for key, value in pairs:
        if key in result: raise ValueError("duplicate JSON field")
        result[key] = value
    return result


def valid_result(result, case, half_output=False):
    dimensions = tuple(result.get(key) for key in ("source_width", "source_height", "target_width", "target_height"))
    frames = result.get("frames_verified")
    if dimensions != CASES[case] or type(frames) is not int or frames < 1:
        return False
    if result.get("passed") is not True or result.get("frames_converted") != frames or result.get("ram_frames_written") != frames:
        return False
    if case == 4:
        converted = (result.get("converted_width"), result.get("converted_height"))
        checksum = result.get("reference_full_frame_checksum")
        if (result.get("half_output") is not half_output or converted != (dimensions[2:] if half_output else dimensions[:2])
                or result.get("reference_full_frame_verified") is not True
                or type(checksum) is not int or not 0 <= checksum < 2**64):
            return False
    for key in ("processed_fps", "p50_frame_ms", "p95_frame_ms"):
        if type(result.get(key)) not in (int, float) or not math.isfinite(result[key]) or result[key] <= 0:
            return False
    return (type(result.get("elapsed_ns")) is int and result["elapsed_ns"] > 0
            and type(result.get("deadline_overruns_60hz")) is int and 0 <= result["deadline_overruns_60hz"] <= frames
            and result.get("output_format") == "XRGB8888" and result.get("capture_format") == "YUYV_8bit_BT709_limited"
            and result.get("input_fixture") is True and result.get("ram_framebuffer") is True
            and result.get("hardware_present_fence") is False and result.get("physically_shown") is False
            and result.get("hdcp_tested") is False and result.get("audio_tested") is False
            and result.get("timed_verification_included") is True)


def parse(text, expected):
    results, active, seen, ended = [], None, set(), False
    for line in text.splitlines():
        if line.startswith("CFPERF CASE_BEGIN "):
            if active is not None: raise ValueError("overlapping benchmark cases")
            active = json.loads(line[len("CFPERF CASE_BEGIN "):], object_pairs_hook=unique)
            index = active.get("id")
            if type(index) is not int or index in seen or index != len(results) or index >= len(expected) or active != expected[index]:
                raise ValueError("unexpected benchmark case/order")
            active = dict(active, result=None)
            seen.add(index)
        elif line.startswith("CFPERF RESULT "):
            value = json.loads(line[len("CFPERF RESULT "):], object_pairs_hook=unique)
            if active is None or active["result"] is not None or not valid_result(value, active["case"], active.get("half_output", False)):
                raise ValueError("invalid or uncorrelated ARM result")
            active["result"] = value
        elif line.startswith("CFPERF CASE_EXIT "):
            value = json.loads(line[len("CFPERF CASE_EXIT "):], object_pairs_hook=unique)
            if active is None or value != {"id": active["id"], "status": 0} or active["result"] is None:
                raise ValueError("benchmark executable failed or result missing")
            results.append(active); active = None
        elif line == "CFPERF ALL_DONE":
            if ended or active is not None or len(results) != len(expected): raise ValueError("premature completion")
            ended = True
    if active is not None or not ended or len(results) != len(expected): raise ValueError("incomplete benchmark")
    checksums = {row["result"]["reference_full_frame_checksum"] for row in results if row["case"] == 4}
    if len(checksums) > 1: raise ValueError("4K to 1080p full-frame checksums differ")
    return results


def summarize(results):
    summaries = {}
    for case in sorted({row["case"] for row in results}):
        by_variant = {}
        for variant in ("baseline", "candidate"):
            rows = [r["result"] for r in results if r["case"] == case and r["variant"] == variant]
            if not rows: continue
            fps = [r["processed_fps"] for r in rows]
            total_frames = sum(r["frames_verified"] for r in rows)
            misses = sum(r["deadline_overruns_60hz"] for r in rows)
            by_variant[variant] = {"runs": len(rows), "processed_fps_median": statistics.median(fps),
                "processed_fps_min": min(fps), "processed_fps_max": max(fps),
                "median_of_run_p50_ms": statistics.median(r["p50_frame_ms"] for r in rows),
                "median_of_run_p95_ms": statistics.median(r["p95_frame_ms"] for r in rows),
                "frames_verified": total_frames, "frames_over_16_67ms": misses,
                "fraction_frames_over_16_67ms": misses / total_frames}
        if all(v in by_variant for v in ("baseline", "candidate")):
            by_variant["candidate_fps_ratio"] = by_variant["candidate"]["processed_fps_median"] / by_variant["baseline"]["processed_fps_median"]
        summaries[str(case)] = by_variant
    return summaries


def init_script(cases, milliseconds):
    script = '#!/bin/sh\n/bin/busybox mkdir -p /proc /tmp /dev\n/bin/busybox mount -t proc proc /proc\n'
    script += '/bin/busybox echo CFPERF_CPU_BEGIN\n/bin/busybox cat /proc/cpuinfo\n'
    script += '/bin/busybox grep MemTotal /proc/meminfo\n/bin/busybox echo CFPERF_CPU_END\n'
    for item in cases:
        begin = json.dumps(item, separators=(",", ":"))
        script += "/bin/busybox echo 'CFPERF CASE_BEGIN " + begin + "'\n"
        script += "/bench-" + item["variant"] + " --case " + str(item["case"]) + " --milliseconds " + str(milliseconds) + " --frames 4096 --bpp 32 --alpha 0 --format yuyv"
        if "half_output" in item:
            script += " --half-output " + str(int(item["half_output"]))
        script += "\n"
        script += 'status=$?\n/bin/busybox printf \'CFPERF CASE_EXIT {"id":' + str(item["id"]) + ',"status":%d}\\n\' "$status"\n'
        script += 'if [ "$status" -ne 0 ]; then /bin/busybox poweroff -f; exit 1; fi\n'
    script += '/bin/busybox echo CFPERF ALL_DONE\n/bin/busybox poweroff -f\nwhile :; do /bin/busybox sleep 3600; done\n'
    return script.encode()


def self_test_serial(cases):
    lines = []
    for item in cases:
        value = {"source_width": CASES[item["case"]][0], "source_height": CASES[item["case"]][1],
                 "target_width": CASES[item["case"]][2], "target_height": CASES[item["case"]][3],
                 "passed": True, "frames_verified": 1, "frames_converted": 1, "ram_frames_written": 1,
                 "elapsed_ns": 1000000000, "processed_fps": 1, "p50_frame_ms": 1000, "p95_frame_ms": 1000,
                 "deadline_overruns_60hz": 1, "output_format": "XRGB8888", "capture_format": "YUYV_8bit_BT709_limited",
                 "input_fixture": True, "ram_framebuffer": True, "hardware_present_fence": False,
                 "physically_shown": False, "hdcp_tested": False, "audio_tested": False, "timed_verification_included": True}
        if "half_output" in item:
            half_output = item["half_output"]
            value.update(half_output=half_output, reference_full_frame_verified=True, reference_full_frame_checksum=17,
                         converted_width=value["target_width" if half_output else "source_width"],
                         converted_height=value["target_height" if half_output else "source_height"])
        lines += ["CFPERF CASE_BEGIN " + json.dumps(item), "CFPERF RESULT " + json.dumps(value),
                  "CFPERF CASE_EXIT " + json.dumps({"id": item["id"], "status": 0})]
    return "\n".join(lines + ["CFPERF ALL_DONE"])


def self_test():
    cases = plan(2)
    assert len(cases) == 12
    for case in (1, 2, 3):
        assert [x["variant"] for x in cases if x["case"] == case] == ["baseline", "candidate", "candidate", "baseline"]
    script = init_script(cases, 3000).decode()
    assert script.count(" --milliseconds 3000") == 12 and "/dev/fb" not in script and "cleanframe.qa" not in script
    text = self_test_serial(cases)
    result = parse(text, cases)
    assert len(result) == 12 and summarize(result)["2"]["candidate_fps_ratio"] == 1
    for broken in [text.replace('"status": 0', '"status": 1', 1), text.replace("CFPERF ALL_DONE", ""),
                   text.replace('"frames_verified": 1', '"frames_verified": 0', 1)]:
        try: parse(broken, cases)
        except ValueError: pass
        else: raise AssertionError("invalid benchmark accepted")
    reduced_cases = plan(2, compare_half_output=True)
    assert [row["half_output"] for row in reduced_cases] == [False, True, True, False]
    script = init_script(reduced_cases, 3000).decode()
    assert script.count(" --case 4") == 4 and script.count(" --half-output 0") == script.count(" --half-output 1") == 2
    text = self_test_serial(reduced_cases)
    assert len(parse(text, reduced_cases)) == 4
    for old, new in [('"reference_full_frame_checksum": 17', '"reference_full_frame_checksum": 18'),
                     ('"reference_full_frame_verified": true', '"reference_full_frame_verified": false'),
                     ('"converted_height": 2160', '"converted_height": 1080')]:
        try: parse(text.replace(old, new, 1), reduced_cases)
        except ValueError: pass
        else: raise AssertionError("invalid 4K to 1080p benchmark accepted")
    print(json.dumps({"passed": True, "counterbalanced_cases": 12, "counterbalanced_4k_to_1080p_cases": 4,
                      "negative_cases": 6, "qemu_started": False}))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=WORKSPACE / ".local/cf-os-tools/qemu/qemu-system-aarch64.exe")
    parser.add_argument("--kernel", type=Path, default=ROOT / "ui/out/a72-proof/Image")
    parser.add_argument("--baseline", type=Path,
                        help="Baseline build directory; defaults to the candidate build in --compare-half-output mode")
    parser.add_argument("--candidate", type=Path, default=ROOT / "out/linux-av/perf-arm-candidate-final")
    parser.add_argument("--busybox-deb", type=Path, default=WORKSPACE / ".local/cf-os-tools/busybox-static_1.35.0-4+deb12u1+b1_armhf.deb")
    parser.add_argument("--out", type=Path, required=False)
    parser.add_argument("--milliseconds", type=int, default=3000)
    parser.add_argument("--passes", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=110)
    parser.add_argument("--compare-half-output", action="store_true",
                        help="Measure only 4K to 1080p, full conversion for baseline and fused half output for candidate")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test: return self_test()
    if not (3000 <= args.milliseconds <= 4000 and 2 <= args.passes <= 4 and 45 <= args.timeout <= 180):
        parser.error("Require3..4seconds percase,2..4passes,45..180sec outerbound")
    out = (args.out or ROOT / "out/linux-av/renderer-a72-abba").resolve()
    out.mkdir(parents=True, exist_ok=True)
    if any(out.iterdir()): parser.error("Use a fresh empty output directory")
    for path in (args.qemu, args.kernel, args.busybox_deb):
        if not path.is_file(): parser.error("A required local input is missing")
    if sha(args.kernel) != KERNEL_SHA: parser.error("Kernel differs from verified A72 proof")
    pin = next(x for x in PACK.manifest()["packages"] if x["role"] == "busybox")
    if sha(args.busybox_deb) != pin["sha256"]: parser.error("BusyBox package digest mismatch")
    busybox = next(data for name, data in PACK.files_in_deb(args.busybox_deb) if name in ("usr/bin/busybox", "bin/busybox"))
    PACK.require_static_arm(busybox, "busybox")
    archive = PACK.RamArchive()
    archive.add("bin/busybox", busybox, 0o755)
    archive.add("bin/sh", b"busybox", 0o777, stat.S_IFLNK)
    archive.add("dev/console", b"", 0o600, stat.S_IFCHR, 5, 1)
    artifacts = {}
    baseline = args.baseline
    if baseline is None:
        baseline = args.candidate if args.compare_half_output else ROOT / "out/linux-av/perf-arm-baseline-final"
    for variant, directory in (("baseline", baseline), ("candidate", args.candidate)):
        path = directory / "bench-renderer"
        data = path.read_bytes(); PACK.require_static_arm(data, variant)
        archive.add("bench-" + variant, data, 0o755)
        artifacts[variant] = {"binary": str(path.resolve()), "sha256": sha(path),
                              "build_json_sha256": sha(directory / "build.json"),
                              "build": json.loads((directory / "build.json").read_bytes())}
    if args.compare_half_output:
        candidate_build = artifacts["candidate"]["build"]
        if candidate_build.get("half_output_supported") is not True:
            parser.error("Candidate build must support fused half output")
        benchmark_hash = candidate_build.get("bench_source_sha256")
        if not benchmark_hash or artifacts["baseline"]["build"].get("bench_source_sha256") != benchmark_hash:
            parser.error("4K to 1080p comparison requires both builds to use the same benchmark source")
    expected = plan(args.passes, compare_half_output=args.compare_half_output)
    script = init_script(expected, args.milliseconds)
    archive.add("init", script, 0o755)
    ram = out / "initramfs.cpio.gz"
    ram.write_bytes(gzip.compress(archive.encode(PACK.DEFAULT_EPOCH), mtime=0))
    argv = [str(args.qemu.resolve()), "-machine", "virt,highmem=off,gic-version=3", "-cpu", "cortex-a72",
            "-smp", "4", "-m", "1424", "-accel", "tcg,thread=multi", "-kernel", str(args.kernel.resolve()),
            "-initrd", str(ram), "-append", "console=ttyAMA0 rdinit=/init loglevel=3 panic=-1", "-nic", "none",
            "-display", "none", "-monitor", "none", "-serial", "stdio", "-no-reboot"]
    (out / "command.json").write_text(json.dumps(argv, indent=2) + "\n", encoding="utf-8")
    (out / "init").write_bytes(script)
    report = {"passed": False, "actual_arm_code_executed": False, "tv_contact": False,
              "cpu": "Cortex-A72", "configured_cpus": 4, "configured_ram_mib": 1424,
              "milliseconds_per_case": args.milliseconds, "compare_half_output": args.compare_half_output,
              "plan": expected, "artifacts": artifacts,
              "kernel_sha256": sha(args.kernel), "qemu_sha256": sha(args.qemu),
              "busybox_package_sha256": sha(args.busybox_deb), "initramfs_sha256": sha(ram),
              "runner_sha256": sha(Path(__file__)), "results": [], "error": None,
              "limitations": ["QEMU TCG single-threaded renderer throughput, not physical TV FPS",
                  "RAM framebuffer only; no VSync, GPU display, HDMI, HDCP, eARC or device IO",
                  "Includes YUYV conversion, real production render/present and timed output verification",
                  "60Hz overruns are frames slower than16.67ms, not hardware-reported dropped frames",
                  "Host scheduling/caches affect timings; ABBA ordering counterbalances drift",
                  "Per-run duration is checked between frames; a slow final frame may exceed the budget"]}
    start = time.monotonic()
    process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        stdout, _ = process.communicate(timeout=args.timeout)
    except subprocess.TimeoutExpired:
        process.kill(); stdout, _ = process.communicate(timeout=5)
        report["error"] = "owned_qemu_timeout"
    text = stdout.decode("utf-8", errors="replace")
    (out / "serial.log").write_text(text, encoding="utf-8")
    report["wall_elapsed_s"] = time.monotonic() - start
    report["qemu_exit_code"] = process.returncode
    report["owned_process_stopped"] = process.poll() is not None
    parts = re.findall(r"^CPU part\s*:\s*(0x[0-9a-f]+)\s*$", text, re.MULTILINE)
    memory = re.search(r"^MemTotal:\s+(\d+) kB", text, re.MULTILINE)
    report["guest_cpu_parts"] = parts
    report["guest_memtotal_kib"] = int(memory[1]) if memory else None
    try:
        if report["error"]: raise ValueError(report["error"])
        if process.returncode != 0 or parts != ["0xd08"] * 4 or memory is None: raise ValueError("guest identity/exit not confirmed")
        report["results"] = parse(text, expected)
        report["summary"] = summarize(report["results"])
        report["actual_arm_code_executed"] = report["passed"] = True
    except (ValueError, KeyError) as error:
        report["error"] = str(error)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"passed": report["passed"], "error": report["error"], "wall_elapsed_s": report["wall_elapsed_s"],
                      "summary": report.get("summary"), "out": str(out)}))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
