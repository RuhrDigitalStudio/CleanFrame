#ifndef CLEANFRAME_CAPTURE_V4L2_H
#define CLEANFRAME_CAPTURE_V4L2_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define CF_CAPTURE_MAX_BUFFERS 8
#define CF_CAPTURE_MAX_PIXELS (4096U * 2160U)
typedef struct {
    uint32_t width, height, stride, format;
    int bt709, full_range;
} CFCaptureLayout;
typedef struct {
    int fd, streaming;
    bool half_output;
    CFCaptureLayout layout;
    void *maps[CF_CAPTURE_MAX_BUFFERS];
    size_t lengths[CF_CAPTURE_MAX_BUFFERS];
    unsigned count;
    const char *error;
} CFCapture;
int cf_capture_layout_valid(const CFCaptureLayout *layout, size_t bytes);
/* YUYV, RGB24/BGR24 and the eight explicit V4L2 8-bit RGB32 formats.
 * RGB output is always opaque 0x00RRGGBB; source X/alpha is ignored.
 * Accept only colorimetry the 8-bit SDR converter can actually represent.
 * V4L2 enum arguments; no implicit HDR/WCG tone/gamut conversion exists. */
int cf_capture_color_supported(uint32_t format, uint32_t colorspace,
                               uint32_t ycbcr_enc, uint32_t quantization, uint32_t xfer_func);
int cf_capture_convert(const CFCaptureLayout *layout, const uint8_t *input,
                       size_t bytes, uint32_t *rgb, size_t pixels);
/* Exact 2:1 on both axes with the same pixels as scaling after conversion.
 * Source stride and full-frame bounds are still validated. */
int cf_capture_convert_half(const CFCaptureLayout *layout, const uint8_t *input,
                            size_t bytes, uint32_t *rgb, size_t pixels);
void cf_capture_init(CFCapture *capture);
/* Subscribe on the input currently selected on this video fd. */
int cf_capture_subscribe_source_change(int fd);
/* Drain at most eight events from an O_NONBLOCK fd. Returns 1 for a
 * resolution change (including signal loss), 0 for none, or -errno. */
int cf_capture_source_changed(int fd);
/* After endpoint validation and before buffer setup. An unsupported timing
 * API falls back to G_FMT. Returns 0 or -errno, including ENOLINK/ENOLCK. */
int cf_capture_refresh_timings(int fd);
/* Explicit /dev/videoN only; starts single-planar MMAP capture after validation.
 * May negotiate YUYV once if the driver's current format is unsupported;
 * then re-reads the actual format. Driver-confirmed RGB32 needs no S_FMT.
 */
int cf_capture_open(CFCapture *capture, const char *path, bool refresh_timings);
/* 1 converted frame, 0 EAGAIN/driver-marked bad frame, -1 fatal stream error. */
int cf_capture_next(CFCapture *capture, uint32_t *rgb, size_t pixels);
/* Always drops this process's mappings/fd; returns0 or a negative cleanup errno. */
int cf_capture_close(CFCapture *capture);
#endif
