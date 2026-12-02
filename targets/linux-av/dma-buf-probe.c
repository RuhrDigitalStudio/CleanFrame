/* SPDX-License-Identifier: MIT
 * Isolated Linux standard-UAPI capability probe. No STREAMON, S_FMT, modeset,
 * SET_MASTER, real atomic commit, DRM lease or protected-content access.
 * Only this fd's allocated buffers/GEM handle/framebuffer are destroyed.
 */
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <linux/videodev2.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_OBJECTS 64u
#define MAX_FORMATS 256u
#define MAX_PROPS 128u
#define PTR(value) ((uint64_t)(uintptr_t)(value))
static volatile sig_atomic_t expired;
static void timeout_handler(int value) { (void)value; expired = 1; }
static int call(int fd, unsigned long op, void *arg) {
    int rc;
    if (expired) { errno = ETIMEDOUT; return -1; }
    do { rc = ioctl(fd, op, arg); } while (rc < 0 && errno == EINTR && !expired);
    if (expired && rc < 0) errno = ETIMEDOUT;
    return rc;
}
static void step(const char *name, int error) {
    printf("CFZC STAGE {\"stage\":\"%s\",\"errno\":%d}\n", name, error); fflush(stdout);
}
static int numbered_node(const char *path, const char *prefix) {
    if (!path || strncmp(path, prefix, strlen(prefix))) return 0;
    const char *p = path + strlen(prefix);
    if (!*p) return 0;
    unsigned n = 0;
    do { if (*p < '0' || *p > '9' || n > 999u) return 0; n = n * 10u + (unsigned)(*p++ - '0'); } while (*p);
    return n <= 9999u;
}
static int opened_node(const char *path, unsigned major_number) {
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat identity;
    if (fstat(fd, &identity) || !S_ISCHR(identity.st_mode) || major(identity.st_rdev) != major_number) {
        int saved = errno ? errno : ENODEV; close(fd); errno = saved; return -1;
    }
    return fd;
}

static uint32_t mapped_format(uint32_t input) {
    if (input == V4L2_PIX_FMT_YUYV) return DRM_FORMAT_YUYV;
    /* V4L2 names describe byte order; DRM names describe little-endian words.
     * B,G,R,X bytes (V4L2 XBGR32) are DRM XRGB8888, NOT DRM XBGR8888. */
    if (input == V4L2_PIX_FMT_XBGR32) return DRM_FORMAT_XRGB8888;
    if (input == V4L2_PIX_FMT_XRGB32) return DRM_FORMAT_BGRX8888;
    return 0;
}
static int valid_layout(const struct v4l2_pix_format *pix, uint32_t *drm_format, uint32_t *pitch) {
    *drm_format = mapped_format(pix->pixelformat);
    if (!*drm_format || !pix->width || !pix->height || pix->width > 8192 || pix->height > 8192 ||
        pix->field != V4L2_FIELD_NONE) return 0;
    unsigned bytes = pix->pixelformat == V4L2_PIX_FMT_YUYV ? 2 : 4;
    if (bytes == 2 && pix->width % 2) return 0;
    *pitch = pix->bytesperline;
    uint64_t row = (uint64_t)pix->width * bytes;
    uint64_t size = (uint64_t)(pix->height - 1) * *pitch + row;
    return *pitch >= row && size <= pix->sizeimage && size <= 256u * 1024u * 1024u;
}

static int drm_planes(int fd, uint32_t *ids, unsigned *count, uint32_t wanted) {
    struct drm_mode_get_plane_res res = {0};
    if (call(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res)) return -1;
    if (!res.count_planes || res.count_planes > MAX_OBJECTS) { errno = EOVERFLOW; return -1; }
    unsigned capacity = res.count_planes;
    res.plane_id_ptr = PTR(ids);
    if (call(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res)) return -1;
    if (res.count_planes > capacity) { errno = EAGAIN; return -1; }
    *count = res.count_planes;
    for (unsigned i = 0; i < *count; ++i) {
        struct drm_mode_get_plane plane = {0}; plane.plane_id = ids[i];
        if (call(fd, DRM_IOCTL_MODE_GETPLANE, &plane)) return -1;
        if (plane.count_format_types > MAX_FORMATS) { errno = EOVERFLOW; return -1; }
        uint32_t formats[MAX_FORMATS]; unsigned cap = plane.count_format_types;
        plane.format_type_ptr = PTR(formats);
        if (call(fd, DRM_IOCTL_MODE_GETPLANE, &plane)) return -1;
        if (plane.count_format_types > cap) { errno = EAGAIN; return -1; }
        int supported = 0;
        printf("CFZC PLANE {\"id\":%u,\"crtc_id\":%u,\"possible_crtcs\":%u,\"formats\":[",
               ids[i], plane.crtc_id, plane.possible_crtcs);
        for (unsigned j = 0; j < plane.count_format_types; ++j) {
            if (formats[j] == wanted) supported = 1;
            printf("%s%u", j ? "," : "", formats[j]);
        }
        printf("],\"capture_format_listed\":%s}\n", supported ? "true" : "false");
    }
    fflush(stdout); return 0;
}
static int active_crtc(int fd, uint32_t *id, unsigned *index, unsigned *width, unsigned *height) {
    struct drm_mode_card_res res = {0}; uint32_t crtcs[MAX_OBJECTS];
    if (call(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return -1;
    if (!res.count_crtcs || res.count_crtcs > 32) { errno = ENODATA; return -1; }
    unsigned capacity = res.count_crtcs;
    res.crtc_id_ptr = PTR(crtcs);
    /* Request only the CRTC array; other pointers remainNULL. */
    res.count_fbs = 0; res.count_connectors = 0; res.count_encoders = 0;
    if (call(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return -1;
    if (res.count_crtcs > capacity) { errno = EAGAIN; return -1; }
    for (unsigned i = 0; i < res.count_crtcs; ++i) {
        struct drm_mode_crtc crtc = {0}; crtc.crtc_id = crtcs[i];
        if (call(fd, DRM_IOCTL_MODE_GETCRTC, &crtc)) return -1;
        if (crtc.mode_valid && crtc.mode.hdisplay && crtc.mode.vdisplay &&
            crtc.mode.hdisplay <= 8192 && crtc.mode.vdisplay <= 8192) {
            *id = crtc.crtc_id; *index = i; *width = crtc.mode.hdisplay; *height = crtc.mode.vdisplay;
            return 0;
        }
    }
    errno = ENODATA; return -1;
}
static int suitable_plane(int fd, const uint32_t *ids, unsigned count, unsigned index,
                          uint32_t format, uint32_t *selected) {
    for (unsigned i = 0; i < count; ++i) {
        struct drm_mode_get_plane plane = {0}; uint32_t formats[MAX_FORMATS];
        plane.plane_id = ids[i];
        if (call(fd, DRM_IOCTL_MODE_GETPLANE, &plane)) return -1;
        if (!(plane.possible_crtcs & (1u << index))) continue;
        if (plane.count_format_types > MAX_FORMATS) { errno = EOVERFLOW; return -1; }
        unsigned capacity = plane.count_format_types; plane.format_type_ptr = PTR(formats);
        if (call(fd, DRM_IOCTL_MODE_GETPLANE, &plane)) return -1;
        if (plane.count_format_types > capacity) { errno = EAGAIN; return -1; }
        for (unsigned j = 0; j < plane.count_format_types; ++j)
            if (formats[j] == format) { *selected = ids[i]; return 0; }
    }
    errno = ENOTSUP; return -1;
}
static const char *required_properties[10] = {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
                                             "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
static int plane_properties(int fd, uint32_t plane, uint32_t *required) {
    struct drm_mode_obj_get_properties obj = {0};
    obj.obj_id = plane; obj.obj_type = DRM_MODE_OBJECT_PLANE;
    if (call(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &obj)) return -1;
    if (!obj.count_props || obj.count_props > MAX_PROPS) { errno = EOVERFLOW; return -1; }
    uint32_t ids[MAX_PROPS]; uint64_t values[MAX_PROPS]; unsigned capacity = obj.count_props;
    obj.props_ptr = PTR(ids); obj.prop_values_ptr = PTR(values);
    if (call(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &obj)) return -1;
    if (obj.count_props > capacity) { errno = EAGAIN; return -1; }
    memset(required, 0, 10 * sizeof(*required));
    for (unsigned i = 0; i < obj.count_props; ++i) {
        struct drm_mode_get_property property = {0}; property.prop_id = ids[i];
        if (call(fd, DRM_IOCTL_MODE_GETPROPERTY, &property)) return -1;
        property.name[sizeof(property.name) - 1] = 0;
        for (unsigned j = 0; j < 10; ++j) if (!strcmp(property.name, required_properties[j])) {
            if (required[j]) { errno = EPROTO; return -1; }
            required[j] = ids[i];
        }
    }
    for (unsigned i = 0; i < 10; ++i) if (!required[i]) { errno = ENOTSUP; return -1; }
    return 0;
}

static int self_test(void) {
    int ok = numbered_node("/dev/video0", "/dev/video") && !numbered_node("/dev/video0/../null", "/dev/video") &&
             !numbered_node("/dev/dri/renderD128", "/dev/dri/card") &&
             mapped_format(V4L2_PIX_FMT_XBGR32) == DRM_FORMAT_XRGB8888 &&
             mapped_format(V4L2_PIX_FMT_XRGB32) == DRM_FORMAT_BGRX8888 &&
             mapped_format(V4L2_PIX_FMT_YUYV) == DRM_FORMAT_YUYV && !mapped_format(V4L2_PIX_FMT_NV12);
    struct v4l2_pix_format p = {0}; uint32_t fmt, pitch;
    p.width = 1920; p.height = 1080; p.bytesperline = 3840; p.sizeimage = 4147200;
    p.pixelformat = V4L2_PIX_FMT_YUYV; p.field = V4L2_FIELD_NONE;
    ok &= valid_layout(&p, &fmt, &pitch); p.width = 1919; ok &= !valid_layout(&p, &fmt, &pitch);
    p.width = 1920; p.sizeimage = 1; ok &= !valid_layout(&p, &fmt, &pitch);
    printf("CFZC SELFTEST {\"passed\":%s,\"device_io\":false}\n", ok ? "true" : "false");
    return ok ? 0 : 1;
}
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
    if (argc != 5 || strcmp(argv[1], "--capture") || strcmp(argv[3], "--drm") ||
        !numbered_node(argv[2], "/dev/video") || !numbered_node(argv[4], "/dev/dri/card")) {
        fputs("usage: dma-buf-probe --capture /dev/videoN --drm /dev/dri/cardN\n", stderr); return 2;
    }
    struct sigaction action; memset(&action, 0, sizeof(action)); action.sa_handler = timeout_handler;
    sigemptyset(&action.sa_mask); sigaction(SIGALRM, &action, NULL); alarm(6);
    int video = -1, drm = -1, dma = -1, allocated = 0, error = 0, cleanup_ok = 1;
    int exported = 0, imported = 0, added = 0, attempted = 0, accepted = 0;
    uint32_t handle = 0, fb_id = 0, format = 0, pitch = 0, plane = 0, crtc = 0;
    unsigned crtc_index = 0, dw = 0, dh = 0, planes_count = 0;
    uint32_t planes[MAX_OBJECTS];
    struct v4l2_format capture_format; memset(&capture_format, 0, sizeof(capture_format));
    const char *stage = "open_capture";
#define TRY(name, expr) do { stage = (name); if ((expr) < 0) { error = errno; goto cleanup; } step(stage, 0); } while (0)
    TRY("open_capture", (video = opened_node(argv[2], 81)));
    struct v4l2_capability cap = {0}; TRY("capture_querycap", call(video, VIDIOC_QUERYCAP, &cap));
    uint32_t caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
        stage = "capture_single_planar_required"; error = ENOTSUP; goto cleanup;
    }
    capture_format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    TRY("capture_get_format", call(video, VIDIOC_G_FMT, &capture_format));
    if (!valid_layout(&capture_format.fmt.pix, &format, &pitch)) {
        stage = "capture_linear_packing_mapping"; error = ENOTSUP; goto cleanup;
    }
    TRY("open_drm", (drm = opened_node(argv[4], 226)));
    struct drm_set_client_cap client = {DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1};
    TRY("drm_universal_planes_client_cap", call(drm, DRM_IOCTL_SET_CLIENT_CAP, &client));
    TRY("drm_enumerate_planes", drm_planes(drm, planes, &planes_count, format));
    client.capability = DRM_CLIENT_CAP_ATOMIC;
    TRY("drm_atomic_client_cap", call(drm, DRM_IOCTL_SET_CLIENT_CAP, &client));
    struct v4l2_requestbuffers request = {0};
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; request.memory = V4L2_MEMORY_MMAP; request.count = 2;
    TRY("capture_reqbufs_owned", call(video, VIDIOC_REQBUFS, &request)); allocated = 1;
    if (!request.count || request.count > 8) { error = EOVERFLOW; goto cleanup; }
    struct v4l2_buffer buffer = {0}; buffer.type = request.type; buffer.memory = request.memory;
    TRY("capture_query_owned_buffer", call(video, VIDIOC_QUERYBUF, &buffer));
    if (buffer.length < capture_format.fmt.pix.sizeimage) { error = EOVERFLOW; goto cleanup; }
    struct v4l2_exportbuffer export = {0}; export.type = request.type; export.flags = O_CLOEXEC | O_RDWR;
    TRY("capture_expbuf", call(video, VIDIOC_EXPBUF, &export)); dma = export.fd;
    if (dma < 0) { error = EIO; goto cleanup; } exported = 1;
    struct drm_prime_handle prime = {0}; prime.fd = dma;
    TRY("drm_prime_fd_to_handle", call(drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime)); handle = prime.handle;
    if (!handle) { error = EIO; goto cleanup; } imported = 1;
    struct drm_get_cap modifier_cap = {DRM_CAP_ADDFB2_MODIFIERS, 0};
    TRY("drm_linear_modifier_cap", call(drm, DRM_IOCTL_GET_CAP, &modifier_cap));
    if (!modifier_cap.value) { error = ENOTSUP; goto cleanup; }
    struct drm_mode_fb_cmd2 fb; memset(&fb, 0, sizeof(fb));
    fb.width = capture_format.fmt.pix.width; fb.height = capture_format.fmt.pix.height;
    fb.pixel_format = format; fb.handles[0] = handle; fb.pitches[0] = pitch;
    fb.flags = DRM_MODE_FB_MODIFIERS; fb.modifier[0] = DRM_FORMAT_MOD_LINEAR;
    TRY("drm_addfb2_owned_linear", call(drm, DRM_IOCTL_MODE_ADDFB2, &fb)); fb_id = fb.fb_id;
    if (!fb_id) { error = EIO; goto cleanup; } added = 1;
    TRY("drm_existing_active_crtc", active_crtc(drm, &crtc, &crtc_index, &dw, &dh));
    TRY("drm_format_compatible_plane", suitable_plane(drm, planes, planes_count, crtc_index, format, &plane));
    uint32_t property_ids[10]; TRY("drm_required_plane_properties", plane_properties(drm, plane, property_ids));
    uint32_t counts = 10;
    uint64_t values[10] = {fb_id, crtc, 0, 0, (uint64_t)fb.width << 16, (uint64_t)fb.height << 16, 0, 0, dw, dh};
    struct drm_mode_atomic atomic; memset(&atomic, 0, sizeof(atomic));
    atomic.flags = DRM_MODE_ATOMIC_TEST_ONLY; atomic.count_objs = 1;
    atomic.objs_ptr = PTR(&plane); atomic.count_props_ptr = PTR(&counts);
    atomic.props_ptr = PTR(property_ids); atomic.prop_values_ptr = PTR(values);
    attempted = 1;
    TRY("drm_atomic_test_only_no_modeset", call(drm, DRM_IOCTL_MODE_ATOMIC, &atomic)); accepted = 1;
cleanup:
    if (error) step(stage, error);
    /* No global source/CRTC/plane state was committed. Only our unused FB dies. */
    if (fb_id && ioctl(drm, DRM_IOCTL_MODE_RMFB, &fb_id)) { cleanup_ok = 0; step("cleanup_owned_fb", errno); }
    if (handle) { struct drm_gem_close gem = {handle, 0}; if (ioctl(drm, DRM_IOCTL_GEM_CLOSE, &gem)) { cleanup_ok = 0; step("cleanup_owned_gem", errno); } }
    if (dma >= 0 && close(dma)) cleanup_ok = 0;
    if (allocated) { struct v4l2_requestbuffers release = {0}; release.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; release.memory = V4L2_MEMORY_MMAP;
        if (ioctl(video, VIDIOC_REQBUFS, &release)) { cleanup_ok = 0; step("cleanup_owned_capture_buffers", errno); } }
    if (drm >= 0 && close(drm)) cleanup_ok = 0;
    if (video >= 0 && close(video)) cleanup_ok = 0;
    alarm(0);
    printf("CFZC RESULT {\"stage\":\"%s\",\"errno\":%d,\"capture_fourcc\":%u,\"drm_fourcc\":%u,"
        "\"width\":%u,\"height\":%u,\"pitch\":%u,\"capture_exported\":%s,\"prime_imported\":%s,"
        "\"own_framebuffer_added\":%s,\"test_only_attempted\":%s,\"test_only_accepted\":%s,"
        "\"cleanup_ok\":%s,\"modeset_performed\":false,\"streaming_started\":false,"
        "\"physically_shown\":false,\"protected_content\":false,\"fence_sync_tested\":false}\n",
        stage, error, capture_format.fmt.pix.pixelformat, format, capture_format.fmt.pix.width,
        capture_format.fmt.pix.height, pitch, exported ? "true" : "false", imported ? "true" : "false",
        added ? "true" : "false", attempted ? "true" : "false", accepted ? "true" : "false", cleanup_ok ? "true" : "false");
    return !cleanup_ok ? 1 : accepted ? 0 : 3;
}
