#!/usr/bin/env python3
"""Record actual Buildroot outputs without claiming a successful boot."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--project", type=Path, required=True)
parser.add_argument("--build", type=Path, required=True)
parser.add_argument("--out", type=Path, required=True)
parser.add_argument("--source-mode", choices=("verified-git-commit", "operator-verified-release-archive"), required=True)
parser.add_argument("--source-commit", default=None)
args = parser.parse_args()
args.out.mkdir(parents=True, exist_ok=True)
for source, target in (("zImage", "zImage"), ("rootfs.cpio.gz", "initramfs.cpio.gz")):
    shutil.copyfile(args.build / "images" / source, args.out / target)
hashfile = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
files = ("zImage", "initramfs.cpio.gz")
info = {
    "schema_version": 1,
    "name": "CleanFrame OS",
    "mode": "buildroot",
    "target": "qemu-arm-virt",
    "architecture": "armv7l-armhf",
    "buildroot_version": "2025.02.20",
    "buildroot_expected_commit": "2f9129e7909bff6d78ae8cfda3d0e73503dfcac6",
    "buildroot_observed_commit": args.source_commit,
    "source_verification": args.source_mode,
    "kernel_version": "6.12.117",
    "toolchain": "Bootlin armv7-eabihf musl stable 2024.05-1",
    "artifacts": {name: {"sha256": hashfile(args.out / name), "size": (args.out / name).stat().st_size} for name in files},
    "effective_buildroot_config_sha256": hashfile(args.build / ".config"),
    "ui_sha256": hashfile(args.build / "target/usr/bin/cleanframe-ui"),
    "init_sha256": hashfile(args.build / "target/init"),
    "font_sha256": hashfile(args.build / "target/usr/share/consolefonts/Lat15-TerminusBold16.psf"),
    "hardware_supported": ["QEMU virt only"],
    "samsung_hardware_tested": False,
    "guest_network_enabled": False,
    "persistent_disk_attached": False,
    "boot_verified_by_this_script": False,
}
(args.out / "build-info.json").write_text(json.dumps(info, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
(args.out / "SHA256SUMS").write_text("".join(hashfile(args.out / name) + "  " + name + "\n" for name in (*files, "build-info.json")), encoding="ascii", newline="\n")
print(json.dumps({"built": True, "mode": "buildroot", "out": str(args.out), "tv_contact": False}))
