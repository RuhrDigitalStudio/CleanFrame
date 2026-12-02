/* Optional Linux class-device bindings for the live viewer. No TV firmware API. */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/cec.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int read_level(int dir, const char *name, long *value)
{
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    char buf[32], *end;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    int err = errno;
    close(fd);
    if (n < 0) return -err;
    if (!n || n == sizeof(buf) - 1) return -EINVAL;
    buf[n] = '\0';
    errno = 0;
    long result = strtol(buf, &end, 10);
    if (errno || end == buf || result < 0 || result > INT32_MAX) return -ERANGE;
    while (isspace((unsigned char)*end)) ++end;
    if (*end) return -EINVAL;
    *value = result;
    return 0;
}

static int brightness_at(int dir, int percent)
{
    long maximum, level;
    if (percent < -1 || percent > 100) return -EINVAL;
    int rc = read_level(dir, "max_brightness", &maximum);
    if (rc < 0 || !maximum) return rc < 0 ? rc : -ERANGE;
    if (percent >= 0) {
        char text[32];
        long target = (long)(((int64_t)percent * maximum + 50) / 100);
        int length = snprintf(text, sizeof(text), "%ld\n", target);
        int fd = openat(dir, "brightness", O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -errno;
        ssize_t written = write(fd, text, (size_t)length);
        int error = errno;
        close(fd);
        if (written != length) return written < 0 ? -error : -EIO;
    }
    rc = read_level(dir, "brightness", &level);
    if (rc < 0 || level > maximum) return rc < 0 ? rc : -ERANGE;
    return (int)(((int64_t)level * 100 + maximum / 2) / maximum);
}

/* -1 reads the driver's selected brightness. 0..100 writes and reads it back.
 * The board owner chooses the backlight by its Linux class name. */
int cf_linux_brightness(int percent)
{
    const char *name = getenv("CLEANFRAME_BACKLIGHT");
    if (!name || !*name) return -ENODEV;
    if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return -EINVAL;
    int base = open("/sys/class/backlight", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (base < 0) return -errno;
    int dir = openat(base, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int err = errno;
    close(base);
    if (dir < 0) return -err;
    int rc = brightness_at(dir, percent);
    close(dir);
    return rc;
}

static int read_extcon_attr(int dir, const char *attr, char text[128])
{
    int fd = openat(dir, attr, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? -ENODATA : -errno;
    ssize_t n = read(fd, text, 128);
    int error = errno;
    close(fd);
    if (n < 0) return -error;
    if (!n || n == 128 || memchr(text, '\0', (size_t)n)) return -EINVAL;
    if (text[n - 1] == '\n') --n;
    if (!n || memchr(text, '\n', (size_t)n) || memchr(text, '\r', (size_t)n)) return -EINVAL;
    text[n] = '\0';
    return 0;
}

/* Find a single named provider or cable. ENOENT means the scan completed
 * and found no match; an unreadable entry cannot rule out a duplicate. */
static int find_extcon_entry(DIR *entries, const char *prefix, const char *name)
{
    size_t length = strlen(prefix);
    int selected = -ENOENT, error = 0;
    rewinddir(entries);
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(entries);
        if (!entry) { error = -errno; break; }
        if (strncmp(entry->d_name, prefix, length)) continue;
        const char *index = entry->d_name + length;
        if (!*index || index[strspn(index, "0123456789")]) continue;
        int fd = openat(dirfd(entries), entry->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) { error = errno == ENOENT ? -ENODATA : -errno; break; }
        char text[128];
        error = read_extcon_attr(fd, "name", text);
        if (error || strcmp(text, name)) {
            close(fd);
            if (error) break;
            continue;
        }
        if (selected >= 0) { close(fd); error = -ENOTUNIQ; break; }
        selected = fd;
    }
    if (error && selected >= 0) close(selected);
    return error ? error : selected;
}

static int extcon_cable_state(DIR *cables, const char *name)
{
    int fd = find_extcon_entry(cables, "cable.", name);
    if (fd < 0) return fd;
    char text[128];
    int rc = read_extcon_attr(fd, "state", text);
    close(fd);
    if (rc < 0) return rc;
    if (!strcmp(text, "1")) return 1;
    if (!strcmp(text, "0")) return 0;
    return -EINVAL;
}

static int hdmi_audio_link_at(const char *class_path, const char *name)
{
    DIR *providers = opendir(class_path);
    if (!providers) return -errno;
    int fd = find_extcon_entry(providers, "extcon", name);
    closedir(providers);
    if (fd < 0) return fd;
    DIR *cables = fdopendir(fd);
    if (!cables) { int error = errno; close(fd); return -error; }
    int earc = extcon_cable_state(cables, "EARC");
    int arc = extcon_cable_state(cables, "ARC");
    closedir(cables);
    if (earc < 0) return earc;
    if (arc < 0 && !(earc == 1 && arc == -ENOENT)) return arc;
    /* A confirmed EARC=1 wins over ARC, even if ARC is absent. Otherwise
     * ARC=1 needs EARC=0; report disconnected only when both states are 0. */
    return earc ? 2 : arc;
}

/* This is the configured driver's reported HDMI audio link state. */
int cf_linux_hdmi_audio_link(void)
{
    const char *name = getenv("CLEANFRAME_HDMI_AUDIO_EXTCON");
    if (!name || !*name) return -ENODEV;
    if (strpbrk(name, "\r\n")) return -EINVAL;
    return hdmi_audio_link_at("/sys/class/extcon", name);
}

static int validate_cec_path(const char *path)
{
    if (!path || !*path) return -ENODEV;
    if (strncmp(path, "/dev/cec", 8) || !path[8] ||
        strspn(path + 8, "0123456789") != strlen(path + 8)) return -EINVAL;
    return 0;
}

static int open_tv_cec_flags(int flags)
{
    const char *path = getenv("CLEANFRAME_CEC");
    int rc = validate_cec_path(path);
    if (rc < 0) return rc;
    int fd = open(path, O_RDWR | O_CLOEXEC | flags);
    if (fd < 0) return -errno;
    struct cec_caps caps = {0};
    struct cec_log_addrs addresses = {0};
    if (ioctl(fd, CEC_ADAP_G_CAPS, &caps) < 0 ||
        ioctl(fd, CEC_ADAP_G_LOG_ADDRS, &addresses) < 0) rc = -errno;
    else if (!(caps.capabilities & CEC_CAP_TRANSMIT) ||
             !(addresses.log_addr_mask & CEC_LOG_ADDR_MASK_TV)) rc = -ENOTSUP;
    if (rc < 0) close(fd);
    return rc < 0 ? rc : fd;
}

static int open_tv_cec(void)
{
    return open_tv_cec_flags(0);
}

static void control_message(struct cec_msg *msg, uint8_t destination, uint8_t opcode, int operand)
{
    cec_msg_init(msg, CEC_LOG_ADDR_TV, destination);
    msg->msg[1] = opcode;
    msg->len = operand < 0 ? 2 : 3;
    if (operand >= 0) msg->msg[2] = (uint8_t)operand;
}

static int transmit(int fd, uint8_t opcode, int operand)
{
    struct cec_msg msg;
    control_message(&msg, CEC_LOG_ADDR_AUDIOSYSTEM, opcode, operand);
    if (ioctl(fd, CEC_TRANSMIT, &msg) < 0) return -errno;
    return (msg.tx_status & CEC_TX_STATUS_OK) ? 0 : -EIO;
}

static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t audio_idle = PTHREAD_COND_INITIALIZER;
static pthread_once_t audio_once = PTHREAD_ONCE_INIT;
static bool audio_busy;
static pthread_cond_t status_changed;
static pthread_t status_thread;
static bool status_started, status_stop, status_pending, status_in_flight, status_known;
static bool status_condition_ready;
static uint64_t status_generation, status_due, status_at;
static int status_percent, status_muted;
struct audio_request { int fd; uint8_t key; };
static struct audio_request audio_job;

static uint64_t audio_now_ms(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) return 0;
    return (uint64_t)time.tv_sec * 1000 + (uint64_t)time.tv_nsec / 1000000;
}

/* Owned by the UI thread, independently of audio keys and status. */
static struct {
    int fd, port;
    uint32_t sequence;
    uint64_t deadline;
} source_request = {.fd = -1};

static int source_address(const char *text, uint16_t *value)
{
    if (!text || !*text) return -ENODEV;
    if (strlen(text) != 7) return -EINVAL;
    uint16_t address = 0;
    bool zero_seen = false;
    for (unsigned i = 0; i < 4; ++i) {
        int c = tolower((unsigned char)text[i * 2]);
        int nibble = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (nibble < 0 || (zero_seen && nibble != 0) || (i < 3 && text[i * 2 + 1] != '.'))
            return -EINVAL;
        address = (uint16_t)((address << 4) | (unsigned)nibble);
        zero_seen |= nibble == 0;
    }
    if (address == 0 || address == 0xffff) return -EINVAL;
    *value = address;
    return 0;
}

static pthread_mutex_t playback_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t playback_idle = PTHREAD_COND_INITIALIZER;
static bool playback_busy, playback_cancelled, playback_stopping, playback_cleanup_registered;
struct playback_request { uint16_t physical; uint8_t logical, key; };
static struct playback_request playback_job;

void cf_linux_cec_playback_cancel(void)
{
    pthread_mutex_lock(&playback_lock);
    playback_cancelled = true;
    pthread_mutex_unlock(&playback_lock);
}

static bool playback_is_cancelled(void)
{
    pthread_mutex_lock(&playback_lock);
    bool cancelled = playback_cancelled;
    pthread_mutex_unlock(&playback_lock);
    return cancelled;
}

/* The async Linux API reports transmit status and the correlated reply
 * separately. A broadcast with sequence zero is unsolicited traffic. */
static int playback_completion(int fd, const struct cec_msg *request, struct cec_msg *response)
{
    uint8_t sent = request->tx_status;
    if (sent && !(sent & CEC_TX_STATUS_OK)) return -EIO;
    if (sent && !response) return 0;
    if (!request->sequence) return -EIO;
    uint64_t now = audio_now_ms();
    if (!now) return -EIO;
    uint64_t deadline = now + 1000;
    while ((now = audio_now_ms()) && now < deadline) {
        if (response && playback_is_cancelled()) return -ECANCELED;
        struct pollfd ready = {fd, POLLIN, 0};
        int timeout = deadline - now < 50 ? (int)(deadline - now) : 50;
        if (poll(&ready, 1, timeout) < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) return -EIO;
        if (!(ready.revents & POLLIN)) continue;
        struct cec_msg result = {0};
        if (ioctl(fd, CEC_RECEIVE, &result) < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return -errno;
        }
        if (result.sequence != request->sequence) continue;
        if (result.tx_status) {
            if (!(result.tx_status & CEC_TX_STATUS_OK)) return -EIO;
            sent = result.tx_status;
            if (!response) return 0;
        }
        if (response && result.rx_status) {
            if (!(sent & CEC_TX_STATUS_OK) || !(result.rx_status & CEC_RX_STATUS_OK) ||
                (result.rx_status & (CEC_RX_STATUS_FEATURE_ABORT | CEC_RX_STATUS_TIMEOUT | CEC_RX_STATUS_ABORTED)))
                return -ENODATA;
            *response = result;
            return 0;
        }
    }
    return now ? -ETIMEDOUT : -EIO;
}

static int playback_query(int fd, uint8_t logical, uint8_t opcode, uint8_t reply, struct cec_msg *result)
{
    if (playback_is_cancelled()) return -ECANCELED;
    struct cec_msg request;
    control_message(&request, logical, opcode, -1);
    request.reply = reply;
    request.timeout = 350;
    if (ioctl(fd, CEC_TRANSMIT, &request) < 0) return -errno;
    int rc = playback_completion(fd, &request, result);
    if (rc < 0) return rc;
    return result->len == 5 && result->msg[0] == ((logical << 4) | CEC_LOG_ADDR_BROADCAST) &&
           result->msg[1] == reply ? 0 : -ENODATA;
}

static int confirm_apple_tv(int fd, const struct playback_request *job)
{
    uint16_t physical;
    if (ioctl(fd, CEC_ADAP_G_PHYS_ADDR, &physical) < 0) return -errno;
    if (physical != 0) return -ENOTSUP;
    struct cec_msg reply;
    int rc = playback_query(fd, job->logical, CEC_MSG_GIVE_PHYSICAL_ADDR, CEC_MSG_REPORT_PHYSICAL_ADDR, &reply);
    if (rc < 0) return rc;
    if (((reply.msg[2] << 8) | reply.msg[3]) != job->physical || reply.msg[4] != CEC_OP_PRIM_DEVTYPE_PLAYBACK)
        return -ENODEV;
    rc = playback_query(fd, job->logical, CEC_MSG_GIVE_DEVICE_VENDOR_ID, CEC_MSG_DEVICE_VENDOR_ID, &reply);
    if (rc < 0) return rc;
    const uint8_t apple_vendor[] = {0x00, 0x10, 0xfa};
    return memcmp(reply.msg + 2, apple_vendor, sizeof(apple_vendor)) ? -ENODEV : 0;
}

static void playback_press_release(int fd, const struct playback_request *job)
{
    struct cec_msg msg;
    control_message(&msg, job->logical, CEC_MSG_USER_CONTROL_PRESSED, job->key);
    /* Commit only the nonblocking enqueue while holding the cancellation
     * mutex. After the press attempt the release is mandatory. */
    pthread_mutex_lock(&playback_lock);
    if (playback_cancelled) { pthread_mutex_unlock(&playback_lock); return; }
    int press = ioctl(fd, CEC_TRANSMIT, &msg) < 0 ? -errno : 0;
    pthread_mutex_unlock(&playback_lock);
    if (!press) press = playback_completion(fd, &msg, NULL);
    control_message(&msg, job->logical, CEC_MSG_USER_CONTROL_RELEASED, -1);
    int release = ioctl(fd, CEC_TRANSMIT, &msg) < 0 ? -errno : playback_completion(fd, &msg, NULL);
    if (press < 0 || release < 0)
        fprintf(stderr, "CFHW Apple TV CEC press=%d release=%d\n", press, release);
}

static void *send_playback_key(void *opaque)
{
    const struct playback_request *job = opaque;
    int fd = open_tv_cec_flags(O_NONBLOCK);
    int rc = fd < 0 ? fd : confirm_apple_tv(fd, job);
    if (rc == 0) playback_press_release(fd, job);
    else if (rc != -ECANCELED) fprintf(stderr, "CFHW Apple TV CEC identity=%d\n", rc);
    if (fd >= 0) close(fd);
    pthread_mutex_lock(&playback_lock);
    playback_busy = false;
    pthread_cond_signal(&playback_idle);
    pthread_mutex_unlock(&playback_lock);
    return NULL;
}

static void finish_playback(void)
{
    pthread_mutex_lock(&playback_lock);
    playback_stopping = true;
    playback_cancelled = true;
    while (playback_busy) pthread_cond_wait(&playback_idle, &playback_lock);
    pthread_mutex_unlock(&playback_lock);
}

static int playback_command(const char *action)
{
    static const struct { const char *action; uint8_t key; } commands[] = {
        {"left", CEC_OP_UI_CMD_LEFT}, {"right", CEC_OP_UI_CMD_RIGHT},
        {"up", CEC_OP_UI_CMD_UP}, {"down", CEC_OP_UI_CMD_DOWN},
        {"ok", CEC_OP_UI_CMD_SELECT}, {"back", CEC_OP_UI_CMD_BACK},
        {"play_pause", CEC_OP_UI_CMD_PAUSE_PLAY_FUNCTION},
    };
    if (action) for (unsigned i = 0; i < sizeof(commands) / sizeof(*commands); ++i)
        if (!strcmp(action, commands[i].action)) return commands[i].key;
    return -EINVAL;
}

/* Schedule one key at a time. Never reuse identity across jobs: a new
 * device may claim the same logical address between two button presses. */
int cf_linux_cec_playback_key(const char *action)
{
    int key = playback_command(action);
    if (key < 0) return key;
    const char *logical = getenv("CLEANFRAME_CEC_APPLE_TV_LOGICAL");
    if (!logical || !*logical) return -ENODEV;
    uint8_t address;
    if (!strcmp(logical, "4")) address = CEC_LOG_ADDR_PLAYBACK_1;
    else if (!strcmp(logical, "8")) address = CEC_LOG_ADDR_PLAYBACK_2;
    else if (!strcmp(logical, "11")) address = CEC_LOG_ADDR_PLAYBACK_3;
    else return -EINVAL;
    uint16_t physical;
    int rc = source_address(getenv("CLEANFRAME_CEC_SOURCE1"), &physical);
    if (rc < 0) return rc;
    rc = validate_cec_path(getenv("CLEANFRAME_CEC"));
    if (rc < 0) return rc;
    pthread_mutex_lock(&playback_lock);
    if (playback_stopping) rc = -ESHUTDOWN;
    else if (playback_busy) rc = -EAGAIN;
    else if (!playback_cleanup_registered && atexit(finish_playback) != 0) rc = -EIO;
    else {
        playback_cleanup_registered = true;
        playback_job = (struct playback_request){physical, address, (uint8_t)key};
        playback_cancelled = false;
        pthread_t thread;
        int err = pthread_create(&thread, NULL, send_playback_key, &playback_job);
        if (err) rc = -err;
        else {
            playback_busy = true;
            pthread_detach(thread);
        }
    }
    pthread_mutex_unlock(&playback_lock);
    return rc;
}

static void close_source_request(void)
{
    if (source_request.fd >= 0) close(source_request.fd);
    source_request.fd = -1;
}

int cf_linux_cec_source_request(int port)
{
    if (port && source_request.fd >= 0 && source_request.port == port)
        return 0;
    close_source_request();
    if (!port) return 0;
    if (port != 1 && port != 3) return -EINVAL;
    uint16_t target, physical = 0xffff;
    int rc = source_address(getenv(port == 1 ? "CLEANFRAME_CEC_SOURCE1" : "CLEANFRAME_CEC_SOURCE3"), &target);
    if (rc < 0) return rc;
    int fd = open_tv_cec_flags(O_NONBLOCK);
    if (fd < 0) return fd;
    struct cec_msg message;
    cec_msg_init(&message, CEC_LOG_ADDR_TV, CEC_LOG_ADDR_BROADCAST);
    message.len = 4;
    message.msg[1] = CEC_MSG_SET_STREAM_PATH;
    message.msg[2] = (uint8_t)(target >> 8);
    message.msg[3] = (uint8_t)target;
    if (ioctl(fd, CEC_ADAP_G_PHYS_ADDR, &physical) < 0) rc = -errno;
    else if (physical != 0) rc = -ENOTSUP;
    else if (ioctl(fd, CEC_TRANSMIT, &message) < 0) rc = -errno;
    else if (message.tx_status) {
        rc = (message.tx_status & CEC_TX_STATUS_OK) ? 1 : -EIO;
    } else if (!message.sequence) rc = -EIO;
    if (rc) {
        close(fd);
        return rc;
    }
    source_request.fd = fd;
    source_request.port = port;
    source_request.sequence = message.sequence;
    source_request.deadline = audio_now_ms() + 1500;
    return 0;
}

int cf_linux_cec_source_fd(uint64_t *deadline)
{
    if (deadline) *deadline = source_request.fd < 0 ? 0 : source_request.deadline;
    return source_request.fd;
}

int cf_linux_cec_source_complete(short events)
{
    if (source_request.fd < 0) return 0;
    int rc = (events & (POLLERR | POLLHUP | POLLNVAL)) ? -EIO : 0;
    if (!rc && (events & POLLIN)) {
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            struct cec_msg result = {0};
            if (ioctl(source_request.fd, CEC_RECEIVE, &result) < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN) rc = -errno;
                break;
            }
            if (result.sequence == source_request.sequence && result.tx_status) {
                rc = (result.tx_status & CEC_TX_STATUS_OK) ? 1 : -EIO;
                break;
            }
        }
    }
    if (!rc && audio_now_ms() >= source_request.deadline) rc = -ETIMEDOUT;
    if (rc) close_source_request();
    return rc;
}

static void audio_status_request(struct cec_msg *msg)
{
    cec_msg_init(msg, CEC_LOG_ADDR_TV, CEC_LOG_ADDR_AUDIOSYSTEM);
    msg->len = 2;
    msg->msg[1] = CEC_MSG_GIVE_AUDIO_STATUS;
    msg->reply = CEC_MSG_REPORT_AUDIO_STATUS;
    msg->timeout = 350;
}

static int parse_audio_status(const struct cec_msg *msg, int *percent, int *muted)
{
    if (!(msg->tx_status & CEC_TX_STATUS_OK) || !(msg->rx_status & CEC_RX_STATUS_OK) ||
        (msg->rx_status & (CEC_RX_STATUS_FEATURE_ABORT | CEC_RX_STATUS_TIMEOUT | CEC_RX_STATUS_ABORTED)) || msg->len != 3 ||
        msg->msg[0] != ((CEC_LOG_ADDR_AUDIOSYSTEM << 4) | CEC_LOG_ADDR_TV) ||
        msg->msg[1] != CEC_MSG_REPORT_AUDIO_STATUS) return -ENODATA;
    int level = msg->msg[2] & 0x7f;
    /* 127 means unknown,101..126 are reserved: never turn these into100 or0. */
    if (level > 100) return -ENODATA;
    *percent = level;
    *muted = !!(msg->msg[2] & 0x80);
    return 0;
}

static bool audio_status_cancelled(uint64_t generation)
{
    pthread_mutex_lock(&audio_lock);
    bool cancelled = status_stop || generation != status_generation;
    pthread_mutex_unlock(&audio_lock);
    return cancelled;
}

/* Separate nonblocking fd. CEC async completion is correlated by sequence,
 * opcode and both logical addresses. No status wait holds the key mutex. */
static int query_audio_status_fd(int fd, uint64_t generation, int *percent, int *muted)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -errno;
    struct cec_msg request;
    audio_status_request(&request);
    if (ioctl(fd, CEC_TRANSMIT, &request) < 0) return -errno;
    uint32_t sequence = request.sequence;
    if (!sequence) return -EIO;
    uint8_t transmitted = request.tx_status;
    if (transmitted && !(transmitted & CEC_TX_STATUS_OK)) return -EIO;
    uint64_t deadline = audio_now_ms() + 900;
    while (audio_now_ms() < deadline && !audio_status_cancelled(generation)) {
        struct pollfd ready = {fd, POLLIN, 0};
        int rc = poll(&ready, 1, 50);
        if (rc < 0) { if (errno == EINTR) continue; return -errno; }
        if (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) return -EIO;
        if (!(ready.revents & POLLIN)) continue;
        struct cec_msg reply = {0};
        if (ioctl(fd, CEC_RECEIVE, &reply) < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return -errno;
        }
        if (reply.sequence != sequence) continue;
        /* Nonblocking CEC delivers transmit completion and receiver reply as
         * separate messages. A reply itself normally has tx_status==0. */
        if (reply.tx_status) {
            if (!(reply.tx_status & CEC_TX_STATUS_OK)) return -EIO;
            transmitted = reply.tx_status;
        }
        if (!reply.rx_status) continue;
        if (!(transmitted & CEC_TX_STATUS_OK)) return -ENODATA;
        reply.tx_status = transmitted;
        return parse_audio_status(&reply, percent, muted);
    }
    return -ETIMEDOUT;
}

static void publish_audio_status_locked(uint64_t generation, int rc, int percent, int muted)
{
    if (generation != status_generation || status_stop) return;
    status_known = rc == 0 && percent >= 0 && percent <= 100 && (muted == 0 || muted == 1);
    if (status_known) { status_percent = percent; status_muted = muted; status_at = audio_now_ms(); }
}

static void *read_audio_status(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&audio_lock);
    while (!status_stop) {
        if (!status_pending || audio_busy) { pthread_cond_wait(&status_changed, &audio_lock); continue; }
        uint64_t now = audio_now_ms();
        if (now < status_due) {
            struct timespec until = {(time_t)(status_due / 1000), (long)(status_due % 1000) * 1000000};
            pthread_cond_timedwait(&status_changed, &audio_lock, &until);
            continue;
        }
        uint64_t generation = status_generation;
        status_pending = false;
        status_in_flight = true;
        pthread_mutex_unlock(&audio_lock);
        int percent = -1, muted = -1, fd = open_tv_cec();
        int rc = fd < 0 ? fd : query_audio_status_fd(fd, generation, &percent, &muted);
        if (fd >= 0) close(fd);
        pthread_mutex_lock(&audio_lock);
        status_in_flight = false;
        publish_audio_status_locked(generation, rc, percent, muted);
    }
    pthread_mutex_unlock(&audio_lock);
    return NULL;
}

static int request_status_locked(void)
{
    if (!status_condition_ready || status_stop) return -ENOSYS;
    if (!status_started) {
        int error = pthread_create(&status_thread, NULL, read_audio_status, NULL);
        if (error) return -error;
        status_started = true;
    }
    status_pending = true;
    status_due = audio_now_ms() + 250;
    pthread_cond_signal(&status_changed);
    return 0;
}

/* Cache-only and nonblocking: never opens a device or waits for a response. */
int cf_linux_volume_read(int *percent, int *muted)
{
    if (!percent || !muted) return -EINVAL;
    pthread_mutex_lock(&audio_lock);
    bool known = status_known && audio_now_ms() - status_at <= 4000;
    bool pending = status_pending || status_in_flight;
    if (known) { *percent = status_percent; *muted = status_muted; }
    pthread_mutex_unlock(&audio_lock);
    return known ? 0 : pending ? -EAGAIN : -ENODATA;
}

static void *send_audio_key(void *opaque)
{
    const struct audio_request *req = opaque;
    int press = transmit(req->fd, CEC_MSG_USER_CONTROL_PRESSED, req->key);
    /* A lost acknowledgement can follow a delivered key. Always release it,
     * never retry the press, especially for a mute toggle. */
    int release = transmit(req->fd, CEC_MSG_USER_CONTROL_RELEASED, -1);
    close(req->fd);
    if (press < 0 || release < 0)
        fprintf(stderr, "CFHW CEC press=%d release=%d\n", press, release);
    pthread_mutex_lock(&audio_lock);
    audio_busy = false;
    pthread_cond_broadcast(&audio_idle);
    if (status_started) { status_due = audio_now_ms() + 250; pthread_cond_signal(&status_changed); }
    pthread_mutex_unlock(&audio_lock);
    return NULL;
}

static void finish_key(void)
{
    pthread_mutex_lock(&audio_lock);
    while (audio_busy) pthread_cond_wait(&audio_idle, &audio_lock);
    status_stop = true;
    if (status_condition_ready) pthread_cond_signal(&status_changed);
    bool join_status = status_started;
    pthread_mutex_unlock(&audio_lock);
    if (join_status) pthread_join(status_thread, NULL);
}

static void setup_shutdown(void)
{
    pthread_condattr_t attributes;
    if (pthread_condattr_init(&attributes) == 0) {
        if (pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC) == 0 && pthread_cond_init(&status_changed, &attributes) == 0)
            status_condition_ready = true;
        pthread_condattr_destroy(&attributes);
    }
    atexit(finish_key);
}

/* Schedule Give Audio Status without changing volume or mute. Pending
 * status transactions already provide the same receiver response. */
int cf_linux_volume_request_status(void)
{
    int rc = validate_cec_path(getenv("CLEANFRAME_CEC"));
    if (rc < 0) return rc;
    pthread_once(&audio_once, setup_shutdown);
    pthread_mutex_lock(&audio_lock);
    if (status_stop) rc = -ESHUTDOWN;
    else if (!status_pending && !status_in_flight) rc = request_status_locked();
    if (!rc) status_known = false;
    pthread_mutex_unlock(&audio_lock);
    return rc;
}

/* Return 0 when a key is accepted. A slow receiver cannot build up delayed
 * volume changes after key-up, and transport acknowledgement is never a level. */
int cf_linux_volume_action(int action)
{
    if (action < -1 || action > 1) return -EINVAL;
    pthread_once(&audio_once, setup_shutdown);
    pthread_mutex_lock(&audio_lock);
    if (audio_busy) {
        if (status_started) { status_due = audio_now_ms() + 250; pthread_cond_signal(&status_changed); }
        pthread_mutex_unlock(&audio_lock); return -EAGAIN;
    }
    int fd = open_tv_cec();
    if (fd < 0) { pthread_mutex_unlock(&audio_lock); return fd; }
    audio_job.fd = fd;
    audio_job.key = action > 0 ? CEC_OP_UI_CMD_VOLUME_UP :
                    action < 0 ? CEC_OP_UI_CMD_VOLUME_DOWN : CEC_OP_UI_CMD_MUTE;
    pthread_t thread;
    audio_busy = true;
    int err = pthread_create(&thread, NULL, send_audio_key, &audio_job);
    if (err) { close(fd); audio_busy = false; }
    else {
        pthread_detach(thread);
        status_generation++;
        status_known = false;
        request_status_locked();
    }
    pthread_mutex_unlock(&audio_lock);
    return -err;
}

/* The live UI owns this route on its main thread. Source changes and Home
 * release the current capture/playback pair before opening another one. */
enum { PCM_CHECK_MS = 200, PCM_RETRY_MS = 300, PCM_RETRY_LIMIT = 3 };
static pid_t pcm_child;
static int pcm_port;
static uint64_t pcm_deadline;
static unsigned pcm_retries_left;
static bool pcm_can_retry;
extern char **environ;

/* Optional multichannel PCM must bypass ALSA plug/default conversion. Numeric
 * hw:C,D[,S] only; this does not assert a board driver's speaker assignment. */
static bool pcm_hardware_endpoint(const char *name)
{
    if (!name || strncmp(name, "hw:", 3)) return false;
    const char *part = name + 3;
    unsigned fields = 0;
    for (;;) {
        unsigned value = 0, digits = 0;
        while (*part >= '0' && *part <= '9') {
            value = value * 10u + (unsigned)(*part++ - '0');
            if (++digits > 3 || value > 255) return false;
        }
        if (!digits || ++fields > 3) return false;
        if (!*part) return fields >= 2;
        if (*part++ != ',') return false;
    }
}

static void stop_pcm(void)
{
    pcm_deadline = 0;
    if (pcm_child <= 0) return;
    pid_t pid = pcm_child;
    pcm_child = 0;
    if (kill(pid, SIGTERM) < 0 && errno != ESRCH)
        fprintf(stderr, "CFHW PCM stop_error=%d\n", errno);
    for (unsigned i = 0; i < 10; ++i) {
        int status = 0;
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) {
            printf("CFHW PCM_STOP pid=%ld\n", (long)pid);
            fflush(stdout);
            return;
        }
        struct timespec delay = {0, 10000000};
        nanosleep(&delay, NULL);
    }
    kill(pid, SIGKILL);
    pid_t waited;
    do { waited = waitpid(pid, NULL, 0); } while (waited < 0 && errno == EINTR);
    if (waited == pid || (waited < 0 && errno == ECHILD)) {
        printf("CFHW PCM_STOP pid=%ld\n", (long)pid);
        fflush(stdout);
    }
}

static void schedule_pcm_retry(uint64_t now)
{
    pcm_deadline = pcm_can_retry && pcm_retries_left ? now + PCM_RETRY_MS : 0;
}

static void start_pcm(void)
{
    static int registered;
    const int port = pcm_port;
    pcm_deadline = 0;
    pcm_can_retry = false;
    const char *input = getenv(port == 1 ? "CLEANFRAME_AUDIO1" : "CLEANFRAME_AUDIO3");
    const char *output = getenv("CLEANFRAME_AUDIO_OUT");
    if (!input || !input[0] || !output || !output[0]) return;
    const char *profile = getenv(port == 1 ? "CLEANFRAME_AUDIO_PROFILE1" : "CLEANFRAME_AUDIO_PROFILE3");
    const char *rate = getenv(port == 1 ? "CLEANFRAME_AUDIO_RATE1" : "CLEANFRAME_AUDIO_RATE3");
    bool iec958 = profile && !strcmp(profile, "iec958-subframe-le");
    bool pcm6 = profile && !strcmp(profile, "pcm-6ch");
    bool pcm8 = profile && !strcmp(profile, "pcm-8ch");
    bool multichannel = pcm6 || pcm8;
    const char *channels = pcm6 ? "6" : pcm8 ? "8" : "2";
    if (profile && *profile && strcmp(profile, "pcm-stereo") && !iec958 && !multichannel) {
        fprintf(stderr, "CFHW PCM unsupported_profile port=%d\n", port); return;
    }
    if (multichannel && (!pcm_hardware_endpoint(input) || !pcm_hardware_endpoint(output))) {
        fprintf(stderr, "CFHW PCM multichannel_requires_numeric_hw port=%d\n", port); return;
    }
    if (iec958 && (!rate || !*rate)) {
        fprintf(stderr, "CFHW PCM missing_iec958_rate port=%d\n", port); return;
    }
    if (!registered) {
        if (atexit(stop_pcm) != 0) return;
        registered = 1;
    }
    char *pcm_args[] = {"/usr/bin/alsaloop", "-C", (char *)input, "-P", (char *)output,
                    "-r", "48000", "-c", "2", "-f", "S16_LE", "-t", "40000",
                    "-S", "simple", NULL};
    /* Disable automatic slave negotiation for explicit 6/8 channels. Upstream
     * alsaloop otherwise may adopt snd-aloop's active producer channel count.
     * Format/channels are exact; rate is requested via alsaloop's rate_near.
     * This ordinary PCM path is not a MAT/Atmos decoder or bitstream relay. */
    char *multichannel_args[] = {"/usr/bin/alsaloop", "-C", (char *)input, "-P", (char *)output,
                    "-r", "48000", "-c", (char *)channels, "-f", "S16_LE", "-t", "40000",
                    "-S", "simple", "-a", "2", NULL};
    char *raw_args[] = {"/usr/bin/cf-iec958-relay", "--capture", (char *)input,
                       "--playback", (char *)output, "--format", "IEC958_SUBFRAME_LE",
                       "--rate", (char *)rate, NULL};
    char **args = iec958 ? raw_args : multichannel ? multichannel_args : pcm_args;
    /* Encoded subframes are only handed off at an explicit source start. */
    pcm_can_retry = !iec958;
    int result = posix_spawn(&pcm_child, args[0], NULL, NULL, args, environ);
    if (result) {
        pcm_child = 0;
        fprintf(stderr, "CFHW PCM start_error=%d\n", result);
        schedule_pcm_retry(audio_now_ms());
    } else {
        pcm_deadline = audio_now_ms() + PCM_CHECK_MS;
        printf("CFHW PCM_START port=%d pid=%ld\n", port, (long)pcm_child);
        if (iec958) printf("CFHW AUDIO_PROFILE port=%d profile=iec958-subframe-le\n", port);
        if (multichannel) printf("CFHW AUDIO_PROFILE port=%d profile=%s requested_rate=48000 channels=%s format=S16_LE layout=interleaved_indexed\n",
                                 port, pcm6 ? "pcm-6ch" : "pcm-8ch", channels);
        fflush(stdout);
    }
}

void cf_linux_audio_route(int port)
{
    stop_pcm();
    pcm_port = port;
    pcm_retries_left = PCM_RETRY_LIMIT;
    if (port == 1 || port == 3) start_pcm();
}

uint64_t cf_linux_audio_deadline(void)
{
    return pcm_deadline;
}

void cf_linux_audio_tick(void)
{
    uint64_t now = audio_now_ms();
    if (!pcm_deadline || now < pcm_deadline) return;
    if (pcm_child <= 0) {
        --pcm_retries_left;
        printf("CFHW PCM_RETRY port=%d retries_left=%u\n", pcm_port, pcm_retries_left);
        fflush(stdout);
        start_pcm();
        return;
    }

    int status;
    pid_t pid = waitpid(pcm_child, &status, WNOHANG);
    if (!pid || (pid < 0 && errno == EINTR)) {
        pcm_deadline = now + PCM_CHECK_MS;
        return;
    }
    if (pid > 0) {
        int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        int signal_number = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        printf("CFHW PCM_EXIT port=%d pid=%ld exit=%d signal=%d\n",
               pcm_port, (long)pid, exit_code, signal_number);
    } else {
        printf("CFHW PCM_WAIT_ERROR port=%d pid=%ld errno=%d\n", pcm_port, (long)pcm_child, errno);
    }
    fflush(stdout);
    pcm_child = 0;
    schedule_pcm_retry(now);
}
