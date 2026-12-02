/* SPDX-License-Identifier: MIT */
/* Drives the synthetic HDMI input of the QEMU source-change integration test. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
    VIVID_COLORSPACE = 0x00f0f000 + 25,
    VIVID_SIGNAL_MODE = 0x00f0f000 + 62,
    VIVID_TIMINGS = 0x00f0f000 + 63,
    VIVID_COLOR_SRGB = 2,
    VIVID_COLOR_BT2020 = 4,
    NO_SIGNAL = 1,
    SELECTED_TIMINGS = 4,
};

static bool synthetic_guest(void)
{
    const char compatible[] = "linux,dummy-virt";
    char text[4096];
    FILE *tree = fopen("/proc/device-tree/compatible", "rb");
    if (!tree)
        return false;
    size_t size = fread(text, 1, sizeof(text), tree);
    fclose(tree);
    bool virt = false;
    for (size_t i = 0; i + sizeof(compatible) <= size; i++)
        if ((!i || text[i - 1] == '\0') && memcmp(text + i, compatible, sizeof(compatible)) == 0)
            virt = true;
    if (!virt)
        return false;
    FILE *cmdline = fopen("/proc/cmdline", "r");
    if (!cmdline)
        return false;
    bool read = fgets(text, sizeof(text), cmdline) != NULL && strchr(text, '\n') != NULL;
    fclose(cmdline);
    if (!read)
        return false;
    for (char *word = strtok(text, " \n\t"); word; word = strtok(NULL, " \n\t"))
        if (strcmp(word, "cleanframe.source-events-qa=1") == 0)
            return true;
    return false;
}

static bool vivid_hdmi(int fd)
{
    struct stat identity;
    struct v4l2_capability cap = {0};
    struct v4l2_input input = {0};
    unsigned active;
    if (fd < 0 || fstat(fd, &identity) < 0 || !S_ISCHR(identity.st_mode) ||
        ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0 ||
        memcmp(cap.driver, "vivid", sizeof("vivid")) != 0 ||
        ioctl(fd, VIDIOC_G_INPUT, &active) < 0 || active != 0 ||
        ioctl(fd, VIDIOC_ENUMINPUT, &input) < 0 || !(input.capabilities & V4L2_IN_CAP_DV_TIMINGS))
        return false;
    unsigned caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    return (caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING);
}

static bool menu_entry(int fd, unsigned id, unsigned index, const char *name)
{
    struct v4l2_querymenu menu = {.id = id, .index = index};
    return ioctl(fd, VIDIOC_QUERYMENU, &menu) == 0 &&
           strncmp((const char *)menu.name, name, sizeof(menu.name)) == 0;
}

static int timing_index(int fd)
{
    struct v4l2_queryctrl menu = {.id = VIVID_TIMINGS};
    if (ioctl(fd, VIDIOC_QUERYCTRL, &menu) < 0 || menu.type != V4L2_CTRL_TYPE_MENU ||
        menu.minimum < 0 || menu.maximum > 256)
        return -1;
    for (int i = menu.minimum; i <= menu.maximum; i++)
        if (menu_entry(fd, VIVID_TIMINGS, (unsigned)i, "800x600p60"))
            return i;
    return -1;
}

static bool write_record(const char *text, int length, size_t capacity)
{
    /* The viewer shares the serial console. Publish each JSON record in one write. */
    return length > 0 && (size_t)length < capacity &&
           write(STDOUT_FILENO, text, (size_t)length) == length;
}

static bool query_timing(int fd, const char *phase, unsigned width, unsigned height)
{
    struct v4l2_dv_timings timings = {0};
    int result = ioctl(fd, VIDIOC_QUERY_DV_TIMINGS, &timings);
    int error = result < 0 ? errno : 0;
    char record[192];
    int length = snprintf(record, sizeof(record),
                          "CFVS TIMING {\"phase\":\"%s\",\"errno\":%d,\"width\":%u,\"height\":%u,\"interlaced\":%u}\n",
                          phase, error, timings.bt.width, timings.bt.height, timings.bt.interlaced);
    if (!write_record(record, length, sizeof(record)))
        return false;
    if (!width)
        return result < 0 && error == ENOLINK;
    return result == 0 && timings.type == V4L2_DV_BT_656_1120 && !timings.bt.interlaced &&
           timings.bt.width == width && timings.bt.height == height;
}

static bool near_60hz(const struct v4l2_bt_timings *timing)
{
    uint64_t width = (uint64_t)timing->width + timing->hfrontporch + timing->hsync + timing->hbackporch;
    uint64_t height = (uint64_t)timing->height + timing->vfrontporch + timing->vsync + timing->vbackporch;
    if (!width || !height || width > 10000 || height > 10000 || timing->pixelclock > 1000000000)
        return false;
    uint64_t millihz = timing->pixelclock * 1000 / (width * height);
    return millihz >= 59500 && millihz <= 60500;
}

static bool configure_4k_input(int fd)
{
    for (unsigned index = 0; index < 256; ++index) {
        struct v4l2_enum_dv_timings entry = {.index = index};
        if (ioctl(fd, VIDIOC_ENUM_DV_TIMINGS, &entry) < 0)
            return false;
        const struct v4l2_bt_timings *wanted = &entry.timings.bt;
        if (entry.timings.type != V4L2_DV_BT_656_1120 || wanted->interlaced ||
                wanted->width != 3840 || wanted->height != 2160 || !near_60hz(wanted))
            continue;
        struct v4l2_dv_timings actual = {0};
        return ioctl(fd, VIDIOC_S_DV_TIMINGS, &entry.timings) == 0 &&
               ioctl(fd, VIDIOC_G_DV_TIMINGS, &actual) == 0 && actual.type == V4L2_DV_BT_656_1120 &&
               !actual.bt.interlaced && actual.bt.width == 3840 && actual.bt.height == 2160 && near_60hz(&actual.bt);
    }
    return false;
}

static bool change_signal(int fd, int timing, bool signal, const char *phase)
{
    struct v4l2_ext_control values[] = {
        {.id = VIVID_SIGNAL_MODE, .value = signal ? SELECTED_TIMINGS : NO_SIGNAL},
        {.id = VIVID_TIMINGS, .value = timing},
    };
    /* These controls belong to one vivid cluster. One S_EXT_CTRLS changes
     * the signal mode and timing together, even while the viewer streams. */
    struct v4l2_ext_controls update = {.which = V4L2_CTRL_WHICH_CUR_VAL, .count = 2, .controls = values};
    printf("CFVS CHANGE phase=%s\n", phase);
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &update) < 0)
        return false;
    return query_timing(fd, phase, signal ? 800 : 0, signal ? 600 : 0);
}

static bool capture_format(int fd)
{
    struct v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (ioctl(fd, VIDIOC_G_FMT, &format) < 0)
        return false;
    char record[144];
    int length = snprintf(record, sizeof(record), "CFVS FORMAT {\"width\":%u,\"height\":%u,\"stride\":%u,\"field\":%u}\n",
                          format.fmt.pix.width, format.fmt.pix.height, format.fmt.pix.bytesperline, format.fmt.pix.field);
    return write_record(record, length, sizeof(record));
}

static bool change_colorspace(int fd, bool unsupported, const char *phase)
{
    struct v4l2_control control = {.id = VIVID_COLORSPACE,
        .value = unsupported ? VIVID_COLOR_BT2020 : VIVID_COLOR_SRGB};
    struct v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (ioctl(fd, VIDIOC_S_CTRL, &control) < 0 || ioctl(fd, VIDIOC_G_FMT, &format) < 0)
        return false;
    const struct v4l2_pix_format *pix = &format.fmt.pix;
    char record[192];
    int length = snprintf(record, sizeof(record), "CFVS COLORIMETRY {\"phase\":\"%s\",\"width\":%u,\"height\":%u,"
                          "\"field\":%u,\"colorspace\":%u,\"xfer_func\":%u}\n",
                          phase, pix->width, pix->height, pix->field, pix->colorspace, pix->xfer_func);
    return write_record(record, length, sizeof(record)) && pix->width == 1280 && pix->height == 720 &&
           pix->field == V4L2_FIELD_NONE && pix->colorspace == (unsupported ? V4L2_COLORSPACE_BT2020 : V4L2_COLORSPACE_SRGB);
}

static bool wait_success(pid_t child)
{
    int status;
    pid_t done;
    do { done = waitpid(child, &status, 0); } while (done < 0 && errno == EINTR);
    return done == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    bool direct = argc == 2 && strcmp(argv[1], "--direct") == 0;
    bool half_scale = argc == 2 && strcmp(argv[1], "--half-scale") == 0;
    bool color_recovery = argc == 2 && strcmp(argv[1], "--color-recovery") == 0;
    if ((!direct && !half_scale && !color_recovery && argc != 1) || !synthetic_guest())
        return 2;
    char command[40];
    if (direct) {
        pid_t config = fork();
        if (config < 0)
            return 5;
        if (!config) {
            execl("/usr/bin/configure-direct-vivid", "configure-direct-vivid", (char *)NULL);
            _exit(127);
        }
        if (!wait_success(config))
            return 3;
        puts("CFVS ORIGINAL_DISPLAY");
        if (!fgets(command, sizeof(command), stdin) || strcmp(command, "start\n") != 0)
            return 2;
    }
    int node = open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (!vivid_hdmi(node) || !menu_entry(node, VIVID_SIGNAL_MODE, NO_SIGNAL, "No Signal") ||
        !menu_entry(node, VIVID_SIGNAL_MODE, SELECTED_TIMINGS, "Selected DV Timings"))
        return 3;
    if (half_scale && !configure_4k_input(node)) {
        printf("CFVS ERROR stage=configure_4k errno=%d\n", errno);
        return 3;
    }
    if (color_recovery &&
            (!menu_entry(node, VIVID_COLORSPACE, VIVID_COLOR_SRGB, "sRGB") ||
             !menu_entry(node, VIVID_COLORSPACE, VIVID_COLOR_BT2020, "BT.2020") ||
             !change_colorspace(node, false, "initial"))) {
        printf("CFVS ERROR stage=configure_color errno=%d\n", errno);
        return 3;
    }
    if (!query_timing(node, "initial", half_scale ? 3840 : 1280, half_scale ? 2160 : 720))
        return 3;
    int timing = timing_index(node);
    if (timing < 0)
        return 4;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) < 0)
        return 5;
    pid_t viewer = fork();
    if (viewer < 0)
        return 5;
    if (!viewer) {
        if (dup2(pipefd[0], STDIN_FILENO) < 0)
            _exit(126);
        execl("/usr/bin/cleanframe-ui-v4l2", "cleanframe-ui-v4l2", "--live",
              direct ? "--drm" : "--fb", direct ? "/dev/dri/card0" : "/dev/fb0",
              "--capture1", "/dev/video0", "--capture3", "/dev/video1",
              direct ? "--direct" : (char *)NULL, (char *)NULL);
        _exit(127);
    }
    close(pipefd[0]);
    signal(SIGPIPE, SIG_IGN);
    bool quit = false;
    while (fgets(command, sizeof(command), stdin)) {
        bool ok;
        if (strcmp(command, "resize\n") == 0)
            ok = change_signal(node, timing, true, "resize");
        else if (strcmp(command, "loss\n") == 0)
            ok = change_signal(node, timing, false, "loss");
        else if (strcmp(command, "restore\n") == 0)
            ok = change_signal(node, timing, true, "restore");
        else if (color_recovery && strcmp(command, "bt2020\n") == 0)
            ok = change_colorspace(node, true, "bt2020") && query_timing(node, "bt2020", 1280, 720);
        else if (color_recovery && strcmp(command, "sdr\n") == 0)
            ok = change_colorspace(node, false, "sdr") && query_timing(node, "sdr", 1280, 720);
        else if (strcmp(command, "format\n") == 0)
            ok = capture_format(node);
        else if (strcmp(command, "quit\n") == 0) {
            quit = write(pipefd[1], "quit\n", 5) == 5;
            break;
        } else ok = false;
        if (!ok) {
            printf("CFVS ERROR errno=%d\n", errno);
            break;
        }
    }
    close(pipefd[1]);
    close(node);
    if (!quit)
        kill(viewer, SIGTERM);
    bool normal = wait_success(viewer) && quit;
    printf("CFVS EXIT normal=%d\n", normal);
    if (direct && normal &&
        (!fgets(command, sizeof(command), stdin) || strcmp(command, "finish\n") != 0))
        return 2;
    return normal ? 0 : 1;
}
