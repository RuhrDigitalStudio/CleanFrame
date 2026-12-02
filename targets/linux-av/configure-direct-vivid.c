/* SPDX-License-Identifier: MIT */
/* Configure only the two synthetic inputs of the opt-in A72/COMPAT QA guest. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum { WIDTH = 1280, HEIGHT = 720, PITCH = WIDTH * 4 };

static ssize_t read_small(const char *path, char *bytes, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t length = read(fd, bytes, capacity - 1);
    close(fd);
    if (length <= 0 || (size_t)length == capacity - 1)
        return -1;
    bytes[length] = 0;
    return length;
}

static bool synthetic_guest(void)
{
    char text[4096];
    static const char compatible[] = "linux,dummy-virt";
    ssize_t length = read_small("/proc/device-tree/compatible", text, sizeof(text));
    if (length < 0 || !memmem(text, (size_t)length, compatible, sizeof(compatible)) ||
        read_small("/proc/cmdline", text, sizeof(text)) < 0)
        return false;
    bool qa = false, direct = false;
    for (char *word = strtok(text, " \n\t"); word; word = strtok(NULL, " \n\t")) {
        qa |= strcmp(word, "cleanframe.qa=1") == 0;
        direct |= strcmp(word, "cleanframe.direct=1") == 0 || strcmp(word, "cleanframe.direct-fixture=1") == 0;
    }
    return qa && direct;
}

static bool vivid_input(int fd)
{
    struct stat identity;
    struct v4l2_capability cap = {0};
    if (fd < 0 || fstat(fd, &identity) < 0 || !S_ISCHR(identity.st_mode) ||
        ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0 ||
        memcmp(cap.driver, "vivid", sizeof("vivid")) != 0)
        return false;
    unsigned capabilities = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ?
                             cap.device_caps : cap.capabilities;
    return (capabilities & V4L2_CAP_VIDEO_CAPTURE) && (capabilities & V4L2_CAP_STREAMING);
}

static bool configure_input(int fd, unsigned node, const char *label)
{
    struct v4l2_format format = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .fmt.pix = {
            .width = WIDTH, .height = HEIGHT, .pixelformat = V4L2_PIX_FMT_XBGR32,
            .field = V4L2_FIELD_NONE, .bytesperline = PITCH,
            .colorspace = V4L2_COLORSPACE_SRGB, .xfer_func = V4L2_XFER_FUNC_SRGB,
            .quantization = V4L2_QUANTIZATION_FULL_RANGE,
            .priv = V4L2_PIX_FMT_PRIV_MAGIC, .flags = V4L2_PIX_FMT_FLAG_SET_CSC,
        },
    };
    /* Local exact-driver guard above; query the vivid private menu before
     * selecting a color-bar intensity so this cannot silently pick another pattern. */
    const unsigned test_pattern = 0x00f0f000;
    struct v4l2_querymenu menu = {.id = test_pattern, .index = node};
    struct v4l2_control control = {.id = test_pattern, .value = (int)node};
    if (ioctl(fd, VIDIOC_QUERYMENU, &menu) < 0 || strcmp((const char *)menu.name, label) != 0 ||
        ioctl(fd, VIDIOC_S_CTRL, &control) < 0 ||
        ioctl(fd, VIDIOC_S_FMT, &format) < 0)
        return false;

    format = (struct v4l2_format){.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (ioctl(fd, VIDIOC_G_FMT, &format) < 0)
        return false;
    const struct v4l2_pix_format *pix = &format.fmt.pix;
    fprintf(stderr, "DIRECT_VIVID %s %ux%u format=%08x field=%u pitch=%u size=%u colorspace=%u quantization=%u xfer=%u\n",
            label, pix->width, pix->height, pix->pixelformat, pix->field, pix->bytesperline,
            pix->sizeimage, pix->colorspace, pix->quantization, pix->xfer_func);
    struct v4l2_streamparm rate = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (ioctl(fd, VIDIOC_G_PARM, &rate) < 0 ||
        !(rate.parm.capture.capability & V4L2_CAP_TIMEPERFRAME) ||
        !rate.parm.capture.timeperframe.numerator || !rate.parm.capture.timeperframe.denominator)
        return false;
    printf("CFHW DIRECT_VIVID_RATE node=%u numerator=%u denominator=%u\n", node,
           rate.parm.capture.timeperframe.numerator, rate.parm.capture.timeperframe.denominator);
    return pix->width == WIDTH && pix->height == HEIGHT && pix->pixelformat == V4L2_PIX_FMT_XBGR32 &&
           pix->field == V4L2_FIELD_NONE && pix->bytesperline == PITCH && pix->sizeimage == PITCH * HEIGHT &&
           pix->quantization != V4L2_QUANTIZATION_LIM_RANGE;
}

int main(void)
{
    if (!synthetic_guest()) {
        fputs("CFHW DIRECT_VIVID failed\n", stderr);
        return 2;
    }
    int flags = O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW;
    int first = open("/dev/video0", flags);
    int second = open("/dev/video1", flags);
    bool configured = vivid_input(first) && vivid_input(second) &&
                      configure_input(first, 0, "75% Colorbar") && configure_input(second, 1, "100% Colorbar");
    if (first >= 0)
        close(first);
    if (second >= 0)
        close(second);
    if (!configured) {
        fputs("CFHW DIRECT_VIVID failed\n", stderr);
        return 1;
    }
    puts("CFHW DIRECT_VIVID_READY width=1280 height=720 format=XBGR32 pitch=5120");
    return 0;
}
