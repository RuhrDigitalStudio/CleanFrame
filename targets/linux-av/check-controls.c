/* Runs in the disposable ARM test guest. ioctl is intercepted for the CEC test. */
#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/cec.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static struct cec_msg observed[2];
static unsigned message_count;
static int fail_press;
static int status_mode, status_phase, status_queries;
static int source_mode, source_messages, source_phase;
static unsigned source_target;
static uint16_t source_physical;
static uint64_t fake_now;
static int fixture_ioctl(int fd, unsigned long op, ...);
static int fixture_open(const char *path, int flags)
{
    if (source_mode && !strcmp(path, "/dev/cec99")) {
        assert(flags & O_NONBLOCK);
        path = "/dev/null";
    }
    return open(path, flags);
}
static int fixture_clock_gettime(clockid_t clock, struct timespec *time)
{
    if (!fake_now) return clock_gettime(clock, time);
    fake_now += 200;
    time->tv_sec = (time_t)(fake_now / 1000);
    time->tv_nsec = (long)(fake_now % 1000) * 1000000;
    return 0;
}

#define ioctl fixture_ioctl
#define open fixture_open
#define clock_gettime fixture_clock_gettime
#include "controls.c"
#undef clock_gettime
#undef open
#undef ioctl

static int fixture_ioctl(int fd, unsigned long op, ...)
{
    (void)fd;
    va_list ap;
    va_start(ap, op);
    if (source_mode) {
        switch (op) {
        case CEC_ADAP_G_CAPS:
            va_arg(ap, struct cec_caps *)->capabilities = CEC_CAP_TRANSMIT;
            break;
        case CEC_ADAP_G_LOG_ADDRS:
            va_arg(ap, struct cec_log_addrs *)->log_addr_mask = CEC_LOG_ADDR_MASK_TV;
            break;
        case CEC_ADAP_G_PHYS_ADDR:
            *va_arg(ap, uint16_t *) = source_physical;
            break;
        case CEC_TRANSMIT: {
            struct cec_msg *msg = va_arg(ap, struct cec_msg *);
            assert(msg->len == 4 && msg->msg[0] == 0x0f && msg->msg[1] == CEC_MSG_SET_STREAM_PATH);
            assert(((unsigned)msg->msg[2] << 8 | msg->msg[3]) == source_target);
            assert(msg->reply == 0 && msg->timeout == 0);
            source_messages++;
            msg->sequence = 74;
            break;
        }
        case CEC_RECEIVE: {
            struct cec_msg *msg = va_arg(ap, struct cec_msg *);
            msg->sequence = source_phase++ ? 74 : 75;
            msg->tx_status = source_mode == 2 ? CEC_TX_STATUS_NACK : CEC_TX_STATUS_OK;
            break;
        }
        default:
            abort();
        }
        va_end(ap);
        return 0;
    }
    struct cec_msg *msg = va_arg(ap, struct cec_msg *);
    va_end(ap);
    if (status_mode) {
        if (op == CEC_TRANSMIT) {
            assert(msg->len == 2 && msg->msg[0] == 0x05 && msg->msg[1] == CEC_MSG_GIVE_AUDIO_STATUS);
            assert(msg->reply == CEC_MSG_REPORT_AUDIO_STATUS && msg->timeout == 350);
            status_queries++;
            msg->sequence = 41;
            if (status_mode == 4) status_generation++;
            return 0;
        }
        assert(op == CEC_RECEIVE);
        if (status_mode == 3) { errno = EAGAIN; return -1; }
        memset(msg, 0, sizeof(*msg));
        msg->sequence = 41;
        if (!status_phase++) {
            msg->tx_status = status_mode == 2 ? CEC_TX_STATUS_NACK : CEC_TX_STATUS_OK;
            return 0;
        }
        if (status_mode == 5 && status_phase == 2) { msg->sequence = 42; return 0; }
        msg->rx_status = CEC_RX_STATUS_OK;
        msg->len = 3; msg->msg[0] = 0x50; msg->msg[1] = CEC_MSG_REPORT_AUDIO_STATUS;
        msg->msg[2] = 0xa0; /* Muted, actual level32. tx_status intentionally0. */
        return 0;
    }
    assert(op == CEC_TRANSMIT && message_count < 2);
    observed[message_count++] = *msg;
    msg->tx_status = (fail_press && message_count == 1) ? CEC_TX_STATUS_NACK : CEC_TX_STATUS_OK;
    return 0;
}

static void put_level(int dir, const char *name, const char *s)
{
    int fd = openat(dir, name, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, s, strlen(s)) == (ssize_t)strlen(s));
    close(fd);
}

static int fixture_dir(int parent, const char *name)
{
    assert(mkdirat(parent, name, 0700) == 0);
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY);
    assert(fd >= 0);
    return fd;
}

static void check_hdmi_audio_link(void)
{
    const char *name = "tztv_hdmi_sw";
    unsetenv("CLEANFRAME_HDMI_AUDIO_EXTCON");
    assert(cf_linux_hdmi_audio_link() == -ENODEV);
    assert(setenv("CLEANFRAME_HDMI_AUDIO_EXTCON", "tztv_hdmi_sw\nother", 1) == 0);
    assert(cf_linux_hdmi_audio_link() == -EINVAL);
    unsetenv("CLEANFRAME_HDMI_AUDIO_EXTCON");

    char tmp[] = "/tmp/cf-extcon-XXXXXX";
    assert(mkdtemp(tmp));
    int root = open(tmp, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    assert(hdmi_audio_link_at(tmp, name) == -ENOENT);
    int provider = fixture_dir(root, "extcon8");
    put_level(provider, "name", "tztv_hdmi_sw\n");
    assert(hdmi_audio_link_at(tmp, "tztv_hdmi_sw_extra") == -ENOENT);
    int earc = fixture_dir(provider, "cable.2");
    put_level(earc, "name", "EARC\n");
    put_level(earc, "state", "1\n");
    assert(hdmi_audio_link_at(tmp, name) == 2);
    put_level(earc, "state", "0\n");
    assert(hdmi_audio_link_at(tmp, name) == -ENOENT);
    int arc = fixture_dir(provider, "cable.19");
    put_level(arc, "name", "ARC\n");
    assert(hdmi_audio_link_at(tmp, name) == -ENODATA);
    put_level(earc, "state", "1\n");
    assert(hdmi_audio_link_at(tmp, name) == -ENODATA);
    put_level(earc, "state", "0\n");
    put_level(arc, "state", "0\n");
    assert(hdmi_audio_link_at(tmp, name) == 0);
    put_level(arc, "state", "1\n");
    assert(hdmi_audio_link_at(tmp, name) == 1);
    put_level(earc, "state", "01\n");
    assert(hdmi_audio_link_at(tmp, name) == -EINVAL);
    assert(unlinkat(earc, "state", 0) == 0);
    assert(hdmi_audio_link_at(tmp, name) == -ENODATA);
    put_level(earc, "state", "1\n");
    assert(hdmi_audio_link_at(tmp, name) == 2);
    int duplicate = fixture_dir(provider, "cable.7");
    put_level(duplicate, "name", "ARC\n");
    assert(hdmi_audio_link_at(tmp, name) == -ENOTUNIQ);
    put_level(duplicate, "name", "EARC\n");
    assert(hdmi_audio_link_at(tmp, name) == -ENOTUNIQ);
    assert(unlinkat(duplicate, "name", 0) == 0);
    close(duplicate);
    assert(unlinkat(provider, "cable.7", AT_REMOVEDIR) == 0);
    duplicate = fixture_dir(root, "extcon9");
    put_level(duplicate, "name", "tztv_hdmi_sw\n");
    assert(hdmi_audio_link_at(tmp, name) == -ENOTUNIQ);
    assert(unlinkat(duplicate, "name", 0) == 0);
    close(duplicate);
    assert(unlinkat(root, "extcon9", AT_REMOVEDIR) == 0);
    assert(unlinkat(earc, "name", 0) == 0 && unlinkat(earc, "state", 0) == 0);
    assert(unlinkat(arc, "name", 0) == 0 && unlinkat(arc, "state", 0) == 0);
    close(earc); close(arc);
    assert(unlinkat(provider, "cable.2", AT_REMOVEDIR) == 0);
    assert(unlinkat(provider, "cable.19", AT_REMOVEDIR) == 0);
    assert(unlinkat(provider, "name", 0) == 0);
    close(provider);
    assert(unlinkat(root, "extcon8", AT_REMOVEDIR) == 0);
    close(root);
    assert(rmdir(tmp) == 0);
    puts("CFHW HDMI_AUDIO_LINK_TEST passed=1 transport=fixture");
}

static void check_source_wake(void)
{
    uint64_t deadline = 0, repeated_deadline = 0;
    unsetenv("CLEANFRAME_CEC_SOURCE1");
    assert(cf_linux_cec_source_request(1) == -ENODEV);
    assert(cf_linux_cec_source_request(2) == -EINVAL);
    assert(cf_linux_cec_source_fd(NULL) == -1);
    assert(setenv("CLEANFRAME_CEC", "/dev/cec99", 1) == 0);
    assert(setenv("CLEANFRAME_CEC_SOURCE1", "1.0.2.0", 1) == 0);
    assert(cf_linux_cec_source_request(1) == -EINVAL);
    assert(setenv("CLEANFRAME_CEC_SOURCE1", "1.0.0.0", 1) == 0);
    assert(setenv("CLEANFRAME_CEC_SOURCE3", "3.2.0.0", 1) == 0);
    source_mode = 1;
    source_physical = 0x1000;
    assert(cf_linux_cec_source_request(1) == -ENOTSUP && source_messages == 0);
    source_physical = 0;
    source_target = 0x1000;
    assert(cf_linux_cec_source_request(1) == 0 && source_messages == 1);
    int fd = cf_linux_cec_source_fd(&deadline);
    assert(fd >= 0 && deadline > audio_now_ms());
    assert(cf_linux_cec_source_request(1) == 0 && source_messages == 1);
    assert(cf_linux_cec_source_fd(&repeated_deadline) == fd && repeated_deadline == deadline);
    assert(cf_linux_cec_source_complete(POLLIN) == 1 && source_phase == 2);
    assert(cf_linux_cec_source_fd(&deadline) == -1 && deadline == 0);
    assert(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    source_mode = 2;
    source_phase = 0;
    source_target = 0x3200;
    assert(cf_linux_cec_source_request(3) == 0 && source_messages == 2);
    assert(cf_linux_cec_source_complete(POLLIN) == -EIO && source_phase == 2);
    assert(cf_linux_cec_source_fd(&deadline) == -1 && deadline == 0);
    fake_now = 10000;
    assert(cf_linux_cec_source_request(3) == 0 && source_messages == 3);
    assert(cf_linux_cec_source_complete(0) == 0);
    assert(cf_linux_cec_source_fd(&deadline) >= 0);
    fake_now = deadline;
    assert(cf_linux_cec_source_complete(0) == -ETIMEDOUT);
    fake_now = 0;
    assert(cf_linux_cec_source_request(3) == 0 && source_messages == 4);
    source_target = 0x1000;
    assert(cf_linux_cec_source_request(1) == 0 && source_messages == 5);
    fd = cf_linux_cec_source_fd(NULL);
    assert(fd >= 0 && cf_linux_cec_source_request(0) == 0);
    assert(cf_linux_cec_source_fd(&deadline) == -1 && deadline == 0);
    assert(cf_linux_cec_source_complete(0) == 0 && source_messages == 5);
    assert(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    source_mode = 0;
    unsetenv("CLEANFRAME_CEC");
    unsetenv("CLEANFRAME_CEC_SOURCE1");
    unsetenv("CLEANFRAME_CEC_SOURCE3");
    puts("CFCEC SOURCE_SELFTEST passed=1 transport=fixture");
}

int main(void)
{
    check_hdmi_audio_link();
    check_source_wake();
    unsetenv("CLEANFRAME_BACKLIGHT");
    unsetenv("CLEANFRAME_CEC");
    assert(cf_linux_brightness(-1) == -ENODEV);
    assert(cf_linux_volume_action(0) == -ENODEV);
    assert(cf_linux_volume_request_status() == -ENODEV);
    assert(setenv("CLEANFRAME_CEC", "/somewhere/cec0", 1) == 0);
    assert(cf_linux_volume_request_status() == -EINVAL);
    unsetenv("CLEANFRAME_CEC");
    setenv("CLEANFRAME_BACKLIGHT", "..", 1);
    assert(cf_linux_brightness(-1) == -EINVAL);
    char temp[] = "/tmp/cf-backlight-XXXXXX";
    assert(mkdtemp(temp));
    int dir = open(temp, O_RDONLY | O_DIRECTORY);
    assert(dir >= 0);
    put_level(dir, "max_brightness", "255\n");
    put_level(dir, "brightness", "64\n");
    assert(brightness_at(dir, -1) == 25);
    assert(brightness_at(dir, 50) == 50);
    assert(brightness_at(dir, 101) == -EINVAL);
    put_level(dir, "max_brightness", "0\n");
    assert(brightness_at(dir, 40) == -ERANGE);
    unlinkat(dir, "brightness", 0);
    unlinkat(dir, "max_brightness", 0);
    close(dir);
    rmdir(temp);
    for (fail_press = 0; fail_press <= 1; ++fail_press) {
        message_count = 0;
        struct audio_request job = {open("/dev/null", O_RDONLY), CEC_OP_UI_CMD_MUTE};
        assert(job.fd >= 0);
        send_audio_key(&job);
        assert(message_count == 2);
        assert(observed[0].len == 3 && observed[0].msg[0] == 0x05);
        assert(observed[0].msg[1] == CEC_MSG_USER_CONTROL_PRESSED && observed[0].msg[2] == CEC_OP_UI_CMD_MUTE);
        assert(observed[1].len == 2 && observed[1].msg[1] == CEC_MSG_USER_CONTROL_RELEASED);
    }
    unsigned status_checks = 0;
#define CHECK(expr) do { assert(expr); status_checks++; } while (0)
    int percent = -1, muted = -1;
    CHECK(cf_linux_volume_read(&percent, &muted) == -ENODATA && percent == -1 && muted == -1);
    CHECK(cf_linux_volume_read(NULL, &muted) == -EINVAL);
    struct cec_msg report = {0};
    report.len = 3; report.msg[0] = 0x50; report.msg[1] = CEC_MSG_REPORT_AUDIO_STATUS;
    report.tx_status = CEC_TX_STATUS_OK; report.rx_status = CEC_RX_STATUS_OK;
    for (unsigned level = 0; level <= 100; ++level) {
        report.msg[2] = (uint8_t)level;
        CHECK(parse_audio_status(&report, &percent, &muted) == 0 && percent == (int)level && muted == 0);
        report.msg[2] |= 0x80;
        CHECK(parse_audio_status(&report, &percent, &muted) == 0 && percent == (int)level && muted == 1);
    }
    for (unsigned level = 101; level <= 127; ++level) {
        report.msg[2] = (uint8_t)level;
        CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA);
        report.msg[2] |= 0x80;
        CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA);
    }
    report.msg[2] = 32;
    report.msg[0] = 0x40; CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA); report.msg[0] = 0x50;
    report.msg[1] = CEC_MSG_GIVE_AUDIO_STATUS; CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA); report.msg[1] = CEC_MSG_REPORT_AUDIO_STATUS;
    report.len = 2; CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA); report.len = 3;
    report.rx_status |= CEC_RX_STATUS_FEATURE_ABORT; CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA);
    report.rx_status = CEC_RX_STATUS_OK | CEC_RX_STATUS_TIMEOUT; CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA);
    report.rx_status = CEC_RX_STATUS_OK; report.tx_status = 0; CHECK(parse_audio_status(&report, &percent, &muted) == -ENODATA);
    for (status_mode = 1; status_mode <= 5; ++status_mode) {
        status_phase = 0; status_queries = 0; status_generation = 10;
        int fd = open("/dev/null", O_RDONLY);
        CHECK(fd >= 0);
        if (status_mode == 3) fake_now = 10000;
        int rc = query_audio_status_fd(fd, 10, &percent, &muted);
        fake_now = 0;
        close(fd);
        CHECK(status_queries == 1 && message_count == 2); /* No key retry/duplicate. */
        if (status_mode == 1 || status_mode == 5) CHECK(rc == 0 && percent == 32 && muted == 1);
        else CHECK(rc == (status_mode == 2 ? -EIO : -ETIMEDOUT));
    }
    status_mode = 0; status_generation = 20;
    publish_audio_status_locked(19, 0, 32, 1);
    CHECK(cf_linux_volume_read(&percent, &muted) == -ENODATA);
    publish_audio_status_locked(20, 0, 32, 1);
    CHECK(cf_linux_volume_read(&percent, &muted) == 0 && percent == 32 && muted == 1);
    status_at = audio_now_ms() - 4001;
    CHECK(cf_linux_volume_read(&percent, &muted) == -ENODATA);
    publish_audio_status_locked(20, 0, 127, 1);
    CHECK(cf_linux_volume_read(&percent, &muted) == -ENODATA);
    publish_audio_status_locked(20, -ETIMEDOUT, 0, 0);
    CHECK(cf_linux_volume_read(&percent, &muted) == -ENODATA);
    status_stop = true;
    publish_audio_status_locked(20, 0, 32, 1);
    CHECK(!status_known);
    printf("CFCEC SELFTEST {\"passed\":true,\"assertions\":%u,\"device_access\":false,\"transport\":\"mock\"}\n", status_checks);
    puts("CFHW CONTROLS_TEST passed=1 cec_transport=fixture backlight=fixture audio_status=fixture");
    return 0;
}
