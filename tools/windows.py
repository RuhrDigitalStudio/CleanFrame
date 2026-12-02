"""Build or run the ARM emulator image on Windows without a system-wide install."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from smoke import machine_profile


ROOT = Path(__file__).resolve().parents[1]
CACHE = Path(os.environ.get("CLEANFRAME_TOOLS", ROOT.parent / ".local/cf-os-tools")).resolve()
QEMU_URL = "https://qemu.weilnetz.de/w64/2025/qemu-w64-setup-20251224.exe"
QEMU_SHA = "1285e85026910c7350fdf49c92323bb813f9feb0889f7aa7f2c6e3409c901ed5"
ZIG_URL = "https://files.pythonhosted.org/packages/e0/0c/66f4710aedf5544e15779ff9c6e770322986e15daf9299b1a4df0be19e09/ziglang-0.13.0-py3-none-win_amd64.whl"
ZIG_SHA = "b64b2aa936ebbfeecfbb2611df331a5474edebe1246b98c2f56d6ae4d58b71fc"


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def download(name, url, expected):
    CACHE.mkdir(parents=True, exist_ok=True)
    target = CACHE / name
    if target.is_file() and sha256(target) == expected:
        return target
    print(f"Lade {name} ...", flush=True)
    with tempfile.NamedTemporaryFile(dir=CACHE, delete=False) as tmp:
        temporary = Path(tmp.name)
    try:
        with urllib.request.urlopen(url, timeout=90) as source, temporary.open("wb") as dest:
            shutil.copyfileobj(source, dest, length=1024 * 1024)
        if sha256(temporary) != expected:
            raise RuntimeError(f"SHA256-Prüfung fehlgeschlagen: {name}")
        temporary.replace(target)
    finally:
        temporary.unlink(missing_ok=True)
    return target


def qemu(architecture="arm"):
    name = "qemu-system-" + architecture
    variable = "QEMU_" + architecture.upper()
    installed = os.environ.get(variable) or shutil.which(name)
    if installed:
        return installed
    folder = CACHE / "qemu"
    binary = folder / (name + ".exe")
    if binary.is_file():
        return str(binary)
    seven_zip = shutil.which("7z") or str(Path(os.environ["ProgramFiles"]) / "7-Zip/7z.exe")
    if not Path(seven_zip).is_file():
        raise RuntimeError(f"Zum Entpacken wird 7-Zip benötigt. Alternativ {variable} auf {name}.exe setzen.")
    archive = download("qemu.exe", QEMU_URL, QEMU_SHA)
    subprocess.run([seven_zip, "x", f"-o{folder}", "-y", str(archive)], check=True,
                   stdout=subprocess.DEVNULL)
    return str(binary)


def build():
    archive = download("zig.whl", ZIG_URL, ZIG_SHA)
    folder = CACHE / "zig"
    compiler = folder / "ziglang/zig.exe"
    if not compiler.is_file():
        with zipfile.ZipFile(archive) as wheel:
            wheel.extractall(folder)
    out = ROOT / "out/debian"
    out.mkdir(parents=True, exist_ok=True)
    ui = out / "cleanframe-ui"
    env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(CACHE / "zig-build-cache"))
    subprocess.run([str(compiler), "cc", "-target", "arm-linux-musleabihf",
                    "-mcpu=cortex_a15", "-static", "-O2", "-s", "-std=c99",
                    "-D_DEFAULT_SOURCE", "-o", str(ui), str(ROOT / "ui/cleanframe-ui.c")], check=True, env=env)
    subprocess.run([sys.executable, str(ROOT / "tools/pack_debian.py"),
                    "--ui", str(ui), "--cache", str(CACHE), "--out", str(out), "--fetch"], check=True)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("run", "av", "build", "smoke"), nargs="?", default="run")
    parser.add_argument("--image-dir", type=Path)
    parser.add_argument("--headless", action="store_true", help="Nur serielle Bedienung")
    args = parser.parse_args()
    if args.action == "build":
        print(build())
        return
    if args.action == "av":
        a72 = ROOT / "out/linux-av-a72-compat/qa-image"
        out = args.image_dir or (a72 if a72.exists() else ROOT / "out/linux-av/qa-image")
        aarch64 = (out / "Image").is_file()
        kernel, machine = machine_profile("a72" if aarch64 else "a15")
        if not (out / kernel).is_file() or not (out / "initramfs.cpio.gz").is_file():
            raise FileNotFoundError(f"Unvollständiges AV-Testabbild: {out}")
        executable = qemu("aarch64" if aarch64 else "arm")
    else:
        preferred = ROOT / "out/buildroot"
        out = args.image_dir or (preferred if (preferred / "initramfs.cpio.gz").is_file() else ROOT / "out/debian")
        kernel, machine = "zImage", ["-machine", "virt", "-cpu", "cortex-a15", "-accel", "tcg", "-m", "256"]
        if not (out / kernel).is_file() or not (out / "initramfs.cpio.gz").is_file():
            if args.image_dir:
                raise FileNotFoundError(f"Unvollständiges Abbild: {out}")
            out = build()
        executable = qemu()
    if args.action == "smoke":
        subprocess.run([sys.executable, str(ROOT / "tools/smoke.py"), "--qemu", executable,
                        "--image-dir", str(out)], check=True)
        return
    subprocess.run([executable, *machine, "-global", "virtio-mmio.force-legacy=false",
                    "-kernel", str(out / kernel), "-initrd", str(out / "initramfs.cpio.gz"),
                    "-append", "console=ttyAMA0 rdinit=/init panic=1 quiet", "-device", "virtio-gpu-device",
                    "-device", "virtio-keyboard-device", "-nic", "none", "-monitor", "none",
                    "-display", "none" if args.headless else "gtk", "-serial", "stdio", "-no-reboot"],
                   check=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"CleanFrame OS: {error}")
