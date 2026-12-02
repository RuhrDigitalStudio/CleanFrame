/* SPDX-License-Identifier: MIT
 * Isolated real-kernel virtual CEC QA; NEVER use on a physical adapter.
 * Own fresh vivid cap0/out0 only and call the real production controls.
 * Build -std=c99 -D_DEFAULT_SOURCE -O2 -static -pthread -Wall -Wextra -Werror.
 */
#define _POSIX_C_SOURCE 200809L
#include "controls.c"
#include <sys/stat.h>

typedef struct {
    pthread_mutex_t lock;
    int fd, stop, level, muted, held, unknown, error;
    unsigned up, down, mute, releases, queries, replies, reply_acks;
    unsigned stream_paths;
    uint16_t first_paths[2];
} VirtualAudio;
static VirtualAudio endpoint = {.lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1, .level = 35};
static unsigned checks, failures;
static volatile sig_atomic_t deadline_expired;
static void deadline_handler(int value) { (void)value; deadline_expired = 1; }
static void delay_ms(unsigned ms) {
    struct timespec delay = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    while (nanosleep(&delay, &delay) && errno == EINTR && !deadline_expired) {}
}
static void check(int ok, const char *name) {
    checks++; if (!ok) failures++;
    printf("CFCEC CHECK %s %s\n", name, ok ? "PASS" : "FAIL"); fflush(stdout);
}
static int numeric_cec(const char *p) {
    return p && !strncmp(p, "/dev/cec", 8) && p[8] &&
           strspn(p + 8, "0123456789") == strlen(p + 8);
}
static int open_fresh_vivid(const char *path, const char *name, uint16_t physical) {
    if (!numeric_cec(path)) return -EINVAL;
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -errno;
    struct stat identity; struct cec_caps caps = {0};
    struct cec_log_addrs addresses = {0}; uint16_t actual_physical = 0xffff;
    int rc = 0;
    if (fstat(fd, &identity)) rc = -errno;
    else if (!S_ISCHR(identity.st_mode)) rc = -ENODEV;
    else if (ioctl(fd, CEC_ADAP_G_CAPS, &caps) || ioctl(fd, CEC_ADAP_G_LOG_ADDRS, &addresses) ||
        ioctl(fd, CEC_ADAP_G_PHYS_ADDR, &actual_physical)) rc = -errno;
    else if (strncmp(caps.driver, "vivid", sizeof(caps.driver)) || strncmp(caps.name, name, sizeof(caps.name)) ||
        !(caps.capabilities & CEC_CAP_TRANSMIT) || !(caps.capabilities & CEC_CAP_LOG_ADDRS) ||
        addresses.num_log_addrs || addresses.log_addr_mask || actual_physical != physical) rc = -ENOTSUP;
    printf("CFCEC ADAPTER {\"name\":\"%.*s\",\"driver\":\"%.*s\",\"physical_address\":%u,\"fresh\":%s}\n",
        (int)sizeof(caps.name), caps.name, (int)sizeof(caps.driver), caps.driver, actual_physical,
        addresses.num_log_addrs || addresses.log_addr_mask ? "false" : "true"); fflush(stdout);
    if (rc) close(fd);
    return rc ? rc : fd;
}
enum virtual_role { ROLE_TV, ROLE_AUDIO, ROLE_PLAYBACK };
static int claim_role(int fd, enum virtual_role role, uint32_t vendor) {
    static const struct {
        uint8_t primary, logical_type, all_types;
        uint16_t mask;
        const char *name;
    } roles[] = {
        {CEC_OP_PRIM_DEVTYPE_TV, CEC_LOG_ADDR_TYPE_TV, CEC_OP_ALL_DEVTYPE_TV,
         CEC_LOG_ADDR_MASK_TV, "CF-QA-TV"},
        {CEC_OP_PRIM_DEVTYPE_AUDIOSYSTEM, CEC_LOG_ADDR_TYPE_AUDIOSYSTEM, CEC_OP_ALL_DEVTYPE_AUDIOSYSTEM,
         CEC_LOG_ADDR_MASK_AUDIOSYSTEM, "CF-QA-Audio"},
        {CEC_OP_PRIM_DEVTYPE_PLAYBACK, CEC_LOG_ADDR_TYPE_PLAYBACK, CEC_OP_ALL_DEVTYPE_PLAYBACK,
         1U << CEC_LOG_ADDR_PLAYBACK_1, "CF-QA-Player"},
    };
    struct cec_log_addrs a = {0};
    a.cec_version = CEC_OP_CEC_VERSION_1_4; a.num_log_addrs = 1; a.vendor_id = vendor;
    a.primary_device_type[0] = roles[role].primary;
    a.log_addr_type[0] = roles[role].logical_type;
    a.all_device_types[0] = roles[role].all_types;
    snprintf(a.osd_name, sizeof(a.osd_name), "%s", roles[role].name);
    /* A blocking fd makes successful allocation/readback unambiguous. */
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) return -errno;
    if (ioctl(fd, CEC_ADAP_S_LOG_ADDRS, &a)) return -errno;
    if (fcntl(fd, F_SETFL, flags) < 0) return -errno;
    struct cec_log_addrs actual = {0};
    if (ioctl(fd, CEC_ADAP_G_LOG_ADDRS, &actual)) return -errno;
    return actual.log_addr_mask == roles[role].mask && actual.num_log_addrs == 1 &&
           actual.vendor_id == vendor ? 0 : -ENOTSUP;
}
static void *audio_receiver(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&endpoint.lock); int stop = endpoint.stop; pthread_mutex_unlock(&endpoint.lock);
        if (stop || deadline_expired) break;
        struct pollfd ready = {endpoint.fd, POLLIN, 0};
        int rc = poll(&ready, 1, 50);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || ready.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            pthread_mutex_lock(&endpoint.lock); endpoint.error = 1; pthread_mutex_unlock(&endpoint.lock); break;
        }
        if (!(ready.revents & POLLIN)) continue;
        struct cec_msg message = {0};
        if (ioctl(endpoint.fd, CEC_RECEIVE, &message)) {
            if (errno == EAGAIN || errno == EINTR) continue;
            pthread_mutex_lock(&endpoint.lock); endpoint.error = 1; pthread_mutex_unlock(&endpoint.lock); break;
        }
        pthread_mutex_lock(&endpoint.lock);
        if (message.sequence && message.tx_status) {
            if (!(message.tx_status & CEC_TX_STATUS_OK)) endpoint.error = 1;
            else endpoint.reply_acks++;
            pthread_mutex_unlock(&endpoint.lock); continue;
        }
        if (message.len >= 2 && message.msg[0] == 0x0f && message.msg[1] == CEC_MSG_SET_STREAM_PATH) {
            if (message.len != 4) endpoint.error = 1;
            else {
                if (endpoint.stream_paths < 2)
                    endpoint.first_paths[endpoint.stream_paths] = (uint16_t)((message.msg[2] << 8) | message.msg[3]);
                endpoint.stream_paths++;
            }
        }
        if (message.len < 2 || message.msg[0] != 0x05) { pthread_mutex_unlock(&endpoint.lock); continue; }
        unsigned op = message.msg[1];
        if (op == CEC_MSG_USER_CONTROL_PRESSED && message.len == 3) {
            if (endpoint.held) endpoint.error = 1;
            endpoint.held = 1;
            if (message.msg[2] == CEC_OP_UI_CMD_VOLUME_UP) { endpoint.up++; if (endpoint.level < 100) endpoint.level++; }
            else if (message.msg[2] == CEC_OP_UI_CMD_VOLUME_DOWN) { endpoint.down++; if (endpoint.level) endpoint.level--; }
            else if (message.msg[2] == CEC_OP_UI_CMD_MUTE) { endpoint.mute++; endpoint.muted = !endpoint.muted; }
            else endpoint.error = 1;
        } else if (op == CEC_MSG_USER_CONTROL_RELEASED && message.len == 2) {
            if (!endpoint.held) endpoint.error = 1;
            endpoint.held = 0; endpoint.releases++;
        } else if (op == CEC_MSG_GIVE_AUDIO_STATUS && message.len == 2) {
            endpoint.queries++;
            int value = endpoint.unknown ? 127 : endpoint.level;
            if (endpoint.muted) value |= 0x80;
            struct cec_msg reply;
            cec_msg_init(&reply, CEC_LOG_ADDR_AUDIOSYSTEM, CEC_LOG_ADDR_TV);
            reply.len = 3; reply.msg[1] = CEC_MSG_REPORT_AUDIO_STATUS; reply.msg[2] = (uint8_t)value;
            if (ioctl(endpoint.fd, CEC_TRANSMIT, &reply)) endpoint.error = 1;
            else endpoint.replies++;
        }
        pthread_mutex_unlock(&endpoint.lock);
    }
    return NULL;
}
static int await_feedback(int level, int mute) {
    uint64_t until = audio_now_ms() + 2500;
    while (!deadline_expired && audio_now_ms() < until) {
        int actual = -1, muted = -1;
        if (!cf_linux_volume_read(&actual, &muted) && actual == level && muted == mute) return 1;
        delay_ms(20);
    }
    return 0;
}

static int await_source_result(int status) {
    while (!status && !deadline_expired) {
        uint64_t deadline = 0;
        int fd = cf_linux_cec_source_fd(&deadline);
        if (fd < 0 || !deadline) return -ENODATA;
        struct pollfd ready = {fd, POLLIN, 0};
        int rc = poll(&ready, 1, 50);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        status = cf_linux_cec_source_complete(ready.revents);
    }
    return status;
}

static void check_sources(void) {
    int configured = setenv("CLEANFRAME_CEC_SOURCE1", "1.0.0.0", 1) == 0 &&
                     setenv("CLEANFRAME_CEC_SOURCE3", "3.2.0.0", 1) == 0;
    check(configured, "explicit_source_physical_addresses_configured");
    if (!configured) return;

    uint64_t deadline = 0, repeated_deadline = 0;
    int status = cf_linux_cec_source_request(1);
    int fd = cf_linux_cec_source_fd(&deadline);
    int repeated = cf_linux_cec_source_request(1);
    check(status == 0 && fd >= 0 && deadline > audio_now_ms() && repeated == 0 &&
          cf_linux_cec_source_fd(&repeated_deadline) == fd && repeated_deadline == deadline,
          "same_pending_source_keeps_one_request");
    check(await_source_result(repeated) == 1 && cf_linux_cec_source_fd(NULL) < 0,
          "real_kernel_source1_transmit_completion");
    check(await_source_result(cf_linux_cec_source_request(3)) == 1 && cf_linux_cec_source_fd(NULL) < 0,
          "real_kernel_source3_transmit_completion");

    uint64_t until = audio_now_ms() + 500;
    while (!deadline_expired && audio_now_ms() < until) {
        pthread_mutex_lock(&endpoint.lock);
        unsigned paths = endpoint.stream_paths;
        pthread_mutex_unlock(&endpoint.lock);
        if (paths >= 2) break;
        delay_ms(10);
    }
    pthread_mutex_lock(&endpoint.lock);
    check(endpoint.stream_paths == 2 && endpoint.first_paths[0] == 0x1000 && endpoint.first_paths[1] == 0x3200,
          "exact_set_stream_path_frames_without_duplicate");
    printf("CFCEC SOURCE_PATHS {\"count\":%u,\"first\":%u,\"second\":%u}\n",
           endpoint.stream_paths, endpoint.first_paths[0], endpoint.first_paths[1]);
    pthread_mutex_unlock(&endpoint.lock);

    check(cf_linux_cec_source_request(1) == 0 && cf_linux_cec_source_fd(NULL) >= 0 &&
          cf_linux_cec_source_request(0) == 0 && cf_linux_cec_source_fd(NULL) < 0 &&
          cf_linux_cec_source_complete(POLLIN) == 0, "source_cancel_releases_pending_fd");
}

typedef struct {
    unsigned physical_requests, physical_replies, vendor_requests, vendor_replies;
    uint32_t vendor;
    unsigned controls;
    struct cec_msg first_controls[2];
} PlaybackTrace;

static int read_playback_trace(int fd, bool expect_keys, PlaybackTrace *trace) {
    uint64_t until = audio_now_ms() + 1000;
    bool release_seen = false;
    while (!deadline_expired && audio_now_ms() < until) {
        struct pollfd ready = {fd, POLLIN, 0};
        int rc = poll(&ready, 1, 25);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || ready.revents & (POLLERR | POLLHUP | POLLNVAL)) return 0;
        if (!(ready.revents & POLLIN)) continue;
        struct cec_msg message = {0};
        if (ioctl(fd, CEC_RECEIVE, &message)) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return 0;
        }
        if (message.len < 2) continue;
        unsigned op = message.msg[1];
        if (message.msg[0] == 0x04 && message.len == 2) {
            if (op == CEC_MSG_GIVE_PHYSICAL_ADDR) trace->physical_requests++;
            if (op == CEC_MSG_GIVE_DEVICE_VENDOR_ID) trace->vendor_requests++;
        }
        if (message.msg[0] == 0x4f && message.len == 5) {
            if (op == CEC_MSG_REPORT_PHYSICAL_ADDR && message.msg[2] == 0x10 &&
                message.msg[3] == 0 && message.msg[4] == CEC_OP_PRIM_DEVTYPE_PLAYBACK)
                trace->physical_replies++;
            if (op == CEC_MSG_DEVICE_VENDOR_ID) {
                trace->vendor_replies++;
                trace->vendor = ((uint32_t)message.msg[2] << 16) | ((uint32_t)message.msg[3] << 8) | message.msg[4];
            }
        }
        if (op == CEC_MSG_USER_CONTROL_PRESSED || op == CEC_MSG_USER_CONTROL_RELEASED) {
            if (trace->controls < 2) trace->first_controls[trace->controls] = message;
            trace->controls++;
            if (expect_keys && !release_seen && op == CEC_MSG_USER_CONTROL_RELEASED) {
                uint64_t settled = audio_now_ms() + 120;
                if (settled < until) until = settled;
                release_seen = true;
            }
        }
    }
    return !deadline_expired;
}

static int submit_playback_key(const char *action) {
    uint64_t until = audio_now_ms() + 750;
    int rc;
    do {
        rc = cf_linux_cec_playback_key(action);
        if (rc != -EAGAIN) return rc;
        delay_ms(10);
    } while (!deadline_expired && audio_now_ms() < until);
    return rc;
}

static int playback_monitor(int playback, const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat known, monitor;
    uint32_t mode = CEC_MODE_NO_INITIATOR | CEC_MODE_MONITOR_ALL;
    if (fstat(playback, &known) || fstat(fd, &monitor) || known.st_rdev != monitor.st_rdev ||
        known.st_ino != monitor.st_ino || ioctl(fd, CEC_S_MODE, &mode)) {
        close(fd);
        return -1;
    }
    return fd;
}

static void check_playback(int playback, const char *path) {
    static const uint32_t apple_vendor = 0x0010fa, other_vendor = 0x123456;
    static const struct { const char *action, *check_name; uint8_t code; } actions[] = {
        {"left", "apple_left_exact_pair", CEC_OP_UI_CMD_LEFT},
        {"right", "apple_right_exact_pair", CEC_OP_UI_CMD_RIGHT},
        {"up", "apple_up_exact_pair", CEC_OP_UI_CMD_UP},
        {"down", "apple_down_exact_pair", CEC_OP_UI_CMD_DOWN},
        {"ok", "apple_ok_exact_pair", CEC_OP_UI_CMD_SELECT},
        {"back", "apple_back_exact_pair", CEC_OP_UI_CMD_BACK},
        {"play_pause", "apple_play_pause_exact_pair", CEC_OP_UI_CMD_PAUSE_PLAY_FUNCTION},
    };
    struct cec_log_addrs empty = {0};
    uint32_t mode = CEC_MODE_INITIATOR | CEC_MODE_FOLLOWER;
    int claimed = ioctl(playback, CEC_ADAP_S_LOG_ADDRS, &empty) == 0 &&
                  ioctl(playback, CEC_S_MODE, &mode) == 0 && claim_role(playback, ROLE_PLAYBACK, apple_vendor) == 0;
    check(claimed, "vivid_playback_logical4_apple_vendor");
    if (!claimed) return;
    int monitor = playback_monitor(playback, path);
    check(monitor >= 0, "vivid_playback_bus_monitor_all");
    if (monitor < 0) return;
    int configured = setenv("CLEANFRAME_CEC_SOURCE1", "1.0.0.0", 1) == 0 &&
                     setenv("CLEANFRAME_CEC_APPLE_TV_LOGICAL", "4", 1) == 0;
    check(configured, "explicit_apple_playback_endpoint_enabled");
    if (!configured) goto cleanup;

    unsigned positives = 0;
    for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]); i++) {
        PlaybackTrace trace = {0};
        int ok = submit_playback_key(actions[i].action) == 0 && read_playback_trace(monitor, true, &trace);
        const struct cec_msg *press = &trace.first_controls[0], *release = &trace.first_controls[1];
        ok = ok && trace.physical_requests == 1 && trace.physical_replies >= 1 &&
             trace.vendor_requests == 1 && trace.vendor_replies >= 1 && trace.vendor == apple_vendor &&
             trace.controls == 2 &&
             press->len == 3 && press->msg[0] == 0x04 && press->msg[1] == CEC_MSG_USER_CONTROL_PRESSED &&
             press->msg[2] == actions[i].code &&
             release->len == 2 && release->msg[0] == 0x04 && release->msg[1] == CEC_MSG_USER_CONTROL_RELEASED;
        check(ok, actions[i].check_name);
        if (ok) positives++;
        printf("CFCEC PLAYBACK_KEY {\"action\":\"%s\",\"physical_queries\":%u,\"physical_replies\":%u,"
               "\"vendor_queries\":%u,\"vendor_replies\":%u,\"vendor\":%u,\"control_frames\":%u,"
               "\"press_header\":%u,\"release_header\":%u,\"press_code\":%u}\n",
               actions[i].action, trace.physical_requests, trace.physical_replies,
               trace.vendor_requests, trace.vendor_replies, trace.vendor, trace.controls,
               press->msg[0], release->msg[0], press->msg[2]);
    }

    PlaybackTrace invalid = {0}, wrong_path = {0}, wrong_vendor = {0};
    int ok = submit_playback_key("volume_up") == -EINVAL && submit_playback_key("volume_down") == -EINVAL &&
             submit_playback_key("mute") == -EINVAL && read_playback_trace(monitor, false, &invalid);
    check(ok && !invalid.controls && !invalid.physical_requests && !invalid.vendor_requests,
          "volume_keys_do_not_leak_to_apple_or_audio_bus");
    ok = setenv("CLEANFRAME_CEC_SOURCE1", "2.0.0.0", 1) == 0 &&
         submit_playback_key("up") == 0 && read_playback_trace(monitor, false, &wrong_path);
    check(ok && wrong_path.physical_requests == 1 && wrong_path.physical_replies >= 1 && !wrong_path.controls,
          "different_physical_address_blocks_playback_keys");
    ok = setenv("CLEANFRAME_CEC_SOURCE1", "1.0.0.0", 1) == 0 &&
         ioctl(playback, CEC_ADAP_S_LOG_ADDRS, &empty) == 0 && claim_role(playback, ROLE_PLAYBACK, other_vendor) == 0 &&
         submit_playback_key("up") == 0 && read_playback_trace(monitor, false, &wrong_vendor);
    check(ok && wrong_vendor.vendor_requests == 1 && wrong_vendor.vendor_replies >= 1 &&
          wrong_vendor.vendor == other_vendor && !wrong_vendor.controls,
          "different_vendor_blocks_playback_keys");
    printf("CFCEC PLAYBACK {\"valid_key_pairs\":%u,\"wrong_path_controls\":%u,\"wrong_vendor_controls\":%u,"
           "\"volume_controls\":%u,\"logical_address\":4,\"physical_address\":4096,"
           "\"wrong_vendor_observed\":%u,\"physical_cec\":false}\n", positives, wrong_path.controls,
           wrong_vendor.controls, invalid.controls, wrong_vendor.vendor);
cleanup:
    cf_linux_cec_playback_cancel();
    close(monitor);
}

int main(int argc, char **argv) {
    if (argc != 6 || strcmp(argv[1], "--synthetic-only") || strcmp(argv[2], "--tv") ||
        strcmp(argv[4], "--audio") || !strcmp(argv[3], argv[5])) {
        fputs("usage: check-cec-vivid --synthetic-only --tv /dev/cec0 --audio /dev/cec1\n", stderr); return 2;
    }
    struct sigaction action; memset(&action, 0, sizeof(action)); action.sa_handler = deadline_handler;
    sigemptyset(&action.sa_mask); sigaction(SIGALRM, &action, NULL); alarm(25);
    int tv = -1, audio = -1, tv_claimed = 0, audio_claimed = 0, thread_started = 0, cleanup_ok = 1;
    pthread_t receiver;
    tv = open_fresh_vivid(argv[3], "vivid-000-vid-cap0", 0);
    audio = open_fresh_vivid(argv[5], "vivid-000-vid-out0", 0x1000);
    check(tv >= 0 && audio >= 0, "fresh_virtual_adapter_pair_guard");
    if (tv < 0 || audio < 0) goto cleanup;
    tv_claimed = 1; int rc = claim_role(tv, ROLE_TV, CEC_VENDOR_ID_NONE);
    check(rc == 0, "kernel_claim_tv_logical0"); if (rc) goto cleanup;
    audio_claimed = 1; rc = claim_role(audio, ROLE_AUDIO, CEC_VENDOR_ID_NONE);
    check(rc == 0, "kernel_claim_audio_logical5"); if (rc) goto cleanup;
    uint32_t mode = CEC_MODE_INITIATOR | CEC_MODE_EXCL_FOLLOWER_PASSTHRU;
    check(ioctl(audio, CEC_S_MODE, &mode) == 0, "virtual_audio_exclusive_follower");
    if (failures) goto cleanup;
    endpoint.fd = audio;
    check(pthread_create(&receiver, NULL, audio_receiver, NULL) == 0, "virtual_audio_receiver_thread");
    if (failures) goto cleanup;
    thread_started = 1;
    check(setenv("CLEANFRAME_CEC", argv[3], 1) == 0, "production_tv_endpoint_selected");
    check(cf_linux_volume_request_status() == 0 && cf_linux_volume_request_status() == 0,
          "receiver_status_without_volume_action_accepted");
    check(await_feedback(35, 0), "real_kernel_read_only_audio_status35");
    pthread_mutex_lock(&endpoint.lock);
    check(endpoint.queries == 1 && endpoint.replies == 1 &&
          endpoint.up == 0 && endpoint.down == 0 && endpoint.mute == 0 && endpoint.releases == 0,
          "repeated_pending_status_coalesces_without_keys");
    pthread_mutex_unlock(&endpoint.lock);
    check(cf_linux_volume_action(1) == 0, "production_volume_up_accepted");
    check_sources();
    check(await_feedback(36, 0), "real_kernel_up_release_and_correlated_status36");
    check(cf_linux_volume_action(-1) == 0, "production_volume_down_accepted");
    check(await_feedback(35, 0), "real_kernel_down_release_and_correlated_status35");
    check(cf_linux_volume_action(0) == 0, "production_mute_accepted");
    check(await_feedback(35, 1), "real_kernel_mute_status_true");
    pthread_mutex_lock(&endpoint.lock);
    endpoint.unknown = 1; unsigned ack_before = endpoint.reply_acks;
    pthread_mutex_unlock(&endpoint.lock);
    check(cf_linux_volume_action(1) == 0, "production_request_unknown_receiver_level");
    uint64_t until = audio_now_ms() + 2500;
    unsigned observed = ack_before;
    while (!deadline_expired && audio_now_ms() < until) {
        pthread_mutex_lock(&endpoint.lock); observed = endpoint.reply_acks; pthread_mutex_unlock(&endpoint.lock);
        if (observed > ack_before) break;
        delay_ms(20);
    }
    delay_ms(100);
    int level = -1, muted = -1;
    check(observed > ack_before && cf_linux_volume_read(&level, &muted) == -ENODATA,
          "real_kernel_unknown127_not_coerced_to_a_number");
    pthread_mutex_lock(&endpoint.lock);
    check(endpoint.up == 2 && endpoint.down == 1 && endpoint.mute == 1 &&
          endpoint.releases == 4 && !endpoint.held && !endpoint.error, "exactly_one_press_release_per_action");
    printf("CFCEC COUNTERS {\"up\":%u,\"down\":%u,\"mute\":%u,\"release\":%u,\"queries\":%u,\"reply_ack\":%u}\n",
           endpoint.up, endpoint.down, endpoint.mute, endpoint.releases, endpoint.queries, endpoint.reply_acks);
    pthread_mutex_unlock(&endpoint.lock);
cleanup:
    cf_linux_cec_source_request(0);
    /* Finish production workers while the virtual receiver can still reply. */
    if (thread_started) {
        finish_key();
        /* finish_key is also registered by production at exit. Mark the joined
         * status thread absent so its exit callback cannot join it twice. */
        pthread_mutex_lock(&audio_lock); status_started = false; pthread_mutex_unlock(&audio_lock);
        pthread_mutex_lock(&endpoint.lock); endpoint.stop = 1; pthread_mutex_unlock(&endpoint.lock);
        if (pthread_join(receiver, NULL)) cleanup_ok = 0;
    }
    if (!failures && cleanup_ok && !deadline_expired) check_playback(audio, argv[5]);
    struct cec_log_addrs empty = {0};
    if (audio_claimed && ioctl(audio, CEC_ADAP_S_LOG_ADDRS, &empty)) cleanup_ok = 0;
    if (tv_claimed && ioctl(tv, CEC_ADAP_S_LOG_ADDRS, &empty)) cleanup_ok = 0;
    if (audio >= 0 && close(audio)) cleanup_ok = 0;
    if (tv >= 0 && close(tv)) cleanup_ok = 0;
    alarm(0);
    check(cleanup_ok && !deadline_expired, "workers_joined_virtual_roles_released");
    printf("CFCEC RESULT {\"passed\":%s,\"checks\":%u,\"failed\":%u,\"cleanup_ok\":%s,"
        "\"test_endpoints_virtual\":true,\"production_controls\":true,\"real_cec_ioctl_path\":true,"
        "\"physical_cec\":false,\"physical_audio\":false,\"earc_negotiation_tested\":false}\n",
        failures ? "false" : "true", checks, failures, cleanup_ok ? "true" : "false");
    return failures ? 1 : 0;
}
