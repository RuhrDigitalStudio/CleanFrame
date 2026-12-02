/* SPDX-License-Identifier: MIT */
/* Nike-L KMS inventory using only public query ioctls. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifndef __user
#define __user
#endif
#include "../linux-av/qa-drm-uapi-v6.1/drm.h"

#define CARD "/dev/dri/card0"
#define CARD_CLASS "/sys/class/drm/card0"
#define MAX_OBJECTS 32u
#define MAX_FORMATS 64u

#if defined(CLEANFRAME_DRM_STATUS_QEMU_QA)
#define BOARD_COMPATIBLE "linux,dummy-virt"
#define CARD_DRIVER "virtio_gpu"
#else
#define BOARD_COMPATIBLE "samsung,sdp-nikel"
#define CARD_DRIVER "sdp-drm"
#define CARD_COMPATIBLE "samsung,sdp-drm"
#endif

static size_t read_document(const char *path, char *buf, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    size_t read_bytes = 0;
    while (read_bytes < capacity) {
        ssize_t length = read(fd, buf + read_bytes, capacity - read_bytes);
        if (length <= 0) {
            close(fd);
            return length == 0 ? read_bytes : 0;
        }
        read_bytes += (size_t)length;
    }
    close(fd);
    return 0;
}

static bool has_compatible(const char *path, const char *name)
{
    char compatibles[512];
    size_t length = read_document(path, compatibles, sizeof(compatibles));
    for (size_t offset = 0; offset < length;) {
        const char *value = compatibles + offset;
        const char *end = memchr(value, 0, length - offset);
        if (!end)
            return false;
        if (!strcmp(value, name))
            return true;
        offset += (size_t)(end - value) + 1;
    }
    return false;
}

static bool intended_card(void)
{
    char link[512], number[32];
    ssize_t length = readlink(CARD_CLASS "/device/driver", link, sizeof(link) - 1);
    if (length <= 0 || (size_t)length >= sizeof(link) - 1)
        return false;
    link[length] = 0;
    const char *driver = strrchr(link, '/');
    static const char expected[] = "226:0\n";
    if (!driver || strcmp(driver + 1, CARD_DRIVER) ||
        read_document(CARD_CLASS "/dev", number, sizeof(number)) != sizeof(expected) - 1 ||
        memcmp(number, expected, sizeof(expected) - 1))
        return false;
#if defined(CARD_COMPATIBLE)
    return has_compatible(CARD_CLASS "/device/of_node/compatible", CARD_COMPATIBLE);
#else
    return true;
#endif
}

static int report_error(const char *stage, int error)
{
    printf("{\"event\":\"error\",\"stage\":\"%s\",\"errno\":%d}\n", stage, error);
    return 1;
}

static int report_routes(int fd)
{
    uint32_t crtcs[MAX_OBJECTS], connectors[MAX_OBJECTS];
    struct drm_mode_card_res resources = {0};
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) < 0)
        return report_error("getresources_count", errno);
    uint32_t crtc_count = resources.count_crtcs;
    uint32_t connector_count = resources.count_connectors;
    if (crtc_count > MAX_OBJECTS || connector_count > MAX_OBJECTS)
        return report_error("getresources_count", E2BIG);
    resources.count_fbs = 0;
    resources.count_encoders = 0;
    resources.crtc_id_ptr = (uintptr_t)crtcs;
    resources.connector_id_ptr = (uintptr_t)connectors;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) < 0)
        return report_error("getresources_ids", errno);
    if (crtc_count != resources.count_crtcs || connector_count != resources.count_connectors)
        return report_error("getresources_ids", EAGAIN);
    printf("{\"event\":\"resources\",\"crtcs\":%" PRIu32 ",\"connectors\":%" PRIu32 "}\n",
           crtc_count, connector_count);
    for (uint32_t i = 0; i < crtc_count; ++i) {
        struct drm_mode_crtc crtc = {.crtc_id = crtcs[i]};
        if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) < 0)
            return report_error("getcrtc", errno);
        printf("{\"event\":\"crtc\",\"id\":%" PRIu32 ",\"index\":%" PRIu32
               ",\"fb\":%" PRIu32 ",\"mode_valid\":%s,\"width\":%u,\"height\":%u}\n",
               crtc.crtc_id, i, crtc.fb_id, crtc.mode_valid ? "true" : "false",
               (unsigned)crtc.mode.hdisplay, (unsigned)crtc.mode.vdisplay);
    }
    for (uint32_t i = 0; i < connector_count; ++i) {
        struct drm_mode_modeinfo unused_mode = {0};
        struct drm_mode_get_connector connector = {
            .connector_id = connectors[i], .count_modes = 1,
            .modes_ptr = (uintptr_t)&unused_mode
        };
        /* GETCONNECTOR with count_modes == 0 can force connector detection. */
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) < 0)
            return report_error("getconnector", errno);
        printf("{\"event\":\"connector\",\"id\":%" PRIu32 ",\"type\":%" PRIu32
               ",\"type_id\":%" PRIu32 ",\"connection\":%" PRIu32 ",\"encoder\":%" PRIu32 "}\n",
               connector.connector_id, connector.connector_type,
               connector.connector_type_id, connector.connection, connector.encoder_id);
        if (connector.encoder_id) {
            struct drm_mode_get_encoder encoder = {.encoder_id = connector.encoder_id};
            if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &encoder) < 0)
                return report_error("getencoder", errno);
            printf("{\"event\":\"encoder\",\"id\":%" PRIu32 ",\"connector\":%" PRIu32
                   ",\"crtc\":%" PRIu32 ",\"possible_crtcs\":%" PRIu32 "}\n",
                   encoder.encoder_id, connector.connector_id, encoder.crtc_id, encoder.possible_crtcs);
        }
    }
    return 0;
}

static int report_planes(int fd)
{
    uint32_t ids[MAX_OBJECTS];
    struct drm_mode_get_plane_res resources = {0};
    if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &resources) < 0)
        return report_error("getplaneresources_count", errno);
    uint32_t count = resources.count_planes;
    if (count > MAX_OBJECTS)
        return report_error("getplaneresources_count", E2BIG);
    resources.plane_id_ptr = (uintptr_t)ids;
    if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &resources) < 0)
        return report_error("getplaneresources_ids", errno);
    if (count != resources.count_planes)
        return report_error("getplaneresources_ids", EAGAIN);
    printf("{\"event\":\"plane_resources\",\"count\":%" PRIu32 ",\"universal_requested\":false}\n", count);
    for (uint32_t i = 0; i < count; ++i) {
        struct drm_mode_get_plane plane = {.plane_id = ids[i]};
        uint32_t formats[MAX_FORMATS];
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane) < 0)
            return report_error("getplane_count", errno);
        uint32_t format_count = plane.count_format_types;
        if (format_count > MAX_FORMATS)
            return report_error("getplane_count", E2BIG);
        plane.format_type_ptr = (uintptr_t)formats;
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane) < 0)
            return report_error("getplane_formats", errno);
        if (format_count != plane.count_format_types)
            return report_error("getplane_formats", EAGAIN);
        printf("{\"event\":\"plane\",\"id\":%" PRIu32 ",\"crtc\":%" PRIu32 ",\"fb\":%" PRIu32
               ",\"possible_crtcs\":%" PRIu32 ",\"formats\":[", plane.plane_id, plane.crtc_id,
               plane.fb_id, plane.possible_crtcs);
        for (uint32_t f = 0; f < format_count; ++f)
            printf("%s\"%08" PRIx32 "\"", f ? "," : "", formats[f]);
        puts("]}");
    }
    return 0;
}

int main(void)
{
    if (!has_compatible("/sys/firmware/devicetree/base/compatible", BOARD_COMPATIBLE) ||
        !intended_card())
        return report_error("identity", ENODEV);
    struct stat expected, opened;
    if (lstat(CARD, &expected) < 0)
        return report_error("card_stat", errno);
    if (!S_ISCHR(expected.st_mode) || major(expected.st_rdev) != 226 || minor(expected.st_rdev) != 0)
        return report_error("card_stat", ENODEV);
    int fd = open(CARD, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return report_error("card_open", errno);
    int rc;
    if (fstat(fd, &opened) < 0)
        rc = report_error("card_recheck", errno);
    else if (!S_ISCHR(opened.st_mode) || opened.st_rdev != expected.st_rdev ||
             opened.st_dev != expected.st_dev || opened.st_ino != expected.st_ino || !intended_card())
        rc = report_error("card_recheck", ESTALE);
    else {
        rc = report_routes(fd);
        if (rc == 0)
            rc = report_planes(fd);
    }
    if (close(fd) < 0 && rc == 0)
        return report_error("card_close", errno);
    if (rc == 0)
        puts("{\"event\":\"complete\",\"schema\":1,\"mode_writes\":false,\"physical_picture_verified\":false}");
    return rc;
}
