#!/usr/bin/env python3
"""Reproducible Linux-AV boot/source/Home benchmark for QEMU.

The default boot benchmark skips init's QA fixture branch. The opt-in
--matched-drm benchmark uses it to give both viewer modes identical virtual
inputs. QMP keys, received serial markers and sampled framebuffer pixels
are independently timed. Run without other QEMU guests.
Python stdlib only. --self-test never starts QEMU or accesses devices.
SPDX-License-Identifier: MIT
"""
import argparse
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import shutil
import socket
import statistics
import subprocess
import threading
import time
import uuid

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SPEC = importlib.util.spec_from_file_location("cf_vivid_benchmark_helpers", HERE / "check-vivid.py")
VIVID = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(VIVID)
SMOKE, Error = VIVID.SMOKE, VIVID.Error


def parse_marker(line):
    value = SMOKE.parse_ui_line(line)
    if value:
        return value
    match = re.fullmatch(r"CFUI (CAPTURE_OPEN|CAPTURE_FRAME|CAPTURE_CLOSE|DIRECT_FRAME|DIRECT_CLOSE) (\{.*\})", line)
    if match:
        try:
            data = SMOKE.decode_json(match.group(2))
        except ValueError:
            return None
        if isinstance(data, dict):
            return {"kind": match.group(1), "data": data}
    return None


class TimedSerial(SMOKE.SerialLog):
    """Timestamp every complete received line, not time after a wait returns."""
    def __init__(self, stream, start_ns, clock=time.monotonic_ns):
        self.records, self.clock, self.start_ns = [], clock, start_ns
        super().__init__(stream, start_ns / 1e9)

    def _read(self):
        try:
            while True:
                raw = self.stream.readline(self.MAX_LINE + 1)
                if not raw:
                    break
                received_ns = self.clock()
                with self.condition:
                    self.bytes += len(raw)
                    if self.bytes > self.MAX_BYTES or len(raw) > self.MAX_LINE:
                        self.truncated = True
                        self.condition.notify_all()
                        continue
                    line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                    record = {"index": len(self.lines), "host_monotonic_ns": received_ns,
                              "host_elapsed_ms": elapsed_ms(received_ns, self.start_ns), "line": line}
                    self.lines.append(line)
                    marker = parse_marker(line)
                    if marker:
                        record.update(marker)
                        event = dict(marker, host_monotonic_ns=received_ns, line=record["index"])
                        self.events.append(event)
                        if marker["kind"] == "STATE":
                            self.states.append(event)
                    self.records.append(record)
                    self.condition.notify_all()
        except (OSError, ValueError):
            pass
        finally:
            with self.condition:
                self.eof = True
                self.condition.notify_all()


def elapsed_ms(end_ns, start_ns):
    if end_ns < start_ns:
        raise Error("Monotonic measurement precedes its input baseline")
    return round((end_ns - start_ns) / 1e6, 4)


def require_no_fixtures(lines):
    for line in lines:
        if (re.match(r"^(CFPCM|CFMC|CFIEC958|CFCEC|CFCOLOR|CFLIFECYCLE)\s", line)
                or re.match(r"^CFHW (CONTROLS_TEST|PCM_TEST|IEC958_TEST|IEC958_KERNEL_REJECTION|PCM_MULTICHANNEL_TEST)\s", line)
                or "cleanframe.qa=1" in line):
            raise Error("QA fixture execution/flag detected in timed boot")


def live_state(record, page, slot=None):
    data = record.get("data", {})
    return (record.get("kind") == "STATE" and data.get("simulated_av") is False
            and data.get("video_backend") == "v4l2" and data.get("page") == page
            and (slot is None or data.get("source") == slot))


def find_record(log, predicate, since=0):
    return next((record for record in log.records[since:] if predicate(record)), None)


def capture_record(record, kind, slot):
    return (record.get("kind") == kind and
            VIVID.valid_capture({"kind": kind, "data": record.get("data", {})}, kind, slot))


def matched_vivid_rates(lines):
    rates = {}
    for line in lines:
        if not line.startswith("CFHW DIRECT_VIVID_RATE "):
            continue
        match = re.fullmatch(r"CFHW DIRECT_VIVID_RATE node=([01]) numerator=([1-9]\d*) denominator=([1-9]\d*)", line)
        if not match:
            raise Error("Invalid vivid rate readback: " + line)
        node, numerator, denominator = map(int, match.groups())
        slot = 1 if node == 0 else 3
        if slot in rates:
            raise Error("Duplicate vivid rate readback for slot %d" % slot)
        rates[slot] = {"numerator": numerator, "denominator": denominator, "frames_per_second": denominator / numerator}
    if sorted(rates) != [1, 3]:
        raise Error("Vivid rate readback required from both inputs")
    return rates


def ppm_payload(path):
    data = path.read_bytes()
    match = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
    if not match:
        raise Error("Unsupported screenshot header")
    width, height = int(match[1]), int(match[2])
    pixels = data[match.end():]
    if len(pixels) != width * height * 3:
        raise Error("Truncated screenshot")
    return width, height, pixels


def home_pixels(path, focus=0, geometry=None):
    proof = SMOKE.check_ppm(path, require_cleanframe=True, expected_geometry=geometry)
    width, height, pixels = ppm_payload(path)
    scale = min(width / 960, height / 540)
    ox, oy = (width - 960 * scale) / 2, (height - 540 * scale) / 2

    def matches(x, y, color):
        px, py = int(ox + x * scale), int(oy + y * scale)
        actual = pixels[(py * width + px) * 3:(py * width + px) * 3 + 3]
        return all(abs(actual[n] - color[n]) <= (8, 4, 8)[n] for n in range(3))

    cards = [(60, 210), (450, 210), (60, 400), (450, 400),
             (510, 210), (900, 210), (510, 400), (900, 400)]
    backgrounds = [(20, 300), (480, 250), (940, 300)]
    if not all(matches(x, y, (0x20, 0x2c, 0x3b)) for x, y in cards):
        raise Error("Both source card interiors are not visible")
    if not all(matches(x, y, (0x10, 0x15, 0x1c)) for x, y in backgrounds):
        raise Error("Source home background/gap missing")
    if focus not in (0, 1) or not matches(43 + focus * 450, 210, (0x7a, 0xb5, 0xff)):
        raise Error("Expected source focus border missing")
    return dict(proof, card_samples=len(cards), background_samples=len(backgrounds), focus_border_verified=True)


def input_tap(qmp, code):
    """No artificial60ms hold inside the measured latency, unlike smoke.tap."""
    started = time.monotonic_ns()
    qmp.key(code, True)
    down_ack = time.monotonic_ns()
    qmp.key(code, False)
    return {"host_monotonic_ns": started, "keydown_ack_ns": down_ack,
            "keyup_ack_ns": time.monotonic_ns(), "qcode": code}


def visible(qmp, destination, validator, baseline_ns, deadline, poll_ms, records):
    """Return the earliest observed matching screenshot, an upper bound.

    QMP's actual capture happens somewhere between request and reply. Pixels
    may have been visible earlier; no initial negative means no lower bound.
    PNG encoding is after the capture timestamp and excluded from latency.
    """
    attempts, last_failed = 0, None
    while time.monotonic() < deadline:
        attempts += 1
        requested = time.monotonic_ns()
        qmp.execute("screendump", {"filename": str(destination)})
        completed = time.monotonic_ns()
        item = {"attempt": attempts, "request_ms": elapsed_ms(requested, baseline_ns),
                "reply_ms": elapsed_ms(completed, baseline_ns)}
        try:
            proof = validator(destination)
            item["matches"] = True
            records.append(item)
            width, height, pixels = ppm_payload(destination)
            png = destination.with_suffix(".png")
            png.write_bytes(SMOKE.png_bytes(width, height, pixels))
            return {"observed_latency_ms": item["reply_ms"], "first_matching_capture": item,
                    "last_nonmatching_capture": last_failed, "attempts": attempts,
                    "pixel_proof": proof, "ppm": destination.name, "png": png.name}
        except (Error, FileNotFoundError) as error:
            item.update(matches=False, reason=str(error))
            records.append(item)
            last_failed = item
        left = deadline - time.monotonic()
        if left > 0:
            time.sleep(min(left, poll_ms / 1000))
    raise Error("Visible target not observed within deadline")


def command(qemu, image, port, name, profile="a15", drm_path=None, built_in_av=False):
    kernel_name, machine = VIVID.machine_profile(profile)
    append = "console=ttyAMA0,115200 rdinit=/init loglevel=3 panic=-1"
    gpu = "virtio-gpu-device"
    if drm_path:
        append += " cleanframe.qa=1 cleanframe.drm=1 cleanframe.direct-fixture=1 vt.global_cursor_default=0"
        if drm_path == "dmabuf":
            append += " cleanframe.direct=1"
        gpu += ",xres=%d,yres=%d" % VIVID.DIRECT_GEOMETRY
    if built_in_av:
        append += " " + VIVID.BUILT_IN_AV_ARGS
    return [qemu, "-name", name, *machine, "-global", "virtio-mmio.force-legacy=false",
            "-kernel", str(image / kernel_name), "-initrd", str(image / "initramfs.cpio.gz"),
            "-append", append,
            "-device", gpu, "-device", "virtio-keyboard-device", "-nic", "none", "-display", "none",
            "-monitor", "none", "-serial", "stdio", "-no-reboot",
            "-qmp", "tcp:127.0.0.1:" + str(port) + ",server=on,wait=off"]


def run_boot(qemu, image, folder, index, rounds, timeout, poll_ms, profile="a15", drm_path=None, built_in_release=None):
    folder.mkdir()
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0)); port = reserve.getsockname()[1]
    name = "cleanframe-bench-" + uuid.uuid4().hex
    argv = command(qemu, image, port, name, profile, drm_path, built_in_av=built_in_release is not None)
    (folder / "command.json").write_text(json.dumps(argv, indent=2) + "\n", encoding="utf-8")
    report = {"boot_index": index, "passed": False, "sources": [], "error": None,
              "qa_fixtures_enabled": drm_path is not None, "pixel_poll_interval_ms": poll_ms}
    if drm_path:
        report["drm_path"] = drm_path
    process = serial = qmp = connection = watchdog = None
    timed_out = threading.Event()
    started_ns = time.monotonic_ns()  # Immediately before spawning the process.
    deadline = started_ns / 1e9 + timeout
    report["spawn_monotonic_ns"] = started_ns

    def wait(predicate, description, since=0):
        return serial.wait(lambda log: find_record(log, predicate, since), deadline, description)

    def frame_for(state):
        sequence = state["data"]["sequence"]
        return wait(lambda r: r.get("kind") == "FRAME" and r["data"].get("sequence") == sequence
                    and r["data"].get("page") == 0 and r["data"].get("simulated_av") is False,
                    "home render for current sequence", state["index"])

    def opened_source(slot, since):
        opened = wait(lambda r: capture_record(r, "CAPTURE_OPEN", slot), "fresh V4L2 open", since)
        captured = wait(lambda r: capture_record(r, "CAPTURE_FRAME", slot), "fresh V4L2 frame", opened["index"])
        state = wait(lambda r: live_state(r, "video", slot), "current video state", since)
        return opened, captured, state

    def check_path():
        if drm_path == "dmabuf":
            VIVID.require_no_direct_fallback(serial.lines, 0)
        elif drm_path == "software":
            if any(line.startswith("CFUI DIRECT_") for line in serial.lines):
                raise Error("Software benchmark entered the direct viewer path")
        else:
            require_no_fixtures(serial.lines)

    try:
        process = subprocess.Popen(argv, stdin=subprocess.PIPE if drm_path else subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        report["spawn_returned_ms"] = elapsed_ms(time.monotonic_ns(), started_ns)

        def terminate_late():
            if process.poll() is None:
                timed_out.set()
                try: process.kill()
                except OSError: pass
        watchdog = threading.Timer(timeout, terminate_late)
        watchdog.daemon = True; watchdog.start()
        serial = TimedSerial(process.stdout, started_ns)
        connection = SMOKE.connect_qmp(port, process, min(deadline, time.monotonic() + 10))
        qmp = SMOKE.Qmp(connection, deadline)
        if qmp.execute("query-name").get("name") != name:
            raise Error("QMP endpoint does not identify this owned process")
        if drm_path:
            wait(lambda r: r["line"] == "CFHW DRM_PREVIOUS_DISPLAY", "QA DRM handshake")
            if serial.lines.count(VIVID.DIRECT_VIVID_READY) != 1:
                raise Error("Matched vivid setup was not confirmed")
            report["fixture_frame_rates"] = matched_vivid_rates(serial.lines)
        if built_in_release is not None:
            identity = {line.rpartition(" kernel=")[2] for line in serial.lines if line.startswith("CFBOARD identity ")}
            if identity != {built_in_release}:
                raise Error("Guest kernel release differs from the built-in A/V manifest")
            report["guest_kernel_release"] = built_in_release
            process.stdin.write(b"start-drm\n")
            process.stdin.flush()
        ready = wait(lambda r: r.get("kind") == "READY", "real framebuffer ready")
        data = ready["data"]
        if (data.get("headless") is not False or data.get("simulated_av") is not False or
                data.get("video_backend") != "v4l2" or data.get("inputs", 0) < 1 or
                data.get("capture1_configured") is not True or data.get("capture3_configured") is not True):
            raise Error("Guest must have a framebuffer, evdev and two configured V4L2 sources")
        geometry = (data["width"], data["height"])
        if drm_path and (data.get("display_backend") != "drm" or geometry != VIVID.DIRECT_GEOMETRY):
            raise Error("Matched test requires 1280x720 DRM scanout on both paths")
        home = wait(lambda r: live_state(r, "home"), "initial sources home")
        first_frame = frame_for(home)
        check_path()
        samples = []
        home_view = visible(qmp, folder / "boot-home.ppm", lambda p: home_pixels(p, home["data"]["focus"], geometry),
                            started_ns, deadline, poll_ms, samples)
        report["boot"] = {"ready_marker_ms": elapsed_ms(ready["host_monotonic_ns"], started_ns),
                          "home_state_ms": elapsed_ms(home["host_monotonic_ns"], started_ns),
                          "home_frame_marker_ms": elapsed_ms(first_frame["host_monotonic_ns"], started_ns),
                          "visible_home": home_view, "pixel_samples": samples}
        order_index = index // 2 if drm_path else index
        slots = ([1, 3] if order_index % 2 == 0 else [3, 1]) * rounds
        for iteration, slot in enumerate(slots):
            focus = 0 if slot == 1 else 1
            while home["data"]["focus"] != focus:
                with serial.condition: since = len(serial.records)
                input_tap(qmp, "right" if home["data"]["focus"] < focus else "left")
                home = wait(lambda r: live_state(r, "home") and r["data"].get("focus") == focus,
                            "source focus", since)
                frame_for(home)  # Do not charge a previous focus render to open.
            with serial.condition: since = len(serial.records)
            entered = input_tap(qmp, "ret")
            baseline = entered["host_monotonic_ns"]
            dims = geometry
            if not drm_path:
                opened, captured, state = opened_source(slot, since)
                dims = (opened["data"]["width"], opened["data"]["height"])
            video_samples = []
            def validate_video(path):
                samples = VIVID.direct_pixels(path, slot, False, None, geometry) if drm_path else {}
                proof = SMOKE.check_ppm(path, expected_geometry=geometry)
                proof.update(VIVID.video_pixels(path, *dims))
                return dict(proof, **samples)
            # Matched modes start polling pixels before any serial wait so
            # different event ordering cannot delay the initial sample.
            video_view = visible(qmp, folder / ("%02d-source%d.ppm" % (iteration, slot)), validate_video,
                                 baseline, deadline, poll_ms, video_samples)
            path_proof = {}
            if drm_path:
                opened, captured, state = opened_source(slot, since)
                layout = {key: opened["data"].get(key) for key in ("width", "height", "stride", "format")}
                expected = dict(width=dims[0], height=dims[1], stride=dims[0] * 4,
                                format=int.from_bytes(b"XR24", "little"))
                if layout != expected or (captured["data"]["width"], captured["data"]["height"]) != dims:
                    raise Error("Capture path did not retain the matched XR24 layout")
                path_proof = {"capture_layout": layout, "capture_fourcc": "XR24",
                              "fixture_frame_rate": report["fixture_frame_rates"][slot]}
                if drm_path == "dmabuf":
                    first_direct = wait(lambda r: r.get("kind") == "DIRECT_FRAME" and
                                        VIVID.valid_direct(r, "DIRECT_FRAME", slot),
                                        "fresh direct present", opened["index"] + 1)
                    path_proof["direct_present_marker_ms"] = elapsed_ms(first_direct["host_monotonic_ns"], baseline)
            with serial.condition: closing_since = len(serial.records)
            home_input = input_tap(qmp, "home")
            home_baseline = home_input["host_monotonic_ns"]
            returned_samples = []
            if drm_path:
                returned = visible(qmp, folder / ("%02d-home.ppm" % iteration),
                                   lambda p: home_pixels(p, focus, geometry), home_baseline,
                                   deadline, poll_ms, returned_samples)
            closed = wait(lambda r: capture_record(r, "CAPTURE_CLOSE", slot)
                          and r["data"].get("owned_fd_released") is True, "capture release", closing_since)
            home = wait(lambda r: live_state(r, "home"), "returned home", closing_since)
            if closed["index"] >= home["index"]:
                raise Error("Home announced before the captured input was released")
            home_frame = frame_for(home)
            if not drm_path:
                returned = visible(qmp, folder / ("%02d-home.ppm" % iteration),
                                   lambda p: home_pixels(p, home["data"]["focus"], geometry), home_baseline,
                                   deadline, poll_ms, returned_samples)
            if drm_path == "dmabuf":
                released = wait(lambda r: r.get("kind") == "DIRECT_CLOSE" and
                                VIVID.valid_direct(r, "DIRECT_CLOSE", slot),
                                "direct buffer release", closing_since)
                if released["index"] >= closed["index"]:
                    raise Error("Direct buffer was not released before capture STREAMOFF")
                path_proof["direct_release_marker_ms"] = elapsed_ms(released["host_monotonic_ns"], home_baseline)
            report["sources"].append({"iteration": iteration, "port": slot, "input": entered,
                "open_marker_ms": elapsed_ms(opened["host_monotonic_ns"], baseline),
                "first_v4l2_frame_ms": elapsed_ms(captured["host_monotonic_ns"], baseline),
                "video_state_ms": elapsed_ms(state["host_monotonic_ns"], baseline),
                "rendered_video": video_view, "video_pixel_samples": video_samples,
                "home_input": home_input, "capture_closed_ms": elapsed_ms(closed["host_monotonic_ns"], home_baseline),
                "home_state_ms": elapsed_ms(home["host_monotonic_ns"], home_baseline),
                "home_frame_marker_ms": elapsed_ms(home_frame["host_monotonic_ns"], home_baseline),
                "visible_home": returned, "home_pixel_samples": returned_samples, **path_proof})
            check_path()
        report["passed"] = True
    except Exception as error:
        report["error"] = type(error).__name__ + ": " + str(error)
    finally:
        if process and process.poll() is None:
            if qmp and time.monotonic() < deadline:
                try: qmp.execute("quit"); process.wait(3)
                except (Error, OSError, subprocess.TimeoutExpired): pass
            if process.poll() is None:
                process.terminate()
                try: process.wait(3)
                except subprocess.TimeoutExpired: process.kill(); process.wait(3)
        if connection: connection.close()
        if watchdog: watchdog.cancel()
        if serial:
            serial.reader.join(1)
            (folder / "serial.log").write_text("\n".join(serial.lines) + "\n", encoding="utf-8")
            (folder / "timed-serial.json").write_text(json.dumps(serial.records, indent=2) + "\n", encoding="utf-8")
            report["serial_truncated"] = serial.truncated
            try: check_path()
            except Error as error: report["passed"] = False; report["error"] = str(error)
        if process:
            report["owned_process_stopped"] = process.poll() is not None
            report["qemu_exit_code"] = process.returncode
            if process.stdout: process.stdout.close()
            if process.stdin: process.stdin.close()
        report["hard_timeout"] = timed_out.is_set()
        if report["hard_timeout"]: report["passed"] = False
        report["total_elapsed_ms"] = elapsed_ms(time.monotonic_ns(), started_ns)
        (folder / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def stats(values):
    return {"count": len(values), "median_ms": round(statistics.median(values), 4),
            "min_ms": min(values), "max_ms": max(values)} if values else {"count": 0}


def summarize(boots):
    complete = [boot for boot in boots if boot.get("passed")]
    cases = [case for boot in complete for case in boot["sources"]]
    result = {"completed_boots": len(complete), "failed_boots": len(boots) - len(complete),
              "boot_visible_home": stats([boot["boot"]["visible_home"]["observed_latency_ms"] for boot in complete]),
              "by_port": {}}
    for port in (1, 3):
        selected = [case for case in cases if case["port"] == port]
        result["by_port"][str(port)] = {"first_v4l2_frame": stats([case["first_v4l2_frame_ms"] for case in selected]),
            "rendered_video_observed": stats([case["rendered_video"]["observed_latency_ms"] for case in selected]),
            "home_marker": stats([case["home_frame_marker_ms"] for case in selected]),
            "home_visible_observed": stats([case["visible_home"]["observed_latency_ms"] for case in selected])}
    return result


def self_test():
    import unittest
    class MemoryPath:
        def __init__(self, data): self.data = data
        def read_bytes(self): return self.data
    class Tests(unittest.TestCase):
        def test_marker_parser_and_fresh_slot(self):
            r = parse_marker('CFUI CAPTURE_FRAME {"slot":1,"width":640,"height":480,"real_pixels":true}')
            self.assertTrue(capture_record(r, "CAPTURE_FRAME", 1))
            self.assertFalse(capture_record(r, "CAPTURE_FRAME", 3))
            for text in ['CFUI CAPTURE_FRAME []', 'CFUI CAPTURE_FRAME {"slot":1,"slot":3}', 'CFUI CAPTURE_FRAME {']:
                self.assertIsNone(parse_marker(text))
        def test_timing_and_stats(self):
            self.assertEqual(elapsed_ms(1500000, 1000000), .5)
            with self.assertRaises(Error): elapsed_ms(1, 2)
            self.assertEqual(stats([1, 3, 2, 8]), {"count": 4, "median_ms": 2.5, "min_ms": 1, "max_ms": 8})
        def test_no_fixture_command_or_detection(self):
            argv = command("qemu", Path("image"), 1234, "test")
            self.assertNotIn("cleanframe.qa=1", " ".join(argv))
            self.assertEqual(argv[argv.index("-nic") + 1], "none")
            require_no_fixtures(["CFHW PCM_START port=1 pid=40", "CFUI READY {}"])
            for line in ["CFMC RESULT {}", "CFHW PCM_TEST passed=1", "Kernel command line: cleanframe.qa=1"]:
                with self.assertRaises(Error): require_no_fixtures([line])
        def test_matched_command_differs_only_by_viewer_flag(self):
            image = Path("qa-image")
            software = command("qemu", image, 1234, "name", "a72", "software")
            dmabuf = command("qemu", image, 1234, "name", "a72", "dmabuf")
            index = software.index("-append") + 1
            self.assertIn("cleanframe.direct-fixture=1", software[index])
            self.assertEqual(dmabuf[index], software[index] + " cleanframe.direct=1")
            dmabuf[index] = software[index]
            self.assertEqual(software, dmabuf)
            self.assertEqual(software[software.index("-device") + 1], "virtio-gpu-device,xres=1280,yres=720")
        def test_matched_vivid_rates_reject_partial_or_invalid_readback(self):
            lines = ["CFHW DIRECT_VIVID_RATE node=0 numerator=1 denominator=60",
                     "CFHW DIRECT_VIVID_RATE node=1 numerator=1 denominator=60"]
            self.assertEqual(matched_vivid_rates(lines)[3]["frames_per_second"], 60)
            for invalid in (lines[:1], lines + lines[:1], lines[:1] + [lines[1].replace("numerator=1", "numerator=0")]):
                with self.assertRaises(Error):
                    matched_vivid_rates(invalid)
        def test_serial_actual_received_timestamp(self):
            values = iter([1000000, 2000000])
            log = TimedSerial(io.BytesIO(b'CFUI READY {}\nCFUI CAPTURE_FRAME {"slot":3}\n'), 0, lambda: next(values))
            log.reader.join(1)
            self.assertEqual([r["host_elapsed_ms"] for r in log.records], [1, 2])
            self.assertIsNone(find_record(log, lambda r: r.get("kind") == "READY", since=1))
        def test_input_has_no_sleep_or_hold_delay(self):
            class Qmp:
                def __init__(self): self.calls = []
                def key(self, code, down): self.calls.append((code, down))
            qmp = Qmp(); value = input_tap(qmp, "ret")
            self.assertEqual(qmp.calls, [("ret", True), ("ret", False)])
            self.assertLessEqual(value["host_monotonic_ns"], value["keydown_ack_ns"])
        def test_sampled_home_rejects_video_or_palette_only(self):
            width, height = 960, 540
            pixels = bytearray(bytes((0x10, 0x15, 0x1c)) * width * height)
            def box(x, y, w, h, color):
                row = bytes(color) * w
                for yy in range(y, y+h): pixels[(yy*width+x)*3:(yy*width+x+w)*3] = row
            box(42, 155, 426, 264, (0x20, 0x2c, 0x3b)); box(492, 155, 426, 264, (0x20, 0x2c, 0x3b))
            box(42, 155, 3, 264, (0x7a, 0xb5, 0xff)); box(50, 20, 100, 15, (0xf3, 0xf6, 0xfa))
            path = MemoryPath(b'P6\n960 540\n255\n' + pixels)
            self.assertEqual(home_pixels(path)["card_samples"], 8)
            with self.assertRaises(Error): home_pixels(path, 1)
            box(500, 205, 20, 20, (255, 0, 0))
            with self.assertRaises(Error): home_pixels(MemoryPath(b'P6\n960 540\n255\n' + pixels))
        def test_stale_records_and_non_live_state_rejected(self):
            record = {"kind": "STATE", "data": {"page": "home", "source": 1, "simulated_av": True, "video_backend": "v4l2"}}
            self.assertFalse(live_state(record, "home")); record["data"]["simulated_av"] = False
            self.assertTrue(live_state(record, "home", 1)); self.assertFalse(live_state(record, "home", 3))
        def test_visible_timing_retains_failed_and_first_matching_sample(self):
            import tempfile
            pixels = b'P6\n64 64\n255\n' + bytes((200, 30, 20)) * 64 * 64
            class Qmp:
                def __init__(self): self.calls = 0
                def execute(self, name, arguments):
                    self.calls += 1
                    self.assertion = name == "screendump"
                    Path(arguments["filename"]).write_bytes(pixels)
            qmp, attempts = Qmp(), []
            def validate(path):
                if qmp.calls == 1: raise Error("previous page")
                return {"verified": True}
            with tempfile.TemporaryDirectory() as folder:
                baseline = time.monotonic_ns()
                result = visible(qmp, Path(folder) / "sample.ppm", validate, baseline,
                                 time.monotonic() + 2, 10, attempts)
                self.assertEqual(result["attempts"], 2)
                self.assertFalse(attempts[0]["matches"]); self.assertTrue(attempts[1]["matches"])
                self.assertEqual(result["last_nonmatching_capture"], attempts[0])
                self.assertEqual(result["observed_latency_ms"], attempts[1]["reply_ms"])
                self.assertGreaterEqual(attempts[1]["reply_ms"], attempts[1]["request_ms"])
                self.assertTrue(Path(folder, "sample.png").is_file())
        def test_summary_separates_marker_pixels_ports_and_failed_boots(self):
            def case(port, frame, pixel):
                return {"port": port, "first_v4l2_frame_ms": frame, "rendered_video": {"observed_latency_ms": pixel},
                        "home_frame_marker_ms": 4, "visible_home": {"observed_latency_ms": 9}}
            boots = [{"passed": True, "boot": {"visible_home": {"observed_latency_ms": 100}},
                      "sources": [case(1, 2, 8), case(3, 10, 20)]},
                     {"passed": True, "boot": {"visible_home": {"observed_latency_ms": 120}},
                      "sources": [case(3, 14, 30), case(1, 6, 12)]}, {"passed": False, "sources": []}]
            result = summarize(boots)
            self.assertEqual(result["boot_visible_home"]["median_ms"], 110)
            self.assertEqual(result["failed_boots"], 1)
            self.assertEqual(result["by_port"]["1"]["first_v4l2_frame"]["median_ms"], 4)
            self.assertEqual(result["by_port"]["1"]["rendered_video_observed"]["median_ms"], 10)
            self.assertEqual(result["by_port"]["3"]["rendered_video_observed"]["count"], 2)
    result = unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(Tests))
    print(json.dumps({"ok": result.wasSuccessful(), "tests": result.testsRun, "qemu_started": False, "tv_contact": False}))
    return 0 if result.wasSuccessful() else 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default=os.environ.get("QEMU_SYSTEM_ARM", "qemu-system-arm"))
    parser.add_argument("--image-dir", type=Path, default=ROOT / "out/linux-av/qa-image")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--boots", type=int, help="Defaults to 3, or 4 for --matched-drm")
    parser.add_argument("--cpu-profile", choices=("a15", "a72"), default="a15")
    parser.add_argument("--matched-drm", action="store_true", help="Compare software upload and DMA-BUF with matched vivid inputs")
    parser.add_argument("--built-in-av", action="store_true", help="Use the matched benchmark with the stripped ARMv7 QA image")
    parser.add_argument("--rounds", type=int, default=2, help="alternating 1/3 pairs per boot")
    parser.add_argument("--timeout", type=int, default=90, help="hard per-boot bound seconds")
    parser.add_argument("--poll-ms", type=int, default=50)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test: return self_test()
    if args.boots is None:
        args.boots = 4 if args.matched_drm else 3
    if not (1 <= args.boots <= 20 and 1 <= args.rounds <= 20 and 15 <= args.timeout <= 300 and 10 <= args.poll_ms <= 1000):
        parser.error("Require boots/rounds1..20, timeout15..300, poll-ms10..1000")
    if args.built_in_av and (not args.matched_drm or args.cpu_profile != "a15"):
        parser.error("--built-in-av needs --matched-drm and --cpu-profile a15")
    if args.matched_drm and ((args.cpu_profile != "a72" and not args.built_in_av) or args.boots % 4):
        parser.error("--matched-drm needs an A72 image or --built-in-av and a multiple of four boots")
    qemu, image = shutil.which(args.qemu), args.image_dir.resolve()
    kernel_name, _ = VIVID.machine_profile(args.cpu_profile)
    if not qemu or not all((image / name).is_file() for name in (kernel_name, "initramfs.cpio.gz")):
        parser.error("Need existing QEMU and Linux-AV qa-image")
    built_in_release = VIVID.built_in_av_manifest(image)["kernel_release"] if args.built_in_av else None
    out = (args.out or image / ("benchmark-" + uuid.uuid4().hex[:8])).resolve()
    out.mkdir(parents=True, exist_ok=True)
    if any(out.iterdir()): parser.error("Use a fresh empty output directory")
    report = {"passed": False, "tv_contact": False, "qa_fixtures_enabled": args.matched_drm,
        "cpu_profile": args.cpu_profile, "built_in_av": args.built_in_av,
        "kernel_sha256": SMOKE.sha256(image / kernel_name), "initramfs_sha256": SMOKE.sha256(image / "initramfs.cpio.gz"),
        "qemu_sha256": SMOKE.sha256(qemu), "requested_boots": args.boots, "rounds_per_boot": args.rounds,
        "pixel_poll_ms": args.poll_ms, "boots": [],
        "limitations": ["TCG ARMv7 virt benchmark, not Samsung hardware/bootloader/secure boot or HDCP",
            "Serial host-arrival timestamps include buffering; sampled pixels are observed upper bounds",
            "QMP screendump and polling add overhead; actual visibility may precede the first sample",
            "Source identity comes from fresh V4L2 markers; vivid devices can display identical synthetic patterns",
            "No physical HDMI/eARC/audio or remote control latency measured; no QA fixture data counted",
            "Host load, warmed filesystem caches and QEMU scheduling affect results; raw samples retained",
            "Video FRAME logs are throttled; benchmark does not wait for an artificial1s FRAME-log interval"]}
    order = ("software", "dmabuf", "dmabuf", "software")
    if args.matched_drm:
        report["boot_order"] = list(order) * (args.boots // 4)
        report["error"] = None
        report["limitations"] = [
            ("Cortex-A15" if args.built_in_av else "Cortex-A72") +
            " TCG and virtio-gpu with synthetic vivid/snd-aloop; no physical TV, HDMI, CEC, or eARC timing",
            "Only source and Home are compared: fixture setup and boot handshake occur before timed input",
            "QMP keydown request to first matching screenshot reply; pixels are observed upper bounds",
            "Serial host-arrival, guest scheduling, host load, QMP and pixel polling add overhead",
            "Reported vivid frame rate is the fixture's G_PARM readback, not sustained playback throughput",
        ]
    for index in range(args.boots):
        mode = report["boot_order"][index] if args.matched_drm else None
        boot = run_boot(qemu, image, out / ("boot-%02d" % (index+1)), index, args.rounds, args.timeout,
                        args.poll_ms, args.cpu_profile, mode, built_in_release)
        report["boots"].append(boot)
        if args.matched_drm:
            baseline_rates = report["boots"][0].get("fixture_frame_rates")
            if boot["passed"] and boot["fixture_frame_rates"] != baseline_rates:
                report["error"] = "Vivid frame interval differs between runs"
            report["summary"] = {}
            for path in ("software", "dmabuf"):
                summary = summarize([b for b in report["boots"] if b["drm_path"] == path])
                del summary["boot_visible_home"]
                report["summary"][path] = summary
        else:
            report["summary"] = summarize(report["boots"])
        report["passed"] = (len(report["boots"]) == args.boots and all(b["passed"] for b in report["boots"])
                            and report.get("error") is None)
        (out / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"boot": index+1, "passed": boot["passed"], "error": boot["error"],
                          **({"drm_path": mode} if mode else {})}), flush=True)
        if not boot["passed"] or report.get("error"): break
    print(json.dumps({"passed": report["passed"], "summary": report["summary"], "out": str(out)}))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
