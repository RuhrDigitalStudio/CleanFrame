# Optional generic Linux capture viewer

The normal `cleanframe-ui` target remains the QEMU simulation. Build the distinct
`cleanframe-ui-v4l2` target with `make cleanframe-ui-v4l2`; use a Linux ARM cross
compiler and `LDFLAGS=-static` for an ARM RAM image. Equivalently compile
`cleanframe-ui.c capture-v4l2.c` with `-DCLEANFRAME_V4L2`. Optional control source
files can be added using `CONTROL_SOURCES=...`.

`cleanframe-ui-v4l2 --live --capture1 /dev/video0 --capture3 /dev/video1`
creates two explicit logical mappings. `--capture` aliases `--capture1`.
`--live` alone displays unconfigured sources; it never probes devices. Home and
Settings stop and close the active capture; selecting a mapped source starts
that explicit device again. Source numbers are UI slots, not discovered Samsung
HDMI ports. A camera or vivid test driver is not evidence of physical HDMI input.

The backend uses Linux V4L2 single-planar VIDEO_CAPTURE, STREAMING and MMAP UAPI.
It accepts progressive YUYV, RGB24/BGR24 and the eight explicit 8-bit RGB32
formats: XBGR32/ABGR32, BGRX32/BGRA32, RGBX32/RGBA32 and XRGB32/ARGB32, with
bounded dimensions/stride/buffer sizes. Alpha and undefined padding bytes are
discarded; output is opaque `0x00RRGGBB`. XBGR32 (`XR24`, B,G,R,X in memory)
uses a direct little-endian word load with its high byte cleared. These are
[V4L2 byte orders](https://docs.kernel.org/userspace-api/media/v4l/pixfmt-rgb.html),
which differ from DRM word-order names. A supported current RGB32 format needs
no packing change. If packing is unsupported, the backend tries and sets YUYV
once, then re-reads `G_FMT` and validates the actual returned geometry/format.
REQBUFS, QBUF and STREAMON/OFF configure only the explicitly selected capture
stream. There are no EDID, CEC, HDMI routing, media graph or register operations.
MJPEG/H.264, multi-planar buffers, interlacing, HDR and BT.2020 are unsupported.
An HDMI capture device needs its real Linux driver and supported output format.
The output uses `/dev/fb0`; on a DRM/KMS host this requires fbdev emulation and a
working modeset. The current QEMU kernel does not by itself provide HDMI capture.

When the active driver supports `V4L2_EVENT_SOURCE_CHANGE` for its current
input, the viewer handles `POLLPRI` before reading another frame. A resolution
event retires the old capture buffers and audio route. The next open queries
the detected DV timing, applies a changed timing before allocating buffers,
and reads the format again. An unchanged timing still gets a fresh stream.
Drivers without the optional event API keep the existing frame watchdog.
[Linux DV timings](https://docs.kernel.org/userspace-api/media/v4l/dv-timings.html)

Missing device, unsupported format, stream errors and absent frames leave Home
navigation available. Frames older than 2 seconds are hidden instead of labelled
current. While the source remains selected, transient failures retry with a
500 ms to 5 second backoff; the initial frame has a 5 second budget. Home,
Settings and exit cancel retries. Invalid configuration/unsupported formats
require a new selection after correction.
No shell command is executed and headless capture is rejected before device I/O.

Optional linked callbacks are weak symbols:

* `int cf_linux_volume_action(int action)` accepts +1/-1/0 for up/down/mute,
  returns0 when accepted or negative errno. No retry or synthetic level follows.
* `int cf_linux_volume_read(int *percent, int *muted)` returns0 only for a
  receiver-reported numeric0..100 and independently reported mute bit; otherwise
  negative errno. It only reads a cache. Missing/unknown status stays unknown,
  including a muted reply with unknown numeric level.
* `int cf_linux_brightness(int new_percent)` reads for-1 or writes0..100 and
  returns a verified actual percent or negative errno. Live Settings exposes
  this picture control when configured.
* `void cf_linux_audio_route(int hdmi_port)` receives1 or3 once after the first
  valid frame of an opened source, and0 at stop/switch/Home/Settings/error/loss
  or exit. The module must do nothing unless endpoints are explicitly supplied.
  This callback is independent of CEC volume control.

Current live frames aspect-fit the full physical framebuffer with black
letterboxing. Header, source labels and navigation hints appear on Home or the
missing-image screen; valid video has only an on-demand volume overlay. Source
names Apple TV and Switch / Wii identify the configured logical mappings, not
automatic device identification. Home, Settings and source switches stop audio
and release capture before emitting the new page state or drawing its frame.

The optional `targets/linux-av/controls.c` backend uses only the explicitly
configured `CLEANFRAME_CEC=/dev/cecN`. The existing adapter must already have the
TV logical address; this code never configures its address or adapter mode. A
separate worker coalesces audio-status requests until250ms after key activity,
sends one GIVE_AUDIO_STATUS and handles the kernel's separate asynchronous
transmit completion and REPORT_AUDIO_STATUS reply using its sequence. The
350ms CEC response timeout has a900ms userspace read bound with50ms cancellation
checks. No status wait holds the key mutex or delays a key worker. New accepted
keys invalidate older status results; cache values expire after4seconds.
No response, NACK, abort, invalid address/opcode, or reserved numeric101..127
produces an invented level. An accepted key still means accepted for sending,
not evidence that the receiver changed its volume. This tests the Linux CEC
protocol; it does not establish that a specific Sonos/ARC/eARC setup supports it.
See the Linux kernel [CEC receive](https://docs.kernel.org/userspace-api/media/cec/cec-ioc-receive.html)
and [CEC modes](https://docs.kernel.org/userspace-api/media/cec/cec-ioc-g-mode.html) documentation.

The capture converter tests use synthetic bounded pixel fixtures and invalid
paths rejected before open. These tests do not establish hardware capture or
Samsung compatibility. Real V4L2 integration must be reported separately with
the tested driver/device; vivid integration is a Linux driver-path test only.

`capture-format-tests.c` includes the actual capture module with every device
system call replaced by a fixture. Its 256 ARM assertions cover all eight RGB32
byte orders, nonzero alpha/padding, padded and unaligned rows, output/input
bounds, HDR/limited-range rejection, negotiated format readback and normal
open/MMAP/frame/close cleanup. Build with
`cc -std=c99 -O2 -Wall -Wextra -Werror capture-format-tests.c -o capture-format-tests`.
The recorded normal A15/A72 vivid regressions exercise YUYV capture; the new
RGB32 formats have fixture coverage, not a physical HDMI-driver qualification.

`lifecycle-tests.c` includes the actual UI command/event/render code with mock
capture and audio hooks. It checks stop-before-page-change for serial, evdev,
Home, Settings and source switches, immediate same-source reopening, and full
framebuffer aspect-fit pixels. `check-controls.c` mocks ioctls for CEC status
and key-pair handling. Both are runnable as static ARM programs in the isolated
QEMU runner with `--controls PATH --lifecycle PATH`. Their success does not
claim physical receiver, audio or HDMI capture verification.

## Runtime color format changes

An unsupported color format reaches the existing capture recovery loop with
`ENOTSUP`. The viewer shows **Bildformat inkompatibel** and keeps the selected
source. Reopening follows the same backoff as signal recovery. Home clears
the pending attempt.

The vivid test changes sRGB → BT.2020 → sRGB at 1280 × 720 while the input
remains selected. It checks the kernel's format readback, inactive capture
during BT.2020 and the restored SDR picture. A second change verifies that
Home cancels automatic reopening even after the test driver returns to sRGB.
ARMv7 Linux 5.4.77 and A72 Linux 6.1 both passed. The test exercises format
identification and recovery. HDR scanout on the Q60B remains an open test.
[Linux vivid color controls](https://docs.kernel.org/admin-guide/media/vivid.html#capture-feature-selection-controls) ·
[ARMv7 test](../out/q60b-color-recovery/qa-5477-color/result.json) ·
[A72 test](../out/q60b-color-recovery/qa-a72-color/result.json)

```powershell
py -3.13 -B cleanframe-os/targets/linux-av/check-source-events.py `
  --color-recovery --built-in-av `
  --qemu .local/cf-os-tools/qemu/qemu-system-aarch64.exe `
  --zig .local/cf-os-tools/zig/ziglang/zig.exe `
  --image-dir cleanframe-os/out/q60b-color-recovery/qa-5477-image `
  --evidence-dir cleanframe-os/out/q60b-color-recovery/qa-5477-color-neu
```
