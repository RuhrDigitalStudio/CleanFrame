/* SPDX-License-Identifier: MIT */
/* Synthetic Samsung identity for the QEMU evdev integration test. */
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static bool qa_guest(void)
{
    const char compatible[] = "linux,dummy-virt";
    char data[4096];
    FILE *tree = fopen("/proc/device-tree/compatible", "rb");
    if (!tree)
        return false;
    size_t count = fread(data, 1, sizeof(data), tree);
    fclose(tree);
    bool virt = false;
    for (size_t i = 0; i + sizeof(compatible) <= count; i++)
        if ((!i || data[i - 1] == '\0') && memcmp(data + i, compatible, sizeof(compatible)) == 0)
            virt = true;
    if (!virt)
        return false;
    FILE *cmdline = fopen("/proc/cmdline", "r");
    if (!cmdline)
        return false;
    bool read = fgets(data, sizeof(data), cmdline) != NULL && strchr(data, '\n') != NULL;
    fclose(cmdline);
    if (!read)
        return false;
    for (char *word = strtok(data, " \n\t"); word; word = strtok(NULL, " \n\t"))
        if (strcmp(word, "cleanframe.hotplug-qa=1") == 0)
            return true;
    return false;
}

static int attach(void)
{
    struct uinput_setup setup = {
        .id = {.bustype = BUS_BLUETOOTH, .vendor = 0x04e8, .product = 0x2075},
        .name = "Smart Control 2016",
    };
    int fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char sysname[64] = {0};
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, KEY_ENTER) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, KEY_F5) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, KEY_F10) < 0 ||
        ioctl(fd, UI_DEV_SETUP, &setup) < 0 ||
        ioctl(fd, UI_DEV_CREATE) < 0 ||
        ioctl(fd, UI_GET_SYSNAME(sizeof(sysname) - 1), sysname) < 0) {
        close(fd);
        return -1;
    }
    printf("CFINQ ATTACHED sysname=%s bus=0005 vendor=04e8 product=2075\n", sysname);
    return fd;
}

static bool emit_key(int fd, unsigned code, bool tap)
{
    const struct input_event events[] = {
        {.type = EV_KEY, .code = code, .value = 1},
        {.type = EV_SYN, .code = SYN_REPORT},
        {.type = EV_KEY, .code = code, .value = 0},
        {.type = EV_SYN, .code = SYN_REPORT},
    };
    size_t length = tap ? sizeof(events) : sizeof(events) / 2;
    if (write(fd, events, length) != (ssize_t)length)
        return false;
    printf("CFINQ KEY code=%u tap=%d\n", code, tap);
    return true;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = -1;
    char command[48];
    while (fgets(command, sizeof(command), stdin)) {
        bool ok = false;
        if (!strcmp(command, "attach\n") && fd < 0 && qa_guest()) {
            fd = attach();
            ok = fd >= 0;
        } else if (!strcmp(command, "detach\n") && fd >= 0) {
            ok = ioctl(fd, UI_DEV_DESTROY) == 0;
            close(fd);
            fd = -1;
            if (ok)
                puts("CFINQ DETACHED");
        } else if (!strcmp(command, "enter\n")) {
            ok = emit_key(fd, KEY_ENTER, true);
        } else if (!strcmp(command, "f5\n")) {
            ok = emit_key(fd, KEY_F5, true);
        } else if (!strcmp(command, "hold-f10\n")) {
            ok = emit_key(fd, KEY_F10, false);
        } else if (!strcmp(command, "quiet\n") && fd < 0) {
            usleep(650000);
            puts("CFINQ QUIET_END");
            ok = true;
        }
        if (!ok) {
            fputs("CFINQ ERROR\n", stderr);
            break;
        }
    }
    if (fd >= 0)
        close(fd);
    return 0;
}
