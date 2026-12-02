/* SPDX-License-Identifier: MIT
 * Original optional Linux legacy-KMS output. No libdrm, TV/private APIs,
 * protected-video handling, firmware operations, or capture dependencies.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "display-drm.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* These are unmodified public Linux UAPI headers, not recreated ABI structs.
 * headers_install normally removes the sparse __user annotation. */
#ifndef __user
#define __user
#endif
#include "../targets/linux-av/qa-drm-uapi-v6.1/drm.h"
#include "../targets/linux-av/qa-drm-uapi-v6.1/drm_fourcc.h"
#include "drm-flip-events.h"

#define CF_DRM_MAX_OBJECTS 64u
#define CF_DRM_MAX_BYTES (256u * 1024u * 1024u)
#define CF_DRM_VIDEO_FLIP_NS UINT64_C(250000000)

struct cf_drm_video_slot {
    uint32_t handle, fb;
    struct cf_drm_video_buffer buffer;
    void *mapping;
};

struct cf_drm_display_state {
    int fd, master;
    uint32_t handle, fb, connector, encoder;
    void *mapping;
    size_t mapping_length;
    int restore_required, restored;
    struct drm_mode_crtc saved;
    struct cf_drm_video_slot video[CF_DRM_VIDEO_BUFFERS];
    unsigned video_slots;
    int video_ready, video_index, video_pending;
    uint64_t video_cookie;
};

static int drm_call(int fd, unsigned long request, void *argument)
{
    /* No unbounded retry loop: callers can cancel and retain resources. */
    return ioctl(fd, request, argument);
}

static int fail(struct cf_drm_display *display, int error)
{
    if (!error) error = EIO;
    display->last_error = error;
    errno = error;
    return -1;
}

static void *map_dumb(int fd, uint32_t handle, size_t length, int protection)
{
    struct drm_mode_map_dumb map = {.handle = handle};
    if (drm_call(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0)
        return MAP_FAILED;
    if (map.offset > INT64_MAX) {
        errno = EOVERFLOW;
        return MAP_FAILED;
    }
    return mmap(NULL, length, protection, MAP_SHARED, fd, (off_t)map.offset);
}

static int valid_card_path(const char *path)
{
    static const char prefix[] = "/dev/dri/card";
    if (!path || strncmp(path, prefix, sizeof(prefix)-1)) return 0;
    path += sizeof(prefix)-1;
    if (!*path) return 0;
    for (; *path; ++path) if (*path < '0' || *path > '9') return 0;
    return 1;
}

static int same_mode(const struct drm_mode_modeinfo *a, const struct drm_mode_modeinfo *b)
{
    return a->clock == b->clock && a->hdisplay == b->hdisplay &&
        a->hsync_start == b->hsync_start && a->hsync_end == b->hsync_end &&
        a->htotal == b->htotal && a->hskew == b->hskew &&
        a->vdisplay == b->vdisplay && a->vsync_start == b->vsync_start &&
        a->vsync_end == b->vsync_end && a->vtotal == b->vtotal &&
        a->vscan == b->vscan && a->vrefresh == b->vrefresh &&
        a->flags == b->flags && a->type == b->type &&
        !memcmp(a->name,b->name,sizeof(a->name));
}

static int same_crtc(const struct drm_mode_crtc *a, const struct drm_mode_crtc *b)
{
    return a->crtc_id == b->crtc_id && a->fb_id == b->fb_id &&
        a->x == b->x && a->y == b->y && a->mode_valid == b->mode_valid &&
        (!a->mode_valid || same_mode(&a->mode,&b->mode));
}

static int get_crtc(int fd, uint32_t id, struct drm_mode_crtc *crtc)
{
    memset(crtc,0,sizeof(*crtc));
    crtc->crtc_id = id;
    return drm_call(fd,DRM_IOCTL_MODE_GETCRTC,crtc);
}

static int get_connector(int fd, uint32_t id, struct drm_mode_get_connector *connector)
{
    struct drm_mode_modeinfo scratch;
    memset(connector,0,sizeof(*connector));
    memset(&scratch,0,sizeof(scratch));
    connector->connector_id = id;
    /* Nonzero count_modes avoids asking GETCONNECTOR to force a new probe.
     * No returned mode is used: only the current CRTC's existing mode. */
    connector->count_modes = 1;
    connector->modes_ptr = (uint64_t)(uintptr_t)&scratch;
    return drm_call(fd,DRM_IOCTL_MODE_GETCONNECTOR,connector);
}

static int route_unchanged(struct cf_drm_display_state *state)
{
    struct drm_mode_get_connector connector;
    struct drm_mode_get_encoder encoder;
    if (get_connector(state->fd,state->connector,&connector) < 0) return -1;
    if (connector.connection != 1 || connector.encoder_id != state->encoder) {
        errno = ESTALE; return -1;
    }
    memset(&encoder,0,sizeof(encoder)); encoder.encoder_id = state->encoder;
    if (drm_call(state->fd,DRM_IOCTL_MODE_GETENCODER,&encoder) < 0) return -1;
    if (encoder.crtc_id != state->saved.crtc_id) { errno = ESTALE; return -1; }
    return 0;
}

static int select_existing_route(struct cf_drm_display_state *state)
{
    uint32_t connectors[CF_DRM_MAX_OBJECTS], crtcs[CF_DRM_MAX_OBJECTS];
    struct drm_mode_card_res resources;
    int stable = 0;
    for (unsigned attempt=0; attempt<3 && !stable; ++attempt) {
        memset(&resources,0,sizeof(resources));
        if (drm_call(state->fd,DRM_IOCTL_MODE_GETRESOURCES,&resources) < 0) return -1;
        uint32_t nc = resources.count_connectors, nr = resources.count_crtcs;
        if (!nc || !nr) { errno = ENODEV; return -1; }
        if (nc > CF_DRM_MAX_OBJECTS || nr > CF_DRM_MAX_OBJECTS) { errno = E2BIG; return -1; }
        memset(connectors,0,sizeof(connectors)); memset(crtcs,0,sizeof(crtcs));
        /* GETRESOURCES overwrites all counts, including arrays we do not
         * request. Clear their counts again so a NULL pointer is never paired
         * with a sufficient nonzero capacity on the second ioctl. */
        resources.count_fbs = 0;
        resources.count_encoders = 0;
        resources.connector_id_ptr = (uint64_t)(uintptr_t)connectors;
        resources.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
        if (drm_call(state->fd,DRM_IOCTL_MODE_GETRESOURCES,&resources) < 0) return -1;
        stable = nc == resources.count_connectors && nr == resources.count_crtcs;
    }
    if (!stable) { errno = EAGAIN; return -1; }
    unsigned routes = 0;
    for (uint32_t i=0; i<resources.count_connectors; ++i) {
        struct drm_mode_get_connector connector;
        struct drm_mode_get_encoder encoder;
        struct drm_mode_crtc crtc;
        if (get_connector(state->fd,connectors[i],&connector) < 0) return -1;
        if (!connector.encoder_id) continue;
        memset(&encoder,0,sizeof(encoder)); encoder.encoder_id = connector.encoder_id;
        if (drm_call(state->fd,DRM_IOCTL_MODE_GETENCODER,&encoder) < 0) return -1;
        if (!encoder.crtc_id) continue;
        if (get_crtc(state->fd,encoder.crtc_id,&crtc) < 0) return -1;
        if (!crtc.mode_valid || !crtc.fb_id) continue;
        /* Includes disconnected-but-still-bound clones: never silently remove
         * a second connector or choose one of several active outputs. */
        if (++routes > 1) { errno = ENOTSUP; return -1; }
        if (connector.connection != 1) { errno = ENODEV; return -1; }
        state->connector = connector.connector_id;
        state->encoder = encoder.encoder_id;
        state->saved = crtc;
    }
    if (routes != 1) { errno = ENODEV; return -1; }
    if (!state->saved.mode.hdisplay || !state->saved.mode.vdisplay ||
        state->saved.mode.hdisplay > 16384 || state->saved.mode.vdisplay > 16384) {
        errno = ERANGE; return -1;
    }
    return 0;
}

static int set_crtc(struct cf_drm_display_state *state, uint32_t framebuffer,
                    uint32_t x, uint32_t y)
{
    uint32_t connector = state->connector;
    struct drm_mode_crtc request;
    memset(&request,0,sizeof(request));
    request.crtc_id = state->saved.crtc_id;
    request.fb_id = framebuffer;
    request.x = x; request.y = y;
    request.mode_valid = state->saved.mode_valid;
    request.mode = state->saved.mode;
    request.count_connectors = 1;
    request.set_connectors_ptr = (uint64_t)(uintptr_t)&connector;
    return drm_call(state->fd,DRM_IOCTL_MODE_SETCRTC,&request);
}

static int restore(struct cf_drm_display *display)
{
    struct cf_drm_display_state *state = display->state;
    struct drm_mode_crtc current;
    if (!state->restore_required || state->restored) return 0;
    display->restore_attempted = 1;
    if (get_crtc(state->fd,state->saved.crtc_id,&current) < 0) return -1;
    if (!same_crtc(&current,&state->saved)) {
        /* Refuse to overwrite an unrelated takeover or unknown partial mode. */
        if (current.fb_id != state->fb || !current.mode_valid || current.x || current.y ||
            !same_mode(&current.mode,&state->saved.mode)) { errno = ESTALE; return -1; }
        if (route_unchanged(state) < 0) return -1;
        if (set_crtc(state,state->saved.fb_id,state->saved.x,state->saved.y) < 0) return -1;
        if (get_crtc(state->fd,state->saved.crtc_id,&current) < 0) return -1;
        if (!same_crtc(&current,&state->saved)) { errno = EIO; return -1; }
    }
    if (route_unchanged(state) < 0) return -1;
    state->restored = 1;
    display->restore_verified = 1;
    return 0;
}

static int verify_video_scanout(struct cf_drm_display_state *state, uint32_t fb)
{
    struct drm_mode_crtc current;
    if (get_crtc(state->fd,state->saved.crtc_id,&current) < 0)
        return -1;
    if (current.fb_id != fb || current.x || current.y || !current.mode_valid ||
        !same_mode(&current.mode,&state->saved.mode)) {
        errno = ESTALE;
        return -1;
    }
    return 0;
}

int cf_drm_display_video_prepare(struct cf_drm_display *display,
                                struct cf_drm_video_buffer buffers[CF_DRM_VIDEO_BUFFERS])
{
    if (!display || !display->state || !display->ready || !buffers) {
        errno = EINVAL;
        return -1;
    }
    struct cf_drm_display_state *state = display->state;
    if (state->video_slots || state->video_pending || state->video_index != -1)
        return fail(display,EBUSY);
    for (unsigned i = 0; i < CF_DRM_VIDEO_BUFFERS; ++i)
        buffers[i] = (struct cf_drm_video_buffer){.fd = -1};
    if (verify_video_scanout(state,state->fb) < 0 || route_unchanged(state) < 0)
        return fail(display,errno);

    struct drm_get_cap cap = {.capability = DRM_CAP_PRIME};
    if (drm_call(state->fd,DRM_IOCTL_GET_CAP,&cap) < 0)
        return fail(display,errno);
    if (!(cap.value & DRM_PRIME_CAP_EXPORT))
        return fail(display,ENOTSUP);
    cap = (struct drm_get_cap){.capability = DRM_CAP_CRTC_IN_VBLANK_EVENT};
    if (drm_call(state->fd,DRM_IOCTL_GET_CAP,&cap) < 0)
        return fail(display,errno);
    if (!cap.value)
        return fail(display,ENOTSUP);
    int flags = fcntl(state->fd,F_GETFL);
    if (flags < 0 || (!(flags & O_NONBLOCK) && fcntl(state->fd,F_SETFL,flags | O_NONBLOCK) < 0))
        return fail(display,errno);

    for (unsigned i = 0; i < CF_DRM_VIDEO_BUFFERS; ++i) {
        struct cf_drm_video_slot *slot = &state->video[i];
        *slot = (struct cf_drm_video_slot){.buffer = {.fd = -1}};
        struct drm_mode_create_dumb create = {.width = display->width, .height = display->height, .bpp = 32};
        if (drm_call(state->fd,DRM_IOCTL_MODE_CREATE_DUMB,&create) < 0)
            return fail(display,errno);
        slot->handle = create.handle;
        state->video_slots = i + 1;
        if (!create.handle || create.pitch < (uint64_t)display->width * 4 ||
            create.size < (uint64_t)create.pitch * display->height ||
            create.size > CF_DRM_MAX_BYTES)
            return fail(display,ERANGE);
        slot->buffer.pitch = create.pitch;
        slot->buffer.length = (uint32_t)create.size;
        if (i && (slot->buffer.pitch != state->video[0].buffer.pitch ||
                  slot->buffer.length != state->video[0].buffer.length))
            return fail(display,ERANGE);

        struct drm_mode_fb_cmd2 fb = {
            .width = display->width, .height = display->height,
            .pixel_format = DRM_FORMAT_XRGB8888
        };
        fb.handles[0] = create.handle;
        fb.pitches[0] = create.pitch;
        if (drm_call(state->fd,DRM_IOCTL_MODE_ADDFB2,&fb) < 0)
            return fail(display,errno);
        slot->fb = fb.fb_id;
        if (!slot->fb)
            return fail(display,EIO);
        struct drm_prime_handle prime = {
            .handle = create.handle, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1
        };
        if (drm_call(state->fd,DRM_IOCTL_PRIME_HANDLE_TO_FD,&prime) < 0)
            return fail(display,errno);
        slot->buffer.fd = prime.fd;
        if (slot->buffer.fd < 0)
            return fail(display,EIO);
    }
    for (unsigned i = 0; i < CF_DRM_VIDEO_BUFFERS; ++i)
        buffers[i] = state->video[i].buffer;
    state->video_ready = 1;
    display->last_error = 0;
    return 0;
}

int cf_drm_display_video_map(struct cf_drm_display *display, unsigned index,
                             int dma_buf_fd, const void **pixels)
{
    if (!display || !display->state || !pixels) {
        errno = EINVAL;
        return -1;
    }
    struct cf_drm_display_state *state = display->state;
    if (!state->video_ready || index >= state->video_slots || state->video_pending)
        return fail(display, EBUSY);
    struct cf_drm_video_slot *slot = &state->video[index];
    if (dma_buf_fd < 0 || slot->buffer.fd != dma_buf_fd)
        return fail(display, EINVAL);
    if (!slot->mapping) {
        void *mapping = map_dumb(state->fd, slot->handle, slot->buffer.length, PROT_READ);
        if (mapping == MAP_FAILED)
            return fail(display, errno);
        slot->mapping = mapping;
    }
    *pixels = slot->mapping;
    display->last_error = 0;
    return 0;
}

static int monotonic_ns(uint64_t *result)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now) < 0)
        return -1;
    *result = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
    return 0;
}

static int wait_video_flip(struct cf_drm_display_state *state, uint64_t deadline)
{
    for (;;) {
        uint64_t now;
        if (monotonic_ns(&now) < 0)
            return -1;
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }
        uint64_t left = deadline - now;
        struct timespec timeout = {
            .tv_sec = (time_t)(left / UINT64_C(1000000000)),
            .tv_nsec = (long)(left % UINT64_C(1000000000))
        };
        struct pollfd watched = {.fd = state->fd, .events = POLLIN};
        int ready = ppoll(&watched,1,&timeout,NULL);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return -1;
        if (ready == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (watched.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            errno = EIO;
            return -1;
        }
        if (!(watched.revents & POLLIN))
            continue;
        unsigned char events[4096];
        ssize_t length = read(state->fd,events,sizeof(events));
        if (length < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (length <= 0) {
            if (!length) errno = EIO;
            return -1;
        }
        enum cf_drm_flip_event_result match =
            cf_drm_match_flip(events,(size_t)length,state->video_cookie,state->saved.crtc_id);
        if (match == CF_DRM_FLIP_MATCH)
            return 0;
        if (match == CF_DRM_FLIP_INVALID) {
            errno = EPROTO;
            return -1;
        }
    }
}

int cf_drm_display_video_flip(struct cf_drm_display *display, int index)
{
    if (!display || !display->state || !display->ready) {
        errno = EINVAL;
        return -1;
    }
    struct cf_drm_display_state *state = display->state;
    if (state->video_pending)
        return fail(display,EBUSY);
    if (!state->video_ready || index < -1 || index >= (int)CF_DRM_VIDEO_BUFFERS)
        return fail(display,EINVAL);
    if (state->video_cookie == UINT64_MAX)
        return fail(display,EOVERFLOW);
    uint32_t current = state->video_index < 0 ? state->fb : state->video[state->video_index].fb;
    if (verify_video_scanout(state,current) < 0) {
        state->video_pending = 1;
        return fail(display,errno);
    }
    uint64_t now;
    if (monotonic_ns(&now) < 0)
        return fail(display,errno);
    uint32_t target = index < 0 ? state->fb : state->video[index].fb;
    struct drm_mode_crtc_page_flip flip = {
        .crtc_id = state->saved.crtc_id, .fb_id = target,
        .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = ++state->video_cookie
    };
    state->video_pending = 1;
    if (drm_call(state->fd,DRM_IOCTL_MODE_PAGE_FLIP,&flip) < 0) {
        int error = errno;
        /* These errors explicitly reject the operation before a flip. */
        if (error == ENOTTY || error == ENOSYS || error == EOPNOTSUPP || error == EINVAL)
            state->video_pending = 0;
        return fail(display,error);
    }
    if (wait_video_flip(state,now + CF_DRM_VIDEO_FLIP_NS) < 0 ||
        verify_video_scanout(state,target) < 0)
        return fail(display,errno);
    state->video_index = index;
    state->video_pending = 0;
    display->last_error = 0;
    return 0;
}

int cf_drm_display_video_release(struct cf_drm_display *display)
{
    if (!display) { errno = EINVAL; return -1; }
    struct cf_drm_display_state *state = display->state;
    if (!state) return 0;
    if (state->video_pending || state->video_index != -1)
        return fail(display,EBUSY);
    if (!state->video_slots) return 0;
    if (verify_video_scanout(state,state->fb) < 0 || route_unchanged(state) < 0)
        return fail(display,errno);
    state->video_ready = 0;
    for (unsigned i = 0; i < state->video_slots; ++i) {
        struct cf_drm_video_slot *slot = &state->video[i];
        if (slot->mapping) {
            if (munmap(slot->mapping, slot->buffer.length) < 0)
                return fail(display, errno);
            slot->mapping = NULL;
        }
        if (slot->fb) {
            if (drm_call(state->fd,DRM_IOCTL_MODE_RMFB,&slot->fb) < 0)
                return fail(display,errno);
            slot->fb = 0;
        }
        if (slot->buffer.fd >= 0) {
            int closed = close(slot->buffer.fd);
            slot->buffer.fd = -1;
            if (closed < 0)
                return fail(display,errno);
        }
        if (slot->handle) {
            struct drm_mode_destroy_dumb destroy = {.handle = slot->handle};
            if (drm_call(state->fd,DRM_IOCTL_MODE_DESTROY_DUMB,&destroy) < 0)
                return fail(display,errno);
            slot->handle = 0;
        }
    }
    state->video_slots = 0;
    display->last_error = 0;
    return 0;
}

int cf_drm_display_close(struct cf_drm_display *display)
{
    if (!display) { errno = EINVAL; return -1; }
    struct cf_drm_display_state *state = display->state;
    if (!state) return 0;
    if (state->video_slots || state->video_pending || state->video_index != -1)
        return fail(display,EBUSY);
    if (restore(display) < 0) return fail(display,errno);
    display->ready = 0;
    if (state->fb) {
        uint32_t fb = state->fb;
        if (drm_call(state->fd,DRM_IOCTL_MODE_RMFB,&fb) < 0) return fail(display,errno);
        state->fb = 0;
    }
    display->owned_framebuffers_removed = 1;
    if (state->mapping) {
        if (munmap(state->mapping,state->mapping_length) < 0) return fail(display,errno);
        state->mapping = NULL;
        display->pixels = NULL; display->length = 0;
    }
    if (state->handle) {
        struct drm_mode_destroy_dumb destroy = {.handle=state->handle};
        if (drm_call(state->fd,DRM_IOCTL_MODE_DESTROY_DUMB,&destroy) < 0) return fail(display,errno);
        state->handle = 0;
    }
    display->owned_handles_closed = 1;
    /* Once restoration and explicit object release succeeded, close only our
     * own descriptor. Do not retry close(EINTR) against a possibly reused fd. */
    int closed = state->fd < 0 ? 0 : close(state->fd);
    int error = closed < 0 ? errno : 0;
    state->fd = -1;
    display->drm_fd_closed = 1;
    free(state); display->state = NULL;
    if (error) return fail(display,error);
    display->last_error = 0;
    return 0;
}

int cf_drm_display_present(struct cf_drm_display *display)
{
    if (!display || !display->state || !display->ready || !display->pixels ||
        display->state->restored) { errno = EINVAL; return -1; }
    if (display->dirtyfb_mode != 2) {
        struct drm_mode_fb_dirty_cmd dirty = {.fb_id=display->state->fb};
        __sync_synchronize();
        if (drm_call(display->state->fd,DRM_IOCTL_MODE_DIRTYFB,&dirty) < 0) {
            int error = errno;
            if (error != ENOSYS && error != ENOTTY && error != EOPNOTSUPP) return fail(display,error);
            display->dirtyfb_mode = 2; display->dirtyfb_errno = error;
        } else { display->dirtyfb_mode = 1; display->dirtyfb_errno = 0; }
    }
    ++display->present_count;
    display->last_error = 0;
    return 0;
}

int cf_drm_display_open(struct cf_drm_display *display, const char *path)
{
    if (!display || !valid_card_path(path)) { errno = EINVAL; return -1; }
    if (display->state || display->pixels) { errno = EBUSY; return -1; }
    const uint16_t endian = 1;
    if (*(const uint8_t *)&endian != 1) { errno = ENOTSUP; return -1; }
    memset(display,0,sizeof(*display));
    struct cf_drm_display_state *state = calloc(1,sizeof(*state));
    if (!state) return fail(display,ENOMEM);
    state->fd = -1; state->video_index = -1; display->state = state;
    state->fd = open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    if (state->fd < 0) goto failed;
    struct stat status;
    if (fstat(state->fd,&status) < 0) goto failed;
    if (!S_ISCHR(status.st_mode)) { errno = ENODEV; goto failed; }
    /* Standard master acquisition cannot displace another active master. */
    if (drm_call(state->fd,DRM_IOCTL_SET_MASTER,NULL) < 0) goto failed;
    state->master = 1;
    struct drm_get_cap capability = {.capability=DRM_CAP_DUMB_BUFFER};
    if (drm_call(state->fd,DRM_IOCTL_GET_CAP,&capability) < 0) goto failed;
    if (!capability.value) { errno = ENOTSUP; goto failed; }
    if (select_existing_route(state) < 0) goto failed;
    display->connector_id = state->connector;
    display->crtc_id = state->saved.crtc_id;
    display->original_framebuffer_id = state->saved.fb_id;
    display->width = state->saved.mode.hdisplay;
    display->height = state->saved.mode.vdisplay;
    struct drm_mode_create_dumb create = {.width=display->width,.height=display->height,.bpp=32};
    if (drm_call(state->fd,DRM_IOCTL_MODE_CREATE_DUMB,&create) < 0) goto failed;
    state->handle = create.handle;
    uint64_t minimum = (uint64_t)create.pitch*display->height;
    if (!create.handle || create.pitch < (uint64_t)display->width*4 || create.size < minimum ||
        !create.size || create.size > CF_DRM_MAX_BYTES || create.size > SIZE_MAX) { errno = ERANGE; goto failed; }
    state->mapping_length = (size_t)create.size;
    display->pitch = create.pitch;
    void *mapping = map_dumb(state->fd, create.handle, state->mapping_length, PROT_READ | PROT_WRITE);
    if (mapping == MAP_FAILED) goto failed;
    state->mapping = mapping;
    display->pixels = mapping; display->length = state->mapping_length;
    memset(mapping,0,state->mapping_length);
    struct drm_mode_fb_cmd2 fb;
    memset(&fb,0,sizeof(fb));
    fb.width = display->width; fb.height = display->height;
    fb.pixel_format = DRM_FORMAT_XRGB8888; fb.handles[0] = create.handle; fb.pitches[0] = create.pitch;
    if (drm_call(state->fd,DRM_IOCTL_MODE_ADDFB2,&fb) < 0) goto failed;
    state->fb = fb.fb_id; display->framebuffer_id = fb.fb_id;
    if (!state->fb) { errno = EIO; goto failed; }
    struct drm_mode_crtc current;
    if (get_crtc(state->fd,state->saved.crtc_id,&current) < 0 || route_unchanged(state) < 0) goto failed;
    if (!same_crtc(&current,&state->saved)) { errno = ESTALE; goto failed; }
    /* Mark before SETCRTC: an error is not assumed to prove no state change. */
    state->restore_required = 1; display->modeset_attempted = 1;
    if (set_crtc(state,state->fb,0,0) < 0) goto failed;
    if (get_crtc(state->fd,state->saved.crtc_id,&current) < 0) goto failed;
    if (current.fb_id != state->fb || current.x || current.y || !current.mode_valid ||
        !same_mode(&current.mode,&state->saved.mode) || route_unchanged(state) < 0) {
        errno = EIO; goto failed;
    }
    display->ready = 1;
    return 0;
failed: {
    int initial_error = errno ? errno : EIO;
    if (cf_drm_display_close(display) < 0) return -1;
    return fail(display,initial_error);
}
}
