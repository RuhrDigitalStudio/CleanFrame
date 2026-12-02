/* SPDX-License-Identifier: MIT */
#ifndef CLEANFRAME_DISPLAY_DRM_H
#define CLEANFRAME_DISPLAY_DRM_H

#include <stddef.h>
#include <stdint.h>

struct cf_drm_display_state;

/* Initialize with {0}. Never copy an open instance or free state yourself.
 * Pixels are little-endian DRM_FORMAT_XRGB8888, with pitch bytes per row.
 * No source/capture/audio API is used. There is no fbdev fallback.
 *
 * An unsuccessful open can retain state when a scanout change might have
 * applied and restoration could not be verified. Call close() again; do not
 * release/copy the object or report a clean exit while state remains nonnull.
 * The kernel ultimately reclaims resources at process exit, which is not a
 * substitute for verified restoration and must be reported as a failure.
 */
struct cf_drm_display {
    uint8_t *pixels;
    size_t length;
    uint32_t width, height, pitch;
    uint32_t connector_id, crtc_id, framebuffer_id, original_framebuffer_id;
    uint64_t present_count;
    int dirtyfb_mode; /* 0 untested, 1 explicit DIRTYFB, 2 standard unsupported */
    int dirtyfb_errno;
    int ready, modeset_attempted, restore_attempted, restore_verified;
    int owned_framebuffers_removed, owned_handles_closed, drm_fd_closed;
    int last_error;
    struct cf_drm_display_state *state;
};

/* Explicit /dev/dri/cardN only. Requires one unambiguous already-active,
 * connected route, an existing framebuffer and mode. Never invents a mode or
 * steals another DRM master's ownership. All functions: 0 success/-1 errno.
 */
int cf_drm_display_open(struct cf_drm_display *display, const char *path);

/* Call after CPU pixel writes. ENOSYS/ENOTTY/EOPNOTSUPP from DIRTYFB mean that
 * no explicit dirty operation is available; all other errors are returned.
 * Success is not a physical presentation/vblank completion fence.
 */
int cf_drm_display_present(struct cf_drm_display *display);

#define CF_DRM_VIDEO_BUFFERS 3u
struct cf_drm_video_buffer {
    int fd;
    uint32_t pitch, length;
};

/* Allocate an XR24 pool at the active UI geometry. The display owns the
 * returned DMA-BUF descriptors. Finish using them before calling release.
 * A failed prepare can retain a partial pool for release. */
int cf_drm_display_video_prepare(struct cf_drm_display *display,
                                struct cf_drm_video_buffer buffers[CF_DRM_VIDEO_BUFFERS]);

/* Borrow a read-only mapping of the owned slot until video_release. The caller
 * must hold the capture buffer and bracket CPU access with DMA-BUF sync. */
int cf_drm_display_video_map(struct cf_drm_display *display, unsigned index,
                             int dma_buf_fd, const void **pixels);

/* Flip to an owned capture index, or -1 to return to the preserved UI FB.
 * Success requires the exact CRTC's completion event. Uncertain completion
 * keeps the pool busy and prevents unrelated flips or resource release. */
int cf_drm_display_video_flip(struct cf_drm_display *display, int index);

/* After capture drops its imported references, release the pool with the
 * UI framebuffer verified active and no outstanding flip. */
int cf_drm_display_video_release(struct cf_drm_display *display);

/* Idempotent after success. For a changed scanout, successful GETCRTC readback
 * of the original framebuffer, x/y and mode is mandatory before releasing any
 * framebuffer/handle/mapping/fd. On restoration failure all are retained.
 * Audit fields remain readable after close; pixels/state are then NULL.
 */
int cf_drm_display_close(struct cf_drm_display *display);

#endif
