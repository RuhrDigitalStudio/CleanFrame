# ARMv7 QEMU test package

The local test package contains a generic Linux 5.4.77 kernel, a current CleanFrame image, a prior read-only fallback image and emulator test evidence. The source checkout provides the procedures and code for building and checking the images.

From the extracted `CleanFrame-OS` directory with QEMU installed:

```powershell
$build = 'out/q60b-input-first-regression'
qemu-system-arm -machine virt,highmem=off,gic-version=2 -cpu cortex-a15 `
  -accel tcg -m 512 -smp 2 -nic none -no-reboot `
  -kernel "$build/qa-5477-image/zImage" `
  -initrd "$build/cleanframe/initramfs.cpio.gz" `
  -global virtio-mmio.force-legacy=false `
  -device virtio-gpu-device,xres=1280,yres=800 -device virtio-keyboard-device `
  -append 'console=ttyAMA0 rdinit=/init vt.global_cursor_default=0'
```

Use the arrow keys and Enter to open sources and Home or H to return. The separate `qa-5477-image` initramfs is used for virtual HDMI and audio testing.

The local fallback exercises cover an invalid UI font and a viewer startup that stalls after Linux boots. Physical Q60B boot and recovery remain unverified.
