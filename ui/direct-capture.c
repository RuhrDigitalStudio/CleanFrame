/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "direct-capture.h"

#include <linux/dma-buf.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { MAX_TRANSIENT_ATTEMPTS = 8 };

static bool explicit_video_node(const char *path)
{
    const size_t prefix = sizeof("/dev/video") - 1;
    return path && !strncmp(path, "/dev/video", prefix) && path[prefix] &&
        path[prefix + strspn(path + prefix, "0123456789")] == '\0';
}

static int query(int fd, unsigned long op, void *arg)
{
    int result;
    do { result = ioctl(fd, op, arg); } while (result < 0 && errno == EINTR);
    return result;
}

static int check_format(int fd, const CFCaptureLayout *layout, uint32_t size_image)
{
    struct v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (query(fd, VIDIOC_G_FMT, &format) < 0) return -1;
    const struct v4l2_pix_format *pix = &format.fmt.pix;
    /* DEFAULT quantization is full range for RGB per V4L2. The shared
     * color validator rejects limited-range RGB and non-SDR colorimetry. */
    if (format.type != V4L2_BUF_TYPE_VIDEO_CAPTURE || pix->pixelformat != layout->format ||
        pix->field != V4L2_FIELD_NONE || pix->width != layout->width ||
        pix->height != layout->height || pix->bytesperline != layout->stride ||
        pix->sizeimage != size_image ||
        !cf_capture_color_supported(pix->pixelformat, pix->colorspace, pix->ycbcr_enc,
                                    pix->quantization, pix->xfer_func)) {
        errno = ENOTSUP;
        return -1;
    }
    return 0;
}

int cf_direct_capture_open(CFDirectCapture *capture, const char *path,
                           uint32_t width, uint32_t height, bool refresh_timings,
                           const struct cf_drm_video_buffer buffers[CF_DRM_VIDEO_BUFFERS])
{
    if (!capture || !buffers || !explicit_video_node(path)) {
        errno = EINVAL;
        return -1;
    }
    if (capture->fd >= 0 || capture->queue.requested) {
        errno = EBUSY;
        return -1;
    }
    CFCaptureLayout layout = {
        .width = width, .height = height, .stride = buffers[0].pitch,
        .format = V4L2_PIX_FMT_XBGR32, .full_range = 1
    };
    uint64_t bytes = (uint64_t)layout.stride * height;
    if (bytes > 64u * 1024u * 1024u || !cf_capture_layout_valid(&layout, (size_t)bytes)) {
        errno = EINVAL;
        return -1;
    }
    uint32_t size_image = (uint32_t)bytes;
    CFDmabufBuffer pool[CF_DRM_VIDEO_BUFFERS];
    for (unsigned i = 0; i < CF_DRM_VIDEO_BUFFERS; ++i) {
        if (buffers[i].pitch != layout.stride || buffers[i].length < size_image) {
            errno = EINVAL;
            return -1;
        }
        pool[i] = (CFDmabufBuffer){.fd = buffers[i].fd, .length = buffers[i].length};
    }

    capture->fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (capture->fd < 0) return -1;
    struct stat identity;
    if (fstat(capture->fd, &identity) < 0) goto fail;
    if (!S_ISCHR(identity.st_mode)) { errno = ENODEV; goto fail; }

    struct v4l2_capability cap = {0};
    if (query(capture->fd, VIDIOC_QUERYCAP, &cap) < 0) goto fail;
    uint32_t caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
    const uint32_t required = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
    if ((caps & required) != required) { errno = ENOTSUP; goto fail; }
    if (refresh_timings) {
        int rc = cf_capture_refresh_timings(capture->fd);
        if (rc < 0) { errno = -rc; goto fail; }
    }
    if (check_format(capture->fd, &layout, size_image) < 0) goto fail;

    if (cf_v4l2_dmabuf_request(&capture->queue, capture->fd, pool, CF_DRM_VIDEO_BUFFERS, size_image) < 0)
        goto fail;
    if (capture->queue.count != CF_DRM_VIDEO_BUFFERS) { errno = ENOBUFS; goto fail; }
    if (check_format(capture->fd, &layout, size_image) < 0) goto fail;
    for (unsigned i = 0; i < CF_DRM_VIDEO_BUFFERS; ++i)
        if (cf_v4l2_dmabuf_enqueue(&capture->queue, i) < 0) goto fail;
    if (cf_v4l2_dmabuf_start(&capture->queue) < 0) goto fail;
    capture->layout = layout;
    capture->size_image = size_image;
    return 0;

fail:;
    int saved = errno;
    if (cf_direct_capture_close(capture) == 0) errno = saved;
    return -1;
}

static bool held(CFDirectCapture *capture, unsigned index)
{
    if (!capture || !capture->queue.streaming || index >= capture->queue.count) {
        errno = EINVAL;
        return false;
    }
    if (capture->queue.faulted || (capture->queue.queued & (1u << index))) {
        errno = capture->queue.faulted ? EPROTO : EBUSY;
        return false;
    }
    return true;
}

int cf_direct_capture_next(CFDirectCapture *capture, unsigned *index)
{
    if (!capture || !index) { errno = EINVAL; return -1; }
    struct v4l2_buffer frame;
    int result;
    unsigned attempts = 0;
    do { result = cf_v4l2_dmabuf_dequeue(&capture->queue, &frame); }
    while (result < 0 && errno == EINTR && ++attempts < MAX_TRANSIENT_ATTEMPTS);
    if (result < 0) return errno == EAGAIN ? 0 : -1;
    if (frame.flags & V4L2_BUF_FLAG_ERROR)
        return cf_direct_capture_return(capture, frame.index);
    *index = frame.index;
    return 1;
}

int cf_direct_capture_return(CFDirectCapture *capture, unsigned index)
{
    if (!held(capture, index)) return -1;
    if (cf_v4l2_dmabuf_enqueue(&capture->queue, index) < 0) {
        capture->queue.faulted = true;
        return -1;
    }
    return 0;
}

static int sync_read(int fd, uint64_t phase)
{
    struct dma_buf_sync sync = {.flags = phase | DMA_BUF_SYNC_READ};
    int result;
    unsigned attempts = 0;
    do { result = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync); }
    while (result < 0 && (errno == EINTR || errno == EAGAIN) && ++attempts < MAX_TRANSIENT_ATTEMPTS);
    return result;
}

int cf_direct_capture_pixels(CFDirectCapture *capture, struct cf_drm_display *display, unsigned index,
                             uint32_t *pixels, size_t count)
{
    if (!held(capture, index)) return -1;
    if (!pixels || count < (size_t)capture->layout.width * capture->layout.height) {
        errno = EINVAL;
        return -1;
    }
    int fd = capture->queue.buffers[index].fd;
    unsigned bit = 1u << index;
    const void *mapping = capture->maps[index];
    if (!mapping && !(capture->drm_maps & bit)) {
        void *map = mmap(NULL, capture->size_image, PROT_READ, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            capture->maps[index] = map;
            mapping = map;
        } else if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP && errno != ENODEV) {
            return -1;
        }
    }
    if (!mapping) {
        /* Some DRM drivers reject PRIME mmap but map their own dumb handle. */
        if (cf_drm_display_video_map(display, index, fd, &mapping) < 0)
            return -1;
        capture->drm_maps |= bit;
    }
    if (sync_read(fd, DMA_BUF_SYNC_START) < 0) return -1;
    int result = cf_capture_convert(&capture->layout, mapping,
                                    capture->size_image, pixels, count);
    int saved = errno;
    if (sync_read(fd, DMA_BUF_SYNC_END) < 0) {
        capture->queue.faulted = true;
        return -1;
    }
    if (result < 0) errno = saved;
    return result;
}

int cf_direct_capture_close(CFDirectCapture *capture)
{
    if (!capture) { errno = EINVAL; return -1; }
    if (cf_v4l2_dmabuf_release(&capture->queue) < 0) return -1;
    for (unsigned i = 0; i < CF_DRM_VIDEO_BUFFERS; ++i) {
        if (!capture->maps[i]) continue;
        if (munmap(capture->maps[i], capture->size_image) < 0) return -1;
        capture->maps[i] = NULL;
    }
    int fd = capture->fd;
    *capture = (CFDirectCapture){.fd = -1};
    return fd >= 0 ? close(fd) : 0;
}
