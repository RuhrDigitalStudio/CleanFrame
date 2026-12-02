# Renderer performance and capability limits

This is a Linux software capture/rendering pipeline, not a verified Samsung
panel driver. No TV access or HDCP experiment is part of this verification.

## Actual current capabilities

- `ui/capture-v4l2.c` accepts progressive single-planar MMAP capture, YUYV8,
  RGB24/BGR24 and the eight explicit 8-bit RGB32 formats (XBGR32/ABGR32,
  BGRX32/BGRA32, RGBX32/RGBA32, XRGB32/ARGB32), up to 4096×2160. It discards
  alpha/padding and produces opaque RGB. It reads the driver's selected format; it does
  not request or verify a 60Hz capture interval. Unsupported packing can be
  negotiated to YUYV once, after rejecting unsupported input colorimetry.
  The negotiated result is re-read using G_FMT before buffer allocation.
- Conversion is CPU-based, producing an intermediate 32-bit RGB surface. There
  is no DMA-BUF/DRM video-plane scanout in this path.
- The framebuffer renderer uses the existing framebuffer geometry, 16-bit or
  32-bit packed pixels, at most8bits per color component. It does not configure
  a physical output mode or obtain a hardware-present/vblank fence. A written
  RAM framebuffer is not proof of panel presentation or tear-free60Hz.
- HDR/PQ, BT.2020/P3, unsupported transfer functions/matrices and limited-range
  RGB are now rejected instead of silently interpreting them as supported SDR.
  `check-capture-color.c` has15 pure regression cases, including DEFAULT+BT.2020
  and REC709+PQ. This is rejection, not tone mapping, HDR output or gamut support.
- V4L2 `buffer.sequence`/driver timestamps are not currently exposed as dropped
  frame measurements. Frame-rate capability and observed input drops remain
  unknown unless independently measured; no drop count is invented from60Hz.
- The renderer does not authenticate/decrypt protected HDMI. A capture driver
  accepting a pixel format does not establish a working HDCP input path.
- Audio is a separate ALSA route. The standard PCM route requests48kHz/S16_LE;
  optional explicitly configured6/8-channel PCM or exact IEC958 subframe relay
  do not prove receiver negotiation, eARC, Atmos/MAT decoding or A/V sync.

## Reproducible CPU/memory pipeline benchmark

The archived baseline/candidate timing comparison below used the previous
YUYV capture-conversion path and its recorded source hashes. The later RGB32
support has separate correctness fixtures and normal YUYV regression tests;
no new RGB32 performance measurement or speedup is claimed by this change.

`bench-renderer.c` calls the actual `cf_capture_convert` and `render`. The ARM
build includes the complete production UI translation unit under a renamed
`main`; the actual UI entrypoint is never called and no device is opened.
Full-resolution patterned8-bit source surfaces feed a guarded RAM framebuffer.
The source stimulus changes every frame. Pixel samples, x/y offsets and row
padding are checked after every completed frame.

Three cases are separate:1920×1080→1920×1080,3840×2160→3840×2160 and
1920×1080→3840×2160. Default output is XRGB8888 (high byte0). `--alpha8` tests
ARGB8888, `--bpp16` RGB565, and `--format rgb24` the packed RGB capture path.

```sh
python3 build-renderer-bench.py --source-dir ../../ui \
  --out-dir /new/arm-build --zig /path/to/zig
# Execute inside the separately scheduled disposable ARM guest:
/usr/bin/bench-renderer --milliseconds 2000
# One case only, separately bounded by the parent:
/usr/bin/bench-renderer --case 2 --milliseconds 2000 --frames 8
```

The build manifest records source/compiler command/binary hashes. `CFPERF
RESULT` records actual completed conversions, RAM writes, verified frames,
elapsed/conversion/render times, nearest-rank p95 and per-frame60Hz deadline
overruns. Frame count and elapsed time are independently reported. Very small
ARM samples must be reported as such, not presented as sustained qualification.
The inner time budget is checked between frames; an external watchdog must
bound an unusually slow frame. The parent owns all QEMU runs to avoid contention.

`measured_capture_drops:null` is intentional: this is an in-memory workload,
with no input producer to drop frames. Deadline overruns are measured CPU work
above16.67ms, not physical input losses. All records say `physically_shown:false`.

## Optional host isolation

```sh
python3 build-renderer-bench.py --source-dir ../../ui \
  --out-dir /new/host-build --zig /path/to/zig --host --run-host
```

This mode automatically extracts the unmodified production pure conversion,
draw, packing and render functions and records each function hash. It substitutes
only platform/runtime/error/UI branches, which are outside the exercised valid
video/no-overlay path. It is explicitly a host hot-path test, not the complete
UI translation unit, a V4L2 device test or a TV speed measurement.

Windows single-pass2s/case results in `out/linux-av/perf-host-*-final/result.json`:

| Source→RAM output | Baseline verified frames / fps | Candidate verified frames / fps | Candidate p95 |
| --- | ---: | ---: | ---: |
|1080p→1080p|163 /81.26|482 /240.70|4.53ms|
|4K→4K|37 /18.26|106 /52.72|22.55ms|
|1080p→4K|48 /23.76|157 /78.50|14.07ms|

These are desktop CPU measurements with no affinity or thermal qualification.
The candidate4K case exceeded16.67ms in96/106 iterations: it does not qualify
4K60, even on this host. Separate quick ARGB8888/RGB565/RGB24 cases also passed
all guarded pixel checks. ARM/QEMU rates are recorded separately by the parent.

## 4K CPU-copy budget

For3840×2160 YUYV input to32-bit output, an ideal direct path must at least
read16.59MB of capture data, write33.18MB RGB, read33.18MB RGB and write33.18MB
output per frame:116.12MB/frame or6.97GB/s at60Hz of logical accesses. Real
traffic depends on cache/write allocation, DMA and framebuffer mapping.
Scaling, intermediate surfaces and clears add work; these numbers are a derived
lower bound, not a measured DRAM bandwidth counter.

The archived baseline additionally cleared the canvas twice and copied/scaled
through it, approximately30logical bytes/pixel (14.93GB/s at4K60) before cache
effects. The candidate avoids the canvas for matching geometry/no overlay and
uses scanline operations where pixel layouts permit them. This is a material
software-path optimization; physical4K60 still needs suitable capture/scanout
drivers and likely a hardware video-plane path rather than this CPU budget.

## YUYV pixel-pair conversion

The converter now calculates the shared chroma contributions once per
two neighbouring YUYV pixels. The selected BT.601 or BT.709 coefficients and
range are fixed for the frame. Independent checks cover all four combinations,
clipping at the channel boundaries, uneven row padding and unaligned input.
[Linux YUYV layout](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-packed-yuv.html)

The A72 virtual-machine comparison held the UI, kernel, compiler and RAM
framebuffer fixture constant and alternated the conversion variants over
two passes of three seconds per case. The median throughput improved as
follows.

| Source → RAM output | Previous | Pixel-pair converter |
|---|---:|---:|
| 1080p → 1080p | 24.33 fps | 29.85 fps |
| 4K → 4K | 5.46 fps | 7.78 fps |
| 1080p → 4K | 11.52 fps | 13.17 fps |

All 308 candidate frames passed the guarded pixel checks. The measured
software path still exceeded 16.67 ms per frame in every case. The Q60B
hardware video plane has its own output path and was outside this benchmark.
[Run records and build hashes](../../../.local/cf-os-tools/dec02-pair-abba/result.json)

## Exact doubling

For exact 2× scaling on both axes, the renderer expands each source row once
and reuses it for the next destination row. The pixel test matches the
general coordinate formula across 4,096 geometries. It also checks a whole
1920 × 1080 frame in a 3841 × 2160 destination to verify the black extra column.

The confirmation run on the same A72 kernel improved median throughput for
1080p → 4K from 12.71 to 17.68 frames/s, about 39%. Median run p95 dropped from
83.16 to 61.39 ms per frame. Results for unchanged source and destination sizes
varied between runs. This is a measurement of the software renderer in QEMU.
[First measurement](../../../.local/cf-os-tools/dec02-scale2-abba/result.json) ·
[Confirmation](../../../.local/cf-os-tools/dec02-scale2-confirm/result.json)

## Exact halving during capture conversion

For an input twice the display width and height, the software viewer converts
the top-left sample of each 2 × 2 block. This matches the former
nearest-neighbor output pixel for pixel. The converter still validates the
entire input buffer and keeps the original V4L2 timing, format and stride.
The 4K → 1080p conversion buffer drops from 33,177,600 to 8,294,400 bytes.
A clean frame can go straight to presentation. Overlays use the separate
canvas. Other geometries retain the general scaling path.

The paired A72/QEMU test ran one ARM binary in full, half, half, full order.
The input was synthetic 8-bit BT.709 limited-range YUYV. Output pixels
matched the independent full-frame reference. The median throughput rose
from 7.40 to 21.07 frames/s. The median of run p50 processing times fell
from 137.07 to 47.87 ms. These measurements cover the software path in a
virtual RAM framebuffer. The test inspected 45 full-path and 128 half-path
frames during the timed runs.
[Paired measurement](../../out/q60b-half-scale-fused/renderer-abba/result.json)

The production viewer also consumed a real vivid stream at 3840 × 2160 in
ARMv7 Linux 5.4.77. The 1920 × 1080 scanout showed its image. After a change
to 800 × 600 the viewer reopened capture and displayed the expected side
margins. The loss, restoration and Home checks passed.
[ARMv7 integration and screenshots](../../out/q60b-half-scale-fused/qa-5477-half-scale/result.json)

```powershell
py -3.13 -B cleanframe-os/targets/linux-av/build-renderer-bench.py `
  --source-dir cleanframe-os/ui --zig .local/cf-os-tools/zig/ziglang/zig.exe `
  --out-dir .local/cf-os-tools/half-scale-benchmark-neu
py -3.13 -B cleanframe-os/targets/linux-av/run-renderer-bench.py --compare-half-output `
  --qemu .local/cf-os-tools/qemu/qemu-system-aarch64.exe `
  --kernel cleanframe-os/out/q60b-half-scale-fused/qa-a72-image/Image `
  --candidate .local/cf-os-tools/half-scale-benchmark-neu `
  --out cleanframe-os/out/q60b-half-scale-fused/renderer-abba-neu
```
