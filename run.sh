#!/usr/bin/env bash
# Emulated QEMU virt only: no disks, NICs, host shares or physical passthrough.
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
mode=buildroot
images=
headless=0
qemu=${QEMU_SYSTEM_ARM:-qemu-system-arm}
memory=256
cpus=2
extra=
serial_log=
while (($#)); do
    case "$1" in
        --mode) mode=$2; shift 2 ;;
        --image-dir) images=$2; shift 2 ;;
        --qemu) qemu=$2; shift 2 ;;
        --headless) headless=1; shift ;;
        --memory) memory=$2; shift 2 ;;
        --smp) cpus=$2; shift 2 ;;
        --append) extra=$2; shift 2 ;;
        --serial-log) serial_log=$2; shift 2 ;;
        --help|-h)
            echo 'Usage: run.sh [--mode debian|buildroot] [--image-dir DIR] [--headless] [--qemu PATH] [--serial-log FILE]'
            echo 'QEMU generates the ARM virt device tree. Serial input remains available with --headless.'
            exit 0 ;;
        *) echo "Unknown run argument: $1" >&2; exit 2 ;;
    esac
done
case "$mode" in debian|buildroot) ;; *) echo 'Invalid image mode' >&2; exit 2 ;; esac
images=${images:-"$project/out/$mode"}
[[ -r "$images/zImage" && -r "$images/initramfs.cpio.gz" ]] || { echo "Build images first: $images" >&2; exit 1; }
[[ "$memory" =~ ^[0-9]+$ && "$cpus" =~ ^[1-8]$ ]] || { echo 'Invalid memory/CPU count' >&2; exit 2; }
command -v "$qemu" >/dev/null || { echo "QEMU executable unavailable: $qemu" >&2; exit 1; }
args=(-machine virt,highmem=off,gic-version=2 -cpu cortex-a15 -accel tcg
    -global virtio-mmio.force-legacy=false
    -m "$memory" -smp "$cpus" -kernel "$images/zImage" -initrd "$images/initramfs.cpio.gz"
    -append "console=ttyAMA0,115200 rdinit=/init loglevel=3 panic=-1 $extra"
    -device virtio-gpu-device -device virtio-keyboard-device -nic none -monitor none -no-reboot)
if [[ "$headless" == 1 ]]; then args+=(-display none); fi
if [[ -n "$serial_log" ]]; then
    [[ "$serial_log" != *,* ]] || { echo 'Serial log path cannot contain commas' >&2; exit 2; }
    args+=(-chardev "stdio,id=cfserial,signal=off,logfile=$serial_log" -serial chardev:cfserial)
else
    args+=(-serial stdio)
fi
exec "$qemu" "${args[@]}"
