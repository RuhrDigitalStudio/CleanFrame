# Reverse DMA-BUF testing in QEMU

`check-reverse-prime.c` is a QEMU-only experiment. It requires an isolated `virt` guest with `virtio_gpu`, vivid configured with `allocators=0`, one virtual display connector and the verified `6.1.0-50-arm64` kernel.

Linux 6.1.176 virtio-gpu rejects imports of foreign PRIME buffers with `ENODEV`. Its own shmem buffers provide `vmap` and `vunmap`, and vivid can write into an exported DRM buffer through `vb2_vmalloc`. [virtio PRIME](https://github.com/gregkh/linux/blob/v6.1.176/drivers/gpu/drm/virtio/virtgpu_prime.c) · [virtio shmem](https://github.com/gregkh/linux/blob/v6.1.176/drivers/gpu/drm/virtio/virtgpu_object.c) · [vb2-vmalloc](https://github.com/gregkh/linux/blob/v6.1.176/drivers/media/common/videobuf2/videobuf2-vmalloc.c)

The probe creates three linear 32-bit KMS dumb buffers, exports DMA-BUF descriptors, and passes them to `V4L2_MEMORY_DMABUF`. DRM XRGB8888 maps to V4L2 XBGR32 on this little-endian configuration. The driver must confirm the requested format, dimensions and pitch. The [shared queue](../../ui/v4l2-dmabuf-queue.h) validates the index, descriptor and bounds and rejects duplicate queues. The caller retains its descriptors, timings and formats. It returns a displayed buffer only once DRM confirms replacement. [V4L2 buffer exchange](https://docs.kernel.org/userspace-api/media/v4l/vidioc-qbuf.html)

## Build and run

From this directory with an ARM cross-compiler:

```sh
arm-linux-gnueabihf-gcc -std=c99 -O2 -Wall -Wextra -Werror -static \
  -I qa-drm-uapi-v6.1 check-reverse-prime.c -o check-reverse-prime
```

Alternatively use `zig cc -target arm-linux-musleabihf -mcpu=cortex_a15` with the same build flags. The three vendored DRM UAPI headers retain their original provenance and notices. `--info` and `--self-test` operate without device access.

| CLI | Kernel flags | Operation |
| --- | --- | --- |
| `--qa-kms-export-vivid-once` | `cleanframe.reverse_prime_qa=1` | Export, capture and check shared data |
| `--qa-query-modes` | QA flag | Read timing capabilities and DRM modes |
| `--qa-kms-export-vivid-scanout-once` | QA plus `cleanframe.reverse_prime_scanout=1` | Show up to three captured buffers on the virtual CRTC |
| `--qa-kms-export-vivid-scanout-1080p-once` or `--qa-kms-export-vivid-scanout-2160p-once` | QA plus scanout | Hold three captured frames at the requested size |
| `--qa-stream-1080p-5s` or `--qa-stream-2160p-5s` | QA, scanout and `cleanframe.reverse_prime_stream=1` | Measure up to five seconds or 180 matching completed flips |
| `--qa-stream-2160p-60s` | Same three flags | Measure up to 60 seconds or 3,600 matching completed flips |

The probe checks guest identity, kernel version, process privileges and both virtual drivers before exercising `/dev/dri/card0` and `/dev/video0`. Use a separate bounded guest controller. The probe must run outside PID 1.

## Evidence and limits

The initial guest run confirmed three exported buffers and identical contents in both mappings, with all 576 sampled pixels changed from the fill value and eight RGB color groups. The held-frame run confirmed three different visible QMP captures at both 1080p and UHD. It enumerates the corresponding progressive capture timings and accepted DRM modes and restores the original CRTC, timing and capture state before releasing the test buffers.

Streaming uses the lifecycle `QUEUED → HELD → PENDING → DISPLAYED`. The [DRM event parser](../../ui/drm-flip-events.h) validates the whole event buffer and requires a complete flip event with the matching CRTC and cookie before requeueing the previous buffer. The measurements discard three warm-up flips and count only matching completions in the time window. They sample 576 pixels per frame and count sequence gaps, duplicates and timing jitter separately. [DRM events](https://docs.kernel.org/gpu/drm-uapi.html)

| Synthetic input | Measured window | Matching completions per second |
| --- | ---: | ---: |
| 1920 × 1080 | 3.000280400 s | 59.99439 |
| 3840 × 2160, first run | 2.991715600 s | 60.16615 |
| 3840 × 2160, second run | 3.003109696 s | 59.93787 |

Each short run reached 180 measured completions, with no sequence gaps or duplicates after warm-up. Stricter one-period flip thresholds were exceeded 56, 60 and 52 times respectively. The subsequent 60-second UHD run measured 3,594 matching completions, or 59.9/s, with 17 sequence gaps, 11 duplicates and 25 capture intervals over 1.5 frame periods. All pending completions were resolved, the original state was restored and QEMU exited normally.

These measurements count virtual driver events. The path avoids a user-space capture-to-framebuffer copy, while vivid still generates pixels on the CPU and virtio transfers the buffer to the host. The results characterize this synthetic workload. Physical display timing, HDR, HDCP and the Nike-L hardware path need separate testing.
