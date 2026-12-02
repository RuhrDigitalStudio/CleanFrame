"""Build an ARM Linux userspace and an optional isolated V4L2 integration guest."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shlex
import stat
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import pack_debian as deb


def build_program(compiler, sources, output, flags=()):
    subprocess.run([*compiler, "-std=c99", "-D_DEFAULT_SOURCE", "-O2", "-static", "-s",
                    "-Wall", "-Wextra", "-pthread", *flags, *map(str, sources), "-o", str(output)],
                   check=True)
    binary = output.read_bytes()
    deb.require_static_arm(binary, output.name)
    return binary


def save_ramfs(archive, directory):
    directory.mkdir(parents=True, exist_ok=True)
    data = gzip.compress(archive.encode(deb.DEFAULT_EPOCH), mtime=0)
    deb.write_atomic(directory / "initramfs.cpio.gz", data)
    return hashlib.sha256(data).hexdigest()


def elf_needed(binary):
    """Read DT_NEEDED from a bounded little-endian ELF32 program header table."""
    if not binary.startswith(b"\x7fELF"):
        return []
    if len(binary) < 52 or binary[:6] != b"\x7fELF\x01\x01":
        raise ValueError("Expected little-endian ELF32 audio payload")
    offset = struct.unpack_from("<I", binary, 28)[0]
    size, count = struct.unpack_from("<HH", binary, 42)
    if size < 32 or offset + size * count > len(binary):
        raise ValueError("Invalid ELF program header table")
    segments = [struct.unpack_from("<8I", binary, offset + i * size) for i in range(count)]
    dynamic = next((p for p in segments if p[0] == 2), None)
    if dynamic is None:
        return []
    if dynamic[4] % 8 or dynamic[1] + dynamic[4] > len(binary):
        raise ValueError("Invalid ELF dynamic segment")
    tags = []
    for position in range(dynamic[1], dynamic[1] + dynamic[4], 8):
        tag, value = struct.unpack_from("<II", binary, position)
        if tag == 0:
            break
        tags.append((tag, value))
    wanted = [value for tag, value in tags if tag == 1]
    if not wanted:
        return []
    address = next((value for tag, value in tags if tag == 5), None)
    length = next((value for tag, value in tags if tag == 10), None)
    load = next((p for p in segments if p[0] == 1 and address is not None
                 and p[2] <= address < p[2] + p[4]), None)
    if load is None or length is None:
        raise ValueError("ELF dependency string table missing")
    start = load[1] + address - load[2]
    if start + length > len(binary):
        raise ValueError("ELF dependency strings exceed file")
    names = []
    for value in wanted:
        end = binary.find(b"\0", start + value, start + length)
        if value >= length or end < 0:
            raise ValueError("Invalid ELF dependency name")
        name = binary[start + value:end].decode("ascii")
        if not name or "/" in name:
            raise ValueError("Unexpected ELF dependency path")
        names.append(name)
    return names


def verify_audio_closure(archive):
    closure = {}
    for path, (mode, binary, _, _) in archive.entries.items():
        if not stat.S_ISREG(mode) or not binary.startswith(b"\x7fELF"):
            continue
        required = elf_needed(binary)
        if required:
            closure[path] = required
        for name in required:
            if not any("lib/" + prefix + name in archive.entries
                       for prefix in ("", "arm-linux-gnueabihf/")):
                raise ValueError(f"Missing audio runtime dependency: {path} -> {name}")
    return closure


def build_iec958(compiler, output, cache):
    """Use pinned ALSA headers and the already shipped ARM glibc ABI.

    The UI remains static. Only this optional helper uses libasound.so.2;
    no headers or linker artifacts are installed on the host or target.
    """
    development = json.loads((HERE / "iec958-build-package.json").read_bytes())
    library = next(p for p in json.loads((HERE / "audio-packages.json").read_bytes())
                   if p["name"] == "libasound2")
    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        stage = Path(temp)
        for name, data in deb.files_in_deb(deb.package_path(development, cache, True)):
            if name.startswith("usr/include/alsa/"):
                path = stage / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
        linked = stage / "libasound.so.2"
        for name, data in deb.files_in_deb(deb.package_path(library, cache, True)):
            if name == "usr/lib/arm-linux-gnueabihf/libasound.so.2.0.0":
                linked.write_bytes(data)
        if not linked.is_file() or not (stage / "usr/include/alsa/asoundlib.h").is_file():
            raise ValueError("Pinned ALSA development payload incomplete")
        dynamic = list(compiler)
        if "-target" in dynamic:
            dynamic[dynamic.index("-target") + 1] = "arm-linux-gnueabihf.2.36"
        subprocess.run([*dynamic, "-std=c99", "-D_DEFAULT_SOURCE", "-O2", "-s",
                        "-fPIE", "-pie", "-Wall", "-Wextra", "-Werror", "-I", str(stage / "usr/include"),
                        str(HERE / "iec958-relay.c"), str(linked),
                        "-Wl,--dynamic-linker=/lib/ld-linux-armhf.so.3", "-o", str(output)], check=True)
        binary = output.read_bytes()
        if len(binary) < 52 or binary[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<H", binary, 18)[0] != 40:
            raise ValueError("IEC958 helper is not little-endian ARM ELF32")
        # Explicit PIE is required for our Zig/glibc ARM startup combination;
        # default ET_EXEC faulted before main under the actual Debian loader.
        if struct.unpack_from("<H", binary, 16)[0] != 3:
            raise ValueError("IEC958 helper must be a position-independent executable")
        if b"libasound.so.2\0" not in binary or b"/lib/ld-linux-armhf.so.3\0" not in binary:
            raise ValueError("IEC958 helper library/interpreter identity missing")
        return binary


def add_audio(ram, cache):
    packages = json.loads((HERE / "audio-packages.json").read_bytes())
    archlib = "lib/arm-linux-gnueabihf/"
    usrlib = "usr/" + archlib
    files = {
        "alsa-utils": {"usr/bin/alsaloop": "usr/bin/alsaloop", "usr/bin/aplay": "usr/bin/aplay"},
        "libasound2": {usrlib + "libasound.so.2.0.0": archlib + "libasound.so.2"},
        "libsamplerate0": {usrlib + "libsamplerate.so.0.2.2": archlib + "libsamplerate.so.0"},
        "libc6": {archlib + name: archlib + name for name in ("libc.so.6", "libm.so.6", "libpthread.so.0", "ld-linux-armhf.so.3")},
        "libasound2-data": {"usr/share/alsa/alsa.conf": "usr/share/alsa/alsa.conf"},
    }
    for package in packages:
        path = deb.package_path(package, cache, True)
        wanted = files[package["name"]].copy()
        copyright_path = f"usr/share/doc/{package['name']}/copyright"
        for name, data in deb.files_in_deb(path):
            if name in wanted:
                target = wanted.pop(name)
                ram.add(target, data, 0o644 if target.endswith(".conf") else 0o755)
            elif name == copyright_path:
                ram.add(name, data)
        if wanted:
            raise ValueError(f"Missing audio payload in {path.name}: {sorted(wanted)}")
    ram.add("usr/bin/arecord", b"aplay", 0o777, stat.S_IFLNK)
    ram.add("lib/ld-linux-armhf.so.3", b"arm-linux-gnueabihf/ld-linux-armhf.so.3", 0o777, stat.S_IFLNK)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CROSS_CC", "arm-linux-gnueabihf-gcc"))
    parser.add_argument("--zig", type=Path, help="Use this Zig executable as the ARM cross compiler")
    parser.add_argument("--cache", type=Path, default=ROOT / ".cache/debian")
    parser.add_argument("--out", type=Path, default=ROOT / "out/linux-av")
    parser.add_argument("--test-vivid", action="store_true", help="Also build QEMU kernel + RAM guest with two virtual capture devices")
    parser.add_argument("--board-config", type=Path, help="Include site-specific Linux class device mappings")
    parser.add_argument("--board-probe", type=Path, help="Run an optional board diagnostic after mounting /sys and /dev")
    parser.add_argument("--board-tool", type=Path, action="append", default=[],
                        help="Include a static ARM executable in /usr/bin (repeatable)")
    args = parser.parse_args()
    compiler = [str(args.zig.resolve()), "cc", "-target", "arm-linux-musleabihf", "-mcpu=cortex_a15"] if args.zig else shlex.split(args.cc)
    args.out.mkdir(parents=True, exist_ok=True)
    pins = deb.manifest()
    packages = {p["role"]: deb.package_path(p, args.cache, True)
                for p in pins["packages"] if args.test_vivid or p["role"] != "kernel"}
    ram = deb.RamArchive()
    for folder in ("bin", "dev", "proc", "sys", "run", "tmp", "etc", "usr/bin"):
        ram.directory(folder)
    ram.add("dev/console", b"", 0o600, stat.S_IFCHR, 5, 1)
    ram.add("dev/null", b"", 0o666, stat.S_IFCHR, 1, 3)
    busybox = next(data for name, data in deb.files_in_deb(packages["busybox"]) if name in ("usr/bin/busybox", "bin/busybox"))
    deb.require_static_arm(busybox, "BusyBox")
    ram.add("bin/busybox", busybox, 0o755)
    ram.add("bin/sh", b"busybox", 0o777, stat.S_IFLNK)
    ram.add(deb.FONT_PATH, deb.extract_font(packages["font"]))
    add_audio(ram, args.cache)
    ram.add("init", (HERE / "init").read_bytes().replace(b"\r\n", b"\n"), 0o755)
    ram.add("etc/os-release", b'NAME="CleanFrame OS"\nID=cleanframe\nVARIANT="Linux AV userspace"\n')
    if args.board_probe:
        ram.add("usr/bin/cleanframe-board-probe", args.board_probe.read_bytes().replace(b"\r\n", b"\n"), 0o755)
    for path in args.board_tool:
        tool = path.read_bytes()
        deb.require_static_arm(tool, path.name)
        ram.add("usr/bin/" + path.name, tool, 0o755)
    with tempfile.TemporaryDirectory(dir=args.out) as temp:
        relay = build_iec958(compiler, Path(temp) / "cf-iec958-relay", args.cache)
        ram.add("usr/bin/cf-iec958-relay", relay, 0o755)
        ui = build_program(compiler, [ROOT / "ui/cleanframe-ui.c", ROOT / "ui/capture-v4l2.c",
                                     ROOT / "ui/display-drm.c", ROOT / "ui/direct-capture.c", HERE / "controls.c"],
                           Path(temp) / "viewer", ["-DCLEANFRAME_V4L2=1", "-DCLEANFRAME_DRM=1", "-DCLEANFRAME_DIRECT=1"])
        deb.write_atomic(args.out / "cleanframe-ui-v4l2", ui)
        ram.add("usr/bin/cleanframe-ui-v4l2", ui, 0o755)
        mapping = (args.board_config or HERE / "hardware.conf").read_bytes()
        ram.add("etc/cleanframe-hardware.conf", mapping.replace(b"\r\n", b"\n"))
        audio_dependencies = verify_audio_closure(ram)
        digest = save_ramfs(ram, args.out)
        print(f"ARMv7 Linux userspace {digest} (no board kernel included)", flush=True)
        if not args.test_vivid:
            return
        # QA uses the exact same viewer and init. Test-only devices and mappings
        # are confined to the separate QEMU RAM filesystem.
        del ram.entries["etc/cleanframe-hardware.conf"]
        ram.add("etc/cleanframe-hardware.conf", b"HDMI1=/dev/video0\nHDMI3=/dev/video1\nAUDIO1=hw:0,1,0\nAUDIO3=hw:0,1,2\nAUDIO_OUT=hw:0,0,1\n")
        verify = build_program(compiler, [HERE / "check-controls.c"], Path(temp) / "check-controls")
        ram.add("usr/bin/check-controls", verify, 0o755)
        configure_direct = build_program(compiler, [HERE / "configure-direct-vivid.c"], Path(temp) / "configure-direct-vivid")
        ram.add("usr/bin/configure-direct-vivid", configure_direct, 0o755)
        lifecycle = build_program(compiler, [ROOT / "ui/lifecycle-tests.c"], Path(temp) / "check-lifecycle")
        ram.add("usr/bin/check-lifecycle", lifecycle, 0o755)
        color = build_program(compiler, [HERE / "check-capture-color.c", ROOT / "ui/capture-v4l2.c"],
                              Path(temp) / "check-capture-color")
        ram.add("usr/bin/check-capture-color", color, 0o755)
        audio_test = build_program(compiler, [HERE / "check-pcm.c", HERE / "controls.c"], Path(temp) / "check-pcm")
        ram.add("usr/bin/check-pcm", audio_test, 0o755)
        multichannel_test = build_program(compiler, [HERE / "check-pcm-multichannel.c", HERE / "controls.c"],
                                          Path(temp) / "check-pcm-multichannel")
        ram.add("usr/bin/check-pcm-multichannel", multichannel_test, 0o755)
        digital_test = build_program(compiler, [HERE / "check-iec958.c", HERE / "iec958-relay.c"],
                                     Path(temp) / "check-iec958", ["-DCF_IEC958_NO_MAIN", "-DCF_IEC958_COPY_ONLY"])
        ram.add("usr/bin/check-iec958", digital_test, 0o755)
        ram.add("usr/bin/check-iec958-kernel.sh", (HERE / "check-iec958-kernel.sh").read_bytes().replace(b"\r\n", b"\n"), 0o755)
    kernel, _, modules, payloads = deb.select_modules(packages["kernel"], pins["kernel_release"], (*deb.SEEDS, "vivid", "snd_aloop"))
    for name in modules:
        ram.add(name, payloads[name])
    ram.add("etc/qa-modules", "".join("/" + item + "\n" for item in modules).encode("ascii"))
    qa = args.out / "qa-image"
    qasha = save_ramfs(ram, qa)
    deb.write_atomic(qa / "zImage", kernel)
    summary = {"kernel_release": pins["kernel_release"], "kernel_sha256": deb.sha256(kernel),
               "qa_initramfs_sha256": qasha, "hardware_userspace_sha256": digest,
               "viewer_sha256": deb.sha256(ui), "test_video_driver": "vivid", "module_order": modules,
               "iec958_helper_sha256": deb.sha256(relay),
               "audio_runtime_dependencies": audio_dependencies,
               "samsung_board_kernel_included": False}
    deb.write_atomic(qa / "build-info.json", (json.dumps(summary, indent=2) + "\n").encode())
    print(f"QEMU V4L2 integration guest {qasha}")


if __name__ == "__main__":
    main()
