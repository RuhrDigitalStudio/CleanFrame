# CleanFrame OS

CleanFrame OS runs a native ARMv7 viewer that draws directly through fbdev or DRM/KMS. Its Linux A/V build uses configurable V4L2, ALSA and CEC interfaces.

## Run on a PC

On Windows, install Python 3.13 with the `py` launcher. Use an existing QEMU installation or install 7-Zip so the launcher can extract its verified QEMU download. Run from the repository root:

```bat
Start-CleanFrame.cmd
```

Set `QEMU_ARM` to use a specific `qemu-system-arm.exe`. Run `Start-CleanFrame.cmd smoke` for the automated UI check. The Windows demo simulates HDMI and sound.

On Linux, use a checkout path without spaces and install Python 3, Git, GNU make, the Buildroot host dependencies and `qemu-system-arm`. The first build downloads the pinned Buildroot sources and ARM toolchain.

```sh
bash build.sh --mode buildroot
bash run.sh --mode buildroot
```

Select a source or setting with the arrow keys and Enter. Press **Home** or **H** for the source menu. Use **Esc** to leave an edit, **+**, **−** and **M** for volume and mute, and **P** to toggle the simulated HDMI signal in the demo.

## Test the Linux video and audio paths

Use Python 3, a cross-compiler that can statically link ARM hard-float binaries and QEMU. The build also accepts `--zig PATH`. V4L2 Vivid supplies both test video inputs and ALSA Loopback supplies the PCM endpoints.

```sh
python3 targets/linux-av/build.py --test-vivid
python3 targets/linux-av/check-vivid.py --qemu qemu-system-arm
```

Builds go to `out/`. The guest uses a RAM filesystem and resets its settings at shutdown. On Windows, `Start-AV-Test.cmd` opens an existing A/V test image.

![CleanFrame OS picture settings in QEMU](images/os-bild.png)

[Sound settings](images/os-ton.png) · [Virtual HDMI input](images/os-hdmi.png) · [UI build details](../ui/README.md) · [A/V configuration](../targets/README.md)

## Samsung Q60B

The [Q60B board status](../targets/q60b/README.md) lists the required hardware support and open boot, eARC and recovery checks. QEMU is the documented OS installation and test route at this stage.
