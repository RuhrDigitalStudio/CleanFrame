/* SPDX-License-Identifier: MIT */
/* Samsung Nike-L HDMI switch interface. Only the V4L2 source request is exposed. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int ioctl_retry(int fd, unsigned long request, int *selector)
{
    int result;
    do {
        result = ioctl(fd, request, selector);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int read_selector(int fd, int *selector)
{
    int cached = -1;
    if (ioctl_retry(fd, VIDIOC_G_INPUT, &cached) < 0)
        return -1;
    if (cached < 0 || cached > 0xffffff) {
        errno = EPROTO;
        return -1;
    }
    *selector = cached;
    return 0;
}

static int send_source(int fd, unsigned hdmi, int *selector)
{
    if (hdmi != 1 && hdmi != 3) {
        errno = EINVAL;
        return -1;
    }
    int requested = (int)hdmi - 1;
    int input = requested; /* Instance zero, exact selector for the physical port. */
    if (ioctl_retry(fd, VIDIOC_S_INPUT, &input) < 0 || read_selector(fd, selector) < 0)
        return -1;
    if (*selector != requested) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static bool supported_board(void)
{
    static const char needle[] = "samsung,sdp-nikel";
    char compatibles[512];
    FILE *f = fopen("/sys/firmware/devicetree/base/compatible", "rb");
    if (!f)
        return false;
    size_t count = fread(compatibles, 1, sizeof(compatibles), f);
    bool complete = feof(f) && !ferror(f);
    fclose(f);
    if (!complete)
        return false;
    for (size_t offset = 0; offset < count;) {
        char *end = memchr(compatibles + offset, '\0', count - offset);
        if (!end)
            break;
        size_t length = (size_t)(end - (compatibles + offset));
        if (length == sizeof(needle) - 1 && !memcmp(compatibles + offset, needle, length))
            return true;
        offset += length + 1;
    }
    return false;
}

static bool supported_device(const char *path, const struct stat *info)
{
    static const char prefix[] = "/dev/video";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0 || !S_ISCHR(info->st_mode))
        return false;
    const char *number = path + sizeof(prefix) - 1;
    size_t digits = strspn(number, "0123456789");
    if (digits == 0 || digits > 4 || number[digits] != '\0')
        return false;

    char sysfs[128];
    snprintf(sysfs, sizeof(sysfs), "/sys/class/video4linux/video%s/name", number);
    FILE *name = fopen(sysfs, "r");
    if (!name)
        return false;
    char value[256];
    bool switch_name = fgets(value, sizeof(value), name) && !strcmp(value, "hdmi_switch\n");
    fclose(name);
    if (!switch_name)
        return false;

    snprintf(sysfs, sizeof(sysfs), "/sys/class/video4linux/video%s/device/driver", number);
    ssize_t length = readlink(sysfs, value, sizeof(value) - 1);
    if (length <= 0 || (size_t)length == sizeof(value) - 1)
        return false;
    value[length] = '\0';
    const char *driver = strrchr(value, '/');
    if (!driver || strcmp(driver + 1, "tztv_hdmi_sw") != 0)
        return false;

    snprintf(sysfs, sizeof(sysfs), "/sys/class/video4linux/video%s/dev", number);
    FILE *device = fopen(sysfs, "r");
    if (!device)
        return false;
    unsigned dev_major, dev_minor;
    bool same_number = fscanf(device, "%u:%u", &dev_major, &dev_minor) == 2 &&
                       dev_major == major(info->st_rdev) && dev_minor == minor(info->st_rdev);
    fclose(device);
    return same_number;
}

int main(int argc, char **argv)
{
    unsigned hdmi = 0;
    if (argc == 4 && !strcmp(argv[2], "select") &&
        (!strcmp(argv[3], "1") || !strcmp(argv[3], "3"))) {
        hdmi = (unsigned)(argv[3][0] - '0');
    } else if (argc != 3 || strcmp(argv[2], "status") != 0) {
        fprintf(stderr, "Usage: cf-q60b-hdmi-route /dev/videoN [status | select 1 | select 3]\n");
        return 2;
    }

    struct stat expected, opened;
    if (!supported_board() || lstat(argv[1], &expected) < 0 ||
        !supported_device(argv[1], &expected)) {
        fputs("Nike-L HDMI switch identity is unavailable or does not match\n", stderr);
        return 2;
    }
    int fd = open(argv[1], (hdmi ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        perror("HDMI switch open");
        return 2;
    }
    if (fstat(fd, &opened) < 0 || !S_ISCHR(opened.st_mode) || opened.st_rdev != expected.st_rdev) {
        fputs("HDMI switch changed during open\n", stderr);
        close(fd);
        return 2;
    }
    int selected;
    int result = hdmi ? send_source(fd, hdmi, &selected) : read_selector(fd, &selected);
    int error = errno;
    close(fd);
    if (result != 0) {
        fprintf(stderr, "HDMI request/cache check: %s\n", strerror(error));
        return 2;
    }
    if (hdmi)
        printf("{\"requested_hdmi\":%u,\"cached_selector\":%d,\"picture_verified\":false}\n", hdmi, selected);
    else
        printf("{\"cached_selector\":%d,\"picture_verified\":false}\n", selected);
    return 0;
}
