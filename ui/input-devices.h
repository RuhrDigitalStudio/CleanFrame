#ifndef CF_INPUT_DEVICES_H
#define CF_INPUT_DEVICES_H

/* Included after Input, MAX_INPUTS and is_q60b_remote are defined. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define CF_INPUT_DIRECTORY "/dev/input"

struct cf_input_devices {
    int fd;
    int directory_watch;
    int parent_watch;
    char directory[PATH_MAX];
    const char *name;
};

static void cf_input_device_close(Input *input)
{
    if (input->fd >= 0)
        close(input->fd);
    *input = (Input){ .fd = -1 };
}

static bool cf_input_device_matches(const Input *input, const struct stat *st)
{
    return input->fd >= 0 && input->device == st->st_dev &&
           input->inode == st->st_ino && input->rdev == st->st_rdev;
}

static bool cf_input_event_name(const char *name)
{
    if (strncmp(name, "event", 5) != 0)
        return false;
    name += 5;
    const char *digits = name;
    while (*name >= '0' && *name <= '9')
        name++;
    return name != digits && *name == '\0';
}

static bool cf_input_device_stat(int directory, const char *name, bool fixed, struct stat *st)
{
    return fstatat(directory, name, st, fixed ? 0 : AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISCHR(st->st_mode);
}

static int cf_input_device_add(Input *inputs, int count, int directory, const char *name,
                               bool fixed, const struct stat *expected)
{
    for (int i = 0; i < count; i++) {
        /* More than one node may name the same evdev device. */
        if (inputs[i].rdev == expected->st_rdev)
            return count;
    }

    int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY;
    int fd = openat(directory, name, flags | (fixed ? 0 : O_NOFOLLOW));
    if (fd < 0)
        return count;

    Input input = { .fd = fd, .device = expected->st_dev, .inode = expected->st_ino,
                    .rdev = expected->st_rdev };
    struct stat actual;
    int version;
    if (fstat(fd, &actual) != 0 || !S_ISCHR(actual.st_mode) ||
        !cf_input_device_matches(&input, &actual) ||
        ioctl(fd, EVIOCGVERSION, &version) != 0) {
        close(fd);
        return count;
    }

    input.q60b_remote = is_q60b_remote(fd);
    inputs[count] = input;
    return count + 1;
}

static int cf_input_devices_reconcile(Input *inputs, int count, const char *path)
{
    if (path) {
        struct stat st;
        bool present = cf_input_device_stat(AT_FDCWD, path, true, &st);
        if (present && count == 1 && cf_input_device_matches(&inputs[0], &st))
            return count;
        for (int i = 0; i < count; i++)
            cf_input_device_close(&inputs[i]);
        return present ? cf_input_device_add(inputs, 0, AT_FDCWD, path, true, &st) : 0;
    }

    DIR *dir = opendir(CF_INPUT_DIRECTORY);
    if (!dir && errno != ENOENT && errno != ENOTDIR) {
        /* A transient directory error cannot prove that a live device disappeared. */
        int kept = 0;
        for (int i = 0; i < count; i++)
            if (inputs[i].fd >= 0)
                inputs[kept++] = inputs[i];
        return kept;
    }

    bool present[MAX_INPUTS] = {false};
    struct dirent *entry;
    struct stat st;
    int directory = dir ? dirfd(dir) : -1;
    /* Protect all surviving devices before using capacity for new devices. */
    while (dir && (entry = readdir(dir))) {
        if (!cf_input_event_name(entry->d_name) ||
            !cf_input_device_stat(directory, entry->d_name, false, &st))
            continue;
        for (int i = 0; i < count; i++)
            if (cf_input_device_matches(&inputs[i], &st))
                present[i] = true;
    }

    int kept = 0;
    for (int i = 0; i < count; i++) {
        if (present[i])
            inputs[kept++] = inputs[i];
        else
            cf_input_device_close(&inputs[i]);
    }
    if (!dir)
        return kept;

    rewinddir(dir);
    while (kept < MAX_INPUTS && (entry = readdir(dir))) {
        if (cf_input_event_name(entry->d_name) &&
            cf_input_device_stat(directory, entry->d_name, false, &st))
            kept = cf_input_device_add(inputs, kept, directory, entry->d_name, false, &st);
    }
    closedir(dir);
    return kept;
}

static void cf_input_devices_close(struct cf_input_devices *watch)
{
    if (watch->fd >= 0)
        close(watch->fd);
    watch->fd = -1;
}

static void cf_input_devices_arm(struct cf_input_devices *watch)
{
    const uint32_t mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                          IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    char parent[PATH_MAX];
    const char *slash = strrchr(watch->directory, '/');
    int parent_watch = -1;
    if (strcmp(watch->directory, "/") && strcmp(watch->directory, ".")) {
        if (!slash) {
            strcpy(parent, ".");
        } else {
            size_t length = slash == watch->directory ? 1u : (size_t)(slash - watch->directory);
            memcpy(parent, watch->directory, length);
            parent[length] = '\0';
        }
        parent_watch = inotify_add_watch(watch->fd, parent, mask);
    }

    int directory_watch = inotify_add_watch(watch->fd, watch->directory, mask);
    if (watch->directory_watch >= 0 && watch->directory_watch != directory_watch &&
        watch->directory_watch != parent_watch)
        inotify_rm_watch(watch->fd, watch->directory_watch);
    if (watch->parent_watch >= 0 && watch->parent_watch != directory_watch &&
        watch->parent_watch != parent_watch && watch->parent_watch != watch->directory_watch)
        inotify_rm_watch(watch->fd, watch->parent_watch);
    watch->directory_watch = directory_watch;
    watch->parent_watch = parent_watch;
}

/* Install watches before the first reconciliation so startup cannot miss an add. */
static void cf_input_devices_open(struct cf_input_devices *watch, const char *path)
{
    *watch = (struct cf_input_devices){ .fd = -1, .directory_watch = -1, .parent_watch = -1 };
    if (!path) {
        strcpy(watch->directory, CF_INPUT_DIRECTORY);
    } else {
        const char *slash = strrchr(path, '/');
        watch->name = slash ? slash + 1 : path;
        if (!slash) {
            strcpy(watch->directory, ".");
        } else {
            size_t length = slash == path ? 1u : (size_t)(slash - path);
            if (length >= sizeof(watch->directory))
                return;
            memcpy(watch->directory, path, length);
            while (length > 1 && watch->directory[length - 1] == '/')
                length--;
            watch->directory[length] = '\0';
        }
    }

    watch->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch->fd < 0)
        return;
    cf_input_devices_arm(watch);
    if (watch->directory_watch < 0 && watch->parent_watch < 0)
        cf_input_devices_close(watch);
}

static bool cf_input_devices_changed(struct cf_input_devices *watch, short revents)
{
    if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
        cf_input_devices_close(watch);
        return true;
    }
    if (!(revents & POLLIN))
        return false;

    bool changed = false;
    bool rearm = false;
    const char *slash = strrchr(watch->directory, '/');
    const char *basename = slash ? slash + 1 : watch->directory;
    unsigned char buffer[4096];
    for (;;) {
        ssize_t size = read(watch->fd, buffer, sizeof(buffer));
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0) {
            if (size == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                cf_input_devices_close(watch);
                return true;
            }
            break;
        }
        size_t cursor = 0;
        while ((size_t)size - cursor >= sizeof(struct inotify_event)) {
            struct inotify_event event;
            memcpy(&event, buffer + cursor, sizeof(event));
            cursor += sizeof(event);
            const char *name = (const char *)buffer + cursor;
            if (event.len > (size_t)size - cursor)
                break;
            cursor += event.len;
            if (event.mask & IN_Q_OVERFLOW) {
                rearm = true;
                continue;
            }
            if (event.wd != watch->directory_watch && event.wd != watch->parent_watch)
                continue;
            if (event.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) {
                rearm = true;
                continue;
            }
            if (!event.len || !memchr(name, '\0', event.len))
                continue;
            if (event.wd == watch->parent_watch && strcmp(name, basename) == 0)
                rearm = true;
            if (event.wd == watch->directory_watch &&
                (watch->name ? strcmp(name, watch->name) == 0 : cf_input_event_name(name)))
                changed = true;
        }
    }
    if (rearm)
        cf_input_devices_arm(watch);
    return changed || rearm;
}

#endif
