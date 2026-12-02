#!/usr/bin/env python3
"""Verify the production guard and read-only DRM queries in isolated ARMv7 QEMU."""

import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
VIVID = runpy.run_path(str(HERE.parent / "linux-av/check-vivid.py"))
SMOKE = VIVID["SMOKE"]
STAGES = ("before", "production", "after")
LINUX_ENODEV = 19
GUEST_RUNNER = r"""
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

int product_probe(void);
int qa_probe(void);

static void framebuffer(const char *stage)
{
    struct fb_var_screeninfo mode = {0};
    int fd = open("/dev/fb0", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0 && ioctl(fd, FBIOGET_VSCREENINFO, &mode) == 0) {
        printf("CFDRM FB %s %u %u %u %u %u\n", stage, mode.xres, mode.yres,
               mode.bits_per_pixel, mode.xoffset, mode.yoffset);
    } else {
        printf("CFDRM FB %s unavailable\n", stage);
    }
    if (fd >= 0) close(fd);
}

static int check(const char *stage, int (*probe)(void))
{
    printf("CFDRM BEGIN %s\n", stage);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        int status = probe();
        fflush(stdout);
        _exit(status);
    }
    int child_status = 0;
    pid_t waited = -1;
    if (pid > 0) {
        do { waited = waitpid(pid, &child_status, 0); } while (waited < 0 && errno == EINTR);
    }
    int status = waited > 0 && WIFEXITED(child_status) ? WEXITSTATUS(child_status) : 125;
    printf("CFDRM END %s %d\n", stage, status);
    return status;
}

int main(void)
{
    framebuffer("before");
    int before = check("before", qa_probe);
    int production = check("production", product_probe);
    int after = check("after", qa_probe);
    framebuffer("after");
    return before != 0 || production != 1 || after != 0;
}
"""


def build_probe(zig, directory):
    flags = [str(zig), "cc", "-target", "arm-linux-musleabihf", "-mcpu=cortex_a15",
             "-std=c99", "-D_DEFAULT_SOURCE", "-Os", "-Wall", "-Wextra", "-Werror"]
    objects = []
    for profile in ("product", "qa"):
        obj = directory / (profile + ".o")
        macros = ["-Dmain=" + profile + "_probe"]
        if profile == "qa":
            macros.append("-DCLEANFRAME_DRM_STATUS_QEMU_QA=1")
        subprocess.run([*flags, *macros, "-c", str(HERE / "drm-status.c"),
                        "-o", str(obj)], check=True, timeout=60, stdout=sys.stderr)
        objects.append(str(obj))
    wrapper = directory / "check.c"
    wrapper.write_text(GUEST_RUNNER, encoding="utf-8")
    probe = directory / "check"
    subprocess.run([*flags, "-static", "-s", str(wrapper), *objects, "-o", str(probe)],
                   check=True, timeout=60, stdout=sys.stderr)
    return probe


def parse_guest(serial):
    rows = {name: [] for name in STAGES}
    statuses, framebuffers = {}, {}
    stage = None
    for line in serial.splitlines():
        if line.startswith("CFDRM BEGIN "):
            name = line.removeprefix("CFDRM BEGIN ")
            if stage is not None or len(statuses) >= len(STAGES) or name != STAGES[len(statuses)]:
                raise ValueError(f"Unexpected probe section: {name}")
            stage = name
        elif line.startswith("CFDRM END "):
            _, _, name, status = line.split()
            if stage is None or name != stage or not status.isdecimal():
                raise ValueError(f"Invalid probe result: {line}")
            statuses[name] = int(status)
            stage = None
        elif line.startswith("CFDRM FB "):
            _, _, name, *values = line.split()
            if name not in ("before", "after") or name in framebuffers:
                raise ValueError(f"Invalid framebuffer snapshot: {line}")
            if values == ["unavailable"]:
                framebuffers[name] = None
            elif len(values) == 5 and all(value.isdecimal() for value in values):
                framebuffers[name] = list(map(int, values))
            else:
                raise ValueError(f"Invalid framebuffer geometry: {line}")
        elif stage is not None and line.startswith("{"):
            record = SMOKE.decode_json(line)
            if not isinstance(record, dict):
                raise ValueError("Invalid probe JSON record")
            rows[stage].append(record)
    expected = {"before": 0, "production": 1, "after": 0}
    if statuses != expected or stage is not None or framebuffers.keys() != {"before", "after"}:
        raise ValueError(f"Incomplete or unexpected guest statuses: {statuses}")
    return rows, statuses, framebuffers


def validate_routes(records):
    groups = {}
    for row in records:
        kind = row.get("event")
        if kind not in {"resources", "crtc", "connector", "encoder", "plane_resources", "plane", "complete"}:
            raise ValueError(f"Unexpected DRM query record: {row}")
        groups.setdefault(kind, []).append(row)
    for kind in ("resources", "plane_resources", "complete"):
        if len(groups.get(kind, [])) != 1:
            raise ValueError(f"Expected exactly one {kind} record")
    if records[-1] != {"event": "complete", "schema": 1, "mode_writes": False,
                       "physical_picture_verified": False}:
        raise ValueError("Probe did not report query-only completion")
    resources = groups["resources"][0]
    for singular, plural in (("crtc", "crtcs"), ("connector", "connectors")):
        rows = groups.get(singular, [])
        if not rows or len(rows) != resources.get(plural) or len({row.get("id") for row in rows}) != len(rows):
            raise ValueError(f"Inconsistent {singular} inventory")
    active = [row for row in groups["crtc"] if row.get("mode_valid") is True
              and all(type(row.get(key)) is int and row[key] > 0 for key in ("id", "fb", "width", "height"))]
    if not active or not any(row.get("connection") == 1 for row in groups["connector"]):
        raise ValueError("Expected an active CRTC and connected connector")
    planes = groups["plane_resources"][0]
    if planes.get("universal_requested") is not False or planes.get("count") != len(groups.get("plane", [])):
        raise ValueError("Expected the default-visible plane inventory")
    return active


def run_guest(args, out, report):
    reference = VIVID["built_in_av_manifest"](args.image_dir)
    if reference.get("kernel_release") != "5.4.77":
        raise ValueError("Expected the upstream ARMv7 Linux 5.4.77 QA image")
    with tempfile.TemporaryDirectory(prefix="cleanframe-drm-status-") as work:
        probe = build_probe(args.zig, Path(work))
        prepare = subprocess.run(
            [sys.executable, "-B", str(HERE.parent / "linux-av/prepare-a72-probe.py"), "--built-in-av",
             "--base-image", str(args.image_dir), "--program", str(probe), "--out", str(out / "guest")],
            check=True, capture_output=True, timeout=60,
        )
        report["probe_sha256"] = SMOKE.decode_json(prepare.stdout.decode())["probe_sha256"]

    image = out / "guest"
    kernel_name, machine = SMOKE.machine_profile("a15")
    command = [str(args.qemu), *machine, "-kernel", str(image / kernel_name),
               "-initrd", str(image / "initramfs.cpio.gz"),
               "-append", "console=ttyAMA0 rdinit=/init loglevel=3 panic=-1 " + VIVID["BUILT_IN_AV_ARGS"],
               "-global", "virtio-mmio.force-legacy=false",
               "-device", "virtio-gpu-device,xres=1280,yres=800", "-nic", "none",
               "-display", "none", "-monitor", "none", "-serial", "stdio", "-no-reboot"]
    (out / "command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
    log = out / "serial.log"
    with log.open("xb") as stream:
        proc = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=stream,
                              stderr=subprocess.STDOUT, timeout=30)
    serial = log.read_text(encoding="utf-8", errors="replace")
    report["qemu_exit_code"] = proc.returncode
    if (proc.returncode or "CFPROBE EXIT status=0" not in serial
            or not re.search(r"^Linux \S+ 5\.4\.77 .*\barmv7l\b", serial, re.MULTILINE)):
        raise ValueError("QEMU guest did not complete on ARMv7 Linux 5.4.77")
    rows, statuses, framebuffers = parse_guest(serial)
    report.update(probe_status=statuses, probe_records=rows, fbdev_snapshots=framebuffers)
    if rows["production"] != [{"event": "error", "stage": "identity", "errno": LINUX_ENODEV}]:
        raise ValueError("Production guard did not reject the VirtIO guest with ENODEV")
    active = validate_routes(rows["before"])
    validate_routes(rows["after"])
    if rows["before"] != rows["after"] or framebuffers["before"] != framebuffers["after"]:
        raise ValueError("DRM or fbdev mode changed between snapshots")
    fb = framebuffers["before"]
    if fb and (fb[0], fb[1]) not in {(row["width"], row["height"]) for row in active}:
        raise ValueError("fbdev and active DRM mode dimensions differ")
    if VIVID["built_in_av_manifest"](args.image_dir) != reference:
        raise ValueError("Base image changed during QA")
    report.update(kernel_release="5.4.77", kernel_sha256=reference["kernel_sha256"],
                  drm_snapshot_unchanged=True, fbdev_snapshot_unchanged=True if fb else None,
                  base_image_unchanged=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("qemu", "zig", "image-dir", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    for key, value in vars(args).items():
        setattr(args, key, value.resolve())
    if args.image_dir == args.out or args.image_dir in args.out.parents:
        parser.error("Evidence directory must be separate from the base image")
    args.out.mkdir(parents=True, exist_ok=False)
    report = {"passed": False, "local_qemu_only": True, "tv_contact": False,
              "physical_display_verified": False}
    try:
        run_guest(args, args.out, report)
        report["passed"] = True
    except (OSError, ValueError, KeyError, subprocess.SubprocessError, SMOKE.SmokeError) as error:
        report["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            report["stderr"] = error.stderr.decode("utf-8", errors="replace")[-2000:]
    (args.out / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
