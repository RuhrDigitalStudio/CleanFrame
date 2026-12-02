/* MIT. Generic Linux V4L2 UAPI only; no Samsung, TVS, register or firmware code. */
#define _POSIX_C_SOURCE 200809L
#include "capture-v4l2.h"
#include <time.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <limits.h>

static int ioctl_retry(int fd, unsigned long request, void *argument) {
    int result;
    do { result = ioctl(fd, request, argument); } while (result < 0 && errno == EINTR);
    return result;
}

int cf_capture_subscribe_source_change(int fd) {
    int input;
    if (ioctl_retry(fd, VIDIOC_G_INPUT, &input) < 0) return -errno;
    if (input < 0) return -EPROTO;
    struct v4l2_event_subscription sub = {
        .type = V4L2_EVENT_SOURCE_CHANGE, .id = (uint32_t)input
    };
    return ioctl_retry(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0 ? -errno : 0;
}

int cf_capture_source_changed(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return -errno;
    if (!(flags & O_NONBLOCK)) return -EINVAL;
    int changed = 0;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        struct v4l2_event event = {0};
        if (ioctl(fd, VIDIOC_DQEVENT, &event) < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) break;
            return changed ? changed : -errno;
        }
        if (event.type == V4L2_EVENT_SOURCE_CHANGE &&
            (event.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION))
            changed = 1;
    }
    return changed;
}

static bool same_bt_timings(const struct v4l2_bt_timings *a, const struct v4l2_bt_timings *b) {
    /* Compare the signal geometry, clock and sync. Standards, flags used as
     * metadata, and reserved bytes can differ between QUERY and G. */
    return a->width == b->width && a->height == b->height &&
        a->interlaced == b->interlaced && a->polarities == b->polarities &&
        a->pixelclock == b->pixelclock &&
        a->hfrontporch == b->hfrontporch && a->hsync == b->hsync && a->hbackporch == b->hbackporch &&
        a->vfrontporch == b->vfrontporch && a->vsync == b->vsync && a->vbackporch == b->vbackporch &&
        (!a->interlaced || (a->il_vfrontporch == b->il_vfrontporch &&
            a->il_vsync == b->il_vsync && a->il_vbackporch == b->il_vbackporch &&
            !((a->flags ^ b->flags) & (V4L2_DV_FL_HALF_LINE | V4L2_DV_FL_FIRST_FIELD_EXTRA_LINE))));
}

static bool timings_unavailable(int error) {
    return error == ENOTTY || error == ENODATA || error == EOPNOTSUPP;
}

int cf_capture_refresh_timings(int fd) {
    struct v4l2_dv_timings detected = {0}, configured = {0};
    if (ioctl_retry(fd, VIDIOC_QUERY_DV_TIMINGS, &detected) < 0)
        return timings_unavailable(errno) || errno == EINVAL ? 0 : -errno;
    if (detected.type != V4L2_DV_BT_656_1120) return -ENOTSUP;
    if (!detected.bt.width || !detected.bt.height || !detected.bt.pixelclock ||
        detected.bt.interlaced > V4L2_DV_INTERLACED) return -EPROTO;
    if (ioctl_retry(fd, VIDIOC_G_DV_TIMINGS, &configured) < 0)
        return timings_unavailable(errno) || errno == EINVAL ? 0 : -errno;
    if (configured.type != detected.type) return -ENOTSUP;
    if (same_bt_timings(&detected.bt, &configured.bt)) return 0;
    /* Apply only while the validated capture endpoint has no active queue.
     * G_FMT still supplies the actual storage layout after this ioctl. */
    memset(detected.bt.reserved, 0, sizeof(detected.bt.reserved));
    if (ioctl_retry(fd, VIDIOC_S_DV_TIMINGS, &detected) < 0 && !timings_unavailable(errno))
        return -errno;
    return 0;
}

/* Official byte order, not DRM's word-order naming:
 * https://docs.kernel.org/userspace-api/media/v4l/pixfmt-rgb.html
 * The UI is opaque: alpha/padding bytes are deliberately discarded. */
static int rgb32_offsets(uint32_t format, unsigned *r, unsigned *g, unsigned *b) {
    switch (format) {
    case V4L2_PIX_FMT_XBGR32: case V4L2_PIX_FMT_ABGR32:
        *r = 2; *g = 1; *b = 0; return 1;
    case V4L2_PIX_FMT_BGRX32: case V4L2_PIX_FMT_BGRA32:
        *r = 3; *g = 2; *b = 1; return 1;
    case V4L2_PIX_FMT_RGBX32: case V4L2_PIX_FMT_RGBA32:
        *r = 0; *g = 1; *b = 2; return 1;
    case V4L2_PIX_FMT_XRGB32: case V4L2_PIX_FMT_ARGB32:
        *r = 1; *g = 2; *b = 3; return 1;
    default: return 0;
    }
}
static unsigned bytes_per_pixel(uint32_t format) {
    unsigned r, g, b;
    if (rgb32_offsets(format, &r, &g, &b)) return 4;
    return format == V4L2_PIX_FMT_YUYV ? 2 :
        (format == V4L2_PIX_FMT_RGB24 || format == V4L2_PIX_FMT_BGR24 ? 3 : 0);
}
int cf_capture_color_supported(uint32_t format, uint32_t colorspace,
                               uint32_t ycbcr_enc, uint32_t quantization, uint32_t xfer_func) {
    /* No BT.2020/P3 gamut mapping, PQ tone mapping or linear-RGB transfer exists.
     * Default transfer is SDR for these explicitly supported color spaces. */
    switch (colorspace) {
    case V4L2_COLORSPACE_DEFAULT: case V4L2_COLORSPACE_SMPTE170M:
    case V4L2_COLORSPACE_REC709: case V4L2_COLORSPACE_470_SYSTEM_M:
    case V4L2_COLORSPACE_470_SYSTEM_BG: case V4L2_COLORSPACE_JPEG:
    case V4L2_COLORSPACE_SRGB: break;
    default: return 0;
    }
    if (xfer_func != V4L2_XFER_FUNC_DEFAULT && xfer_func != V4L2_XFER_FUNC_709 &&
        xfer_func != V4L2_XFER_FUNC_SRGB) return 0;
    if (quantization != V4L2_QUANTIZATION_DEFAULT && quantization != V4L2_QUANTIZATION_FULL_RANGE &&
        quantization != V4L2_QUANTIZATION_LIM_RANGE) return 0;
    if (format == V4L2_PIX_FMT_YUYV)
        return ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT || ycbcr_enc == V4L2_YCBCR_ENC_601 ||
               ycbcr_enc == V4L2_YCBCR_ENC_709;
    return bytes_per_pixel(format) >= 3 &&
           quantization != V4L2_QUANTIZATION_LIM_RANGE;
}
int cf_capture_layout_valid(const CFCaptureLayout *layout, size_t bytes) {
    unsigned bpp;
    if (!layout || !(bpp = bytes_per_pixel(layout->format)) || !layout->width || !layout->height ||
        layout->width > 4096 || layout->height > 2160 ||
        (layout->format == V4L2_PIX_FMT_YUYV && layout->width % 2) ||
        (layout->bt709 != 0 && layout->bt709 != 1) || (layout->full_range != 0 && layout->full_range != 1)) return 0;
    uint64_t row = (uint64_t)layout->width * bpp;
    uint64_t required = (uint64_t)(layout->height - 1) * layout->stride + row;
    return layout->stride >= row && required <= bytes && required <= 64U * 1024U * 1024U;
}
static unsigned clip(int value) { return value < 0 ? 0U : value > 255 ? 255U : (unsigned)value; }
static uint32_t yuv_pixel(int luma, int red, int green, int blue) {
    return clip((luma + red) >> 8) << 16 |
           clip((luma + green) >> 8) << 8 |
           clip((luma + blue) >> 8);
}
static inline void convert_yuyv(const CFCaptureLayout *layout, const uint8_t *input, uint32_t *rgb, bool half) {
    const int y_scale = layout->full_range ? 256 : 298;
    const int rounding = layout->full_range ? 128 : 128 - 16 * 298;
    const int red_v = layout->full_range ? (layout->bt709 ? 403 : 359) : (layout->bt709 ? 459 : 409);
    const int green_u = layout->full_range ? (layout->bt709 ? 48 : 88) : (layout->bt709 ? 55 : 100);
    const int green_v = layout->full_range ? (layout->bt709 ? 120 : 183) : (layout->bt709 ? 136 : 208);
    const int blue_u = layout->full_range ? (layout->bt709 ? 475 : 454) : (layout->bt709 ? 541 : 516);
    const uint32_t step = half ? 2 : 1;
    for (uint32_t y = 0; y < layout->height; y += step) {
        const uint8_t *pair = input + (size_t)y * layout->stride;
        for (uint32_t x = 0; x < layout->width; x += 2, pair += 4) {
            int u = (int)pair[1] - 128, v = (int)pair[3] - 128;
            int red = red_v * v, green = -green_u * u - green_v * v, blue = blue_u * u;
            *rgb++ = yuv_pixel(y_scale * pair[0] + rounding, red, green, blue);
            if (!half) *rgb++ = yuv_pixel(y_scale * pair[2] + rounding, red, green, blue);
        }
    }
}
static inline int capture_convert(const CFCaptureLayout *layout, const uint8_t *input,
                                  size_t bytes, uint32_t *rgb, size_t pixels, bool half) {
    const uint32_t step = half ? 2 : 1;
    if (!input || !rgb || !cf_capture_layout_valid(layout, bytes) ||
        (half && ((layout->width | layout->height) & 1u)) ||
        (uint64_t)(layout->width / step) * (layout->height / step) > pixels) return -1;
    if (layout->format == V4L2_PIX_FMT_YUYV) {
        convert_yuyv(layout, input, rgb, half);
        return 0;
    }
    unsigned r = 0, g = 1, b = 2;
    unsigned pixel_size = rgb32_offsets(layout->format, &r, &g, &b) ? 4 : 3;
    if (layout->format == V4L2_PIX_FMT_BGR24) { r = 2; b = 0; }
    for (uint32_t y = 0; y < layout->height; y += step) {
        const uint8_t *row = input + (size_t)y * layout->stride;
        for (uint32_t x = 0; x < layout->width; x += step) {
            const uint8_t *pixel = row + (size_t)x * pixel_size;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            if (pixel_size == 4 && b == 0) {
                /* memcpy permits unaligned input and the mask discards X/alpha. */
                uint32_t value;
                memcpy(&value, pixel, sizeof(value));
                *rgb++ = value & 0x00ffffffU;
                continue;
            }
#endif
            *rgb++ = (uint32_t)pixel[r] << 16 | (uint32_t)pixel[g] << 8 | pixel[b];
        }
    }
    return 0;
}
int cf_capture_convert(const CFCaptureLayout *layout, const uint8_t *input,
                       size_t bytes, uint32_t *rgb, size_t pixels) {
    return capture_convert(layout, input, bytes, rgb, pixels, false);
}
int cf_capture_convert_half(const CFCaptureLayout *layout, const uint8_t *input,
                            size_t bytes, uint32_t *rgb, size_t pixels) {
    return capture_convert(layout, input, bytes, rgb, pixels, true);
}
void cf_capture_init(CFCapture *capture) {
    memset(capture, 0, sizeof(*capture)); capture->fd = -1;
}
int cf_capture_close(CFCapture *capture) {
    int result = 0;
    if (capture->fd >= 0 && capture->streaming) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl_retry(capture->fd, VIDIOC_STREAMOFF, &type)) result = -errno;
    }
    for (unsigned i = 0; i < capture->count; i++)
        if (capture->maps[i] && capture->maps[i] != MAP_FAILED && munmap(capture->maps[i], capture->lengths[i]) && !result) result = -errno;
    if (capture->fd >= 0 && close(capture->fd) && !result) result = -errno;
    cf_capture_init(capture); return result;
}
static int fail(CFCapture *capture, const char *error) {
    int saved = errno ? errno : EIO;
    cf_capture_close(capture); capture->error = error; errno = saved; return -1;
}
static int explicit_video_node(const char *path) {
    if (!path || strncmp(path, "/dev/video", 10) || path[10] < '0' || path[10] > '9') return 0;
    for (const char *p = path + 10; *p; p++) if (*p < '0' || *p > '9') return 0;
    return 1;
}
int cf_capture_open(CFCapture *capture, const char *path, bool refresh_timings) {
    struct v4l2_capability cap;
    struct v4l2_format format;
    struct v4l2_requestbuffers request;
    struct stat identity;
    cf_capture_close(capture);
    if (!explicit_video_node(path)) { errno = EINVAL; return fail(capture, "explicit_video_node_required"); }
    capture->fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (capture->fd < 0) return fail(capture, "capture_open_failed");
    if (fstat(capture->fd, &identity) || !S_ISCHR(identity.st_mode)) return fail(capture, "capture_not_character_device");
    memset(&cap, 0, sizeof(cap));
    if (ioctl_retry(capture->fd, VIDIOC_QUERYCAP, &cap)) return fail(capture, "capture_querycap_failed");
    uint32_t caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) return fail(capture, "single_planar_streaming_capture_required");
    if (refresh_timings) {
        int rc = cf_capture_refresh_timings(capture->fd);
        if (rc < 0) {
            errno = -rc;
            return fail(capture, errno == ENOLINK || errno == ENOLCK ?
                "capture_signal_unavailable" : "capture_dv_timings_failed");
        }
        errno = 0;
    }
    memset(&format, 0, sizeof(format)); format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl_retry(capture->fd, VIDIOC_G_FMT, &format)) return fail(capture, "capture_get_format_failed");
    /* Reject known unsupported input before requesting an alternate packing.
     * Converting packing to YUYV does not establish HDR-to-SDR conversion. */
    if (!cf_capture_color_supported(bytes_per_pixel(format.fmt.pix.pixelformat) ?
            format.fmt.pix.pixelformat : V4L2_PIX_FMT_YUYV, format.fmt.pix.colorspace,
            format.fmt.pix.ycbcr_enc, format.fmt.pix.quantization, format.fmt.pix.xfer_func)) {
        errno = ENOTSUP;
        return fail(capture, "capture_hdr_or_colorimetry_not_supported");
    }
    if (!bytes_per_pixel(format.fmt.pix.pixelformat)) {
        struct v4l2_format wanted = format;
        wanted.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
        wanted.fmt.pix.field = V4L2_FIELD_NONE;
        if (ioctl_retry(capture->fd, VIDIOC_TRY_FMT, &wanted) || wanted.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV)
            return fail(capture, "capture_format_not_supported");
        /* One explicit standard negotiation, no fallback after ambiguous S_FMT. */
        if (ioctl_retry(capture->fd, VIDIOC_S_FMT, &wanted)) return fail(capture, "capture_yuyv_negotiation_failed");
        /* S_FMT may adjust the request. Re-query the actual driver state;
         * never allocate/copy according to our TRY_FMT/request dimensions. */
        memset(&format, 0, sizeof(format)); format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl_retry(capture->fd, VIDIOC_G_FMT, &format)) return fail(capture, "capture_get_format_failed");
    }
    struct v4l2_pix_format *pix = &format.fmt.pix;
    if (!cf_capture_color_supported(pix->pixelformat, pix->colorspace, pix->ycbcr_enc,
                                    pix->quantization, pix->xfer_func)) {
        errno = ENOTSUP;
        return fail(capture, "capture_hdr_or_colorimetry_not_supported");
    }
    if (pix->field != V4L2_FIELD_NONE && pix->field != V4L2_FIELD_ANY) return fail(capture, "interlaced_capture_not_supported");
    capture->layout.width = pix->width; capture->layout.height = pix->height;
    capture->layout.format = pix->pixelformat;
    capture->layout.stride = pix->bytesperline ? pix->bytesperline : pix->width * bytes_per_pixel(pix->pixelformat);
    if (pix->pixelformat == V4L2_PIX_FMT_YUYV) {
        if (pix->ycbcr_enc != V4L2_YCBCR_ENC_DEFAULT && pix->ycbcr_enc != V4L2_YCBCR_ENC_601 && pix->ycbcr_enc != V4L2_YCBCR_ENC_709)
            return fail(capture, "capture_color_encoding_not_supported");
        capture->layout.bt709 = pix->ycbcr_enc == V4L2_YCBCR_ENC_709 ||
            (pix->ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT && pix->colorspace == V4L2_COLORSPACE_REC709);
        if (pix->quantization != V4L2_QUANTIZATION_DEFAULT && pix->quantization != V4L2_QUANTIZATION_FULL_RANGE && pix->quantization != V4L2_QUANTIZATION_LIM_RANGE)
            return fail(capture, "capture_quantization_not_supported");
        capture->layout.full_range = pix->quantization == V4L2_QUANTIZATION_FULL_RANGE ||
            (pix->quantization == V4L2_QUANTIZATION_DEFAULT && pix->colorspace == V4L2_COLORSPACE_JPEG);
    }
    if (!cf_capture_layout_valid(&capture->layout, pix->sizeimage)) return fail(capture, "capture_layout_invalid");
    memset(&request, 0, sizeof(request)); request.count = 3;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; request.memory = V4L2_MEMORY_MMAP;
    if (ioctl_retry(capture->fd, VIDIOC_REQBUFS, &request) || request.count < 2 || request.count > CF_CAPTURE_MAX_BUFFERS)
        return fail(capture, "capture_mmap_buffers_unavailable");
    capture->count = request.count;
    uint64_t total = 0;
    for (unsigned i = 0; i < capture->count; i++) {
        struct v4l2_buffer buffer;
        memset(&buffer, 0, sizeof(buffer)); buffer.type = request.type; buffer.memory = request.memory; buffer.index = i;
        if (ioctl_retry(capture->fd, VIDIOC_QUERYBUF, &buffer) || !cf_capture_layout_valid(&capture->layout, buffer.length) ||
            (total += buffer.length) > 256U * 1024U * 1024U) return fail(capture, "capture_mmap_layout_invalid");
        capture->lengths[i] = buffer.length;
        capture->maps[i] = mmap(NULL, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, capture->fd, buffer.m.offset);
        if (capture->maps[i] == MAP_FAILED) return fail(capture, "capture_mmap_failed");
        if (ioctl_retry(capture->fd, VIDIOC_QBUF, &buffer)) return fail(capture, "capture_queue_failed");
    }
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl_retry(capture->fd, VIDIOC_STREAMON, &type)) return fail(capture, "capture_streamon_failed");
    capture->streaming = 1; return 0;
}
int cf_capture_next(CFCapture *capture, uint32_t *rgb, size_t pixels) {
    struct v4l2_buffer buffer;
    if (capture->fd < 0 || !capture->streaming) { errno = EINVAL; return -1; }
    memset(&buffer, 0, sizeof(buffer)); buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; buffer.memory = V4L2_MEMORY_MMAP;
    if (ioctl_retry(capture->fd, VIDIOC_DQBUF, &buffer)) {
        if (errno == EAGAIN) return 0;
        return fail(capture, "capture_dequeue_failed");
    }
    if (buffer.index >= capture->count || buffer.bytesused > capture->lengths[buffer.index]) return fail(capture, "capture_driver_buffer_invalid");
    int result = 0;
    if (!(buffer.flags & V4L2_BUF_FLAG_ERROR)) {
        const uint8_t *input = capture->maps[buffer.index];
        int converted = capture->half_output ? cf_capture_convert_half(&capture->layout, input, buffer.bytesused, rgb, pixels) :
                                               cf_capture_convert(&capture->layout, input, buffer.bytesused, rgb, pixels);
        result = converted == 0 ? 1 : -1;
    }
    if (ioctl_retry(capture->fd, VIDIOC_QBUF, &buffer)) return fail(capture, "capture_requeue_failed");
    if (result < 0) return fail(capture, "capture_frame_truncated");
    return result;
}
