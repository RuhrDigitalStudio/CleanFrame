"""Build and mount the Q60B userspace SquashFS inside an isolated QEMU guest."""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import runpy
import socket
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid


HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
AV = PROJECT / "targets/linux-av"
GUEST_MODULES = ("virtio_mmio.ko", "virtio_blk.ko", "squashfs.ko", "drm.ko",
                 "drm_kms_helper.ko", "drm_shmem_helper.ko", "virtio_dma_buf.ko", "virtio-gpu.ko")
DISK_BYTES = 64 * 1024 * 1024
sys.path.insert(0, str(PROJECT / "tools"))
import pack_debian as pack
from smoke import Qmp, SerialLog, capture_framebuffer, connect_qmp


def install_squashfs_tools(ram, cache):
    packages = json.loads((HERE / "squashfs-tool-packages.json").read_bytes())
    for package in packages:
        source = pack.package_path(package, cache, True)
        with tarfile.open(fileobj=io.BytesIO(pack.deb_tar(source)), mode="r|*") as archive:
            for item in archive:
                name = pack.safe_name(item.name)
                wanted = (name.startswith(("usr/lib/arm-linux-gnueabihf/", "lib/arm-linux-gnueabihf/"))
                          and ".so." in name or name == "usr/bin/mksquashfs")
                if not wanted:
                    continue
                if item.isfile():
                    ram.add(name, archive.extractfile(item).read(), item.mode)
                elif item.issym():
                    if "/" in item.linkname or item.linkname in ("..", "."):
                        raise ValueError("Unexpected shared library link: " + name)
                    ram.add(name, item.linkname.encode(), 0o777, stat.S_IFLNK)


def build_guest(input_cpio, cache, *, boot_mounted=True):
    ram = pack.RamArchive()
    for folder in ("dev", "proc", "sys", "run", "bin", "usr/bin", "lib", "mnt"):
        ram.directory(folder)
    ram.add("dev/console", b"", 0o600, stat.S_IFCHR, 5, 1)
    ram.add("dev/null", b"", 0o666, stat.S_IFCHR, 1, 3)
    pins = pack.manifest()["packages"]
    busybox_pin = next(pin for pin in pins if pin["role"] == "busybox")
    busybox = next(data for path, data in pack.files_in_deb(pack.package_path(busybox_pin, cache, True))
                   if path in ("usr/bin/busybox", "bin/busybox"))
    pack.require_static_arm(busybox, "ARM BusyBox")
    ram.add("bin/busybox", busybox, 0o755)
    ram.add("bin/sh", b"busybox", 0o777, stat.S_IFLNK)
    runpy.run_path(str(AV / "build.py"))["add_audio"](ram, cache)
    install_squashfs_tools(ram, cache)
    package_info = json.loads((AV / "a72-compat-package.json").read_bytes())
    modules = {}
    for path, data in pack.files_in_deb(pack.package_path(package_info, cache, True)):
        name = Path(path).name
        if name in GUEST_MODULES and "/kernel/" in path:
            modules[name] = data
    if set(modules) != set(GUEST_MODULES):
        raise ValueError("QEMU kernel missing one of the checked staging modules")
    for name in GUEST_MODULES:
        ram.add("qemu-modules/" + name, modules[name])
    ram.add("input.cpio", input_cpio)
    install = " ".join("/qemu-modules/" + name for name in GUEST_MODULES)
    init = f"""#!/bin/sh
set -eu
export PATH=/bin:/usr/bin
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
for module in {install}; do insmod "$module"; done
test "$(cat /sys/block/vda/size)" = {DISK_BYTES // 512}
test "$(cat /sys/block/vda/ro)" = 0
mkdir -p /run/tree /mnt
(cd /run/tree && cpio -id < /input.cpio)
chroot /run/tree /bin/busybox --install -s /bin
/usr/bin/mksquashfs /run/tree /run/root.squashfs -noappend -no-xattrs \
 -comp gzip -b 131072 -processors 1 -all-root -all-time 0 -mkfs-time 0 -no-progress
size=$(stat -c %s /run/root.squashfs)
test "$size" -gt 4096
test "$size" -lt {DISK_BYTES}
sha256sum /run/root.squashfs
dd if=/run/root.squashfs of=/dev/vda bs=131072
sync
mount -t squashfs -o ro /dev/vda /mnt
(cd /run/tree && find . -type f | LC_ALL=C sort) > /run/source.files
(cd /mnt && find . -type f | LC_ALL=C sort) > /run/mounted.files
cmp /run/source.files /run/mounted.files
regular_files=0
while IFS= read -r file; do
    cmp "/run/tree/$file" "/mnt/$file"
    test "$(stat -c %a "/run/tree/$file")" = "$(stat -c %a "/mnt/$file")"
    regular_files=$((regular_files + 1))
done </run/source.files
test "$regular_files" -gt 0
test -x /mnt/bin/mount
test -x /mnt/bin/switch_root
/mnt/usr/bin/cleanframe-ui-v4l2 --self-test
echo "CFSQUASH_MOUNT_OK size=$size regular_files=$regular_files"
"""
    if boot_mounted:
        init += """\
umount /dev
umount /sys
umount /proc
exec switch_root /mnt /init
"""
    else:
        init += "poweroff -f\nwhile :; do sleep 3600; done\n"
    ram.add("init", init.encode(), 0o755)
    return gzip.compress(ram.encode(pack.DEFAULT_EPOCH), mtime=0)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, required=True, help="Verified Q60B build with qa-a72-image")
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--qemu", type=Path, required=True, help="Local qemu-system-aarch64 executable")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    base = args.input_dir.resolve()
    out = args.out.resolve()
    qemu = args.qemu.resolve()
    report = json.loads((base / "BUILD.json").read_bytes())
    userspace = (base / "cleanframe/initramfs.cpio.gz").read_bytes()
    kernel_path = base / "qa-a72-image/Image"
    vm_meta = json.loads((base / "qa-a72-image/build-info.json").read_bytes())
    sha = lambda data: hashlib.sha256(data).hexdigest()
    if sha(userspace) != report["cleanframe_userspace"]["initramfs.cpio.gz"]:
        raise ValueError("Q60B userspace artifact mismatch")
    kernel_sha = sha(kernel_path.read_bytes())
    if not qemu.is_file() or kernel_sha != vm_meta["kernel_sha256"]:
        raise ValueError("QEMU executable or checked VM kernel unavailable")
    out.mkdir(parents=True, exist_ok=False)
    packed_guest = build_guest(gzip.decompress(userspace), args.cache.resolve())
    with tempfile.TemporaryDirectory(dir=out) as name:
        tmp = Path(name)
        initrd = tmp / "builder.cpio.gz"
        disk = tmp / "owned-empty-disk.img"
        initrd.write_bytes(packed_guest)
        with disk.open("xb") as stream:
            stream.truncate(DISK_BYTES)
        with socket.socket() as reserve:
            reserve.bind(("127.0.0.1", 0))
            port = reserve.getsockname()[1]
        guest_name = "cleanframe-squashfs-" + uuid.uuid4().hex
        # A blinking kernel cursor could look like a changed page to the pixel check.
        command = [str(qemu), "-name", guest_name, "-machine", "virt,gic-version=3", "-cpu", "cortex-a72",
                   "-m", "512", "-accel", "tcg", "-smp", "2", "-nic", "none",
                   "-no-reboot", "-display", "none", "-monitor", "none", "-serial", "stdio",
                   "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off",
                   "-kernel", str(kernel_path), "-initrd", str(initrd),
                   "-append", "console=ttyAMA0 rdinit=/init loglevel=3 panic=1 vt.global_cursor_default=0",
                   "-global", "virtio-mmio.force-legacy=false",
                   "-drive", f"file={disk},id=scratch,if=none,format=raw",
                   "-device", "virtio-blk-device,drive=scratch", "-device", "virtio-gpu-device"]
        started = time.monotonic()
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT) as guest:
            serial = SerialLog(guest.stdout, started)
            deadline = started + 75
            try:
                with connect_qmp(port, guest, min(deadline, started + 10)) as connection:
                    qmp = Qmp(connection, deadline)
                    if qmp.execute("query-name").get("name") != guest_name:
                        raise ValueError("QMP socket belongs to a different guest")
                    ready = serial.wait(lambda index: next((json.loads(line[11:]) for line in index.lines
                                                           if line.startswith("CFUI READY ")), None),
                                        deadline, "mounted CleanFrame initialization")
                    geometry = (ready["width"], ready["height"])

                    def wait_page(page, frame_page, since=0):
                        state = serial.state(lambda state: state.get("page") == page,
                                             deadline, "mounted UI " + page, since)
                        serial.wait(lambda status: next((event for event in status.events
                            if event["kind"] == "FRAME" and event["data"].get("page") == frame_page
                            and event["data"].get("sequence") == state["sequence"]), None),
                            deadline, "mounted UI frame for " + page)

                    def screenshot(label, previous=None, expected=None):
                        return capture_framebuffer(qmp, tmp / "capture.ppm", out / (label + ".png"),
                                                   geometry, min(deadline, time.monotonic() + 5), previous,
                                                   expected_sha=expected, stable_samples=2)

                    wait_page("home", 0)
                    home = screenshot("home")
                    cursor = serial.cursor()
                    guest.stdin.write(b"settings\n")
                    guest.stdin.flush()
                    wait_page("settings", 2, cursor)
                    settings = screenshot("settings", home["sha256"])
                    cursor = serial.cursor()
                    guest.stdin.write(b"home\n")
                    guest.stdin.flush()
                    wait_page("home", 0, cursor)
                    final_home = screenshot("final-home", settings["sha256"], home["sha256"])
                    if final_home["sha256"] != home["sha256"]:
                        raise ValueError("Returned Home scanout does not match the initial Home")
                guest.stdin.write(b"quit\n")
                guest.stdin.flush()
                guest.wait(timeout=max(1, deadline - time.monotonic()))
            finally:
                if guest.poll() is None:
                    guest.kill()
                    guest.wait()
                serial.reader.join(2)
                log = "\n".join(serial.lines) + "\n"
                (out / "serial.log").write_text(log, encoding="utf-8")
        markers = [line for line in log.splitlines() if line.startswith("CFSQUASH_MOUNT_OK size=")]
        if len(markers) != 1:
            raise ValueError("Guest did not reach the SquashFS mount check; see serial.log")
        verified = re.fullmatch(r"CFSQUASH_MOUNT_OK size=([0-9]+) regular_files=([0-9]+)", markers[0])
        if not verified:
            raise ValueError("Invalid mounted filesystem verification marker")
        length, regular_files = map(int, verified.groups())
        if (guest.returncode or not 4096 < length < DISK_BYTES or regular_files < 1 or '"ok":true' not in log
                or "CLEANFRAME_ROOT_READ_ONLY squashfs" not in log or "CLEANFRAME_UI_EXIT status=0" not in log):
            raise ValueError("Guest did not verify both the extant userspace and mounted filesystem")
        with disk.open("rb") as stream:
            data = stream.read(length)
        if data[:4] != b"hsqs" or struct.unpack_from("<H", data, 20)[0] != 1:
            raise ValueError("Expected gzip SquashFS superblock")
        digest = sha(data)
        if digest + "  /run/root.squashfs" not in log:
            raise ValueError("Guest and host SquashFS hashes differ")
        (out / "rootfs.squashfs").write_bytes(data)
        summary = {"qemu_root_filesystem_mount_verified": True, "compression": "gzip",
                   "size": len(data), "sha256": digest, "viewer_self_test_executed": True,
                   "regular_files_verified_for_bytes_and_mode": regular_files,
                   "normal_init_started_after_switch_root": True, "normal_ui_rendered_home": True,
                   "visible_settings_differs_from_home": True, "visible_home_matches_after_return": True,
                   "visible_output": {"home": home, "settings": settings, "final_home": final_home},
                   "qemu_kernel_sha256": kernel_sha,
                   "source_initramfs_sha256": sha(userspace), "physical_tv_access": False,
                   "stock_q60b_kernel_boot_verified": False}
        (out / "result.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(summary))


if __name__ == "__main__":
    main()
