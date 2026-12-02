#!/usr/bin/env python3
"""Verify CleanFrame's Linux evdev hotplug and remote key routing in QEMU."""
import argparse
import gzip
import importlib.util
import json
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import pack_debian as pack

SPEC = importlib.util.spec_from_file_location("cleanframe_vivid_hotplug", HERE / "check-vivid.py")
VIVID = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(VIVID)
SMOKE, Error = VIVID.SMOKE, VIVID.Error

GUEST_INIT = b"""#!/bin/sh
set -eu
/bin/busybox mkdir -p /run
/bin/busybox mkfifo /run/hotplug.commands /run/viewer.commands
exec 3<>/run/viewer.commands 4<>/run/hotplug.commands
/bin/busybox insmod /qa-uinput.ko
/usr/bin/check-evdev-hotplug <&4 3>&- 4>&- &
/bin/sh /init.cleanframe <&3 3>&- 4>&- &
while IFS=' ' read -r route command; do
    case "$route:$command" in
        remote:attach|remote:detach|remote:enter|remote:f5|remote:hold-f10|remote:quiet)
            printf '%s\\n' "$command" >&4 ;;
        viewer:settings|viewer:quit)
            printf '%s\\n' "$command" >&3 ;;
        *) echo 'CFINQ ERROR'; exit 1 ;;
    esac
done
"""

ATTACHED = re.compile(r"CFINQ ATTACHED sysname=(input[0-9]+) bus=0005 vendor=04e8 product=2075")


def build_guest(image, cache, zig, tmp):
    build = json.loads((image / "build-info.json").read_bytes())
    base = image / "initramfs.cpio.gz"
    pin = json.loads((HERE / "a72-compat-package.json").read_bytes())
    if build.get("kernel_release") != pin["kernel_release"] or SMOKE.sha256(base) != build["qa_initramfs_sha256"]:
        raise Error("Input must be an intact A72 QA image for the pinned package")
    if SMOKE.sha256(image / "Image") != build["kernel_sha256"]:
        raise Error("A72 kernel differs from its manifest")
    package = pack.package_path(pin, cache)
    module = next((data for name, data in pack.files_in_deb(package)
                   if name == "lib/modules/" + pin["kernel_release"] + "/kernel/drivers/input/misc/uinput.ko"), None)
    if (not module or module[:6] != b"\x7fELF\x02\x01"
            or b"vermagic=" + pin["kernel_release"].encode() + b" " not in module):
        raise Error("Pinned AArch64 uinput module missing")
    fixture = tmp / "check-evdev-hotplug"
    subprocess.run([zig, "cc", "-target", "arm-linux-musleabihf", "-mcpu=cortex_a15", "-static",
                    "-O2", "-Wall", "-Wextra", "-Werror", str(HERE / "check-evdev-hotplug.c"),
                    "-o", str(fixture)], check=True)
    binary = fixture.read_bytes()
    pack.require_static_arm(binary, fixture.name)
    ram = pack.RamArchive()
    ram.entries.clear()
    with gzip.open(base, "rb") as stream:
        contents = stream.read(64 * 1024 * 1024 + 1)
    if len(contents) > 64 * 1024 * 1024:
        raise Error("Expanded A72 QA image exceeds test bound")
    offset = 0
    while contents[offset:offset+6] == b"070701":
        fields = [int(contents[offset+6+i*8:offset+14+i*8], 16) for i in range(13)]
        mode, uid, gid, length, namesize = (fields[i] for i in (1, 2, 3, 6, 11))
        end = offset + 110 + namesize
        name = contents[offset+110:end-1].decode()
        if not namesize or contents[end-1:end] != b"\0" or uid or gid:
            raise Error("Invalid generated newc QA member")
        if name == "TRAILER!!!":
            break
        start = (end + 3) & ~3
        offset = (start + length + 3) & ~3
        path = "init.cleanframe" if name == "init" else name
        if (path != "." and pack.safe_name(path) != path) or path in ram.entries or start + length > len(contents):
            raise Error("Invalid generated QA image roster")
        ram.entries[path] = (mode, contents[start:start+length], fields[9], fields[10])
    else:
        raise Error("A72 QA image is missing its newc trailer")
    if ("init.cleanframe" not in ram.entries
            or pack.sha256(ram.entries["usr/bin/cleanframe-ui-v4l2"][1]) != build["viewer_sha256"]):
        raise Error("Original init or matching production viewer missing")
    # vivid's HDMI fixtures register two additional CEC evdev inputs.
    # Retain actual capture but use virtual webcams in this temporary init.
    mode, init, major, minor = ram.entries["init.cleanframe"]
    if init.count(b"input_types=3,3") != 1:
        raise Error("Expected standard QA vivid fixture setup")
    ram.entries["init.cleanframe"] = (mode, init.replace(b"input_types=3,3", b"input_types=0,0"), major, minor)
    ram.add("init", GUEST_INIT, 0o755)
    ram.add("qa-uinput.ko", module)
    ram.add("usr/bin/check-evdev-hotplug", binary, 0o755)
    overlay = tmp / "hotplug-initramfs.cpio.gz"
    overlay.write_bytes(gzip.compress(ram.encode(pack.DEFAULT_EPOCH), mtime=0))
    return overlay, build


def exercise(qmp, process, serial, deadline, evidence, report):
    def limit(seconds=8):
        return min(deadline, time.monotonic() + seconds)

    def command(route, action):
        before = serial.cursor()
        with serial.condition:
            line = len(serial.lines)
        process.stdin.write(("%s %s\n" % (route, action)).encode("ascii"))
        process.stdin.flush()
        return before, line

    def line_after(prefix, since=0):
        def find(log):
            for index, line in enumerate(log.lines[since:], since):
                if line == "CFINQ ERROR":
                    raise Error("Synthetic evdev fixture reported failure")
                if line.startswith(prefix):
                    return index, line
            return None
        return serial.wait(find, limit(), prefix)

    def live_state(page, before):
        return serial.state(lambda state: state.get("page") == page and state.get("simulated_av") is False
                            and state.get("video_backend") == "v4l2", limit(), page, before)

    def capture(kind, since):
        return serial.wait(lambda log: next((event for event in VIVID.capture_events(log.lines, since)
                           if VIVID.valid_capture(event, kind, 1)), None), limit(), kind)

    def visible(name, page=None, source=None):
        details = VIVID.capture_display(qmp, evidence, name, limit(5), require_video=source is not None,
                                       source_geometry=source or (16, 9), visible_page=page,
                                       screen_geometry=geometry, settings_tab="Bild" if page == "settings" else None)
        report["screenshots"][name] = details

    def attach():
        _, line = command("remote", "attach")
        match = ATTACHED.fullmatch(line_after("CFINQ ATTACHED ", line)[1])
        if not match:
            raise Error("Expected the synthetic Samsung Bluetooth input identity")
        line_after('CFUI INPUTS {"active":1}', line)
        return match[1]

    def volume_lines(lines, first, last=None):
        result = []
        for index, line in enumerate(lines[first:last], first):
            prefix = "CFUI CONTROL "
            if line.startswith(prefix):
                data = SMOKE.decode_json(line[len(prefix):])
                if data.get("kind") == "volume_action":
                    result.append({"line": index, **data})
        return result

    serial.wait(lambda log: VIVID.init_ready(log.lines), limit(14), "original CleanFrame init")
    ready = serial.wait(lambda log: VIVID.display_ready(log.lines, "fb"), limit(), "evdev-less viewer READY")
    if ready.get("inputs") != 0 or ready.get("simulated_av") is not False:
        raise Error("Live viewer must start with zero input devices")
    geometry = (ready["width"], ready["height"])
    report["initial_ready"] = ready
    live_state("home", 0)
    visible("initial-home", "home")
    first = attach()

    before, line = command("remote", "enter")
    opened = capture("CAPTURE_OPEN", line)
    capture("CAPTURE_FRAME", opened["line"])
    video = live_state("video", before)
    if video.get("source") != 1:
        raise Error("The new remote did not open the first source")
    visible("source1", source=(opened["data"]["width"], opened["data"]["height"]))
    before, line = command("remote", "f5")
    line_after("CFINQ KEY code=63 tap=1", line)
    closed = capture("CAPTURE_CLOSE", line)
    if closed["data"].get("owned_fd_released") is not True:
        raise Error("Home failed to release the active capture fd")
    live_state("home", before)
    visible("home-after-f5", "home")

    _, line = command("remote", "hold-f10")
    line_after("CFINQ KEY code=68 tap=0", line)
    repeats = serial.wait(lambda log: (values if len(values := volume_lines(log.lines, line)) >= 2 else None),
                          limit(3), "F10 mapped to volume up and repeated while held")
    if any(item.get("action") != 1 or item.get("accepted") is not False or item.get("level_known") is not False
           for item in repeats):
        raise Error("F10 must attempt volume up without claiming a CEC receiver")
    report["held_volume_events"] = repeats
    _, line = command("remote", "detach")
    line_after("CFINQ DETACHED", line)
    removed, _ = line_after('CFUI INPUTS {"active":0}', line)
    _, line = command("remote", "quiet")
    quiet_end, _ = line_after("CFINQ QUIET_END", line)
    if volume_lines(serial.lines, removed, quiet_end):
        raise Error("Held volume continued repeating after removal")
    report["quiet_window_ms"] = 650

    second = attach()
    if second == first:
        raise Error("Reconnect must create a new evdev generation")
    report["synthetic_devices"] = [first, second]
    before, _ = command("viewer", "settings")
    live_state("settings", before)
    visible("settings-after-reconnect", "settings")
    before, line = command("remote", "f5")
    line_after("CFINQ KEY code=63 tap=1", line)
    live_state("home", before)
    visible("home-after-reconnect", "home")
    if volume_lines(serial.lines, removed):
        raise Error("A stale held key repeated after reconnect")
    _, line = command("remote", "detach")
    line_after('CFUI INPUTS {"active":0}', line)
    _, line = command("viewer", "quit")
    line_after("CLEANFRAME_UI_EXIT status=0", line)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image-dir", required=True, type=Path)
    parser.add_argument("--evidence-dir", required=True, type=Path)
    parser.add_argument("--cache", required=True, type=Path)
    parser.add_argument("--qemu", required=True)
    parser.add_argument("--zig", required=True)
    parser.add_argument("--timeout", type=int, default=45)
    args = parser.parse_args(argv)
    qemu, zig = shutil.which(args.qemu), shutil.which(args.zig)
    if not qemu or not zig or not 20 <= args.timeout <= 180:
        parser.error("Supply existing QEMU and Zig executables and a timeout of 20..180 seconds")
    evidence = args.evidence_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    if any(evidence.iterdir()):
        parser.error("Use a fresh evidence directory")
    image = args.image_dir.resolve()
    report = {"passed": False, "tv_contact": False, "input_backend": "synthetic guest uinput",
              "video_source": "vivid webcam mode excludes the virtual HDMI CEC input devices",
              "screenshots": {}, "error": None}
    process = serial = None
    try:
        with tempfile.TemporaryDirectory(prefix="cleanframe-hotplug-") as directory:
            guest, build = build_guest(image, args.cache, zig, Path(directory))
            report["viewer_sha256"] = build["viewer_sha256"]
            report["kernel_sha256"] = build["kernel_sha256"]
            report["base_initramfs_sha256"] = build["qa_initramfs_sha256"]
            with socket.socket() as reserve:
                reserve.bind(("127.0.0.1", 0))
                port = reserve.getsockname()[1]
            name, (_, machine) = "cleanframe-hotplug-" + uuid.uuid4().hex, SMOKE.machine_profile("a72")
            command = [qemu, "-name", name, *machine, "-global", "virtio-mmio.force-legacy=false",
                       "-kernel", str(image / "Image"), "-initrd", str(guest), "-nic", "none", "-display", "none",
                       "-device", "virtio-gpu-device,xres=1280,yres=720", "-monitor", "none", "-serial", "stdio", "-no-reboot",
                       "-append", "console=ttyAMA0 rdinit=/init loglevel=3 panic=-1 cleanframe.hotplug-qa=1",
                       "-qmp", "tcp:127.0.0.1:%d,server=on,wait=off" % port]
            (evidence / "command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
            start = time.monotonic()
            deadline = start + args.timeout
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            try:
                serial = SMOKE.SerialLog(process.stdout, start)
                with SMOKE.connect_qmp(port, process, min(deadline, start+10)) as connection:
                    qmp = SMOKE.Qmp(connection, deadline)
                    if qmp.execute("query-name").get("name") != name:
                        raise Error("QMP endpoint belongs to another process")
                    exercise(qmp, process, serial, deadline, evidence, report)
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
