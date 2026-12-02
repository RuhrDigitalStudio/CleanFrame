# Optional Cortex-A72 QEMU QA image

This target uses QEMU `virt`, four `cortex-a72` CPUs and 1424 MiB configured
guest memory. It boots stock Debian ARM64 Linux with `CONFIG_COMPAT=y`, then
runs the unchanged ARM32 hardfloat UI, BusyBox and ALSA userspace from a
completed reference QA image. It is not a Samsung board or firmware image.

From the `cleanframe-os` directory:

```sh
python3 targets/linux-av/prepare-a72-qa.py \
  --base-image out/linux-av/qa-image \
  --cache .cache/debian \
  --out out/linux-av-a72-compat/qa-image
```

`a72-compat-package.json` pins the Debian 6.1.176 ARM64 kernel package by SHA256.
The preparer verifies the reference image against its build metadata, replaces
the ARMv7 module tree and `/etc/qa-modules`, and preserves every other entry.
ARM64 module dependencies come from their real ELF64 `.modinfo`; every selected
module must match `6.1.0-50-arm64`. The result records the original UI and image
hashes. It refuses to overwrite the reference or write inside its directory.
No QEMU, device or TV access occurs during preparation.

Output files are `Image`, `initramfs.cpio.gz`, `kernel.config` and
`build-info.json`. Keep the config and build metadata with an optional QA bundle,
along with this script and its package pin. No Samsung firmware, credentials or
TV management programs are needed. The existing A15 reference remains separate.

An example interactive run, only when no other benchmark is active:

```sh
qemu-system-aarch64 -machine virt,highmem=off,gic-version=3 \
  -cpu cortex-a72 -smp 4 -m 1424 \
  -kernel out/linux-av-a72-compat/qa-image/Image \
  -initrd out/linux-av-a72-compat/qa-image/initramfs.cpio.gz \
  -append 'console=ttyAMA0 rdinit=/init loglevel=3 panic=-1 cleanframe.qa=1' \
  -global virtio-mmio.force-legacy=false \
  -device virtio-gpu-device -device virtio-keyboard-device \
  -nic none -serial stdio -monitor none -no-reboot
```

The ARM32 executable passed the virtual capture, input and audio tests on this
CPU profile. The integration run checked 20 conditions and captured both
sources and the return to Home. [A72 integration result](../../out/linux-av-a72-compat/verified/result.json)
The QEMU CPU reports part `0xd08` revision 3; the saved TV reports revision 0.
The guest kernel is ARM64 6.1, whereas the TV kernel is ARM32 5.4.77. At `-m 1424`,
the initial proof reported `MemTotal: 1399656 kB`, not the TV's `1457796 kB`.
Kernel reservations and emulator scheduling differ. TCG timings do not predict
the TV's panel, GPU, HDMI/eARC initialization or actual boot speed.
