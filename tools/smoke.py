#!/usr/bin/env python3
"""Bounded, offline QEMU UI smoke QA. Never connects to a television.

Only Python's standard library is needed. The guest has no network interface;
the sole socket is QMP on an ephemeral host loopback port.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import uuid
import zlib


class SmokeError(Exception):
    pass


def machine_profile(profile):
    if profile == "a72":
        return "Image", ["-machine", "virt,highmem=off,gic-version=3", "-cpu", "cortex-a72",
                         "-accel", "tcg", "-m", "1424", "-smp", "4"]
    if profile != "a15":
        raise ValueError("Unknown QEMU CPU profile")
    return "zImage", ["-machine", "virt,highmem=off,gic-version=2", "-cpu", "cortex-a15",
                      "-accel", "tcg", "-m", "256", "-smp", "2"]


def sha256(path):
    value = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def unique_object(pairs):
    value = {}
    for key, item in pairs:
        if key in value:
            raise ValueError("Duplicate JSON property: " + key)
        value[key] = item
    return value


def decode_json(text):
    return json.loads(text, object_pairs_hook=unique_object)


class SerialLog:
    MAX_BYTES = 2 * 1024 * 1024
    MAX_LINE = 16384

    def __init__(self, stream, start):
        self.stream, self.start = stream, start
        self.condition = threading.Condition()
        self.lines, self.states, self.events = [], [], []
        self.bytes = 0
        self.truncated = False
        self.eof = False
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        try:
            while True:
                raw = self.stream.readline(self.MAX_LINE + 1)
                if not raw:
                    break
                with self.condition:
                    self.bytes += len(raw)
                    if self.bytes > self.MAX_BYTES or len(raw) > self.MAX_LINE:
                        self.truncated = True
                        self.condition.notify_all()
                        continue
                    line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                    self.lines.append(line)
                    event = parse_ui_line(line)
                    if event:
                        event["host_elapsed_s"] = round(time.monotonic() - self.start, 4)
                        self.events.append(event)
                        if event["kind"] == "STATE":
                            self.states.append(event)
                    self.condition.notify_all()
        except (OSError, ValueError):
            pass  # The owned process/pipe may close during bounded cleanup.
        finally:
            with self.condition:
                self.eof = True
                self.condition.notify_all()

    def cursor(self):
        with self.condition:
            return len(self.states)

    def wait(self, predicate, deadline, description):
        with self.condition:
            while True:
                if self.truncated:
                    raise SmokeError("Serial output exceeded diagnostic bounds")
                result = predicate(self)
                if result:
                    return result
                remaining = deadline - time.monotonic()
                if self.eof or remaining <= 0:
                    raise SmokeError("Timed out waiting for " + description)
                self.condition.wait(min(remaining, 0.2))

    def state(self, predicate, deadline, description, since=0):
        def find(log):
            for event in log.states[since:]:
                if predicate(event["data"]):
                    return event["data"]
            return None
        return self.wait(find, deadline, description)


def parse_ui_line(line):
    match = re.match(r"^CFUI\s+(READY|STATE|FRAME|ACTION|ERROR)\s+(\{.*\})$", line)
    if not match:
        return None
    try:
        data = decode_json(match.group(2))
    except (ValueError, json.JSONDecodeError):
        return None
    if not isinstance(data, dict):
        return None
    return {"kind": match.group(1), "data": data}


class Qmp:
    MAX_MESSAGE = 1024 * 1024

    def __init__(self, connection, deadline):
        self.connection, self.deadline = connection, deadline
        self.buffer = b""
        self.sequence = 0
        greeting = self._receive()
        if not isinstance(greeting, dict) or "QMP" not in greeting:
            raise SmokeError("Invalid QMP greeting")
        self.execute("qmp_capabilities")

    def _receive(self):
        while True:
            if b"\n" in self.buffer:
                line, self.buffer = self.buffer.split(b"\n", 1)
                if line.strip():
                    return decode_json(line.decode("utf-8"))
            remaining = self.deadline - time.monotonic()
            if remaining <= 0:
                raise SmokeError("QMP deadline expired")
            self.connection.settimeout(min(remaining, 2))
            try:
                chunk = self.connection.recv(65536)
            except socket.timeout as error:
                raise SmokeError("QMP response timeout") from error
            if not chunk:
                raise SmokeError("QMP disconnected")
            self.buffer += chunk
            if len(self.buffer) > self.MAX_MESSAGE:
                raise SmokeError("Oversized QMP response")

    def execute(self, command, arguments=None):
        self.sequence += 1
        request = {"execute": command, "id": self.sequence}
        if arguments is not None:
            request["arguments"] = arguments
        self.connection.sendall((json.dumps(request) + "\n").encode("utf-8"))
        for _ in range(128):
            reply = self._receive()
            if "event" in reply:
                continue
            if reply.get("id") != self.sequence:
                raise SmokeError("Uncorrelated QMP response")
            if "error" in reply:
                raise SmokeError("QMP " + command + ": " + json.dumps(reply["error"]))
            if "return" not in reply:
                raise SmokeError("Missing QMP response value")
            return reply["return"]
        raise SmokeError("QMP event flood")

    def key(self, code, down):
        self.execute("input-send-event", {"events": [{"type": "key", "data": {
            "down": bool(down), "key": {"type": "qcode", "data": code}}}]})

    def tap(self, code):
        self.key(code, True)
        try:
            time.sleep(0.06)
        finally:
            self.key(code, False)


def connect_qmp(port, process, deadline):
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise SmokeError("QEMU exited before QMP became ready")
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=0.25)
        except (ConnectionRefusedError, socket.timeout):
            time.sleep(0.05)
    raise SmokeError("QMP listener did not become ready")


def png_bytes(width, height, pixels):
    def chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload) & 0xffffffff)
    rows = b"".join(b"\x00" + pixels[offset:offset + width * 3]
        for offset in range(0, len(pixels), width * 3))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))


def check_ppm(path, require_cleanframe=False, png_path=None, expected_geometry=None):
    """Check actual nonuniform framebuffer pixels, not just file existence."""
    data = path.read_bytes()
    if len(data) > 24 * 1024 * 1024 or not data.startswith(b"P6"):
        raise SmokeError("Invalid or oversized QEMU screenshot")
    cursor, tokens = 2, []
    while len(tokens) < 3:
        while cursor < len(data) and data[cursor] in b" \t\r\n":
            cursor += 1
        if cursor < len(data) and data[cursor] == ord("#"):
            cursor = data.find(b"\n", cursor)
            if cursor < 0:
                raise SmokeError("Truncated PPM comment")
            continue
        start = cursor
        while cursor < len(data) and data[cursor] not in b" \t\r\n":
            cursor += 1
        if cursor == start:
            raise SmokeError("Truncated PPM header")
        tokens.append(data[start:cursor])
    width, height, maximum = map(int, tokens)
    if not (64 <= width <= 4096 and 64 <= height <= 2160 and maximum == 255):
        raise SmokeError("Unexpected PPM geometry or color depth")
    if expected_geometry is not None and (width, height) != expected_geometry:
        raise SmokeError("Host screenshot differs from guest framebuffer geometry")
    if cursor >= len(data) or data[cursor] not in b" \t\r\n":
        raise SmokeError("Missing PPM pixel delimiter")
    cursor += 2 if data[cursor:cursor + 2] == b"\r\n" else 1
    pixels = data[cursor:]
    if len(pixels) != width * height * 3:
        raise SmokeError("Truncated PPM pixel payload")
    # Bound host-side QA cost even for a large framebuffer.
    stride = max(1, width * height // 65536) * 3
    colors = {pixels[i:i + 3] for i in range(0, len(pixels), stride)}
    if len(colors) < 4:
        raise SmokeError("Screenshot does not contain rendered UI detail")
    if require_cleanframe:
        # Source UI palette, with tolerance for framebuffer RGB565 quantization.
        expected = ((0x10, 0x15, 0x1c), (0xf3, 0xf6, 0xfa), (0x7a, 0xb5, 0xff))
        if not all(any(all(abs(pixel[i] - color[i]) <= (8, 4, 8)[i]
            for i in range(3)) for pixel in colors) for color in expected):
            raise SmokeError("Screenshot is missing the rendered CleanFrame palette")
    result = {"width": width, "height": height, "sampled_distinct_colors": len(colors),
              "sha256": hashlib.sha256(data).hexdigest()}
    if png_path is not None:
        image = png_bytes(width, height, pixels)
        png_path.write_bytes(image)
        result["png_sha256"] = hashlib.sha256(image).hexdigest()
        result["png_file"] = png_path.name
    return result


def capture_framebuffer(qmp, path, png_path, geometry, deadline, previous_sha=None,
                        *, expected_sha=None, stable_samples=1):
    """The guest's FRAME can precede the host virtio display update."""
    started, attempts, last_error = time.monotonic(), 0, None
    last_sha, consecutive = None, 0
    while time.monotonic() < deadline:
        attempts += 1
        qmp.execute("screendump", {"filename": str(path)})
        try:
            pixels = check_ppm(path, require_cleanframe=True, png_path=png_path,
                               expected_geometry=geometry)
            if previous_sha is not None and pixels["sha256"] == previous_sha:
                raise SmokeError("Host display still contains the previous captured page")
            if expected_sha is not None and pixels["sha256"] != expected_sha:
                raise SmokeError("Host display pixels do not yet match the reference")
            consecutive = consecutive + 1 if pixels["sha256"] == last_sha else 1
            last_sha = pixels["sha256"]
            if consecutive >= stable_samples:
                pixels["capture_attempts"] = attempts
                pixels["capture_elapsed_s"] = round(time.monotonic() - started, 4)
                return pixels
            last_error = "Awaiting repeated identical scanout samples"
        except (SmokeError, FileNotFoundError) as error:
            last_error = str(error)
            last_sha, consecutive = None, 0
        remaining = deadline - time.monotonic()
        if remaining > 0:
            time.sleep(min(remaining, 0.1))
    raise SmokeError("Displayed CleanFrame framebuffer did not settle: " + str(last_error))


def run_functional(qmp, serial, deadline, checks, evidence):
    """Use only guest virtio keyboard input, never the serial command backdoor."""
    last_capture_sha = None
    def bounded(seconds=3):
        return min(deadline, time.monotonic() + seconds)

    def passed(name, **detail):
        checks.append(dict(name=name, passed=True, **detail))

    def assert_state(name, fields, since=0):
        value = serial.state(lambda state: state.get("simulated_av") is True and
            all(state.get(key) == item for key, item in fields.items()), bounded(), name, since)
        passed(name, state=value)
        return value

    def key(name, code, **fields):
        before = serial.cursor()
        qmp.tap(code)
        return assert_state(name, fields, before)

    def capture(name, state):
        nonlocal last_capture_sha
        sequence = state.get("sequence")
        serial.wait(lambda log: next((event for event in log.events if event["kind"] == "FRAME"
            and event["data"].get("sequence", -1) >= sequence), None), bounded(), "rendered " + name)
        path = evidence / (name + ".ppm")
        pixels = capture_framebuffer(qmp, path, evidence / (name + ".png"),
            (ready.get("width"), ready.get("height")), bounded(4), last_capture_sha)
        last_capture_sha = pixels["sha256"]
        passed(name + "_framebuffer", cleanframe_palette_verified=True, **pixels)

    ready = serial.wait(lambda log: next((event["data"] for event in log.events
        if event["kind"] == "READY"), None), bounded(), "UI ready data")
    if ready.get("simulated_av") is not True or ready.get("headless") is not False:
        raise SmokeError("Guest must render a real framebuffer in simulated-AV mode")
    if not isinstance(ready.get("inputs"), int) or ready["inputs"] < 1:
        raise SmokeError("Guest has no real evdev input device")
    passed("framebuffer_and_evdev_ready", ready=ready)
    home = assert_state("initial_home", {"page": "home", "focus": 0, "source": 1,
        "signal": True, "volume": 35, "muted": False})
    capture("home", home)
    key("focus_second_source", "right", page="home", focus=1)
    no_signal = key("source3_no_signal", "ret", page="video", source=3, signal=False)
    capture("no-signal", no_signal)
    key("source3_signal_restored", "p", page="video", source=3, signal=True)
    key("home_preserves_source_focus", "h", page="home", focus=1, source=3)
    key("focus_first_source", "left", page="home", focus=0)
    key("source1_video", "ret", page="video", source=1, signal=True)

    # Real held key: a Linux evdev repeat must not repeatedly toggle mute.
    cursor = serial.cursor()
    qmp.key("m", True)
    try:
        assert_state("mute_down", {"muted": True, "volume": 35}, cursor)
        time.sleep(0.65)
    finally:
        qmp.key("m", False)
    time.sleep(0.15)
    with serial.condition:
        mute_states = [event["data"] for event in serial.states[cursor:]]
    if not mute_states or any(state.get("muted") is not True for state in mute_states):
        raise SmokeError("Held mute toggled more than once")
    passed("held_mute_is_single_toggle", observed_states=len(mute_states))
    key("volume_up_unmutes_one_step", "equal", muted=False, volume=36)
    key("volume_down_one_step", "minus", muted=False, volume=35)

    cursor = serial.cursor()
    qmp.key("equal", True)
    try:
        serial.state(lambda state: state.get("muted") is False and
            isinstance(state.get("volume"), int) and 37 <= state["volume"] <= 55,
            bounded(2), "actual held-key evdev volume repeats", cursor)
    finally:
        qmp.key("equal", False)
    time.sleep(0.2)
    with serial.condition:
        released_level = serial.states[-1]["data"].get("volume")
    time.sleep(0.35)
    with serial.condition:
        final_level = serial.states[-1]["data"].get("volume")
    if final_level != released_level:
        raise SmokeError("Volume continued changing after held-key release")
    passed("held_volume_repeats_and_release_stops", final_level=final_level)

    key("home_after_video", "home", page="home", focus=0)
    key("focus_settings", "up", page="home", focus=2)
    key("open_settings", "ret", page="settings", row=-1, tab="Bild", editing=False)
    key("picture_first_row", "down", page="settings", row=0, editing=False)
    key("begin_picture_edit", "ret", editing=True, preview=0)
    preview = key("picture_preview", "right", editing=True, preview=1)
    capture("settings-preview", preview)
    key("cancel_picture_edit", "esc", editing=False)
    key("cancel_preserves_picture_value", "ret", editing=True, preview=0)
    key("picture_new_preview", "right", editing=True, preview=1)
    before_event = len(serial.events)
    key("commit_picture_value", "ret", editing=False)
    serial.wait(lambda log: next((event for event in log.events[before_event:]
        if event["kind"] == "ACTION" and event["data"].get("kind") == "setting_commit"
        and event["data"].get("tab") == "Bild" and event["data"].get("row") == 0
        and event["data"].get("value") == 1 and event["data"].get("simulated") is True), None),
        bounded(), "explicit simulated picture commit")
    key("committed_picture_readback", "ret", editing=True, preview=1)
    key("leave_picture_edit", "esc", editing=False)
    key("settings_tab_focus", "up", row=-1, tab="Bild")
    key("switch_audio_tab", "right", row=-1, tab="Ton")
    key("audio_first_row", "down", row=0, tab="Ton")
    key("audio_delay_row", "down", row=1, tab="Ton")
    key("begin_audio_delay_edit", "ret", editing=True, preview=0)
    key("audio_delay_preview", "right", editing=True, preview=10)
    key("commit_audio_delay", "ret", editing=False)
    key("committed_audio_delay_readback", "ret", editing=True, preview=10)
    key("leave_audio_edit", "esc", editing=False)
    key("back_to_home", "esc", page="home", focus=2)
    final = key("home_key_returns_home", "home", page="home", focus=2)
    capture("final-home", final)
    with serial.condition:
        errors = [event for event in serial.events if event["kind"] == "ERROR"]
    if errors:
        raise SmokeError("Guest emitted CFUI ERROR: " + json.dumps(errors))
    passed("no_guest_ui_errors")


def main(argv=None):
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default=os.environ.get("QEMU_SYSTEM_ARM", "qemu-system-arm"))
    parser.add_argument("--image-dir", type=Path, default=root / "out" / "debian")
    parser.add_argument("--evidence-dir", type=Path)
    parser.add_argument("--timeout", type=int, default=120, help="Total test seconds, 15..300")
    parser.add_argument("--self-test", action="store_true", help="Run portable parser/QMP self-tests; no guest")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not 15 <= args.timeout <= 300:
        parser.error("--timeout must be 15..300 seconds")
    qemu = shutil.which(args.qemu)
    if not qemu:
        parser.error("QEMU not found; supply --qemu or QEMU_SYSTEM_ARM")
    image = args.image_dir.resolve()
    kernel, initramfs = image / "zImage", image / "initramfs.cpio.gz"
    if not kernel.is_file() or not initramfs.is_file():
        parser.error("--image-dir must contain zImage and initramfs.cpio.gz")
    evidence = (args.evidence_dir or root / "evidence" / (
        "smoke-" + time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + uuid.uuid4().hex[:8])).resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    if any((evidence / name).exists() for name in ("result.json", "serial.log", "command.json", "home.ppm")):
        parser.error("Evidence directory already contains smoke output; use a fresh directory")
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    guest_name = "cleanframe-smoke-" + uuid.uuid4().hex
    command = [qemu, "-name", guest_name, "-machine", "virt,highmem=off,gic-version=2", "-cpu", "cortex-a15",
               "-accel", "tcg", "-m", "256", "-smp", "2", "-kernel", str(kernel),
               "-initrd", str(initramfs), "-append", "console=ttyAMA0,115200 rdinit=/init loglevel=3 panic=-1",
               "-global", "virtio-mmio.force-legacy=false",
               "-device", "virtio-gpu-device", "-device", "virtio-keyboard-device", "-nic", "none",
               "-monitor", "none", "-display", "none", "-serial", "stdio", "-no-reboot",
               "-qmp", "tcp:127.0.0.1:" + str(port) + ",server=on,wait=off"]
    (evidence / "command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
    report = {"passed": False, "tv_contact": False, "guest_network": False,
              "qemu_sha256": sha256(qemu), "kernel_sha256": sha256(kernel),
              "initramfs_sha256": sha256(initramfs), "checks": [], "error": None,
              "limitations": ["Generic ARMv7 virt guest; no Samsung SoC/HDMI/eARC hardware emulation.",
                              "QMP framebuffer capture is not physical TV panel presentation."]}
    start = time.monotonic()
    deadline = start + args.timeout
    process = connection = serial = qmp = None
    watchdog_expired = threading.Event()
    watchdog = None
    try:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT)
        report["qemu_pid"] = process.pid
        def hard_stop():
            if process.poll() is None:
                watchdog_expired.set()
                try:
                    process.kill()
                except OSError:
                    pass
        watchdog = threading.Timer(args.timeout, hard_stop)
        watchdog.daemon = True
        watchdog.start()
        serial = SerialLog(process.stdout, start)
        connection = connect_qmp(port, process, min(deadline, start + 10))
        qmp = Qmp(connection, deadline)
        if qmp.execute("query-name").get("name") != guest_name:
            raise SmokeError("QMP endpoint does not belong to this smoke run")
        serial.wait(lambda log: any("CLEANFRAME_INIT_READY" in line for line in log.lines),
                    min(deadline, start + 60), "real guest /init readiness")
        report["checks"].append({"name": "guest_init_booted", "passed": True,
                                 "elapsed_s": round(time.monotonic() - start, 3)})
        serial.wait(lambda log: next((event for event in log.events if event["kind"] == "READY"), None),
                    min(deadline, start + 65), "CFUI READY")
        run_functional(qmp, serial, deadline, report["checks"], evidence)
        report["passed"] = not watchdog_expired.is_set()
    except Exception as error:
        report["error"] = type(error).__name__ + ": " + str(error)
    finally:
        if process is not None:
            if process.poll() is None and qmp is not None and time.monotonic() < deadline:
                try:
                    qmp.execute("quit")
                    process.wait(timeout=3)
                    report["cleanup_method"] = "qmp_quit"
                except (SmokeError, OSError, subprocess.TimeoutExpired):
                    pass
            if process.poll() is None:
                report["cleanup_method"] = "terminate"
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=3)
            report["qemu_exit_code"] = process.returncode
            report["owned_guest_process_stopped"] = process.poll() is not None
        if connection is not None:
            connection.close()
        if watchdog:
            watchdog.cancel()
        if serial:
            serial.reader.join(timeout=1)
            (evidence / "serial.log").write_text("\n".join(serial.lines) + "\n", encoding="utf-8")
            report["serial_truncated"] = serial.truncated
            report["ui_events"] = serial.events
        if process is not None and process.stdout:
            process.stdout.close()
        report["elapsed_s"] = round(time.monotonic() - start, 3)
        report["hard_timeout"] = watchdog_expired.is_set()
        if watchdog_expired.is_set():
            report["passed"] = False
        (evidence / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"passed": report["passed"], "evidence_dir": str(evidence),
                      "checks": len(report["checks"]), "error": report["error"]}))
    return 0 if report["passed"] else 1


def self_test():
    import io
    import unittest
    from unittest.mock import patch

    class FakeSocket:
        def __init__(self):
            self.buffer = b'{"QMP":{"version":{}}}\n'
            self.requests = []
        def settimeout(self, value):
            pass
        def recv(self, count):
            value, self.buffer = self.buffer[:7], self.buffer[7:]
            return value
        def sendall(self, value):
            request = decode_json(value.decode())
            self.requests.append(request)
            self.buffer += (json.dumps({"event": "TEST"}) + "\n" + json.dumps({
                "return": {}, "id": request["id"]}) + "\n").encode()

    class MemoryPath:
        def __init__(self, value):
            self.value = value
        def read_bytes(self):
            return self.value

    class Tests(unittest.TestCase):
        def test_ui_contract(self):
            self.assertEqual(parse_ui_line('CFUI STATE {"focus":0}')["data"], {"focus": 0})
            self.assertEqual(parse_ui_line('CFUI READY {}')["kind"], "READY")

        def test_invalid_contract(self):
            for value in ('CFUI STATE []', 'CFUI STATE {"x":1,"x":2}', 'STATE {}', 'CFUI STATE {'):
                self.assertIsNone(parse_ui_line(value))

        def test_duplicate_json(self):
            with self.assertRaises(ValueError):
                decode_json('{"return":{},"return":1}')

        def test_qmp_fragments_and_events(self):
            connection = FakeSocket()
            qmp = Qmp(connection, time.monotonic() + 2)
            qmp.key("up", True)
            qmp.key("up", False)
            self.assertEqual(len(connection.requests), 3)
            self.assertEqual(connection.requests[1]["arguments"]["events"][0]["data"]["down"], True)
            self.assertEqual(connection.requests[2]["arguments"]["events"][0]["data"]["down"], False)

        def test_qmp_rejects_bad_response(self):
            connection = FakeSocket()
            qmp = Qmp(connection, time.monotonic() + 2)
            connection.buffer = b'{"return":{},"id":999}\n'
            with self.assertRaises(SmokeError):
                qmp.execute("query-status")

        def test_serial_fresh_state(self):
            serial = SerialLog(io.BytesIO(b'CLEANFRAME_INIT_READY\nCFUI READY {}\nCFUI STATE {"focus":0}\n'), time.monotonic())
            serial.reader.join(1)
            self.assertEqual(serial.state(lambda state: state.get("focus") == 0,
                time.monotonic() + 1, "initial state"), {"focus": 0})
            with self.assertRaises(SmokeError):
                serial.state(lambda state: True, time.monotonic() + 0.1, "fresh state", since=serial.cursor())

        def test_qmp_disconnect(self):
            connection = FakeSocket()
            connection.buffer = b""
            with self.assertRaises(SmokeError):
                Qmp(connection, time.monotonic() + 1)

        def test_qmp_error(self):
            connection = FakeSocket()
            qmp = Qmp(connection, time.monotonic() + 2)
            connection.buffer = b'{"error":{"class":"GenericError"},"id":2}\n'
            with self.assertRaises(SmokeError):
                qmp.execute("screendump")

        def test_all_ui_event_kinds(self):
            for kind in ("READY", "STATE", "FRAME", "ACTION", "ERROR"):
                self.assertEqual(parse_ui_line("CFUI " + kind + " {}")["kind"], kind)

        def test_ppm_pixels(self):
            pixels = bytes((0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255)) * 1024
            result = check_ppm(MemoryPath(b"P6\n# test\n64 64\n255\n" + pixels))
            self.assertEqual(result["width"], 64)
            self.assertEqual(result["sampled_distinct_colors"], 4)

        def test_ppm_rejects_empty_display(self):
            with self.assertRaises(SmokeError):
                check_ppm(MemoryPath(b"P6\n64 64\n255\n" + bytes(64 * 64 * 3)))

        def test_ppm_rejects_unrelated_display(self):
            pixels = bytes((0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255)) * 1024
            with self.assertRaises(SmokeError):
                check_ppm(MemoryPath(b"P6\n64 64\n255\n" + pixels), require_cleanframe=True)

        def test_ppm_cleanframe_palette(self):
            pixels = bytes((0x10, 0x15, 0x1c, 0xf3, 0xf6, 0xfa, 0x7a, 0xb5, 0xff, 0, 0, 0)) * 1024
            self.assertEqual(check_ppm(MemoryPath(b"P6\n64 64\n255\n" + pixels),
                require_cleanframe=True)["sampled_distinct_colors"], 4)

        def test_ppm_rejects_truncation(self):
            with self.assertRaises(SmokeError):
                check_ppm(MemoryPath(b"P6\n64 64\n255\n" + bytes(24)))

        def test_ppm_rejects_oversized_geometry(self):
            with self.assertRaises(SmokeError):
                check_ppm(MemoryPath(b"P6\n999999 999999\n255\n"))

        def test_png_encoder(self):
            pixels = bytes((0x10, 0x15, 0x1c, 0xf3, 0xf6, 0xfa))
            image = png_bytes(2, 1, pixels)
            self.assertTrue(image.startswith(b"\x89PNG\r\n\x1a\n"))
            offset, compressed, kinds = 8, b"", []
            while offset < len(image):
                size = struct.unpack(">I", image[offset:offset + 4])[0]
                kind = image[offset + 4:offset + 8]
                payload = image[offset + 8:offset + 8 + size]
                checksum = struct.unpack(">I", image[offset + 8 + size:offset + 12 + size])[0]
                self.assertEqual(checksum, zlib.crc32(kind + payload) & 0xffffffff)
                kinds.append(kind)
                if kind == b"IDAT":
                    compressed += payload
                offset += 12 + size
            self.assertEqual(kinds, [b"IHDR", b"IDAT", b"IEND"])
            self.assertEqual(zlib.decompress(compressed), b"\x00" + pixels)

        def test_capture_retries_uniform_then_fresh_frame(self):
            class Display:
                calls = 0
                def execute(self, command, arguments):
                    self.calls += 1
            display = Display()
            responses = [SmokeError("uniform frame"), {"sha256": "previous"}, {"sha256": "new"}]
            with patch(__name__ + ".check_ppm", side_effect=responses):
                result = capture_framebuffer(display, MemoryPath(b""), None, (64, 64),
                    time.monotonic() + 2, previous_sha="previous")
            self.assertEqual(display.calls, 3)
            self.assertEqual(result["capture_attempts"], 3)
            self.assertEqual(result["sha256"], "new")

        def test_capture_timeout_fails_closed(self):
            display = type("Display", (), {"execute": lambda self, command, arguments: None})()
            with patch(__name__ + ".check_ppm", side_effect=SmokeError("uniform frame")):
                with self.assertRaises(SmokeError):
                    capture_framebuffer(display, MemoryPath(b""), None, (64, 64),
                        time.monotonic() + 0.01)

        def test_capture_waits_for_stable_reference_after_partial_update(self):
            display = type("Display", (), {"execute": lambda self, command, arguments: None})()
            responses = [{"sha256": value} for value in ("mixed", "home", "mixed", "home", "home")]
            with patch(__name__ + ".check_ppm", side_effect=responses), patch("time.sleep"):
                result = capture_framebuffer(display, MemoryPath(b""), None, (64, 64),
                    time.monotonic() + 2, expected_sha="home", stable_samples=2)
            self.assertEqual(result["capture_attempts"], 5)
            self.assertEqual(result["sha256"], "home")

    suite = unittest.defaultTestLoader.loadTestsFromTestCase(Tests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
