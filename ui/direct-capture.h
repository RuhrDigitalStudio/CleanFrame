/* SPDX-License-Identifier: MIT */
#ifndef CLEANFRAME_DIRECT_CAPTURE_H
#define CLEANFRAME_DIRECT_CAPTURE_H

#include "capture-v4l2.h"
#include "display-drm.h"
#include "v4l2-dmabuf-queue.h"

/* Initialize with {.fd = -1}. Keep the display-owned pool alive until
 * close succeeds. Operations run on the thread that owns capture/scanout. */
typedef struct {
    int fd;
    CFCaptureLayout layout;
    CFDmabufQueue queue;
    uint32_t size_image;
    void *maps[CF_DRM_VIDEO_BUFFERS];
    unsigned drm_maps; /* Slots mapped and released by the display. */
} CFDirectCapture;

/* Matching read-back format; optional DV timings refresh before buffer setup.
 * A failed open can retain capture ownership for a subsequent close. */
int cf_direct_capture_open(CFDirectCapture *capture, const char *path,
                           uint32_t width, uint32_t height, bool refresh_timings,
                           const struct cf_drm_video_buffer buffers[CF_DRM_VIDEO_BUFFERS]);
/* 1 held frame index, 0 EAGAIN or dropped error frame, -1 fatal error. */
int cf_direct_capture_next(CFDirectCapture *capture, unsigned *index);
/* Requeue only an index whose display reader has retired. */
int cf_direct_capture_return(CFDirectCapture *capture, unsigned index);
/* Copy a held frame in the UI's opaque RGB representation. */
int cf_direct_capture_pixels(CFDirectCapture *capture, struct cf_drm_display *display, unsigned index,
                             uint32_t *pixels, size_t count);
/* Retire scanout before closing. Failed queue release keeps the video fd
 * and queue for retry. All non-next operations return 0 or -1 with errno. */
int cf_direct_capture_close(CFDirectCapture *capture);

#endif
