"""Derive a QEMU-only A72/COMPAT QA guest; preserve all ARM32 userspace bytes.

No QEMU invocation, disks, hardware access or changes to the A15 reference.
Only the explicitly selected separate output and pinned package cache are written.
"""
import argparse
import gzip
import io
import hashlib
import json
from pathlib import Path
import runpy
import stat
import struct

here = Path(__file__).resolve().parent
project = here.parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--base-image", type=Path, required=True, help="Completed reference ARM32 QA image directory")
parser.add_argument("--cache", type=Path, default=project / ".cache/debian", help="Pinned Debian package cache")
parser.add_argument("--out", type=Path, required=True, help="Separate output directory; cannot overwrite the reference")
args = parser.parse_args()
base = args.base_image.resolve()
output = args.out.resolve()
if output == base or base in output.parents:
    raise ValueError("A72 output must be separate from the reference QA directory")
pack = runpy.run_path(str(project / "tools/pack_debian.py"))
base_info = json.loads((base / "build-info.json").read_bytes())
base_bytes = (base / "initramfs.cpio.gz").read_bytes()
sha = lambda data: hashlib.sha256(data).hexdigest()
if len(base_bytes) > 64 * 1024 * 1024:
    raise ValueError("Reference compressed image exceeds build bound")
if sha(base_bytes) != base_info["qa_initramfs_sha256"]:
    raise ValueError("Reference changed during read; retry only after its build is complete")
metadata = json.loads((here / "a72-compat-package.json").read_bytes())
package = pack["package_path"](metadata, args.cache, True)
release = metadata["kernel_release"]
prefix = "lib/modules/" + release + "/"


def modinfo(data):
    if data[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<H", data, 18)[0] != 183:
        raise ValueError("Expected AArch64 ELF64 kernel module")
    offset = struct.unpack_from("<Q", data, 40)[0]
    size, count, names_index = struct.unpack_from("<HHH", data, 58)
    if size < 64 or names_index >= count or offset + size * count > len(data):
        raise ValueError("Invalid ARM64 section table")
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, offset + n * size) for n in range(count)]
    names = sections[names_index]
    names = data[names[4]:names[4] + names[5]]
    for section in sections:
        end = names.find(b"\0", section[0])
        if names[section[0]:end] == b".modinfo":
            return data[section[4]:section[4] + section[5]]
    raise ValueError("Module metadata missing")


modules = {}; builtins = set(); kernel = config = None
for name, data in pack["files_in_deb"](package):
    if name == "boot/vmlinuz-" + release:
        kernel = data
    elif name == "boot/config-" + release:
        config = data
    elif name == prefix + "modules.builtin":
        builtins.update(pack["module_name"](line) for line in data.decode().splitlines())
    elif name.startswith(prefix) and name.endswith((".ko", ".ko.xz", ".ko.gz")):
        raw = pack["module_bytes"](name, data)
        values = {}
        for field in modinfo(raw).split(b"\0"):
            if b"=" in field:
                key, value = field.split(b"=", 1)
                values.setdefault(key.decode(), []).append(value.decode())
        if not any(v.startswith(release + " ") for v in values.get("vermagic", [])):
            raise ValueError("Wrong module release: " + name)
        dependencies = []
        for value in values.get("depends", []):
            dependencies.extend(v.replace("-", "_") for v in value.split(",") if v)
        for value in values.get("softdep", []):
            dependencies.extend(v.replace("-", "_") for v in value.split() if not v.endswith(":"))
        key = pack["module_name"](name)
        if key in modules:
            raise ValueError("Ambiguous module name")
        modules[key] = (name, dependencies)
if kernel is None or config is None or kernel[56:60] != b"ARMd":
    raise ValueError("ARM64 Image/config missing")
for setting in (b"CONFIG_COMPAT=y", b"CONFIG_DRM_FBDEV_EMULATION=y", b"CONFIG_FRAMEBUFFER_CONSOLE=y"):
    if setting not in config.splitlines():
        raise ValueError("Required kernel option absent")
ordered = []; active = set(); done = set()


def visit(key):
    if key in done or key in builtins:
        return
    if key in active or key not in modules:
        raise ValueError("Unresolved/cyclic module dependency: " + key)
    active.add(key)
    name, dependencies = modules[key]
    for dependency in dependencies:
        visit(dependency)
    active.remove(key); done.add(key); ordered.append(name)


for seed in (*pack["SEEDS"], "vivid", "snd_aloop"):
    visit(seed)
with gzip.GzipFile(fileobj=io.BytesIO(base_bytes)) as compressed:
    inflated = compressed.read(256 * 1024 * 1024 + 1)
if len(inflated) > 256 * 1024 * 1024:
    raise ValueError("Reference expanded image exceeds build bound")
original = pack["unpack_cpio"](inflated)
ram = pack["RamArchive"]()
for name, entry in original.items():
    if not name.startswith("lib/modules/") and name != "etc/qa-modules":
        ram.entries[name] = entry
for name, data in pack["files_in_deb"](package):
    if name in ordered:
        ram.add(name, data)
ram.add("etc/qa-modules", "".join("/" + name + "\n" for name in ordered).encode())
for name, entry in original.items():
    if not name.startswith("lib/modules/") and name != "etc/qa-modules" and ram.entries.get(name) != entry:
        raise ValueError("ARM32 userspace changed: " + name)
for name, (_, data, _, _) in ram.entries.items():
    if name.startswith("lib/modules/") and not stat.S_ISDIR(ram.entries[name][0]):
        if not name.startswith(prefix):
            raise ValueError("Old ARMv7 module retained")
viewer = ram.entries["usr/bin/cleanframe-ui-v4l2"][1]
pack["require_static_arm"](viewer, "same ARM32 production UI")
if sha(viewer) != base_info["viewer_sha256"]:
    raise ValueError("Production UI hash changed")
output.mkdir(parents=True, exist_ok=True)
image = gzip.compress(ram.encode(pack["DEFAULT_EPOCH"]), mtime=0)
(output / "Image").write_bytes(kernel)
(output / "initramfs.cpio.gz").write_bytes(image)
(output / "kernel.config").write_bytes(config)
report = {"purpose": "QEMU-only Cortex-A72 COMPAT integration image; not Samsung firmware",
          "kernel_release": release, "kernel_architecture": "AArch64", "userspace_architecture": "ARM32 hardfloat",
          "compat": True, "cpu": "cortex-a72", "vcpus": 4, "memory_mib": 1424,
          "kernel_sha256": sha(kernel), "qa_initramfs_sha256": sha(image), "viewer_sha256": sha(viewer),
          "base_image_name": base.name, "base_initramfs_sha256": sha(base_bytes),
          "arm64_kernel_package_sha256": metadata["sha256"],
          "arm64_kernel_package_url": metadata["url"],
          "kernel_config_sha256": sha(config),
          "all_non_module_entries_byte_identical": True, "module_order": ordered,
          "all_modules_elf64_aarch64": True, "module_vermagic_release_verified": release,
          "qemu_run": False, "tv_contact": False, "physical_hdmi_or_earc_verified": False}
(output / "build-info.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
print(json.dumps(report))
