#!/usr/bin/env python3
"""Run compiled ARM pixel fixtures and UI self-tests in an isolated QEMU guest.

No V4L2/input/TV device is opened: both test entrypoints stop before device I/O.
Only files below ui/out/arm-tests are written. No network/disk/passthrough.
"""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import runpy
import stat
import subprocess
import sys

project = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--qemu", type=Path, required=True)
parser.add_argument("--kernel", type=Path, default=project / "out/buildroot/zImage")
parser.add_argument("--cache", type=Path, default=project.parent / ".local/cf-os-tools")
parser.add_argument("--controls", type=Path, help="Optional ARM mocked controls fixture")
parser.add_argument("--lifecycle", type=Path, help="Optional ARM mocked lifecycle/render fixture")
args = parser.parse_args()
packer = runpy.run_path(str(project / "tools/pack_debian.py"))
pin = next(item for item in packer["manifest"]()["packages"] if item["role"] == "busybox")
package = packer["package_path"](pin, args.cache)
busybox = next(data for name, data in packer["files_in_deb"](package) if name in ("bin/busybox", "usr/bin/busybox"))
output = project / "ui/out/arm-tests"
output.mkdir(parents=True, exist_ok=True)
files = {
    "tests/capture-tests": project / "ui/out/capture-tests-arm",
    "tests/cleanframe-ui": project / "ui/out/cleanframe-ui-v4l2-arm",
}
if args.controls:
    files["tests/check-controls"] = args.controls
if args.lifecycle:
    files["tests/check-lifecycle"] = args.lifecycle
archive = packer["RamArchive"]()
archive.add("bin/busybox", busybox, 0o755)
archive.add("bin/sh", b"busybox", 0o777, stat.S_IFLNK)
archive.add("dev/console", b"", 0o600, stat.S_IFCHR, 5, 1)
for name, path in files.items():
    data = path.read_bytes()
    packer["require_static_arm"](data, name)
    archive.add(name, data, 0o755)
script = "#!/bin/sh\n/bin/busybox mkdir -p /tmp /dev\n/bin/busybox mknod /dev/null c 1 3\n"
for path in files:
    command = "/" + path + (" --self-test" if path == "tests/cleanframe-ui" else "")
    script += command + '\n/bin/busybox echo CF_ARM_CASE_EXIT ' + path + ' $?\n'
script += "/bin/busybox poweroff -f\nwhile :; do /bin/busybox sleep 3600; done\n"
archive.add("init", script.encode(), 0o755)
compressed = io.BytesIO()
with gzip.GzipFile(filename="", mode="wb", fileobj=compressed, mtime=1767225600) as target:
    target.write(archive.encode(1767225600))
initramfs = output / "initramfs.cpio.gz"
initramfs.write_bytes(compressed.getvalue())
command = [str(args.qemu), "-machine", "virt,highmem=off,gic-version=2", "-cpu", "cortex-a15",
           "-accel", "tcg", "-m", "128", "-kernel", str(args.kernel), "-initrd", str(initramfs),
           "-append", "console=ttyAMA0 rdinit=/init loglevel=3 panic=-1", "-nic", "none",
           "-display", "none", "-monitor", "none", "-serial", "stdio", "-no-reboot"]
run = subprocess.run(command, input=b"", stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
text = run.stdout.decode("utf-8", errors="replace")
(output / "serial.log").write_text(text, encoding="utf-8", newline="\n")
results = {}
for line in text.splitlines():
    for marker in ("CFV4L2 SELFTEST ", "CFUI SELFTEST ", "CFCEC SELFTEST ", "CFLIFECYCLE SELFTEST "):
        if line.startswith(marker):
            results[marker.strip()] = json.loads(line[len(marker):])
passed = (run.returncode == 0 and all("CF_ARM_CASE_EXIT " + name + " 0" in text for name in files)
          and results.get("CFV4L2 SELFTEST", {}).get("passed") is True
          and results.get("CFUI SELFTEST", {}).get("ok") is True
          and all(result.get("device_access") is False for result in results.values()))
if args.controls:
    passed = passed and results.get("CFCEC SELFTEST", {}).get("passed") is True
if args.lifecycle:
    passed = passed and results.get("CFLIFECYCLE SELFTEST", {}).get("passed") is True
report = {"passed": passed, "actual_arm_code_executed": True, "emulator": "QEMU virt cortex-a15",
          "tests": results, "physical_capture_tested": False, "tv_contact": False,
          "artifacts": {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in files.items()}}
(output / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
print(json.dumps(report))
if not passed:
    print(text, file=sys.stderr)
    raise SystemExit(1)
