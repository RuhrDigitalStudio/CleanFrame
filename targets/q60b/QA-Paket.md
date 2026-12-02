# CleanFrame für ARMv7-QEMU

Das Paket enthält den geprüften CleanFrame-Build, seinen Vorgänger als
Rückweg, einen generischen Linux-5.4.77-Kernel sowie die Bild- und
Prüfprotokolle. Es ist für den Emulator vorgesehen. Der Start und die
Wiederherstellung am Samsung Q60B stehen aus.

Aus dem entpackten Ordner `CleanFrame-OS` mit installiertem QEMU starten.

```powershell
$build = 'out/q60b-inventory-startup'
qemu-system-arm -machine virt,highmem=off,gic-version=2 -cpu cortex-a15 `
  -accel tcg -m 512 -smp 2 -nic none -no-reboot `
  -kernel "$build/qa-5477-image/zImage" `
  -initrd "$build/cleanframe/initramfs.cpio.gz" `
  -global virtio-mmio.force-legacy=false `
  -device virtio-gpu-device,xres=1280,yres=800 -device virtio-keyboard-device `
  -append 'console=ttyAMA0 rdinit=/init vt.global_cursor_default=0'
```

Die Quellenübersicht ist mit der Tastatur bedienbar. Für den geprüften
SquashFS-Rückweg liegen beide Abbilder unter `out/` samt Prüfnachweisen.
Der Test für virtuelles HDMI und Audio nutzte das separate Initramfs unter
`qa-5477-image`.
