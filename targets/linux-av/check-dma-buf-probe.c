/* SPDX-License-Identifier: MIT. Mock ALL device operations; actual probe code.
 * No physical nodes are opened. Confirms one-shot TEST_ONLY and own cleanup.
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
#include <stdarg.h>

static int fake_open(const char *, int, ...);
static int fake_stat(int, struct stat *);
static int fake_close(int);
static int fake_ioctl(int, unsigned long, ...);
#define open fake_open
#define fstat fake_stat
#define close fake_close
#define ioctl fake_ioctl
#define main cf_probe_original_main
#include "dma-buf-probe.c"
#undef main
#undef ioctl
#undef close
#undef fstat
#undef open

static unsigned checks, failures;
static int scenario, own_video, own_drm, own_dma, own_buffers, own_handle, own_fb;
static int test_calls, forbidden, requests, buffer_releases, gem_releases, fb_releases;
static void check(int ok, const char *name) {
    checks++; if (!ok) failures++;
    printf("CFZCQA CHECK %s %s\n", name, ok ? "PASS" : "FAIL");
}
static int fake_open(const char *path, int flags, ...) {
    check((flags & (O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)) ==
        (O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK), "explicit_safe_open_flags");
    if (!strcmp(path, "/dev/video0")) { own_video = 1; return 10; }
    if (!strcmp(path, "/dev/dri/card0")) { own_drm = 1; return 11; }
    errno = EACCES; return -1;
}
static int fake_stat(int fd, struct stat *st) {
    memset(st, 0, sizeof(*st)); st->st_mode = S_IFCHR | 0600;
    st->st_rdev = makedev(fd == 10 ? 81 : 226, 0); return 0;
}
static int fake_close(int fd) {
    if (fd == 10) { check(!own_buffers, "capture_buffers_released_before_close"); own_video = 0; }
    else if (fd == 11) { check(!own_fb && !own_handle, "own_drm_objects_released_before_close"); own_drm = 0; }
    else if (fd == 12) { check(own_dma, "close_only_owned_dma_fd_once"); own_dma = 0; }
    else check(0, "never_close_foreign_fd");
    return 0;
}
static int fake_ioctl(int fd, unsigned long operation, ...) {
    (void)fd;
    va_list ap; va_start(ap, operation); void *arg = va_arg(ap, void *); va_end(ap);
    if (operation == VIDIOC_QUERYCAP) {
        struct v4l2_capability *v = arg;
        v->capabilities = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING; return 0;
    }
    if (operation == VIDIOC_G_FMT) {
        struct v4l2_format *v = arg;
        v->fmt.pix = (struct v4l2_pix_format){.width = 1920, .height = 1080,
            .pixelformat = V4L2_PIX_FMT_YUYV, .field = V4L2_FIELD_NONE,
            .bytesperline = 3840, .sizeimage = 4147200}; return 0;
    }
    if (operation == VIDIOC_REQBUFS) {
        struct v4l2_requestbuffers *v = arg;
        if (v->count) { requests++; if (scenario == 6) { errno = EBUSY; return -1; }
            check(!own_buffers, "allocate_only_own_queue_once"); own_buffers = 1; }
        else { check(own_buffers, "release_only_allocated_capture_queue"); own_buffers = 0; buffer_releases++; }
        return 0;
    }
    if (operation == VIDIOC_QUERYBUF) { ((struct v4l2_buffer *)arg)->length = 4147200; return 0; }
    if (operation == VIDIOC_EXPBUF) {
        struct v4l2_exportbuffer *v = arg;
        check(own_buffers && !v->index && !v->plane && v->flags == (O_CLOEXEC | O_RDWR), "export_owned_single_plane_buffer");
        if (scenario == 1) { errno = EINVAL; return -1; }
        v->fd = 12; own_dma = 1; return 0;
    }
    if (operation == DRM_IOCTL_SET_CLIENT_CAP) {
        struct drm_set_client_cap *v = arg;
        check(v->value == 1 && (v->capability == DRM_CLIENT_CAP_ATOMIC ||
            v->capability == DRM_CLIENT_CAP_UNIVERSAL_PLANES), "only_local_client_caps"); return 0;
    }
    if (operation == DRM_IOCTL_MODE_GETPLANERESOURCES) {
        struct drm_mode_get_plane_res *v = arg;
        if (v->plane_id_ptr) *(uint32_t *)(uintptr_t)v->plane_id_ptr = 30;
        v->count_planes = 1; return 0;
    }
    if (operation == DRM_IOCTL_MODE_GETPLANE) {
        struct drm_mode_get_plane *v = arg;
        if (v->format_type_ptr) *(uint32_t *)(uintptr_t)v->format_type_ptr =
            scenario == 7 ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_YUYV;
        v->count_format_types = 1; v->possible_crtcs = 1; return 0;
    }
    if (operation == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
        struct drm_prime_handle *v = arg;
        check(v->fd == 12 && own_dma && !v->flags, "import_only_owned_dma_fd");
        if (scenario == 2) { errno = ENODEV; return -1; }
        v->handle = 70; own_handle = 1; return 0;
    }
    if (operation == DRM_IOCTL_GET_CAP) { ((struct drm_get_cap *)arg)->value = scenario == 8 ? 0 : 1; return 0; }
    if (operation == DRM_IOCTL_MODE_ADDFB2) {
        struct drm_mode_fb_cmd2 *v = arg;
        check(own_handle && v->handles[0] == 70 && v->width == 1920 && v->height == 1080 &&
            v->pixel_format == DRM_FORMAT_YUYV && v->pitches[0] == 3840 && !v->offsets[0] &&
            v->flags == DRM_MODE_FB_MODIFIERS && v->modifier[0] == DRM_FORMAT_MOD_LINEAR,
            "exact_linear_format_pitch_owned_fb");
        if (scenario == 3) { errno = EINVAL; return -1; }
        v->fb_id = 80; own_fb = 1; return 0;
    }
    if (operation == DRM_IOCTL_MODE_GETRESOURCES) {
        struct drm_mode_card_res *v = arg;
        if (v->crtc_id_ptr) {
            check(!v->count_fbs && !v->count_connectors && !v->count_encoders,
                  "no_null_resource_array_copy");
            *(uint32_t *)(uintptr_t)v->crtc_id_ptr = 20;
        }
        v->count_crtcs = 1; v->count_fbs = 1; v->count_connectors = 1; v->count_encoders = 1; return 0;
    }
    if (operation == DRM_IOCTL_MODE_GETCRTC) {
        struct drm_mode_crtc *v = arg;
        v->mode_valid = 1; v->mode.hdisplay = 1920; v->mode.vdisplay = 1080; return 0;
    }
    if (operation == DRM_IOCTL_MODE_OBJ_GETPROPERTIES) {
        struct drm_mode_obj_get_properties *v = arg;
        if (v->props_ptr) for (unsigned i = 0; i < 10; ++i) ((uint32_t *)(uintptr_t)v->props_ptr)[i] = 40 + i;
        v->count_props = 10; return 0;
    }
    if (operation == DRM_IOCTL_MODE_GETPROPERTY) {
        struct drm_mode_get_property *v = arg;
        if (v->prop_id < 40 || v->prop_id >= 50) { errno = EINVAL; return -1; }
        snprintf(v->name, sizeof(v->name), "%s", required_properties[v->prop_id - 40]); return 0;
    }
    if (operation == DRM_IOCTL_MODE_ATOMIC) {
        struct drm_mode_atomic *v = arg;
        check(v->flags == DRM_MODE_ATOMIC_TEST_ONLY && v->count_objs == 1 &&
            *(uint32_t *)(uintptr_t)v->objs_ptr == 30 &&
            *(uint32_t *)(uintptr_t)v->count_props_ptr == 10, "atomic_strictly_test_only_no_modeset");
        const uint64_t expected[10] = {80, 20, 0, 0, 1920u << 16, 1080u << 16, 0, 0, 1920, 1080};
        check(!memcmp((void *)(uintptr_t)v->prop_values_ptr, expected, sizeof(expected)), "test_only_uses_existing_crtc_and_exact_crop");
        for (unsigned i = 0; i < 10; ++i)
            check(((uint32_t *)(uintptr_t)v->props_ptr)[i] == 40 + i, "required_property_ids_from_kernel");
        test_calls++;
        if (scenario == 4) { errno = EACCES; return -1; }
        return 0;
    }
    if (operation == DRM_IOCTL_MODE_RMFB) {
        check(own_fb && *(uint32_t *)arg == 80, "remove_only_own_never_bound_fb"); own_fb = 0; fb_releases++; return 0;
    }
    if (operation == DRM_IOCTL_GEM_CLOSE) {
        check(own_handle && ((struct drm_gem_close *)arg)->handle == 70, "close_only_own_import_handle"); own_handle = 0; gem_releases++; return 0;
    }
    forbidden++; errno = EPERM; return -1;
}
int main(void) {
    char *args[] = {"probe", "--capture", "/dev/video0", "--drm", "/dev/dri/card0", NULL};
    const int cases[] = {0, 1, 2, 3, 4, 6, 7, 8};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        scenario = cases[i]; expired = 0;
        own_video = own_drm = own_dma = own_buffers = own_handle = own_fb = 0;
        test_calls = forbidden = requests = buffer_releases = gem_releases = fb_releases = 0;
        errno = 0;
        int rc = cf_probe_original_main(5, args);
        check(rc == (scenario ? 3 : 0), "expected_supported_or_refusal_exit");
        check(!own_video && !own_drm && !own_dma && !own_buffers && !own_handle && !own_fb,
              "all_owned_resources_released_on_every_branch");
        check(!forbidden, "no_streamon_source_real_commit_or_master_ioctl");
        check(test_calls == (scenario == 0 || scenario == 4), "at_most_one_test_only_no_retry");
        check(requests == 1 && buffer_releases == (scenario != 6), "release_capture_only_after_own_allocation");
        check(gem_releases == (scenario != 1 && scenario != 2 && scenario != 6), "gem_cleanup_matches_successful_import");
        check(fb_releases == (scenario == 0 || scenario == 4 || scenario == 7), "fb_cleanup_matches_successful_addfb");
    }
    printf("CFZCQA RESULT {\"passed\":%s,\"checks\":%u,\"failed\":%u,\"device_io\":false,"
        "\"real_commit_permitted\":false}\n", failures ? "false" : "true", checks, failures);
    return failures ? 1 : 0;
}
