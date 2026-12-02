"""Pair a new CleanFrame QA initramfs with a verified built-in A/V test kernel."""

import argparse
import gzip
import hashlib
from io import BytesIO
import json
from pathlib import Path
import sys

PROJECT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(PROJECT / "tools"))
from pack_debian import DEFAULT_EPOCH, RamArchive, unpack_cpio


def verified_file(path, expected):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"Unexpected checksum for {path}")
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-image", type=Path, required=True)
    parser.add_argument("--kernel-image", type=Path, required=True,
                        help="Previously verified ARMv7 built-in A/V QA image directory")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    base, kernel_dir, out = (path.resolve() for path in (args.base_image, args.kernel_image, args.out))
    if any(out == source or source in out.parents for source in (base, kernel_dir)):
        parser.error("Output must be separate from both inputs")

    original = json.loads((base / "build-info.json").read_bytes())
    reference = json.loads((kernel_dir / "build-info.json").read_bytes())
    if (reference["kernel_architecture"] != "ARMv7" or reference["kernel_release"] != "5.4.77"
            or reference["built_in_av"] is not True):
        raise ValueError("Expected the ARMv7 Linux 5.4.77 QEMU A/V reference")
    kernel = verified_file(kernel_dir / "zImage", reference["kernel_sha256"])
    config = verified_file(kernel_dir / "kernel.config", reference["kernel_config_sha256"])
    enabled = set(config.splitlines())
    for symbol in ("VIDEO_VIVID", "VIDEO_VIVID_CEC", "SND_ALOOP", "VIRTIO_INPUT", "DRM_VIRTIO_GPU"):
        if f"CONFIG_{symbol}=y".encode() not in enabled:
            raise ValueError(f"Reference kernel must include {symbol}")

    compressed = verified_file(base / "initramfs.cpio.gz", original["qa_initramfs_sha256"])
    with gzip.GzipFile(fileobj=BytesIO(compressed)) as source:
        data = source.read(256 * 1024 * 1024 + 1)
    if len(data) > 256 * 1024 * 1024:
        raise ValueError("Expanded input exceeds 256 MiB")
    entries = unpack_cpio(data)
    if hashlib.sha256(entries["usr/bin/cleanframe-ui-v4l2"][1]).hexdigest() != original["viewer_sha256"]:
        raise ValueError("Viewer does not match the base build")
    mode, order, major, minor = entries["etc/qa-modules"]
    modules = {name for name in entries if name.startswith("lib/modules/") and name.endswith(".ko")}
    expected_order = "".join(f"/{name}\n" for name in original["module_order"]).encode("ascii")
    if not modules or modules != set(original["module_order"]) or order != expected_order:
        raise ValueError("Base image lacks its expected loadable QA modules")
    archive = RamArchive()
    archive.entries = {path: entry for path, entry in entries.items()
                       if path != "lib/modules" and not path.startswith("lib/modules/")}
    archive.entries["etc/qa-modules"] = mode, b"", major, minor
    image = gzip.compress(archive.encode(DEFAULT_EPOCH), mtime=0)
    info = {
        "purpose": "Isolated ARMv7 QEMU QA using only built-in A/V drivers",
        "kernel_architecture": reference["kernel_architecture"],
        "kernel_release": reference["kernel_release"],
        "kernel_sha256": reference["kernel_sha256"],
        "kernel_config_sha256": reference["kernel_config_sha256"],
        "qa_initramfs_sha256": hashlib.sha256(image).hexdigest(),
        "viewer_sha256": original["viewer_sha256"],
        "base_initramfs_sha256": original["qa_initramfs_sha256"],
        "removed_module_count": len(modules),
        "built_in_av": True,
        "empty_qa_modules_list": True,
        "physical_tv_access": False,
    }
    out.mkdir(parents=True)
    (out / "zImage").write_bytes(kernel)
    (out / "kernel.config").write_bytes(config)
    (out / "initramfs.cpio.gz").write_bytes(image)
    (out / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    print(info["qa_initramfs_sha256"])


if __name__ == "__main__":
    main()
