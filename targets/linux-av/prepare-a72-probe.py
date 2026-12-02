"""Create a separate QEMU-only graphics probe initramfs; never execute it here.

No product image is modified. Only normal guest virtio/vivid/ALSA nodes are
available; the QEMU command has no disks, network or device passthrough.
"""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import runpy
import shlex
import stat
import struct

here = Path(__file__).resolve().parent
project = here.parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--base-image", type=Path, required=True)
parser.add_argument("--program", type=Path, required=True, help="Static ARM32 or ARM64 probe ELF")
parser.add_argument("--arg", action="append", default=[], help="One literal probe argument; use --arg=--option")
parser.add_argument("--seconds", type=int, default=12, help="Guest watchdog, bounded to 1..90 seconds")
parser.add_argument("--vivid-cec", action="store_true", help="Separate synthetic HDMI capture/output topology for virtual CEC QA")
parser.add_argument("--built-in-av", action="store_true", help="Use a stripped ARMv7 QA image with built-in A/V")
parser.add_argument("--out", type=Path, required=True)
args = parser.parse_args()
base, output = args.base_image.resolve(), args.out.resolve()
if base == output or base in output.parents:
    raise ValueError("Probe output must be separate from the reference")
if not 1 <= args.seconds <= 90 or len(args.arg) > 32 or any(len(s) > 256 or "\0" in s or "\n" in s for s in args.arg):
    raise ValueError("Probe argument/watchdog bound exceeded")
if args.built_in_av and args.vivid_cec:
    raise ValueError("Built-in A/V probe expects the two capture-only vivid inputs")
pack = runpy.run_path(str(project / "tools/pack_debian.py"))
sha = lambda data: hashlib.sha256(data).hexdigest()
info = json.loads((base / "build-info.json").read_bytes())
raw = (base / "initramfs.cpio.gz").read_bytes()
if args.built_in_av:
    if (info.get("kernel_architecture") != "ARMv7" or info.get("built_in_av") is not True
            or info.get("empty_qa_modules_list") is not True):
        raise ValueError("Expected the stripped ARMv7 QA image")
else:
    if info["kernel_architecture"] != "AArch64" or info["kernel_release"] != "6.1.0-50-arm64":
        raise ValueError("Expected the separate stock A72 COMPAT QA image")
if len(raw) > 64 * 1024 * 1024 or sha(raw) != info["qa_initramfs_sha256"]:
    raise ValueError("Reference changed/oversized")
with gzip.GzipFile(fileobj=io.BytesIO(raw)) as compressed:
    data = compressed.read(256 * 1024 * 1024 + 1)
if len(data) > 256 * 1024 * 1024:
    raise ValueError("Expanded reference exceeds bound")
archive = pack["RamArchive"](); offset = 0
while True:
    if data[offset:offset + 6] != b"070701":
        raise ValueError("Expected generated newc QA archive")
    fields = [int(data[offset + 6 + n * 8:offset + 14 + n * 8], 16) for n in range(13)]
    begin = offset + 110; length, namesize = fields[6], fields[11]
    if not namesize or data[begin + namesize - 1] != 0 or fields[2] or fields[3]:
        raise ValueError("Invalid/non-root generated QA entry")
    name = data[begin:begin + namesize - 1].decode()
    if name == "TRAILER!!!":
        break
    if name != ".":
        pack["safe_name"](name)
    begin = (begin + namesize + 3) & ~3
    if begin + length > len(data):
        raise ValueError("Truncated QA entry")
    archive.entries[name] = (fields[1], data[begin:begin + length], fields[9], fields[10])
    offset = (begin + length + 3) & ~3
if args.built_in_av and (
    "etc/qa-modules" not in archive.entries or archive.entries["etc/qa-modules"][1]
    or any(name == "lib/modules" or name.startswith("lib/modules/") for name in archive.entries)
):
    raise ValueError("Unexpected kernel modules in the stripped ARMv7 QA image")
program = args.program.read_bytes()
if len(program) > 16 * 1024 * 1024 or program[:4] != b"\x7fELF":
    raise ValueError("Expected bounded probe ELF")
machine = struct.unpack_from("<H", program, 18)[0]
if machine == 40:
    pack["require_static_arm"](program, "probe")
elif machine == 183 and program[:6] == b"\x7fELF\x02\x01":
    table = struct.unpack_from("<Q", program, 32)[0]
    size, count = struct.unpack_from("<HH", program, 54)
    if size < 56 or table + size * count > len(program) or any(struct.unpack_from("<I", program, table + n * size)[0] == 3 for n in range(count)):
        raise ValueError("ARM64 probe must have valid static program headers")
else:
    raise ValueError("Probe architecture must be static ARM32 or AArch64")
archive.add("usr/bin/cleanframe-graphics-probe", program, 0o755)
command = " ".join(shlex.quote(s) for s in ["/usr/bin/cleanframe-graphics-probe", *args.arg])
vivid_parameters = ("n_devs=1 node_types=0x101 num_inputs=1 input_types=3 num_outputs=1 output_types=1 allocators=0"
                    if args.vivid_cec else "n_devs=2 node_types=1,1 num_inputs=1,1 input_types=3,3 allocators=0,0")
init = """#!/bin/sh
export PATH=/bin:/sbin:/usr/bin
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /tmp /run
failed=0
while IFS= read -r module; do
    case "$module" in
        */vivid.ko) insmod "$module" %s ;;
        */snd-aloop.ko) insmod "$module" index=0 pcm_substreams=4 ;;
        *) insmod "$module" ;;
    esac || failed=1
done </etc/qa-modules
echo "CFPROBE MODULES result=$failed"
attempt=0
while { [ ! -c /dev/dri/card0 ] || [ ! -c /dev/video0 ]; } && [ "$attempt" -lt 100 ]; do
    sleep 0.05
    attempt=$((attempt + 1))
done
uname -a
cat /sys/class/video4linux/video0/name
readlink /sys/class/drm/card0/device/driver
echo 'CFPROBE BEGIN'
status=125
if [ "$failed" -eq 0 ] && [ -c /dev/dri/card0 ] && [ -c /dev/video0 ]; then
    timeout -s TERM -k 1 %d %s
    status=$?
fi
echo "CFPROBE EXIT status=$status"
poweroff -f
while :; do sleep 3600; done
""" % (vivid_parameters, args.seconds, command)
archive.entries["init"] = (stat.S_IFREG | 0o755, init.encode(), 0, 0)
payload = gzip.compress(archive.encode(pack["DEFAULT_EPOCH"]), mtime=0)
kernel_name = "zImage" if args.built_in_av else "Image"
kernel = (base / kernel_name).read_bytes()
if sha(kernel) != info["kernel_sha256"]:
    raise ValueError("Reference kernel changed")
output.mkdir(parents=True, exist_ok=True)
(output / kernel_name).write_bytes(kernel)
(output / "initramfs.cpio.gz").write_bytes(payload)
result = {"purpose": "Isolated QEMU-only graphics probe; not product or Samsung firmware",
          "kernel_release": info["kernel_release"], "kernel_sha256": sha(kernel),
          "base_initramfs_sha256": sha(raw), "initramfs_sha256": sha(payload),
          "probe_sha256": sha(program), "probe_elf_machine": machine,
          "probe_arguments": args.arg, "guest_watchdog_seconds": args.seconds,
          "vivid_module_parameters": vivid_parameters, "synthetic_cec_topology": args.vivid_cec,
          "built_in_av": args.built_in_av,
          "qemu_run": False, "tv_contact": False, "product_modified": False}
(output / "probe-info.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
print(json.dumps(result))
