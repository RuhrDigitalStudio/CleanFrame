#!/usr/bin/env python3
"""Portable, deterministic ARMv7 RAM image assembler; no guest code is executed.

Only exact SHA256-pinned Debian archives are read. Archive paths are never
extracted to the host filesystem. Kernel-module dependencies are obtained from
ELF .modinfo, since Debian's .deb does not contain post-install modules.dep.
"""
import argparse
import gzip
import hashlib
import io
import json
import lzma
import os
from pathlib import Path, PurePosixPath
import stat
import struct
import sys
import tarfile
import urllib.request

PROJECT = Path(__file__).resolve().parents[1]
DEFAULT_EPOCH = 1767225600
FONT_PATH = "usr/share/consolefonts/Lat15-TerminusBold16.psf"
SEEDS = ("virtio_mmio", "virtio_gpu", "virtio_input", "evdev")


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def safe_name(name):
    while name.startswith("./"):
        name = name[2:]
    if not name or name.startswith("/") or ".." in name.split("/") or "\0" in name:
        raise ValueError("Invalid archive path: " + repr(name))
    return str(PurePosixPath(name))


def manifest():
    data = json.loads((PROJECT / "configs/debian-packages.json").read_text(encoding="utf-8"))
    assert data["schema_version"] == 1 and data["architecture"] == "armhf"
    return data


def package_path(package, cache, fetch=False):
    name = package["filename"]
    if Path(name).name != name or len(package["sha256"]) != 64:
        raise ValueError("Invalid package manifest")
    path = cache / name
    if not path.is_file() and fetch:
        cache.mkdir(parents=True, exist_ok=True)
        partial = path.with_name(path.name + ".part")
        request = urllib.request.Request(package["url"], headers={"User-Agent": "CleanFrameOS-local-builder/1"})
        with urllib.request.urlopen(request, timeout=60) as response, partial.open("wb") as target:
            count = 0
            while True:
                chunk = response.read(1024 * 1024)
                if not chunk:
                    break
                count += len(chunk)
                if count > 256 * 1024 * 1024:
                    raise ValueError("Debian package exceeds download bound")
                target.write(chunk)
        if sha256(partial.read_bytes()) != package["sha256"]:
            raise ValueError("Downloaded package SHA256 mismatch: " + name)
        os.replace(partial, path)
    if not path.is_file():
        raise FileNotFoundError("Missing pinned package: " + str(path))
    if path.stat().st_size > 256 * 1024 * 1024 or sha256(path.read_bytes()) != package["sha256"]:
        raise ValueError("Pinned package SHA256 mismatch: " + name)
    return path


def deb_tar(path):
    data = path.read_bytes()
    if data[:8] != b"!<arch>\n":
        raise ValueError("Not an ar Debian archive: " + str(path))
    offset = 8
    while offset < len(data):
        header = data[offset:offset + 60]
        if len(header) != 60 or header[58:60] != b"`\n":
            raise ValueError("Invalid ar member")
        name = header[:16].decode("ascii").strip().rstrip("/")
        size = int(header[48:58])
        end = offset + 60 + size
        if size < 0 or end > len(data):
            raise ValueError("Truncated ar member")
        if name in ("data.tar.xz", "data.tar.gz", "data.tar"):
            return data[offset + 60:end]
        offset = end + (size & 1)
    raise ValueError("Supported data.tar member missing: " + str(path))


def files_in_deb(path):
    # Streaming avoids repeated xz decompression when inspecting many modules.
    with tarfile.open(fileobj=io.BytesIO(deb_tar(path)), mode="r|*") as archive:
        for item in archive:
            if not item.isfile():
                continue
            name = safe_name(item.name)
            if item.size > 64 * 1024 * 1024:
                raise ValueError("Unexpected oversized member: " + name)
            source = archive.extractfile(item)
            if source is not None:
                yield name, source.read()


def elf_named_sections(data):
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise ValueError("Expected little-endian ELF32 kernel module")
    section_offset = struct.unpack_from("<I", data, 32)[0]
    section_size, count, string_index = struct.unpack_from("<HHH", data, 46)
    if section_size < 40 or string_index >= count or section_offset + section_size * count > len(data):
        raise ValueError("Invalid ELF section table")
    sections = [struct.unpack_from("<10I", data, section_offset + index * section_size) for index in range(count)]
    names = elf_section_data(data, sections[string_index])
    return [(elf_string(names, section[0]), section) for section in sections]


def elf_section_data(data, section):
    offset, size = section[4:6]
    if offset + size > len(data):
        raise ValueError("Truncated ELF section")
    return data[offset:offset + size]


def elf_string(table, start):
    end = table.find(b"\0", start)
    if end < 0:
        raise ValueError("Invalid ELF string table entry")
    return table[start:end]


def elf_sections(data):
    for name, section in elf_named_sections(data):
        if name == b".modinfo":
            return elf_section_data(data, section)
    raise ValueError("Kernel module lacks .modinfo")


def module_name(path):
    name = PurePosixPath(path).name
    for suffix in (".xz", ".gz", ".ko"):
        if name.endswith(suffix):
            name = name[:-len(suffix)]
    return name.replace("-", "_")


def module_bytes(name, data):
    if name.endswith(".xz"):
        return lzma.decompress(data)
    if name.endswith(".gz"):
        return gzip.decompress(data)
    return data


def module_info(name, data):
    values = {}
    for entry in elf_sections(module_bytes(name, data)).split(b"\0"):
        if b"=" in entry:
            key, value = entry.split(b"=", 1)
            if key in (b"depends", b"softdep"):
                values.setdefault(key.decode("ascii"), []).append(value.decode("ascii", errors="strict"))
    dependencies = []
    for value in values.get("depends", []):
        dependencies.extend(part.replace("-", "_") for part in value.split(",") if part)
    # These can be needed before registration despite not being ELF symbol deps.
    for value in values.get("softdep", []):
        dependencies.extend(part.replace("-", "_") for part in value.split() if not part.endswith(":"))
    return dependencies


def require_static_arm(data, label):
    if len(data) < 52 or data[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<H", data, 18)[0] != 40:
        raise ValueError(label + " must be little-endian ARM ELF32")
    start = struct.unpack_from("<I", data, 28)[0]
    size, count = struct.unpack_from("<HH", data, 42)
    if count and (size < 32 or start + size * count > len(data)):
        raise ValueError(label + " has an invalid program table")
    if any(struct.unpack_from("<I", data, start + index * size)[0] == 3 for index in range(count)):
        raise ValueError(label + " needs a dynamic interpreter; compile with -static")


def select_modules(kernel_path, release, seeds=SEEDS):
    prefix = "lib/modules/" + release + "/"
    modules, builtins, kernel, config = {}, set(), None, None
    for name, data in files_in_deb(kernel_path):
        if name == "boot/vmlinuz-" + release:
            kernel = data
        elif name == "boot/config-" + release:
            config = data
        elif name == prefix + "modules.builtin":
            builtins.update(module_name(line) for line in data.decode().splitlines())
        elif name.startswith(prefix) and name.endswith((".ko", ".ko.xz", ".ko.gz")):
            key = module_name(name)
            if key in modules:
                raise ValueError("Ambiguous kernel module: " + key)
            modules[key] = (name, module_info(name, data))
    if kernel is None or config is None:
        raise ValueError("Pinned kernel/config not present")
    if len(kernel) < 40 or kernel[36:40] != b"\x18\x28\x6f\x01":
        raise ValueError("Expected an ARM Linux zImage")
    if b"CONFIG_DRM_FBDEV_EMULATION=y" not in config:
        raise ValueError("Kernel lacks DRM framebuffer emulation")
    ordered, visiting, completed = [], set(), set()

    def visit(key):
        if key in completed or key in builtins:
            return
        if key in visiting:
            raise ValueError("Kernel module dependency cycle: " + key)
        if key not in modules:
            raise ValueError("Required module dependency missing: " + key)
        visiting.add(key)
        for dependency in modules[key][1]:
            visit(dependency)
        visiting.remove(key)
        completed.add(key)
        ordered.append(modules[key][0])

    for seed in seeds:
        visit(seed)
    wanted = set(ordered)
    payloads = {name: data for name, data in files_in_deb(kernel_path) if name in wanted}
    if set(payloads) != wanted:
        raise ValueError("Selected module payload missing")
    return kernel, config, ordered, payloads


def extract_font(path):
    wanted = FONT_PATH + ".gz"
    for name, data in files_in_deb(path):
        if name in (FONT_PATH, wanted):
            if name.endswith(".gz"):
                data = gzip.decompress(data)
            if not (data.startswith(b"\x36\x04") or data.startswith(b"\x72\xb5\x4a\x86")):
                raise ValueError("Invalid packaged PSF font")
            return data
    raise ValueError("Exact Terminus font missing from pinned package")


def unpack_cpio(data):
    """Read an uncompressed newc archive produced by RamArchive."""
    entries = {}; offset = 0
    while True:
        if data[offset:offset + 6] != b"070701":
            raise ValueError("Expected newc initramfs")
        values = [int(data[offset + 6 + n * 8:offset + 14 + n * 8], 16) for n in range(13)]
        name_size, length = values[11], values[6]
        if values[2] or values[3]:
            raise ValueError("Expected generated QA archive with root-owned entries")
        begin = offset + 110
        name = data[begin:begin + name_size - 1].decode()
        if not name_size or data[begin + name_size - 1] != 0:
            raise ValueError("Invalid newc path")
        if name == "TRAILER!!!":
            break
        if name != ".":
            safe_name(name)
        begin = (begin + name_size + 3) & ~3
        if begin + length > len(data) or name in entries:
            raise ValueError("Truncated/duplicate newc entry")
        entries[name] = (values[1], data[begin:begin + length], values[9], values[10])
        offset = (begin + length + 3) & ~3
    return entries


class RamArchive:
    def __init__(self):
        self.entries = {}
        self.directory(".")

    def directory(self, name):
        if name != ".":
            name = safe_name(name)
        self.entries.setdefault(name, (stat.S_IFDIR | 0o755, b"", 0, 0))

    def add(self, name, data, mode=0o644, kind=stat.S_IFREG, rmajor=0, rminor=0):
        name = safe_name(name)
        parent = PurePosixPath(name).parent
        while str(parent) != ".":
            self.directory(str(parent))
            parent = parent.parent
        if name in self.entries:
            raise ValueError("Duplicate archive entry: " + name)
        self.entries[name] = (kind | mode, data, rmajor, rminor)

    def encode(self, epoch):
        output = bytearray()
        names = sorted(self.entries, key=lambda value: (value.count("/"), value))
        for number, name in enumerate(names + ["TRAILER!!!"], 1):
            mode, data, major, minor = self.entries.get(name, (0, b"", 0, 0))
            raw_name = name.encode("utf-8") + b"\0"
            fields = (number, mode, 0, 0, 2 if stat.S_ISDIR(mode) else 1, epoch, len(data), 0, 0, major, minor, len(raw_name), 0)
            output.extend(b"070701" + b"".join(("%08x" % value).encode("ascii") for value in fields))
            output.extend(raw_name)
            output.extend(b"\0" * (-len(output) % 4))
            output.extend(data)
            output.extend(b"\0" * (-len(output) % 4))
        output.extend(b"\0" * (-len(output) % 512))
        return bytes(output)


def write_atomic(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    pending = path.with_name(path.name + ".pending")
    pending.write_bytes(data)
    os.replace(pending, path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ui", type=Path, help="Already compiled static ARMhf UI ELF")
    parser.add_argument("--cache", type=Path, default=PROJECT / ".cache/debian")
    parser.add_argument("--out", type=Path, default=PROJECT / "out/debian")
    parser.add_argument("--fetch", action="store_true", help="Download only exact pinned package URLs if absent")
    parser.add_argument("--font-only", type=Path, help="Extract only the verified font to this file (Buildroot hook)")
    parser.add_argument("--script", type=Path, help="Optional local UI command script included in RAM image")
    args = parser.parse_args(argv)
    pins = manifest()
    needed = [item for item in pins["packages"] if not args.font_only or item["role"] == "font"]
    packages = {item["role"]: package_path(item, args.cache, args.fetch) for item in needed}
    font = extract_font(packages["font"])
    if args.font_only:
        write_atomic(args.font_only, font)
        print(json.dumps({"font": str(args.font_only), "sha256": sha256(font)}))
        return 0
    if args.ui is None:
        parser.error("--ui is required for an image build")
    ui = args.ui.read_bytes()
    require_static_arm(ui, "UI")
    kernel, kernel_config, ordered, modules = select_modules(packages["kernel"], pins["kernel_release"])
    busybox = next((data for name, data in files_in_deb(packages["busybox"]) if name in ("bin/busybox", "usr/bin/busybox")), None)
    if busybox is None:
        raise ValueError("Static BusyBox binary missing")
    require_static_arm(busybox, "BusyBox")
    init = (PROJECT / "configs/init").read_bytes()
    if b"\r" in init or not init.startswith(b"#!/bin/sh\n"):
        raise ValueError("/init must use LF line endings")
    epoch = int(os.environ.get("SOURCE_DATE_EPOCH", DEFAULT_EPOCH))
    if not 0 <= epoch <= 0xffffffff:
        raise ValueError("SOURCE_DATE_EPOCH outside cpio range")
    info = {"schema_version": 1, "name": "CleanFrame OS", "mode": "debian", "target": "qemu-arm-virt", "architecture": "armv7l-armhf", "kernel_release": pins["kernel_release"], "source_date_epoch": epoch, "packages": pins["packages"], "module_order": ordered, "ui_sha256": sha256(ui), "init_sha256": sha256(init), "font_sha256": sha256(font), "hardware_supported": ["QEMU virt only"], "samsung_hardware_tested": False, "guest_network_enabled": False, "persistent_disk_attached": False}
    archive = RamArchive()
    for directory in ("bin", "sbin", "dev", "dev/pts", "proc", "sys", "tmp", "run", "root", "etc", "usr/bin"):
        archive.directory(directory)
    archive.add("bin/busybox", busybox, 0o755)
    archive.add("bin/sh", b"busybox", 0o777, stat.S_IFLNK)
    archive.add("init", init, 0o755)
    archive.add("usr/bin/cleanframe-ui", ui, 0o755)
    archive.add(FONT_PATH, font)
    archive.add("dev/console", b"", 0o600, stat.S_IFCHR, 5, 1)
    archive.add("dev/null", b"", 0o666, stat.S_IFCHR, 1, 3)
    archive.add("etc/modules.load", ("\n".join("/" + name for name in ordered) + "\n").encode())
    archive.add("etc/os-release", b'NAME="CleanFrame OS"\nID=cleanframe\nPRETTY_NAME="CleanFrame OS QEMU Prototype"\n')
    archive.add("etc/cleanframe-build.json", (json.dumps(info, indent=2, sort_keys=True) + "\n").encode())
    for name, data in modules.items():
        # Current pinned Debian modules are uncompressed. Keep exact bytes.
        archive.add(name, data)
    if args.script:
        script = args.script.read_bytes()
        if len(script) > 65536:
            raise ValueError("UI script exceeds64KiB")
        archive.add("etc/cleanframe-ui.script", script)
    cpio = archive.encode(epoch)
    compressed = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=compressed, compresslevel=6, mtime=epoch) as target:
        target.write(cpio)
    outputs = {"zImage": kernel, "initramfs.cpio.gz": compressed.getvalue(), "kernel.config": kernel_config}
    info["artifacts"] = {name: {"sha256": sha256(data), "size": len(data)} for name, data in outputs.items()}
    info["packer_sha256"] = sha256(Path(__file__).read_bytes())
    for name, data in outputs.items():
        write_atomic(args.out / name, data)
    info_bytes = (json.dumps(info, indent=2, sort_keys=True) + "\n").encode()
    write_atomic(args.out / "build-info.json", info_bytes)
    sums = "".join(sha256(data) + "  " + name + "\n" for name, data in sorted({**outputs, "build-info.json": info_bytes}.items()))
    write_atomic(args.out / "SHA256SUMS", sums.encode())
    print(json.dumps({"built": True, "mode": "debian", "out": str(args.out), "kernel_release": pins["kernel_release"], "modules": len(ordered), "initramfs_bytes": len(outputs["initramfs.cpio.gz"]), "ui_sha256": sha256(ui), "tv_contact": False}))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, tarfile.TarError) as error:
        print("CleanFrame pack failed: " + str(error), file=sys.stderr)
        raise SystemExit(1)
