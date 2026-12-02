#!/usr/bin/env python3
"""Verify real V4L2 source-change recovery in an isolated vivid QEMU guest."""
import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("cleanframe_source_events", HERE / "check-vivid.py")
VIVID = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(VIVID)
SMOKE, Error = VIVID.SMOKE, VIVID.Error
DISPLAY = (1280, 720)
HALF_SCALE_DISPLAY = (1920, 1080)
UHD_INPUT = (3840, 2160)
RESIZED = (800, 600)
LINUX_ENOLINK = 67
V4L2_COLORSPACE_SRGB = 8
V4L2_COLORSPACE_BT2020 = 10


def screenshot(qmp, evidence, name, deadline, page, source=None, *, geometry=DISPLAY):
    ppm, png = evidence / (name + ".ppm"), evidence / (name + ".png")
    last_error = "no screenshot"
    while time.monotonic() < deadline:
        qmp.execute("screendump", {"filename": str(ppm)})
        try:
            width, height, pixels = VIVID.ppm_pixels(ppm)
            if (width, height) != geometry:
                raise Error("Unexpected QEMU framebuffer dimensions")
            if page == "home":
                proof = VIVID.direct_pixels(ppm, None, False, page, geometry=geometry)
            elif page == "no-signal":
                nonblack = sum(any(pixels[i:i+3]) for i in range(0, len(pixels), 12))
                fraction = nonblack / (width * height / 4)
                if not 0 < fraction < 0.06:
                    raise Error("Expected no-signal UI in place of the previous picture")
                proof = {"nonblack_fraction": round(fraction, 4)}
            else:
                proof = VIVID.video_pixels(ppm, *source)
                if source == RESIZED:
                    side = [((y * width + x) * 3) for y in (100, 360, 600) for x in (32, width - 32)]
                    if any(pixels[i:i+3] != bytes(3) for i in side):
                        raise Error("Expected black side margins around the new 4:3 video")
                    proof["black_side_margins"] = True
            png.write_bytes(SMOKE.png_bytes(width, height, pixels))
            return dict(proof, width=width, height=height, png=png.name, rgb=VIVID.pixel_identity(ppm))
        except (Error, FileNotFoundError) as error:
            last_error = str(error)
        time.sleep(0.06)
    raise Error(name + ": " + last_error)


def exercise(qmp, serial, process, evidence, deadline, report, direct, half_scale, color_recovery):
    display = HALF_SCALE_DISPLAY if half_scale else DISPLAY
    initial_input = UHD_INPUT if half_scale else DISPLAY

    def limit(seconds=8):
        return min(deadline, time.monotonic() + seconds)

    def visible(name, page, source=None):
        return screenshot(qmp, evidence, name, limit(5), page, source, geometry=display)

    def cursor():
        with serial.condition:
            return len(serial.lines), len(serial.states)

    def write(command):
        before, _ = cursor()
        process.stdin.write((command + "\n").encode("ascii"))
        process.stdin.flush()
        return before

    def event(prefix, since=0, predicate=lambda item: True):
        def find(log):
            for index, line in enumerate(log.lines[since:], since):
                if line.startswith("CFVS ERROR "):
                    raise Error(line)
                if line.startswith(prefix):
                    value = SMOKE.decode_json(line[len(prefix):])
                    if isinstance(value, dict) and predicate(value):
                        return {"line": index, "data": value}
            return None
        return serial.wait(find, limit(), prefix)

    def state(page, since=0, frame=None, action=None):
        return serial.state(lambda item: item.get("page") == page and item.get("simulated_av") is False
                            and item.get("source") == 1 and
                            (action is None or item.get("action") == action) and
                            (frame is None or item.get("capture_frame_current") is frame),
                            limit(), "real slot 1 " + page, since)

    def timing(phase, since, size=None):
        proof = event("CFVS TIMING ", since, lambda item: item.get("phase") == phase)
        data = proof["data"]
        if size is None:
            if data.get("errno") != LINUX_ENOLINK:
                raise Error("Synthetic HDMI signal loss did not yield ENOLINK")
        elif (data.get("errno"), data.get("width"), data.get("height"), data.get("interlaced")) != (0, *size, 0):
            raise Error("Unexpected synthetic HDMI timing")
        return proof

    def colorimetry(phase, since):
        proof = event("CFVS COLORIMETRY ", since, lambda item: item.get("phase") == phase)
        data = proof["data"]
        colorspace = V4L2_COLORSPACE_BT2020 if phase == "bt2020" else V4L2_COLORSPACE_SRGB
        if (data.get("width"), data.get("height"), data.get("field"), data.get("colorspace")) != (*DISPLAY, 1, colorspace):
            raise Error("Independent G_FMT did not confirm the requested colorspace at the original resolution")
        return proof

    def capture(kind, since, size=None):
        def found(log):
            return next((item for item in VIVID.capture_events(log.lines, since)
                        if VIVID.valid_capture(item, kind, 1)
                        and (size is None or (item["data"].get("width"), item["data"].get("height")) == size)), None)
        return serial.wait(found, limit(), kind + (" %dx%d" % size if size else ""))

    def changed_and_closed(since):
        changed = event("CFUI CAPTURE_SOURCE_CHANGE ", since, lambda item:
                        item.get("slot") == 1 and type(item.get("at_ms")) is int and item["at_ms"] >= 0)
        closed = capture("CAPTURE_CLOSE", changed["line"] + 1)
        if closed["data"].get("owned_fd_released") is not True:
            raise Error("Source-change restart did not release its old fd")
        return changed, closed

    def picture(name, since, size, direct_live=False):
        opened = capture("CAPTURE_OPEN", since, size)
        if opened["data"].get("source_change_events") is not True:
            raise Error("New V4L2 fd did not subscribe to source change")
        if half_scale and opened["data"].get("software_half_scale") is not (size == UHD_INPUT):
            raise Error("Expected 2:1 software scaling only for the exact UHD input")
        frame = capture("CAPTURE_FRAME", opened["line"] + 1, size)
        direct_frame = None
        if direct_live:
            direct_frame = event("CFUI DIRECT_FRAME ", opened["line"] + 1,
                                 lambda item: item.get("slot") == 1 and item.get("displayed") is True)
        actual = event("CFVS FORMAT ", write("format"))
        if (actual["data"].get("width"), actual["data"].get("height"), actual["data"].get("field")) != (*size, 1):
            raise Error("Independent G_FMT readback disagrees with reported progressive capture layout")
        pixels = visible(name, "video", size)
        report["pictures"][name] = dict(open=opened, frame=frame, g_fmt=actual, pixels=pixels)
        if direct_frame:
            report["pictures"][name]["direct_frame"] = direct_frame

    def rejected(since):
        code = "capture_hdr_or_colorimetry_not_supported" if color_recovery else "capture_signal_unavailable"
        error = VIVID.LINUX_ENOTSUP if color_recovery else LINUX_ENOLINK
        return event("CFUI CAPTURE_ERROR ", since, lambda item:
                     item.get("slot") == 1 and item.get("code") == code and item.get("errno") == error)

    def retry_after(rejection):
        retry = event("CFUI CAPTURE_RETRY ", rejection["line"] + 1, lambda item: item.get("slot") == 1)
        delay = retry["data"].get("delay_ms")
        if type(delay) is not int or not 1 <= delay <= 5000:
            raise Error("Missing bounded retry while capture was unavailable")
        return retry

    def interrupt(name):
        _, state_since = cursor()
        command = "bt2020" if color_recovery else "loss"
        since = write(command)
        signal = timing(command, since, DISPLAY if color_recovery else None)
        changed, closed = changed_and_closed(since)
        interrupted = state("video", state_since, False, "capture_source_change")
        unavailable = rejected(closed["line"] + 1)
        retry = retry_after(unavailable)
        pixels = visible(name, "no-signal")
        proof = dict(signal=signal, change=changed, close=closed, state=interrupted,
                     capture_error=unavailable, retry=retry, pixels=pixels)
        if color_recovery:
            proof["g_fmt"] = colorimetry(command, since)
        report["losses"][name] = proof
        return proof

    def restore_signal():
        command = "sdr" if color_recovery else "restore"
        since = write(command)
        proof = timing(command, since, DISPLAY if color_recovery else RESIZED)
        if color_recovery:
            proof["g_fmt"] = colorimetry(command, since)
        return since, proof

    if direct:
        serial.wait(lambda log: "CFVS ORIGINAL_DISPLAY" in log.lines and VIVID.DIRECT_VIVID_READY in log.lines,
                    limit(), "guarded direct fixture and initial display")
        previous = evidence / "display-before-drm.ppm"
        qmp.execute("screendump", {"filename": str(previous)})
        report["original_display"] = VIVID.pixel_identity(previous)
        write("start")
    report["initial_signal"] = timing("initial", 0, initial_input)
    if color_recovery:
        report["initial_signal"]["g_fmt"] = colorimetry("initial", 0)
    backend = "drm" if direct else "fb"
    ready = serial.wait(lambda log: VIVID.display_ready(log.lines, backend), limit(), "normal viewer READY")
    if (ready.get("simulated_av") is not False or (ready.get("width"), ready.get("height")) != display
            or ready.get("capture1_configured") is not True):
        raise Error("Expected the real framebuffer and V4L2 viewer")
    state("home")
    report["home_initial"] = visible("home-initial", "home")
    begin, state_since = cursor()
    qmp.tap("ret")
    state("video", state_since)
    picture("source1-initial", begin, initial_input, direct_live=direct)

    if not color_recovery:
        _, state_since = cursor()
        since = write("resize")
        resized = timing("resize", since, RESIZED)
        change, close = changed_and_closed(since)
        selected = state("video", state_since, False, "capture_source_change")
        report["resize"] = dict(signal=resized, change=change, close=close, state=selected)
        reopen_start = close["line"] + 1
        if direct:
            released = event("CFUI DIRECT_CLOSE ", change["line"] + 1, lambda item:
                             item.get("slot") == 1 and item.get("restored_ui") is True and item.get("owned_fd_released") is True)
            if released["line"] >= close["line"]:
                raise Error("Capture was released before the direct scanout returned to UI")
            fallback = event("CFUI DIRECT_FALLBACK ", reopen_start, lambda item:
                             item.get("slot") == 1 and item.get("errno") == VIVID.LINUX_ENOTSUP)
            report["resize"].update(direct_close=released, direct_fallback=fallback)
            reopen_start = fallback["line"] + 1
        picture("source1-resized", reopen_start, RESIZED)

    unavailable = "source1-bt2020" if color_recovery else "source1-signal-lost"
    first = interrupt(unavailable)
    if color_recovery:
        repeated = rejected(first["retry"]["line"] + 1)
        first.update(repeated_error=repeated, repeated_retry=retry_after(repeated))
    since, report["restored_signal"] = restore_signal()
    if any(item["kind"] in {"CAPTURE_OPEN", "CAPTURE_FRAME"} for item in
           VIVID.capture_events(serial.lines[:since], first["close"]["line"] + 1)):
        raise Error("Viewer consumed video while capture was unavailable")
    picture("source1-restored", since, DISPLAY if color_recovery else RESIZED)

    pending = interrupt(unavailable + "-again")
    _, state_since = cursor()
    qmp.tap("home")
    state("home", state_since)
    cancelled, _ = cursor()
    if color_recovery and any(item["kind"] in {"CAPTURE_OPEN", "CAPTURE_FRAME"} for item in
            VIVID.capture_events(serial.lines[:cancelled], pending["close"]["line"] + 1)):
        raise Error("Viewer consumed video during the second BT.2020 rejection")
    _, report["restored_after_home"] = restore_signal()
    report["home_after_cancel"] = visible("home-after-cancel", "home")
    quiet = 5.7 if color_recovery else pending["retry"]["data"]["delay_ms"] / 1000 + 0.7
    if deadline - time.monotonic() < quiet:
        raise Error("Insufficient time to check the cancelled retry")
    with serial.condition:
        until = time.monotonic() + quiet
        while time.monotonic() < until:
            serial.condition.wait(max(0, until - time.monotonic()))
        if VIVID.capture_events(serial.lines, cancelled):
            raise Error("Capture restarted after leaving HDMI for Home")
        if any(line.startswith("CFUI CAPTURE_RETRY ") for line in serial.lines[cancelled:]):
            raise Error("Recovery stayed armed after Home")
    report["home_retry_observation_ms"] = round(quiet * 1000)
    exit_line = write("quit")
    if direct:
        if any(line.startswith("CFUI DIRECT_FRAME ") for line in serial.lines[reopen_start:]):
            raise Error("The new smaller source unexpectedly resumed direct scanout")
        restored = event("CFUI DISPLAY_RESTORED ", exit_line,
                         lambda item: item.get("backend") == "drm" and item.get("ok") is True)
        serial.wait(lambda log: "CFVS EXIT normal=1" in log.lines, limit(), "normal viewer exit")
        path = evidence / "display-after-drm.ppm"
        until = limit(5)
        while time.monotonic() < until:
            qmp.execute("screendump", {"filename": str(path)})
            if VIVID.pixel_identity(path) == report["original_display"]:
                break
            time.sleep(0.06)
        else:
            raise Error("Original display pixels were not restored after direct-to-software transition")
        report["drm_exit_restore"] = dict(event=restored, exact_original_pixels=True)
        write("finish")
    serial.wait(lambda log: "CFVS EXIT normal=1" in log.lines and "CFPROBE EXIT status=0" in log.lines,
                limit(), "normal viewer exit and guest probe cleanup")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image-dir", required=True, type=Path)
    parser.add_argument("--evidence-dir", required=True, type=Path)
    parser.add_argument("--qemu", required=True)
    parser.add_argument("--zig", required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--direct", action="store_true", help="Start direct DMA-BUF, require fallback after resize")
    mode.add_argument("--half-scale", action="store_true", help="Start 3840x2160 software capture on a 1920x1080 display")
    mode.add_argument("--color-recovery", action="store_true", help="Require BT.2020 rejection and recovery to SDR")
    parser.add_argument("--built-in-av", action="store_true", help="Use the stripped ARMv7 QA image")
    args = parser.parse_args(argv)
    qemu, zig = shutil.which(args.qemu), shutil.which(args.zig)
    if not qemu or not zig:
        parser.error("Supply existing QEMU and Zig executables")
    evidence = args.evidence_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    if any(evidence.iterdir()):
        parser.error("Use a fresh evidence directory")
    image = args.image_dir.resolve()
    report = {"passed": False, "tv_contact": False, "direct_requested": args.direct, "half_scale_requested": args.half_scale,
              "color_recovery_requested": args.color_recovery, "built_in_av": args.built_in_av,
              "pictures": {}, "losses": {}, "error": None}
    serial = process = None
    try:
        with tempfile.TemporaryDirectory(prefix="cleanframe-source-events-") as directory:
            tmp = Path(directory)
            fixture = tmp / "check-source-events"
            subprocess.run([zig, "cc", "-target", "arm-linux-musleabihf", "-mcpu=cortex_a15", "-static",
                            "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(HERE / "check-source-events.c"), "-o", str(fixture)], check=True, timeout=60)
            guest = tmp / "guest"
            probe = [sys.executable, "-B", str(HERE / "prepare-a72-probe.py"), "--base-image", str(image),
                     "--program", str(fixture), "--seconds", "36", "--out", str(guest)]
            if args.direct:
                probe.append("--arg=--direct")
            elif args.half_scale:
                probe.append("--arg=--half-scale")
            elif args.color_recovery:
                probe.append("--arg=--color-recovery")
            if args.built_in_av:
                probe.append("--built-in-av")
            subprocess.run(probe,
                           check=True, timeout=40, stdout=subprocess.PIPE)
            report["guest"] = json.loads((guest / "probe-info.json").read_bytes())
            report["viewer_sha256"] = json.loads((image / "build-info.json").read_bytes())["viewer_sha256"]
            with socket.socket() as reserve:
                reserve.bind(("127.0.0.1", 0))
                port = reserve.getsockname()[1]
            kernel_name, machine = SMOKE.machine_profile("a15" if args.built_in_av else "a72")
            name = "cleanframe-source-events-" + uuid.uuid4().hex
            kernel_args = ("console=ttyAMA0 rdinit=/init loglevel=3 panic=-1 "
                           "cleanframe.source-events-qa=1 vt.global_cursor_default=0")
            if args.direct:
                kernel_args += " cleanframe.qa=1 cleanframe.direct=1"
            if args.built_in_av:
                kernel_args += " " + VIVID.BUILT_IN_AV_ARGS
            width, height = HALF_SCALE_DISPLAY if args.half_scale else DISPLAY
            command = [qemu, "-name", name, *machine, "-global", "virtio-mmio.force-legacy=false",
                       "-kernel", str(guest / kernel_name), "-initrd", str(guest / "initramfs.cpio.gz"),
                       "-nic", "none", "-display", "none", "-device", "virtio-keyboard-device",
                       "-device", f"virtio-gpu-device,xres={width},yres={height}", "-monitor", "none", "-serial", "stdio",
                       "-no-reboot", "-append", kernel_args,
                       "-qmp", "tcp:127.0.0.1:%d,server=on,wait=off" % port]
            (evidence / "command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
            start = time.monotonic()
            deadline = start + 43
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            try:
                serial = SMOKE.SerialLog(process.stdout, start)
                with SMOKE.connect_qmp(port, process, min(deadline, start+10)) as connection:
                    qmp = SMOKE.Qmp(connection, deadline)
                    if qmp.execute("query-name").get("name") != name:
                        raise Error("QMP endpoint belongs to another process")
                    exercise(qmp, serial, process, evidence, deadline, report, args.direct, args.half_scale, args.color_recovery)
                process.wait(timeout=max(0.1, deadline-time.monotonic()))
                if process.returncode:
                    raise Error("Guest shutdown exited unsuccessfully")
                report["passed"] = True
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(3)
                if serial:
                    serial.reader.join(1)
                process.stdout.close()
                process.stdin.close()
    except Exception as error:
        report["error"] = type(error).__name__ + ": " + str(error)
    finally:
        if serial:
            (evidence / "serial.log").write_text("\n".join(serial.lines) + "\n", encoding="utf-8")
        if process:
            report["owned_qemu_stopped"] = process.poll() is not None
        (evidence / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"passed": report["passed"], "error": report["error"], "evidence_dir": str(evidence)}))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
