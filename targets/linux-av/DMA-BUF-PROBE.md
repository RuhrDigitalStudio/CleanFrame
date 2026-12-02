# Isolated V4L2→DRM import/test-only capability probe

`dma-buf-probe.c` is optional diagnostic code, not a production/default renderer.
It uses Linux standard UAPI only and needs no libdrm or proprietary library.
It opens only the two explicitly supplied numeric character-device paths.

```sh
zig cc -target arm-linux-musleabihf -mcpu=cortex_a15 -std=c99 \
  -D_DEFAULT_SOURCE -O2 -static -Wall -Wextra -Werror \
  dma-buf-probe.c -o dma-buf-probe-arm
./dma-buf-probe-arm --self-test
./dma-buf-probe-arm --capture /dev/video0 --drm /dev/dri/card0
```

Use a separate disposable Linux test environment with explicitly owned capture
access. The process has a6s alarm, checked between/interrupted syscalls; an
independent outer12s watchdog is still required for a non-interruptible driver.
No device path is guessed or scanned. No `SET_MASTER`, lease, source switch,
capture `S_FMT`/`STREAMON`, page flip or real atomic commit exists in this code.
Opening a free primary DRM node can make the fd its implicit master; the probe
never displaces an existing master and does not request master privileges.

## Exact stages

1. Read capture capabilities/current single-planar format. Accept linear packed
   progressive YUYV, V4L2 XBGR32 or V4L2 XRGB32 with bounded size/pitch.
2. Read DRM planes/formats using per-fd universal/atomic client capabilities.
3. Allocate this capture fd's two MMAP buffers, query index0 and export it using
   `VIDIOC_EXPBUF` with `O_CLOEXEC|O_RDWR`. No content is captured or CPU-mapped.
4. Import that fd with `DRM_IOCTL_PRIME_FD_TO_HANDLE` into this DRM fd.
5. Add an owned framebuffer with exact pitch/offset0 and explicit LINEAR
   modifier; lack of modifier support is an explicit refusal, with no fallback.
6. Select a currently active CRTC and a plane advertising the matching format
   and CRTC mask. Obtain all ten plane property IDs from the kernel.
7. Submit only `DRM_MODE_ATOMIC_TEST_ONLY`, without `ALLOW_MODESET`, using that
   existing CRTC/mode and this owned framebuffer. Never apply the state.
8. Remove only the new framebuffer, close only the imported GEM handle and DMA
   fd, release this fd's capture buffers and close the two owned device fds.

Format names differ between V4L2 byte order and DRM little-endian word order:

| V4L2 packing | DRM packing | Memory bytes |
| --- | --- | --- |
|YUYV|YUYV|Y0 U0 Y1 V0|
|XBGR32|XRGB8888|B G R X|
|XRGB32|BGRX8888|X R G B|

Only this explicit allowlist is accepted. No 10-bit/HDR, multi-planar, tiled,
compressed or protected-content mapping is inferred. Successful `ADDFB2` alone
does not prove a compatible plane. Successful TEST_ONLY would validate only the
proposed configuration; it would not show pixels, exercise buffer fences, prove
physical HDMI or measure refresh rate.

## Output/QA

`CFZC STAGE` reports each reached step and errno. `CFZC PLANE` records actual
plane IDs/CRTC masks/fourcc lists. `CFZC RESULT` records export/import/framebuffer
and TEST_ONLY outcomes separately, plus cleanup and false flags for streaming,
real modeset, physical display and protected content. Exit0 means TEST_ONLY was
accepted; exit3 means an unavailable/refused capability; exit1 cleanup failure;
exit2 invalid arguments. A later failure must not be reported as generic support.

`check-dma-buf-probe.c` includes the actual production probe with all device
operations replaced. It tests success and seven refusals, checking one TEST_ONLY
call at most, exact flags/property values, no real-commit/master/streaming ioctl,
and matching ownership/cleanup on every branch. Build it with the same compiler
flags. It has no device I/O; marker `CFZCQA RESULT` is independent of real-driver
capability evidence.

## Actual isolated ARM result

On the Debian6.1.176 A72 QEMU reference guest, recorded in the packaged
[capture-buffer export evidence](../../out/linux-av/verified/messungen/a72-dmabuf-export.json):

- vivid1280×720 YUYV, pitch2560: allocated/exported successfully.
- virtio-gpu PRIME import: errno19 (`ENODEV`), process exit3.
- Primary plane advertised XR24 only; cursor advertised AR24. Neither listed
  the current YUYV capture format.
- No framebuffer was added; TEST_ONLY was not reached. Cleanup succeeded.
- No capture stream or real display operation started; no TV was contacted.

This agrees with the exact reference kernel's virtio import implementation,
which rejects foreign scatter-gather imports. Thus this driver pair cannot
establish the proposed direct path. This result is specific to the tested
kernel/drivers, not a universal conclusion about Linux or physical TV hardware.

The separate [reverse-direction capability evidence](../../out/linux-av/verified/messungen/a72-dmabuf-reverse.json)
is packaged alongside it. Each record describes its own reached stages; the
existence of either file is not a successful physical-display claim. Original
scratch images, extracted driver sources and raw logs stay outside the release.

Primary references:

- [V4L2 EXPBUF contract](https://docs.kernel.org/userspace-api/media/v4l/vidioc-expbuf.html)
- [V4L2 RGB memory ordering](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-rgb.html)
- [DRM UAPI, master ownership and TEST_ONLY](https://docs.kernel.org/gpu/drm-uapi.html)
- [Exact reference-kernel virtio import implementation](https://github.com/gregkh/linux/blob/v6.1.176/drivers/gpu/drm/virtio/virtgpu_prime.c)
