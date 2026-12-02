/* CleanFrame shell. MIT. The optional live mode uses configured Linux interfaces.
 */
#define _POSIX_C_SOURCE 200809L
#if defined(CLEANFRAME_V4L2) && !defined(CF_ENABLE_V4L2_CAPTURE)
#define CF_ENABLE_V4L2_CAPTURE 1
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <linux/fb.h>
#include <linux/input.h>
#ifdef CLEANFRAME_DRM
#include "display-drm.h"
#endif
#ifdef CF_ENABLE_V4L2_CAPTURE
#include "capture-v4l2.h"
#ifdef CLEANFRAME_DIRECT
#include "direct-capture.h"
#endif
/* Optional strong definitions may be linked from an explicitly configured Linux
 * control backend. No shell command, fallback write or fake level is used. */
extern int cf_linux_volume_action(int action) __attribute__((weak));
extern int cf_linux_volume_request_status(void) __attribute__((weak));
extern int cf_linux_volume_read(int *percent, int *muted) __attribute__((weak));
extern int cf_linux_brightness(int new_percent) __attribute__((weak));
extern int cf_linux_hdmi_audio_link(void) __attribute__((weak));
extern void cf_linux_audio_route(int hdmi_port) __attribute__((weak));
extern uint64_t cf_linux_audio_deadline(void) __attribute__((weak));
extern void cf_linux_audio_tick(void) __attribute__((weak));
extern int cf_linux_cec_source_request(int port) __attribute__((weak));
extern int cf_linux_cec_source_fd(uint64_t *deadline) __attribute__((weak));
extern int cf_linux_cec_source_complete(short events) __attribute__((weak));
extern int cf_linux_cec_playback_key(const char *action) __attribute__((weak));
extern void cf_linux_cec_playback_cancel(void) __attribute__((weak));
#endif

#define LW 960
#define LH 540
#define MAX_INPUTS 32
#define MAX_LINE 160
#define HOME 0
#define VIDEO 1
#define SETTINGS 2
#define BG 0x10151cU
#define CARD 0x202c3bU
#define WHITE 0xf3f6faU
#define DIM 0xa5b6caU
#define BLUE 0x7ab5ffU
#define GREEN 0x80e0b0U

typedef struct {
    int page, focus, active, tab, row, volume;
    bool muted, signal[2], editing, running;
    int preview, picture[5], audio[3];
    uint64_t overlay_until, sequence;
} State;
typedef struct {
    uint8_t *data; size_t length, glyphs_offset;
    uint32_t width, height, count, bytes_per_glyph;
} Font;
typedef struct {
    int fd, width, height, stride, bpp;
    unsigned xoffset, yoffset;
    struct fb_bitfield red, green, blue, alpha;
    uint8_t *map; size_t map_size;
    uint32_t *pixels;
    int xorigin, yorigin, scale_num, scale_den;
} Display;
typedef struct {
    int fd; unsigned char bytes[sizeof(struct input_event)]; size_t used;
    unsigned repeat_code; uint64_t repeat_at;
    int repeat_page, repeat_source;
    dev_t device, rdev;
    ino_t inode;
    bool q60b_remote, sync_lost;
} Input;
typedef struct { char bytes[MAX_LINE]; size_t used; bool overflow; } Lines;
static State state;
static Font font;
static Display display;
#ifdef CLEANFRAME_DRM
static struct cf_drm_display kms_display;
static bool kms_active, kms_failed;
#endif

static bool is_q60b_remote(int fd) {
    struct input_id id;
    char name[64] = {0};
    return ioctl(fd, EVIOCGID, &id) >= 0 && id.bustype == BUS_BLUETOOTH &&
        id.vendor == 0x04e8 && id.product == 0x2075 &&
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && strcmp(name, "Smart Control 2016") == 0;
}

#include "input-devices.h"
static volatile sig_atomic_t stop_requested;
static const char *dump_path;
static const char *source_name[2] = {"Apple TV", "Switch / Wii"};
static const char *picture_labels[5] = {"Bildmodus", "Helligkeit", "Kontrast", "Bildschaerfe", "Farbe"};
static const char *audio_labels[3] = {"Tonmodus", "Audioverzoegerung", "eARC"};
static const char *picture_modes[3] = {"Standard", "Film", "Spiel"};
static const char *audio_modes[3] = {"Standard", "Film", "Musik"};
#ifdef CF_ENABLE_V4L2_CAPTURE
static const char *capture_paths[2];
static bool live_requested;
static CFCapture capture = {.fd = -1};
static int capture_attempted = -1, live_brightness = -1, volume_result = -ENOSYS;
static const char *capture_error;
static uint32_t *capture_pixels;
static bool capture_has_frame;
static bool capture_source_events, capture_refresh_timings;
static bool audio_requested;
static uint64_t capture_at, capture_frames;
static uint64_t capture_opened_at, capture_retry_at;
static unsigned capture_retry_step;
static int receiver_percent = -1, receiver_muted = -1;
static int live_hdmi_audio_link = -1;
static bool settings_audio_available;
static uint64_t receiver_poll_due, settings_receiver_until;
#ifdef CLEANFRAME_DIRECT
static CFDirectCapture direct_capture = {.fd = -1};
static bool direct_requested, direct_pool;
static unsigned direct_disabled_sources;
static int direct_displayed = -1;
#endif
static int live_capture_fd(void) {
#ifdef CLEANFRAME_DIRECT
    if (direct_capture.fd >= 0) return direct_capture.fd;
#endif
    return capture.fd;
}
static bool live_mode(void) { return live_requested || capture_paths[0] || capture_paths[1]; }
static bool live_command(const char *name);
static bool capture_current(void);
static void stop_live_capture(void);
static void reset_capture_retry(void) { capture_retry_at = 0; capture_retry_step = 0; }
static int read_receiver_state(void) {
    int percent = -1, muted = -1;
    int result = cf_linux_volume_read ? cf_linux_volume_read(&percent, &muted) : -ENOSYS;
    if (result == 0 && percent >= 0 && percent <= 100 && (muted == 0 || muted == 1)) {
        receiver_percent = percent; receiver_muted = muted;
        if (state.page == SETTINGS && state.tab) settings_audio_available = true;
        return 0;
    } else receiver_percent = receiver_muted = -1;
    return result ? result : -ENODATA;
}
#endif

static uint64_t now_ms(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000U + (uint64_t)value.tv_nsec / 1000000U;
}
static int clamp(int value, int lo, int hi) { return value < lo ? lo : value > hi ? hi : value; }
static int port(void) { return state.active == 0 ? 1 : 3; }
static void emit_state(const char *action) {
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) {
        char level[16] = "null";
        read_receiver_state();
        if (receiver_percent >= 0) snprintf(level, sizeof(level), "%d", receiver_percent);
        const char *link = "null";
        if (state.page == SETTINGS && state.tab && live_hdmi_audio_link >= 0)
            link = live_hdmi_audio_link == 2 ? "2" : live_hdmi_audio_link == 1 ? "1" : "0";
        printf("CFUI STATE {\"sequence\":%llu,\"action\":\"%s\",\"page\":\"%s\",\"focus\":%d,\"source\":%d,\"signal\":null,\"capture_frame_current\":%s,\"volume\":%s,\"muted\":%s,\"tab\":\"%s\",\"row\":%d,\"editing\":%s,\"preview\":%d,\"simulated_av\":false,\"video_backend\":\"v4l2\",\"audio_level_known\":%s,\"settings_backend\":\"optional_linux_controls\",\"hdmi_audio_link\":%s}\n",
            (unsigned long long)++state.sequence, action, state.page == HOME ? "home" : state.page == VIDEO ? "video" : "settings",
            state.focus, port(), capture_current() ? "true" : "false", level,
            receiver_muted < 0 ? "null" : receiver_muted ? "true" : "false", state.tab ? "Ton" : "Bild",
            state.row, state.editing ? "true" : "false", state.preview, receiver_percent >= 0 ? "true" : "false", link);
        fflush(stdout); return;
    }
#endif
    printf("CFUI STATE {\"sequence\":%llu,\"action\":\"%s\",\"page\":\"%s\",\"focus\":%d,\"source\":%d,\"signal\":%s,\"volume\":%d,\"muted\":%s,\"tab\":\"%s\",\"row\":%d,\"editing\":%s,\"preview\":%d,\"simulated_av\":true}\n",
        (unsigned long long)++state.sequence, action,
        state.page == HOME ? "home" : state.page == VIDEO ? "video" : "settings",
        state.focus, port(), state.signal[state.active] ? "true" : "false",
        state.volume, state.muted ? "true" : "false", state.tab ? "Ton" : "Bild",
        state.row, state.editing ? "true" : "false", state.preview);
    fflush(stdout);
}
#ifdef CF_ENABLE_V4L2_CAPTURE
static bool poll_receiver_state(uint64_t now) {
    int old_percent = receiver_percent, old_muted = receiver_muted;
    int result = read_receiver_state();
    bool settings_done = settings_receiver_until && (result != -EAGAIN || now >= settings_receiver_until);
    if (settings_done) settings_receiver_until = 0;
    receiver_poll_due = now + 50;
    if (!settings_done && old_percent == receiver_percent && old_muted == receiver_muted) return false;
    emit_state("receiver_audio_status");
    return true;
}

static void select_live_settings_tab(int tab) {
    state.tab = tab;
    state.row = -1;
    state.preview = 0;
    settings_audio_available = false;
    settings_receiver_until = 0;
    if (tab == 0) {
        live_brightness = cf_linux_brightness ? cf_linux_brightness(-1) : -ENOSYS;
        if (live_brightness > 100) live_brightness = -ERANGE;
        state.preview = live_brightness >= 0 ? live_brightness : 0;
    } else {
        live_hdmi_audio_link = cf_linux_hdmi_audio_link ? cf_linux_hdmi_audio_link() : -ENOSYS;
        if (live_hdmi_audio_link > 2) live_hdmi_audio_link = -ERANGE;
        if (cf_linux_volume_request_status && cf_linux_volume_request_status() == 0) {
            receiver_poll_due = now_ms();
            settings_receiver_until = receiver_poll_due + 1500;
        }
    }
}
#endif

static void init_state(void) {
    memset(&state, 0, sizeof(state));
    state.running = true; state.signal[0] = true; state.signal[1] = false;
    state.volume = 35; state.row = -1;
    state.picture[0] = 0; state.picture[1] = state.picture[2] = state.picture[4] = 50;
    state.picture[3] = 10;
    state.audio[0] = 0; state.audio[1] = 0; state.audio[2] = 1;
}
static int *setting_value(void) { return state.tab ? &state.audio[state.row] : &state.picture[state.row]; }
static int setting_max(void) {
    if (state.row == 0) return 2;
    if (state.tab) return state.row == 1 ? 250 : 1;
    return state.row == 3 ? 20 : 100;
}
static int setting_step(void) { return state.tab && state.row == 1 ? 10 : 1; }
static void set_page(int page) {
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode() && page != VIDEO && state.page == VIDEO && cf_linux_cec_source_request)
        cf_linux_cec_source_request(0);
    /* Stop audio/capture before exposing Home/Settings or another source. */
    if (live_mode() && (page != VIDEO || capture_attempted != state.active)) {
        if (page != VIDEO) capture_refresh_timings = false;
        stop_live_capture();
        reset_capture_retry();
        free(capture_pixels); capture_pixels = NULL;
        capture_has_frame = false; capture_frames = 0; capture_error = NULL;
        /* A second source command in the same input batch must reopen it. */
        capture_attempted = -1;
    }
    if (live_mode() && page != SETTINGS) settings_receiver_until = 0;
#endif
    state.editing = false; state.page = page;
    if (page == SETTINGS) state.row = -1;
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode() && page == SETTINGS) select_live_settings_tab(0);
#endif
}
#ifdef CF_ENABLE_V4L2_CAPTURE
static void report_cec_source(int result) {
    if (result && result != -ENODEV) {
        printf("CFUI CEC_SOURCE_TX {\"slot\":%d,\"result\":%d}\n", port(), result);
        fflush(stdout);
    }
}
#endif
static void choose_source(int source) {
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) {
        if (state.active != source) capture_refresh_timings = false;
        reset_capture_retry();
        if (live_capture_fd() < 0) capture_attempted = -1;
    }
#endif
    state.active = source; set_page(VIDEO);
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (!state.running) return;
    if (live_mode()) {
        if (cf_linux_cec_source_request)
            report_cec_source(cf_linux_cec_source_request(port()));
        printf("CFUI ACTION {\"kind\":\"select_capture_slot\",\"slot\":%d,\"configured\":%s,\"simulated\":false}\n", port(), capture_paths[source] ? "true" : "false");
        return;
    }
#endif
    printf("CFUI ACTION {\"kind\":\"select_source\",\"hdmi\":%d,\"simulated\":true}\n", port());
}
/* Live commands use only the configured Linux AV backends. */
static bool command(const char *name) {
    if (!name || !*name) return false;
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode() && live_command(name)) { emit_state("input"); return true; }
#endif
    if (!strcmp(name, "home")) set_page(HOME);
    else if (!strcmp(name, "settings")) set_page(SETTINGS);
    else if (!strcmp(name, "source1")) choose_source(0);
    else if (!strcmp(name, "source3")) choose_source(1);
    else if (!strcmp(name, "volume_up") || !strcmp(name, "+")) {
        state.volume = clamp(state.volume + 1, 0, 100); state.muted = false;
        state.overlay_until = now_ms() + 2200;
    } else if (!strcmp(name, "volume_down") || !strcmp(name, "-")) {
        state.volume = clamp(state.volume - 1, 0, 100); state.muted = false;
        state.overlay_until = now_ms() + 2200;
    } else if (!strcmp(name, "mute") || !strcmp(name, "m")) {
        state.muted = !state.muted; state.overlay_until = now_ms() + 2200;
    } else if (!strcmp(name, "signal_on")) state.signal[state.active] = true;
    else if (!strcmp(name, "signal_off")) state.signal[state.active] = false;
    else if (!strcmp(name, "power") || !strcmp(name, "p")) {
        int target = state.page == HOME && state.focus < 2 ? state.focus : state.active;
        state.signal[target] = !state.signal[target];
    }
    else if (!strcmp(name, "quit")) state.running = false;
    else if (!strcmp(name, "back") || !strcmp(name, "escape")) {
        if (state.editing) state.editing = false;
        else set_page(HOME);
    } else if (!strcmp(name, "ok") || !strcmp(name, "enter")) {
        if (state.page == HOME) {
            if (state.focus < 2) choose_source(state.focus);
            else set_page(SETTINGS);
        } else if (state.page == SETTINGS && state.row >= 0) {
            if (!state.editing) { state.preview = *setting_value(); state.editing = true; }
            else {
                *setting_value() = state.preview; state.editing = false;
                printf("CFUI ACTION {\"kind\":\"setting_commit\",\"tab\":\"%s\",\"row\":%d,\"value\":%d,\"simulated\":true}\n", state.tab ? "Ton" : "Bild", state.row, state.preview);
            }
        }
    } else if (!strcmp(name, "left") || !strcmp(name, "right")) {
        int delta = !strcmp(name, "right") ? 1 : -1;
        if (state.page == HOME) state.focus = clamp(state.focus + delta, 0, 2);
        else if (state.page == SETTINGS) {
            if (state.editing) state.preview = clamp(state.preview + delta * setting_step(), 0, setting_max());
            else if (state.row == -1) state.tab = delta > 0 ? 1 : 0;
        }
    } else if (!strcmp(name, "up") || !strcmp(name, "down")) {
        bool down = !strcmp(name, "down");
        if (state.page == HOME) state.focus = down ? 0 : 2;
        else if (state.page == SETTINGS && !state.editing)
            state.row = clamp(state.row + (down ? 1 : -1), -1, state.tab ? 2 : 4);
    } else {
        /* Never echo untrusted input into serial JSON. */
        printf("CFUI ERROR {\"code\":\"unknown_command\"}\n"); fflush(stdout); return false;
    }
    emit_state("input"); return true;
}
#ifdef CF_ENABLE_V4L2_CAPTURE
static void live_volume_action(int action, bool overlay) {
    volume_result = cf_linux_volume_action ? cf_linux_volume_action(action) : -ENOSYS;
    receiver_percent = receiver_muted = -1;
    receiver_poll_due = now_ms();
    if (overlay) state.overlay_until = receiver_poll_due + 2200;
    if (volume_result == 0 && state.page == SETTINGS && state.tab)
        settings_receiver_until = receiver_poll_due + 1500;
    printf("CFUI CONTROL {\"kind\":\"volume_action\",\"action\":%d,\"accepted\":%s,\"level_known\":false}\n",
           action, volume_result == 0 ? "true" : "false");
}

static const char *playback_action(const char *name) {
    if (!strcmp(name, "enter")) return "ok";
    if (!strcmp(name, "escape")) return "back";
    if (!strcmp(name, "left") || !strcmp(name, "right") ||
        !strcmp(name, "up") || !strcmp(name, "down") || !strcmp(name, "ok") ||
        !strcmp(name, "back") || !strcmp(name, "play_pause")) return name;
    return NULL;
}

static bool live_command(const char *name) {
    int action = 2;
    if (!strcmp(name, "volume_up") || !strcmp(name, "+")) action = 1;
    else if (!strcmp(name, "volume_down") || !strcmp(name, "-")) action = -1;
    else if (!strcmp(name, "mute") || !strcmp(name, "m")) action = 0;
    if (action != 2) {
        live_volume_action(action, true);
        return true;
    }
    if (!strcmp(name, "signal_on") || !strcmp(name, "signal_off") || !strcmp(name, "power") || !strcmp(name, "p")) {
        printf("CFUI ERROR {\"code\":\"capture_power_and_signal_not_writable\"}\n"); return true;
    }
    if (state.page == VIDEO && state.active == 0 && capture_attempted == 0 &&
        capture_current() && cf_linux_cec_playback_key) {
        const char *key = playback_action(name);
        if (key) {
            int rc = cf_linux_cec_playback_key(key);
            if (rc != -ENODEV) {
                printf("CFUI CEC_PLAYBACK_KEY {\"slot\":1,\"key\":\"%s\",\"result\":%d}\n", key, rc);
                return true;
            }
        }
    }
    if (!strcmp(name, "play_pause")) return true;
    if (state.page != SETTINGS) return false;
    if (!strcmp(name, "left") || !strcmp(name, "right")) {
        bool right = !strcmp(name, "right");
        int step = right ? 1 : -1;
        if (state.row == -1 && state.tab != (int)right) select_live_settings_tab(right);
        else if (!state.tab && state.editing) state.preview = clamp(state.preview + step, 0, 100);
        else if (state.tab && state.row == 0 && settings_audio_available) live_volume_action(step, false);
        return true;
    }
    if (!strcmp(name, "up") || !strcmp(name, "down")) {
        if (!state.editing) {
            if (!strcmp(name, "up")) state.row = clamp(state.row - 1, -1, 1);
            else if (state.tab && settings_audio_available) state.row = clamp(state.row + 1, -1, 1);
            else if (!state.tab && live_brightness >= 0) state.row = 0;
        }
        return true;
    }
    if (!strcmp(name, "ok") || !strcmp(name, "enter")) {
        if (state.tab) {
            if (state.row == 1 && settings_audio_available) live_volume_action(0, false);
            return true;
        }
        if (state.row != 0 || live_brightness < 0 || !cf_linux_brightness) return true;
        if (!state.editing) { state.preview = live_brightness; state.editing = true; }
        else {
            int actual = cf_linux_brightness(state.preview);
            if (actual < 0 || actual > 100) {
                printf("CFUI ERROR {\"code\":\"linux_brightness_write_unconfirmed\"}\n");
                actual = cf_linux_brightness(-1);
            }
            live_brightness = actual >= 0 && actual <= 100 ? actual : -1;
            state.preview = live_brightness >= 0 ? live_brightness : 0;
            if (live_brightness < 0) state.row = -1;
            state.editing = false;
        }
        return true;
    }
    if ((!strcmp(name, "back") || !strcmp(name, "escape")) && state.editing) {
        state.editing = false;
        state.preview = live_brightness;
        return true;
    }
    return false;
}
static bool capture_current(void) {
    return capture_has_frame && live_capture_fd() >= 0 && now_ms() - capture_at < 2000;
}
static bool capture_timing_pending(int error) {
    return error == ENOLINK || error == ENOLCK || error == ERANGE || error == EAGAIN ||
        error == EBUSY || error == ENODEV || error == ENXIO || error == EIO || error == ETIMEDOUT;
}
#ifdef CLEANFRAME_DIRECT
static void direct_cleanup_failed(void) {
    fprintf(stderr, "CFUI ERROR {\"code\":\"direct_cleanup_unconfirmed\",\"errno\":%d}\n", errno);
    kms_failed = true;
    state.running = false;
}
static bool stop_direct_capture(void) {
    if (direct_capture.fd >= 0 && cf_drm_display_video_flip(&kms_display, -1) < 0) return false;
    direct_displayed = -1;
    if (cf_direct_capture_close(&direct_capture) < 0) return false;
    if (cf_drm_display_video_release(&kms_display) < 0) return false;
    direct_pool = false;
    return true;
}
static int try_direct_capture(const char *path) {
    struct cf_drm_video_buffer buffers[CF_DRM_VIDEO_BUFFERS];
    direct_pool = true;
    if (cf_drm_display_video_prepare(&kms_display, buffers) == 0 &&
        cf_direct_capture_open(&direct_capture, path, kms_display.width, kms_display.height,
                               capture_refresh_timings, buffers) == 0) {
        capture.layout = (CFCaptureLayout){.width = kms_display.width, .height = kms_display.height,
            .stride = buffers[0].pitch, .format = V4L2_PIX_FMT_XBGR32};
        return 1;
    }
    int error = errno;
    if (!stop_direct_capture()) {
        direct_cleanup_failed();
        return -1;
    }
    if (!capture_refresh_timings || !capture_timing_pending(error))
        direct_disabled_sources |= 1U << state.active;
    printf("CFUI DIRECT_FALLBACK {\"slot\":%d,\"errno\":%d}\n", port(), error);
    fflush(stdout);
    return 0;
}
static int copy_direct_frame(unsigned index) {
    size_t pixels = (size_t)capture.layout.width * capture.layout.height;
    if (!capture_pixels) {
        capture_pixels = malloc(pixels * sizeof(*capture_pixels));
        if (!capture_pixels) return -1;
    }
    unsigned mapped = direct_capture.drm_maps;
    int result = cf_direct_capture_pixels(&direct_capture, &kms_display, index, capture_pixels, pixels);
    if (result == 0 && direct_capture.drm_maps != mapped) {
        printf("CFUI DIRECT_CPU_MAPPING {\"slot\":%d,\"via\":\"drm_owned\"}\n", port());
        fflush(stdout);
    }
    return result;
}
static int next_direct_frame(void) {
    unsigned index;
    int result = cf_direct_capture_next(&direct_capture, &index);
    if (result <= 0) return result;
    if (state.overlay_until > now_ms()) {
        if (copy_direct_frame(index) < 0 || cf_direct_capture_return(&direct_capture, index) < 0)
            return -1;
        return 1;
    }
    int retired = direct_displayed;
    if (cf_drm_display_video_flip(&kms_display, (int)index) < 0) return -1;
    direct_displayed = (int)index;
    if (retired >= 0 && cf_direct_capture_return(&direct_capture, (unsigned)retired) < 0) return -1;
    if (retired < 0) {
        printf("CFUI DIRECT_FRAME {\"slot\":%d,\"displayed\":true}\n", port());
        fflush(stdout);
    }
    return 1;
}
#endif
static void stop_live_capture(void) {
    capture_source_events = false;
    if (capture_attempted == 0 && live_capture_fd() >= 0 && cf_linux_cec_playback_cancel)
        cf_linux_cec_playback_cancel();
    if (cf_linux_audio_route && (audio_requested || live_capture_fd() >= 0)) cf_linux_audio_route(0);
    audio_requested = false; capture_has_frame = false; capture_opened_at = 0;
#ifdef CLEANFRAME_DIRECT
    if (direct_pool) {
        bool was_streaming = direct_capture.fd >= 0;
        if (!stop_direct_capture()) {
            direct_cleanup_failed();
            return;
        }
        if (was_streaming) {
            int previous = capture_attempted == 0 ? 1 : 3;
            printf("CFUI DIRECT_CLOSE {\"slot\":%d,\"restored_ui\":true,\"owned_fd_released\":true}\n", previous);
            printf("CFUI CAPTURE_CLOSE {\"slot\":%d,\"streamoff_result\":0,\"owned_fd_released\":true}\n", previous);
            fflush(stdout);
        }
    }
#endif
    if (capture.fd >= 0) {
        int previous = capture_attempted == 0 ? 1 : 3;
        int result = cf_capture_close(&capture);
        printf("CFUI CAPTURE_CLOSE {\"slot\":%d,\"streamoff_result\":%d,\"owned_fd_released\":true}\n", previous, result); fflush(stdout);
    } else cf_capture_close(&capture);
}
static bool capture_color_format_error(const char *error) {
    return error && !strcmp(error, "capture_hdr_or_colorimetry_not_supported");
}
static bool capture_transient_error(const char *error, int code) {
    if (!error) return false;
    /* A player can switch to SDR while the same input stays selected. */
    if (capture_color_format_error(error)) return code == ENOTSUP;
    if (!strcmp(error, "capture_disconnected") || !strcmp(error, "capture_frame_timeout")) return true;
    if (!strcmp(error, "capture_signal_unavailable") || !strcmp(error, "capture_dv_timings_failed"))
        return capture_timing_pending(code);
    bool stage = !strcmp(error, "capture_open_failed") || !strcmp(error, "capture_querycap_failed") ||
        !strcmp(error, "capture_get_format_failed") || !strcmp(error, "capture_streamon_failed") ||
        !strcmp(error, "capture_dequeue_failed") || !strcmp(error, "capture_requeue_failed");
    return stage && (code == ENODEV || code == ENXIO || code == ENOENT || code == EBUSY ||
                     code == EAGAIN || code == EIO || code == EPIPE || code == ENOLINK || code == ETIMEDOUT);
}
static void fail_live_capture(const char *error, int code, uint64_t now) {
    capture_error = error;
#ifdef CLEANFRAME_DIRECT
    bool retry_in_software = direct_capture.fd >= 0;
    if (retry_in_software) direct_disabled_sources |= 1U << state.active;
#endif
    stop_live_capture(); free(capture_pixels); capture_pixels = NULL;
    capture_retry_at = 0;
    printf("CFUI CAPTURE_ERROR {\"code\":\"%s\",\"slot\":%d,\"errno\":%d}\n", error, port(), code);
#ifdef CLEANFRAME_DIRECT
    if (retry_in_software && state.running && !stop_requested && state.page == VIDEO) {
        capture_attempted = -1;
        printf("CFUI DIRECT_FALLBACK {\"slot\":%d,\"errno\":%d}\n", port(), code);
        fflush(stdout);
        return;
    }
#endif
    if (state.running && !stop_requested && state.page == VIDEO && capture_attempted == state.active &&
        capture_paths[state.active] && capture_transient_error(error, code)) {
        static const unsigned delay[] = {500, 1000, 2000, 4000, 5000};
        unsigned index = capture_retry_step < 4 ? capture_retry_step++ : 4;
        capture_retry_at = now + delay[index];
        printf("CFUI CAPTURE_RETRY {\"slot\":%d,\"delay_ms\":%u}\n", port(), delay[index]);
    }
    fflush(stdout);
}
static uint64_t capture_poll_deadline(void) {
    if (!live_mode() || state.page != VIDEO || !state.running || stop_requested) return 0;
    return live_capture_fd() >= 0 ? (capture_has_frame ? capture_at + 2000 : capture_opened_at + 5000) : capture_retry_at;
}
static bool capture_timeout_at(uint64_t now) {
    uint64_t deadline = capture_poll_deadline();
    if (live_capture_fd() < 0 || !deadline || now < deadline) return false;
    fail_live_capture("capture_frame_timeout", ETIMEDOUT, now); return true;
}

static bool capture_source_event_at(short revents, uint64_t now) {
    int fd = live_capture_fd();
    if (!capture_source_events || fd < 0 || state.page != VIDEO || !(revents & POLLPRI)) return false;
    int changed = cf_capture_source_changed(fd);
    if (changed < 0) {
        capture_source_events = false;
        printf("CFUI CAPTURE_EVENT_ERROR {\"slot\":%d,\"errno\":%d}\n", port(), -changed);
        fflush(stdout);
    }
    if (changed <= 0) return false;

    printf("CFUI CAPTURE_SOURCE_CHANGE {\"slot\":%d,\"at_ms\":%llu}\n", port(), (unsigned long long)now);
    stop_live_capture();
    free(capture_pixels);
    capture_pixels = NULL;
    capture_frames = 0;
    capture_attempted = -1;
    capture_refresh_timings = true;
    capture_error = "capture_source_changed";
    reset_capture_retry();
#ifdef CLEANFRAME_DIRECT
    direct_disabled_sources &= ~(1U << state.active);
#endif
    emit_state("capture_source_change");
    return true;
}

static size_t capture_output_pixels(void) {
    size_t input_pixels = (size_t)capture.layout.width * capture.layout.height;
    return capture.half_output ? input_pixels / 4 : input_pixels;
}

static bool sync_capture_at(uint64_t now) {
    int selected = live_mode() && state.page == VIDEO && state.running && !stop_requested ? state.active : -1;
    if (selected == capture_attempted && !(selected >= 0 && live_capture_fd() < 0 &&
        capture_retry_at && now >= capture_retry_at)) return false;
    if (selected != capture_attempted) reset_capture_retry();
    capture_retry_at = 0;
    stop_live_capture();
    if (!state.running) return false;
    free(capture_pixels); capture_pixels = NULL;
    capture_has_frame = false; capture_frames = 0; capture_error = NULL;
    capture_attempted = selected;
    if (selected < 0) return true;
    if (!capture_paths[selected]) { capture_error = "capture_slot_not_configured"; return true; }
    bool software = true;
#ifdef CLEANFRAME_DIRECT
    if (direct_requested && !(direct_disabled_sources & (1U << selected))) {
        int direct = try_direct_capture(capture_paths[selected]);
        if (direct < 0) return false;
        software = direct == 0;
    }
#endif
    errno = 0;
    if (software && cf_capture_open(&capture, capture_paths[selected], capture_refresh_timings) < 0) {
        int saved = errno;
        const char *error = capture.error ? capture.error : "capture_open_failed";
        fail_live_capture(error, saved, now); return true;
    }
    if (software) {
        capture.half_output = (uint64_t)display.width * 2 == capture.layout.width &&
                              (uint64_t)display.height * 2 == capture.layout.height;
        capture_pixels = calloc(capture_output_pixels(), sizeof(*capture_pixels));
        if (!capture_pixels) { stop_live_capture(); capture_error = "capture_memory_unavailable"; return true; }
    }
    capture_opened_at = now;
    capture_refresh_timings = false;
    capture_source_events = cf_capture_subscribe_source_change(live_capture_fd()) == 0;
    printf("CFUI CAPTURE_OPEN {\"slot\":%d,\"width\":%u,\"height\":%u,\"stride\":%u,\"format\":%u,\"real_device_requested\":true,\"source_change_events\":%s,\"software_half_scale\":%s}\n",
        port(), capture.layout.width, capture.layout.height, capture.layout.stride, capture.layout.format,
        capture_source_events ? "true" : "false", capture.half_output ? "true" : "false");
    fflush(stdout); return true;
}
static bool sync_capture(void) { return sync_capture_at(now_ms()); }

static bool process_capture_poll(const struct pollfd *ready) {
    bool dirty = false;
    /* Input may close the watched stream. New streams only open at the
     * top of the next iteration, so a ready event here belongs to the
     * current source only if the watched stream is still open. */
    short capture_revents = ready && live_capture_fd() == ready->fd ? ready->revents : 0;
    if ((capture_revents & POLLPRI) && capture_source_event_at(capture_revents, now_ms())) dirty = true;
    else if (capture_revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fail_live_capture("capture_disconnected", ENODEV, now_ms());
        dirty = true;
    } else if (capture_revents & POLLIN) {
        errno = 0;
        int frame;
#ifdef CLEANFRAME_DIRECT
        if (direct_capture.fd >= 0) frame = next_direct_frame();
        else
#endif
        frame = cf_capture_next(&capture, capture_pixels, capture_output_pixels());
        int capture_errno = errno;
        if (frame > 0) {
            capture_has_frame = true; capture_at = now_ms(); capture_frames++;
            reset_capture_retry();
            if (capture_frames == 1 && cf_linux_audio_route) { cf_linux_audio_route(port()); audio_requested = true; }
            if (state.page == VIDEO) dirty = true;
            if (capture_frames == 1) { printf("CFUI CAPTURE_FRAME {\"slot\":%d,\"real_pixels\":true,\"width\":%u,\"height\":%u}\n", port(), capture.layout.width, capture.layout.height); fflush(stdout); }
        } else if (frame < 0) {
            const char *error = capture.error ? capture.error : "capture_disconnected";
            fail_live_capture(error, capture_errno, now_ms()); dirty = true;
        }
    }
    if (capture_timeout_at(now_ms())) dirty = true;
    return dirty;
}
static void draw_capture_pixels(void) {
    int left = 0, top = 0;
    int width = display.width, height = display.height;
    unsigned sw = capture.layout.width, sh = capture.layout.height;
    if (capture.half_output) { sw /= 2; sh /= 2; }
    if (!sw || !sh || width < 1 || height < 1) return;
    if ((uint64_t)width * sh > (uint64_t)height * sw) {
        int fit = (int)((uint64_t)height * sw / sh); left += (width - fit) / 2; width = fit;
    } else {
        int fit = (int)((uint64_t)width * sh / sw); top += (height - fit) / 2; height = fit;
    }
    size_t display_row = (size_t)display.width * sizeof(*display.pixels);
    if (width <= 0 || height <= 0) {
        memset(display.pixels, 0, display_row * display.height);
        return;
    }
    if (width == display.width && height == display.height && sw == (unsigned)width && sh == (unsigned)height) {
        memcpy(display.pixels, capture_pixels, display_row * height);
        return;
    }
    memset(display.pixels, 0, display_row * top);
    bool doubled = (uint64_t)sw * 2 == (unsigned)width && (uint64_t)sh * 2 == (unsigned)height;
    unsigned step = sw / (unsigned)width, remainder = sw % (unsigned)width;
    for (int y = 0; y < height; y += doubled ? 2 : 1) {
        uint32_t *row = display.pixels + (size_t)(top + y) * display.width;
        unsigned source_y = doubled ? (unsigned)y / 2 : (unsigned)y * sh / (unsigned)height;
        const uint32_t *source = capture_pixels + (size_t)source_y * sw;
        memset(row, 0, (size_t)left * sizeof(*row));
        if (doubled) {
            uint32_t *restrict expanded = row + left;
            for (unsigned x = 0; x < sw; ++x) {
                uint32_t pixel = source[x];
                expanded[2 * x] = pixel;
                expanded[2 * x + 1] = pixel;
            }
        } else if (sw == (unsigned)width) {
            memcpy(row + left, source, (size_t)width * sizeof(*row));
        } else {
            unsigned index = 0, fraction = 0;
            for (int x = 0; x < width; ++x) {
                row[left + x] = source[index];
                index += step;
                fraction += remainder;
                if (fraction >= (unsigned)width) { fraction -= (unsigned)width; ++index; }
            }
        }
        memset(row + left + width, 0, (size_t)(display.width - left - width) * sizeof(*row));
        if (doubled) memcpy(row + display.width, row, display_row);
    }
    memset(display.pixels + (size_t)(top + height) * display.width, 0,
           display_row * (display.height - top - height));
}
#endif
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static bool load_font(const char *path) {
    FILE *file = fopen(path, "rb"); long size;
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 4 || size > 4 * 1024 * 1024 || fseek(file, 0, SEEK_SET)) { fclose(file); return false; }
    font.data = malloc((size_t)size); font.length = (size_t)size;
    if (!font.data || fread(font.data, 1, font.length, file) != font.length) { fclose(file); return false; }
    fclose(file);
    if (font.data[0] == 0x36 && font.data[1] == 0x04) {
        font.width = 8; font.height = font.data[3]; font.bytes_per_glyph = font.height;
        font.count = font.data[2] & 1 ? 512 : 256; font.glyphs_offset = 4;
    } else if (font.length >= 32 && le32(font.data) == 0x864ab572U) {
        font.glyphs_offset = le32(font.data + 8); font.count = le32(font.data + 16);
        font.bytes_per_glyph = le32(font.data + 20); font.height = le32(font.data + 24); font.width = le32(font.data + 28);
    } else return false;
    return font.width > 0 && font.width <= 32 && font.height > 0 && font.height <= 64 && font.count >= 128 && font.count <= 65536 &&
        font.bytes_per_glyph >= ((font.width + 7) / 8) * font.height && font.glyphs_offset <= font.length &&
        (uint64_t)font.count * font.bytes_per_glyph <= font.length - font.glyphs_offset;
}
static bool open_display(const char *path, const char *drm_path, bool headless) {
    display.fd = -1;
#ifdef CLEANFRAME_DRM
    if (drm_path) {
        if (cf_drm_display_open(&kms_display, drm_path) != 0) return false;
        kms_active = true;
        display.width = (int)kms_display.width;
        display.height = (int)kms_display.height;
        display.stride = (int)kms_display.pitch;
        display.bpp = 32;
        display.red = (struct fb_bitfield){16, 8, 0};
        display.green = (struct fb_bitfield){8, 8, 0};
        display.blue = (struct fb_bitfield){0, 8, 0};
        display.map = kms_display.pixels;
        display.map_size = kms_display.length;
    } else
#else
    (void)drm_path;
#endif
    if (headless) { display.width = LW; display.height = LH; }
    else {
        struct fb_var_screeninfo var; struct fb_fix_screeninfo fix;
        display.fd = open(path, O_RDWR | O_CLOEXEC);
        if (display.fd < 0 || ioctl(display.fd, FBIOGET_VSCREENINFO, &var) || ioctl(display.fd, FBIOGET_FSCREENINFO, &fix)) return false;
        if ((var.bits_per_pixel != 16 && var.bits_per_pixel != 32) || !var.xres || !var.yres || var.xres > 8192 || var.yres > 8192 || fix.type != FB_TYPE_PACKED_PIXELS || fix.visual != FB_VISUAL_TRUECOLOR) return false;
        if (!var.red.length || !var.green.length || !var.blue.length || var.red.length > 8 || var.green.length > 8 || var.blue.length > 8 || var.transp.length > 8 || var.red.msb_right || var.green.msb_right || var.blue.msb_right || var.transp.msb_right || var.red.offset + var.red.length > var.bits_per_pixel || var.green.offset + var.green.length > var.bits_per_pixel || var.blue.offset + var.blue.length > var.bits_per_pixel || var.transp.offset + var.transp.length > var.bits_per_pixel) return false;
        if (fix.line_length > INT_MAX || !fix.smem_len || fix.smem_len > 512U * 1024U * 1024U ||
            ((uint64_t)var.xres + var.xoffset) * (var.bits_per_pixel / 8) > fix.line_length ||
            ((uint64_t)var.yres + var.yoffset) * fix.line_length > fix.smem_len) return false;
        display.width = (int)var.xres; display.height = (int)var.yres; display.stride = (int)fix.line_length; display.bpp = (int)var.bits_per_pixel;
        display.xoffset = var.xoffset; display.yoffset = var.yoffset;
        display.red = var.red; display.green = var.green; display.blue = var.blue; display.alpha = var.transp;
        display.map_size = fix.smem_len;
        display.map = mmap(NULL, display.map_size, PROT_READ | PROT_WRITE, MAP_SHARED, display.fd, 0);
        if (display.map == MAP_FAILED) { display.map = NULL; return false; }
    }
    display.pixels = calloc((size_t)display.width * display.height, sizeof(uint32_t));
    if (!display.pixels) return false;
    display.scale_den = LW; display.scale_num = display.width;
    if ((int64_t)display.width * LH > (int64_t)display.height * LW) { display.scale_den = LH; display.scale_num = display.height; }
    display.xorigin = (display.width - LW * display.scale_num / display.scale_den) / 2;
    display.yorigin = (display.height - LH * display.scale_num / display.scale_den) / 2;
    return true;
}
static bool close_display(void) {
    bool restored = true;
#ifdef CLEANFRAME_DRM
    if (kms_display.state) {
        restored = cf_drm_display_close(&kms_display) == 0;
        if (kms_display.modeset_attempted) {
            restored = restored && kms_display.restore_verified;
            printf("CFUI DISPLAY_RESTORED {\"backend\":\"drm\",\"ok\":%s}\n",
                   restored ? "true" : "false");
        }
        kms_active = false;
        display.map = NULL;
    }
#endif
    if (display.map) munmap(display.map, display.map_size);
    if (display.fd >= 0) close(display.fd);
    free(display.pixels);
    return restored;
}
static void rect(int x, int y, int w, int h, uint32_t color) {
    int x0 = display.xorigin + x * display.scale_num / display.scale_den;
    int y0 = display.yorigin + y * display.scale_num / display.scale_den;
    int x1 = display.xorigin + (x + w) * display.scale_num / display.scale_den;
    int y1 = display.yorigin + (y + h) * display.scale_num / display.scale_den;
    x0 = clamp(x0, 0, display.width); x1 = clamp(x1, 0, display.width);
    y0 = clamp(y0, 0, display.height); y1 = clamp(y1, 0, display.height);
    for (int j = y0; j < y1; j++) for (int i = x0; i < x1; i++) display.pixels[(size_t)j * display.width + i] = color;
}
static void outline(int x, int y, int w, int h, uint32_t color) {
    rect(x, y, w, 3, color); rect(x, y + h - 3, w, 3, color); rect(x, y, 3, h, color); rect(x + w - 3, y, 3, h, color);
}
static void ellipse(int cx, int cy, int rx, int ry, uint32_t color) {
    for (int y = -ry; y <= ry; y++) for (int x = -rx; x <= rx; x++)
        if ((int64_t)x * x * ry * ry + (int64_t)y * y * rx * rx <= (int64_t)rx * rx * ry * ry) rect(cx + x, cy + y, 1, 1, color);
}
static void text(int x, int y, int scale, uint32_t color, const char *value) {
    if (!font.data) return;
    for (size_t i = 0; value[i]; i++) {
        unsigned ch = (unsigned char)value[i]; if (ch >= font.count) ch = '?';
        const uint8_t *glyph = font.data + font.glyphs_offset + ch * font.bytes_per_glyph;
        for (uint32_t row = 0; row < font.height; row++) for (uint32_t col = 0; col < font.width; col++)
            if (glyph[row * ((font.width + 7) / 8) + col / 8] & (0x80U >> (col % 8))) rect(x + (int)(i * font.width + col) * scale, y + (int)row * scale, scale, scale, color);
    }
}
static void apple_icon(int x, int y) {
    ellipse(x - 15, y, 25, 30, WHITE); ellipse(x + 15, y, 25, 30, WHITE);
    ellipse(x + 33, y - 10, 14, 14, CARD); ellipse(x + 9, y - 39, 13, 6, GREEN);
}
static void console_icon(int x, int y) {
    rect(x - 48, y - 30, 42, 66, 0xeb606a); rect(x + 6, y - 30, 42, 66, 0x6ab7e8);
    ellipse(x - 27, y - 9, 8, 8, BG); ellipse(x + 27, y + 13, 8, 8, BG);
    rect(x - 30, y + 13, 6, 16, BG); rect(x - 35, y + 18, 16, 6, BG);
    ellipse(x + 20, y - 12, 3, 3, BG); ellipse(x + 32, y - 12, 3, 3, BG);
}
static void header(const char *title) {
    text(42, 29, 3, WHITE, title); text(704, 40, 1, BLUE, "CleanFrame OS");
    rect(42, 94, 876, 1, 0x334256);
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) return;
#endif
    text(42, 107, 1, DIM, "EMULATOR-DEMO  /  HDMI, TON UND EINSTELLUNGEN SIMULIERT");
}
static void draw_home(void) {
    header("Quellen");
    for (int i = 0; i < 2; i++) {
        int x = 42 + i * 450;
        rect(x, 155, 426, 264, CARD); if (state.focus == i) outline(x, 155, 426, 264, BLUE);
#ifdef CF_ENABLE_V4L2_CAPTURE
        if (live_mode()) {
            text(x + 24, 176, 1, DIM, i ? "HDMI 3" : "HDMI 1");
            if (i) console_icon(x + 213, 254); else apple_icon(x + 213, 255);
            text(x + 28, 322, 2, WHITE, source_name[i]);
            text(x + 28, 377, 1, DIM, capture_paths[i] ? "Auswaehlen" : "Nicht eingerichtet");
            continue;
        }
#endif
        text(x + 24, 176, 1, DIM, i ? "HDMI 3" : "HDMI 1");
        if (i) console_icon(x + 213, 254); else apple_icon(x + 213, 255);
        text(x + 28, 322, 2, WHITE, source_name[i]);
        text(x + 28, 377, 1, state.signal[i] ? GREEN : DIM, state.signal[i] ? "Signal an (Simulation)" : "Kein Signal (Simulation)");
    }
    rect(682, 440, 236, 43, state.focus == 2 ? 0x31445b : CARD);
    if (state.focus == 2) outline(682, 440, 236, 43, BLUE);
    text(702, 452, 1, WHITE, "Bild / Ton einstellen");
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) { text(42, 500, 1, DIM, "Pfeile: Auswahl   Enter: Start   H: Home   +/-: Ton   M: Stumm"); return; }
#endif
    text(42, 500, 1, DIM, "Pfeile: Auswahl   Enter: Start   H: Home   +/-: Ton   M: Stumm   P: Signal");
}
static void draw_video(void) {
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) {
        if (capture_current()) draw_capture_pixels();
        else {
            memset(display.pixels, 0, (size_t)display.width * display.height * sizeof(*display.pixels));
            const char *label = capture_error ? "Kein Bild" : "Warte auf Bild";
            if (capture_color_format_error(capture_error)) label = "Bildformat inkompatibel";
            text(120, 214, 2, WHITE, label);
            text(120, 280, 1, DIM, "Home / H / Esc: Quellen");
        }
        return;
    }
#endif
    header(source_name[state.active]);
    rect(42, 152, 876, 294, state.signal[state.active] ? 0x172b3b : CARD);
    if (state.signal[state.active]) {
        for (int i = 0; i < 8; i++) rect(50 + i * 108, 310 - i % 3 * 28, 100, 125 + i % 3 * 28, 0x20384a + (uint32_t)i * 0x020303);
        text(80, 188, 2, WHITE, "HDMI-Bildplatzhalter"); text(80, 243, 1, DIM, "Keine echte Quelle angeschlossen / emuliertes AV");
    } else {
        text(214, 208, 3, WHITE, "Kein HDMI-Signal");
        text(180, 282, 1, DIM, "P: Quelle einschalten (Simulation)   H: Quellen");
    }
    text(42, 486, 1, DIM, "Home / H / Esc: Quellen   +/-: Lautstaerke   M: Stumm   P: Signal an/aus");
}
static void setting_text(int row, char *out, size_t size) {
    int value = state.editing && state.row == row ? state.preview : state.tab ? state.audio[row] : state.picture[row];
    if (row == 0) snprintf(out, size, "%s", state.tab ? audio_modes[value] : picture_modes[value]);
    else if (state.tab && row == 2) snprintf(out, size, "%s", value ? "Ein" : "Aus");
    else snprintf(out, size, state.tab && row == 1 ? "%d ms" : "%d", value);
}
static void draw_settings_tabs(void) {
    for (int tab = 0; tab < 2; tab++) {
        int x = 42 + tab * 220;
        rect(x, 145, 202, 44, state.tab == tab ? 0x31445b : CARD);
        if (state.tab == tab && state.row == -1) outline(x, 145, 202, 44, BLUE);
        text(x + 25, 152, 2, WHITE, tab ? "Ton" : "Bild");
    }
}

#ifdef CF_ENABLE_V4L2_CAPTURE
static void live_setting_row(int row, const char *label, const char *value, bool available) {
    int y = 215 + row * 72;
    rect(42, y, 876, 56, CARD);
    if (state.row == row) outline(42, y, 876, 56, state.editing ? GREEN : BLUE);
    text(64, y + 18, 1, WHITE, label);
    text(720, y + 18, 1, available ? WHITE : DIM, value);
}

static void draw_live_settings(void) {
    char value[24];
    if (state.tab == 0) {
        if (live_brightness < 0) {
            text(64, 233, 1, DIM, "Helligkeit nicht verfuegbar");
        } else {
            snprintf(value, sizeof(value), "%d %%", state.editing ? state.preview : live_brightness);
            live_setting_row(0, "Helligkeit", value, true);
            text(42, 446, 1, DIM, state.editing ? "Links/Rechts fuer Vorschau   OK zum Speichern   Zurueck zum Verwerfen"
                                                : "OK zum Bearbeiten");
        }
    } else {
        if (receiver_percent >= 0) {
            snprintf(value, sizeof(value), "%d %%", receiver_percent);
            live_setting_row(0, "Lautstaerke", value, true);
            live_setting_row(1, "Stumm", receiver_muted ? "Ein" : "Aus", true);
        } else {
            live_setting_row(0, "Lautstaerke", settings_receiver_until ? "Abfrage laeuft" : "Nicht verfuegbar", false);
            if (settings_audio_available) live_setting_row(1, "Stumm", "Nicht verfuegbar", false);
        }
        if (settings_audio_available && state.row >= 0)
            text(42, 446, 1, DIM, state.row == 0 ? "Links/Rechts regelt die Lautstaerke" : "OK schaltet Stumm um");
        if (live_hdmi_audio_link >= 0) {
            const char *link = live_hdmi_audio_link == 2 ? "eARC" : live_hdmi_audio_link == 1 ? "ARC" : "Nicht verbunden";
            text(64, 380, 1, WHITE, "HDMI-Tonausgabe");
            text(720, 380, 1, WHITE, link);
        }
    }
    text(42, 486, 1, DIM, "Home / H / Esc zur Quellenwahl");
}
#endif

static void draw_settings(void) {
    header("Einstellungen");
    draw_settings_tabs();
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) { draw_live_settings(); return; }
#endif
    for (int row = 0; row < (state.tab ? 3 : 5); row++) {
        int y = 207 + row * 48; char value[48]; setting_text(row, value, sizeof(value));
        rect(42, y, 876, 42, row == state.row ? 0x2d3d51 : CARD);
        if (row == state.row) outline(42, y, 876, 42, state.editing ? GREEN : BLUE);
        text(61, y + 12, 1, WHITE, state.tab ? audio_labels[row] : picture_labels[row]);
        text(688, y + 12, 1, state.editing && row == state.row ? GREEN : WHITE, value);
    }
    text(42, 465, 1, DIM, state.editing ? "Links/Rechts: Vorschau   Enter: Uebernehmen   Esc: Verwerfen" : "Oben: Kategorie   Links/Rechts: Bild/Ton   Enter: Wert bearbeiten");
    text(42, 500, 1, BLUE, "Nur Demo-Werte. Es werden keine TV-Einstellungen veraendert.");
}
static void draw_volume(void) {
    if (!state.overlay_until) return;
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) {
        char level[32];
        read_receiver_state();
        rect(220, 389, 520, 82, BG); outline(220, 389, 520, 82, BLUE);
        if (receiver_percent >= 0) {
            snprintf(level, sizeof(level), receiver_muted ? "STUMM / %d" : "%d", receiver_percent);
            text(244, 408, 1, WHITE, "Receiver-Lautstaerke (CEC-Rueckmeldung)");
            text(244, 436, 2, receiver_muted ? DIM : GREEN, level);
        } else {
            text(244, 408, 1, WHITE, volume_result == 0 ? "Audiobefehl angenommen" : "Audiosteuerung nicht verfuegbar");
            text(244, 440, 1, DIM, "Echter Lautstaerkepegel unbekannt");
        }
        return;
    }
#endif
    char value[20]; snprintf(value, sizeof(value), "%d", state.volume);
    rect(290, 379, 380, 92, BG); outline(290, 379, 380, 92, BLUE);
    text(310, 391, 1, WHITE, state.muted ? "STUMM" : "Lautstaerke (Simulation)");
    text(596, 402, 2, WHITE, state.muted ? "--" : value);
    rect(310, 435, 260, 12, 0x354256);
    if (!state.muted) rect(310, 435, 260 * state.volume / 100, 12, GREEN);
}
static uint32_t component(uint32_t value, struct fb_bitfield field) {
    if (!field.length) return 0;
    return ((value * ((1U << field.length) - 1U) + 127U) / 255U) << field.offset;
}
static void present(const uint32_t *pixels) {
    if (display.map) {
        bool rgb888 = display.bpp == 32 && display.red.offset == 16 && display.green.offset == 8 &&
                      display.blue.offset == 0 && display.red.length == 8 &&
                      display.green.length == 8 && display.blue.length == 8;
        uint32_t alpha = component(255, display.alpha);
        for (int y = 0; y < display.height; y++) {
            const uint32_t *source = pixels + (size_t)y * display.width;
            uint8_t *row = display.map + ((size_t)y + display.yoffset) * display.stride +
                           (size_t)display.xoffset * (display.bpp / 8);
            if (rgb888 && !display.alpha.length) {
                /* The canvas stores 0x00RRGGBB for both video pixels and UI colors. */
                memcpy(row, source, (size_t)display.width * sizeof(*source));
                continue;
            }
            for (int x = 0; x < display.width; x++) {
                uint32_t rgb = source[x];
                uint32_t packed = rgb888 ? rgb | alpha :
                    component((rgb >> 16) & 255, display.red) | component((rgb >> 8) & 255, display.green) |
                    component(rgb & 255, display.blue) | alpha;
                if (display.bpp == 16) { uint16_t pixel = (uint16_t)packed; memcpy(row + (size_t)x * 2, &pixel, 2); }
                else memcpy(row + (size_t)x * 4, &packed, 4);
            }
        }
    }
#ifdef CLEANFRAME_DRM
    if (kms_active && !kms_failed && cf_drm_display_present(&kms_display) != 0) {
        fprintf(stderr, "CFUI ERROR {\"code\":\"drm_present_failed\",\"errno\":%d}\n", errno);
        kms_failed = true;
        stop_requested = 1;
    }
#endif
    if (dump_path) {
        FILE *file = fopen(dump_path, "wb");
        if (file) {
            fprintf(file, "P6\n%d %d\n255\n", display.width, display.height);
            for (size_t i = 0; i < (size_t)display.width * display.height; i++) {
                unsigned char rgb[3] = {(unsigned char)(pixels[i] >> 16), (unsigned char)(pixels[i] >> 8), (unsigned char)pixels[i]};
                if (fwrite(rgb, 1, 3, file) != 3) break;
            }
            fclose(file);
        }
    }
}
static void render(void) {
    bool render_ui = true;
#ifdef CLEANFRAME_DIRECT
    if (kms_failed) return;
    bool show_direct_overlay = direct_displayed >= 0 && state.overlay_until > now_ms();
    if (direct_displayed >= 0) {
        render_ui = show_direct_overlay;
        if (show_direct_overlay && copy_direct_frame((unsigned)direct_displayed) < 0) {
            fail_live_capture("direct_overlay_copy_failed", errno, now_ms());
            return;
        }
    }
#endif
    if (render_ui) {
        const uint32_t *surface = display.pixels;
        bool clear_background = true;
#ifdef CF_ENABLE_V4L2_CAPTURE
        clear_background = state.page != VIDEO || !live_mode();
        /* A matched, unobscured frame can go straight from conversion to the
         * framebuffer. Overlays always draw on our separate writable canvas. */
        unsigned capture_scale = capture.half_output ? 2 : 1;
        if (!clear_background && !state.overlay_until && capture_current() &&
            capture.layout.width == (uint64_t)display.width * capture_scale &&
            capture.layout.height == (uint64_t)display.height * capture_scale)
            surface = capture_pixels;
#endif
        if (surface == display.pixels) {
            if (clear_background)
                for (size_t i = 0; i < (size_t)display.width * display.height; i++) display.pixels[i] = BG;
            if (state.page == HOME) draw_home(); else if (state.page == SETTINGS) draw_settings(); else draw_video();
            draw_volume();
        }
        present(surface);
    }
#ifdef CLEANFRAME_DIRECT
    if (show_direct_overlay && !kms_failed) {
        if (cf_drm_display_video_flip(&kms_display, -1) < 0) {
            fail_live_capture("direct_overlay_flip_failed", errno, now_ms());
            return;
        }
        unsigned retired = (unsigned)direct_displayed;
        direct_displayed = -1;
        if (cf_direct_capture_return(&direct_capture, retired) < 0) {
            fail_live_capture("direct_overlay_retire_failed", errno, now_ms());
            return;
        }
        printf("CFUI DIRECT_OVERLAY {\"slot\":%d,\"displayed\":true}\n", port());
        fflush(stdout);
    }
#endif
#ifdef CLEANFRAME_DRM
    if (kms_failed) return;
#endif
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) {
        static uint64_t logged_at, logged_sequence;
        if (logged_sequence != state.sequence || now_ms() - logged_at >= 1000) {
            printf("CFUI FRAME {\"sequence\":%llu,\"page\":%d,\"simulated_av\":false,\"video_backend\":\"v4l2\",\"capture_frame_current\":%s}\n", (unsigned long long)state.sequence, state.page, capture_current() ? "true" : "false");
            fflush(stdout); logged_sequence = state.sequence; logged_at = now_ms();
        }
        return;
    }
#endif
    printf("CFUI FRAME {\"sequence\":%llu,\"page\":%d,\"simulated_av\":true}\n", (unsigned long long)state.sequence, state.page); fflush(stdout);
}
static const char *key_command(unsigned code) {
    switch (code) {
        case KEY_HOME: case KEY_HOMEPAGE: case KEY_H: return "home";
        case KEY_ENTER: case KEY_KPENTER: case KEY_OK: return "ok";
        case KEY_LEFT: return "left"; case KEY_RIGHT: return "right";
        case KEY_UP: return "up"; case KEY_DOWN: return "down";
        case KEY_ESC: case KEY_BACKSPACE: case KEY_BACK: return "back";
        case KEY_VOLUMEUP: case KEY_EQUAL: case KEY_KPPLUS: return "volume_up";
        case KEY_VOLUMEDOWN: case KEY_MINUS: case KEY_KPMINUS: return "volume_down";
        case KEY_MUTE: case KEY_M: return "mute";
        case KEY_PLAYPAUSE: return "play_pause";
        case KEY_POWER: case KEY_P: return "power";
        default: return NULL;
    }
}

static unsigned input_key_code(const Input *input, unsigned code) {
    /* Confirmed Q60B translated Bluetooth endpoint, not ordinary keyboard F-keys. */
    if (!input->q60b_remote) return code;
    switch (code) {
        case KEY_F5: return KEY_HOME;
        case KEY_F8: return KEY_MUTE;
        case KEY_F9: return KEY_VOLUMEDOWN;
        case KEY_F10: return KEY_VOLUMEUP;
        default: return code;
    }
}

static bool direction_key(unsigned code) {
    return code == KEY_LEFT || code == KEY_RIGHT || code == KEY_UP || code == KEY_DOWN;
}
static bool repeatable(unsigned code) {
    return direction_key(code) || code == KEY_VOLUMEUP || code == KEY_VOLUMEDOWN ||
        code == KEY_EQUAL || code == KEY_MINUS || code == KEY_KPPLUS || code == KEY_KPMINUS;
}
static bool handle_key(Input *input, unsigned code, int value, uint64_t now) {
    /* Own repeat works even when a virtual keyboard omits EV_REP. Kernel
     * value2 is ignored so two repeat sources can never double a step. */
    if (value == 0) {
        if (input->repeat_code == code) { input->repeat_code = 0; input->repeat_at = 0; }
        return false;
    }
    if (value != 1) return false;
    if (input->q60b_remote && code == 626) return command("source1"); /* Measured Disney key. */
    unsigned mapped = input_key_code(input, code);
    if (repeatable(mapped)) {
        input->repeat_code = code;
        input->repeat_at = now + 350;
        input->repeat_page = state.page;
        input->repeat_source = state.active;
    }
    const char *action = key_command(mapped);
    return action ? command(action) : false;
}

static bool handle_input_event(Input *input, const struct input_event *event, uint64_t now) {
    if (event->type == EV_SYN && event->code == SYN_DROPPED) {
        input->repeat_code = 0;
        input->repeat_at = 0;
        input->sync_lost = true;
    } else if (event->type == EV_SYN && event->code == SYN_REPORT) {
        input->sync_lost = false;
    }
    return !input->sync_lost && event->type == EV_KEY && handle_key(input, event->code, event->value, now);
}
static bool handle_repeat(Input *input, uint64_t now) {
    if (!input->repeat_code) return false;
    if (direction_key(input->repeat_code) &&
        (input->repeat_page != state.page || (state.page == VIDEO && input->repeat_source != state.active))) {
        input->repeat_code = 0;
        input->repeat_at = 0;
        return false;
    }
    if (now < input->repeat_at) return false;
    /* Missed intervals coalesce to one action; never replay a burst. */
    input->repeat_at = now + 80;
    const char *action = key_command(input_key_code(input, input->repeat_code));
    return action ? command(action) : false;
}
static bool feed_line(Lines *line, unsigned char byte) {
    if (byte == '\n' || byte == '\r') {
        bool result = false;
        if (line->overflow) { printf("CFUI ERROR {\"code\":\"serial_line_too_long\"}\n"); fflush(stdout); }
        else if (line->used) {
            line->bytes[line->used] = 0;
            /* Ignore leading/trailing whitespace without passing it to a shell. */
            char *start = line->bytes; while (*start == ' ' || *start == '\t') start++;
            size_t length = strlen(start); while (length && (start[length - 1] == ' ' || start[length - 1] == '\t')) start[--length] = 0;
            result = command(start);
        }
        line->used = 0; line->overflow = false; return result;
    }
    if (byte < 32 || byte > 126) return false;
    if (line->used + 1 >= sizeof(line->bytes)) line->overflow = true;
    else if (!line->overflow) line->bytes[line->used++] = (char)byte;
    return false;
}
static void on_signal(int ignored) { (void)ignored; stop_requested = 1; }
static int self_test(void) {
    int checks = 0;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "CFUI SELFTEST FAIL line=%d\n", __LINE__); return 1; } checks++; } while (0)
    init_state(); CHECK(state.page == HOME && state.volume == 35 && state.signal[0] && !state.signal[1]);
    command("right"); command("ok"); CHECK(state.page == VIDEO && port() == 3 && !state.signal[1]);
    command("power"); CHECK(state.signal[1]); command("home"); CHECK(state.page == HOME && state.focus == 1);
    command("settings"); command("down"); command("ok"); command("right"); CHECK(state.editing && state.preview == 1 && state.picture[0] == 0);
    command("back"); CHECK(!state.editing && state.picture[0] == 0);
    command("ok"); command("right"); command("ok"); CHECK(state.picture[0] == 1 && !state.editing);
    command("up"); command("right"); command("down"); command("down"); command("ok"); command("right"); command("ok"); CHECK(state.tab == 1 && state.audio[1] == 10);
    command("volume_up"); CHECK(state.volume == 36); command("mute"); CHECK(state.muted); command("volume_down"); CHECK(state.volume == 35 && !state.muted);
    state.volume = 100; command("volume_up"); CHECK(state.volume == 100); state.volume = 0; command("volume_down"); CHECK(state.volume == 0);
    Lines line = {{0}, 0, false}; const char *serial = "sou"; for (; *serial; serial++) feed_line(&line, (unsigned char)*serial);
    CHECK(line.used == 3); serial = "rce1\r\n"; for (; *serial; serial++) feed_line(&line, (unsigned char)*serial); CHECK(port() == 1 && state.page == VIDEO);
    for (int i = 0; i < MAX_LINE + 5; i++) feed_line(&line, 'x');
    feed_line(&line, '\n'); CHECK(line.used == 0 && !line.overflow);
    CHECK(!command("; reboot")); CHECK(key_command(KEY_ESC) && !strcmp(key_command(KEY_ESC), "back"));
    CHECK(component(255, (struct fb_bitfield){11, 5, 0}) == 0xf800);
    CHECK(component(255, (struct fb_bitfield){5, 6, 0}) == 0x07e0);
    CHECK(component(255, (struct fb_bitfield){16, 8, 0}) == 0x00ff0000);
    Input held; memset(&held, 0, sizeof(held)); state.volume = 35; state.muted = false;
    CHECK(handle_key(&held, KEY_EQUAL, 1, 1000) && state.volume == 36);
    CHECK(!handle_repeat(&held, 1349) && state.volume == 36);
    CHECK(!handle_key(&held, KEY_EQUAL, 2, 1350) && state.volume == 36);
    CHECK(handle_repeat(&held, 1350) && state.volume == 37);
    CHECK(handle_repeat(&held, 9000) && state.volume == 38);
    CHECK(!handle_key(&held, KEY_EQUAL, 0, 9001) && !held.repeat_code);
    CHECK(!handle_repeat(&held, 9999) && state.volume == 38);
    CHECK(handle_key(&held, KEY_M, 1, 10000) && state.muted);
    CHECK(!handle_key(&held, KEY_M, 2, 10600) && state.muted);
    Input samsung = { .q60b_remote = true };
    CHECK(command("source3") && state.page == VIDEO);
    CHECK(!handle_key(&held, KEY_F5, 1, 11000) && state.page == VIDEO);
    CHECK(handle_key(&samsung, KEY_F5, 1, 11000) && state.page == HOME);
    CHECK(!handle_key(&held, 626, 1, 11100) && state.page == HOME);
    CHECK(handle_key(&samsung, 626, 1, 11100) && state.page == VIDEO && port() == 1);
    CHECK(handle_key(&held, KEY_HOMEPAGE, 1, 11200) && state.page == HOME);
    CHECK(handle_key(&held, KEY_OK, 1, 11300) && state.page == VIDEO);
    state.volume = 35; state.muted = false;
    CHECK(!handle_key(&held, KEY_F10, 1, 11400) && state.volume == 35);
    CHECK(handle_key(&samsung, KEY_F10, 1, 11400) && state.volume == 36);
    CHECK(!handle_key(&samsung, KEY_F10, 2, 11750) && state.volume == 36);
    CHECK(handle_repeat(&samsung, 11750) && state.volume == 37);
    const struct input_event dropped = { .type = EV_SYN, .code = SYN_DROPPED };
    const struct input_event report = { .type = EV_SYN, .code = SYN_REPORT };
    const struct input_event turn_down = { .type = EV_KEY, .code = KEY_F9, .value = 1 };
    CHECK(!handle_input_event(&samsung, &dropped, 11800) && !samsung.repeat_code);
    CHECK(!handle_input_event(&samsung, &turn_down, 11810) && state.volume == 37);
    CHECK(!handle_repeat(&samsung, 12250) && state.volume == 37);
    CHECK(!handle_input_event(&samsung, &report, 12260) && !samsung.sync_lost);
    CHECK(handle_input_event(&samsung, &turn_down, 12300) && state.volume == 36);
    CHECK(!handle_key(&samsung, KEY_F9, 0, 12330) && !samsung.repeat_code);
    CHECK(handle_key(&samsung, KEY_F8, 1, 12400) && state.muted && !samsung.repeat_code);
    CHECK(!handle_key(&samsung, KEY_F8, 2, 12750) && state.muted);
    printf("CFUI SELFTEST {\"ok\":true,\"assertions\":%d,\"device_access\":false,\"simulated_av\":true}\n", checks); return 0;
#undef CHECK
}
int main(int argc, char **argv) {
    const char *fb = getenv("CLEANFRAME_FB"), *font_path = getenv("CLEANFRAME_FONT"), *input_path = NULL, *script = NULL;
    const char *drm_path = NULL;
    bool headless = false; int serial_fd = STDIN_FILENO;
    if (!fb) fb = "/dev/fb0";
    if (!font_path) font_path = "/usr/share/consolefonts/Lat15-TerminusBold16.psf";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--self-test")) {
#ifdef CF_ENABLE_V4L2_CAPTURE
            live_requested = false; capture_paths[0] = capture_paths[1] = NULL;
#endif
            return self_test();
        }
        else if (!strcmp(argv[i], "--headless")) headless = true;
#ifdef CLEANFRAME_DRM
        else if (!strcmp(argv[i], "--drm") && i + 1 < argc && !drm_path) drm_path = argv[++i];
#endif
#ifdef CLEANFRAME_DIRECT
        else if (!strcmp(argv[i], "--direct")) direct_requested = true;
#endif
#ifdef CF_ENABLE_V4L2_CAPTURE
        else if (!strcmp(argv[i], "--live")) live_requested = true;
        else if ((!strcmp(argv[i], "--capture") || !strcmp(argv[i], "--capture1") || !strcmp(argv[i], "--capture3")) && i + 1 < argc) {
            int slot = !strcmp(argv[i], "--capture3") ? 1 : 0;
            if (capture_paths[slot]) { fprintf(stderr, "CFUI ERROR {\"code\":\"duplicate_capture_mapping\"}\n"); return 2; }
            capture_paths[slot] = argv[++i];
        }
#endif
        else if ((!strcmp(argv[i], "--fb") || !strcmp(argv[i], "--font") || !strcmp(argv[i], "--input") || !strcmp(argv[i], "--script") || !strcmp(argv[i], "--dump-ppm")) && i + 1 < argc) {
            const char *option = argv[i++];
            if (!strcmp(option, "--fb")) fb = argv[i]; else if (!strcmp(option, "--font")) font_path = argv[i];
            else if (!strcmp(option, "--input")) input_path = argv[i]; else if (!strcmp(option, "--script")) script = argv[i]; else dump_path = argv[i];
        } else { fprintf(stderr, "Usage: cleanframe-ui [--fb PATH]"
#ifdef CLEANFRAME_DRM
                         " [--drm CARD]"
#endif
#ifdef CLEANFRAME_DIRECT
                         " [--direct]"
#endif
                         " [--font PSF] [--input EVENT] [--script PATH] [--headless] [--dump-ppm PATH] [--self-test]\n"); return 2; }
    }
    if (drm_path && headless) {
        fprintf(stderr, "CFUI ERROR {\"code\":\"drm_conflicts_with_headless\"}\n");
        return 2;
    }
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (headless && live_mode()) { fprintf(stderr, "CFUI ERROR {\"code\":\"headless_capture_forbidden_use_converter_tests\"}\n"); return 2; }
#endif
#ifdef CLEANFRAME_DIRECT
    if (direct_requested && (!drm_path || (!capture_paths[0] && !capture_paths[1]) || dump_path)) {
        fprintf(stderr, "CFUI ERROR {\"code\":\"direct_requires_drm_and_capture_without_ppm_dump\"}\n");
        return 2;
    }
#endif
    if (!load_font(font_path)) { fprintf(stderr, "CFUI ERROR {\"code\":\"font_missing_or_invalid\"}\n"); free(font.data); return 2; }
    if (script) {
        serial_fd = open(script, O_RDONLY | O_CLOEXEC);
        if (serial_fd < 0) { fprintf(stderr, "CFUI ERROR {\"code\":\"script_unavailable\"}\n"); free(font.data); return 2; }
    }
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    if (!open_display(fb, drm_path, headless)) {
        if (drm_path) fprintf(stderr, "CFUI ERROR {\"code\":\"drm_unavailable_or_unsupported\",\"errno\":%d}\n", errno);
        else fprintf(stderr, "CFUI ERROR {\"code\":\"framebuffer_unavailable_or_unsupported\"}\n");
        if (script) close(serial_fd);
        close_display();
        free(font.data);
        return 2;
    }
    Input inputs[MAX_INPUTS]; int input_count = 0;
    struct cf_input_devices devices = { .fd = -1 };
    /* Headless verification must never inspect host input devices. */
    if (!headless) {
        cf_input_devices_open(&devices, input_path);
        input_count = cf_input_devices_reconcile(inputs, 0, input_path);
    }
    init_state();
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) printf("CFUI READY {\"width\":%d,\"height\":%d,\"bpp\":%d,\"inputs\":%d,\"headless\":false,\"simulated_av\":false,\"video_backend\":\"v4l2\",\"display_backend\":\"%s\",\"capture1_configured\":%s,\"capture3_configured\":%s}\n", display.width, display.height, display.bpp, input_count, drm_path ? "drm" : "fbdev", capture_paths[0] ? "true" : "false", capture_paths[1] ? "true" : "false");
    else
#endif
    printf("CFUI READY {\"width\":%d,\"height\":%d,\"bpp\":%d,\"inputs\":%d,\"headless\":%s,\"simulated_av\":true,\"display_backend\":\"%s\"}\n", display.width, display.height, display.bpp, input_count, headless ? "true" : "false", headless ? "headless" : drm_path ? "drm" : "fbdev");
    emit_state("ready"); render();
    Lines line = {{0}, 0, false};
    while (state.running && !stop_requested) {
        struct pollfd watched[MAX_INPUTS + 4]; int count = 0, serial_index = -1, devices_index = -1;
#ifdef CF_ENABLE_V4L2_CAPTURE
        int capture_index = -1, cec_source_index = -1;
        uint64_t cec_source_deadline = 0;
        if (live_mode() && sync_capture()) render();
        if (!state.running || stop_requested) break;
#endif
        if (serial_fd >= 0) { serial_index = count; watched[count++] = (struct pollfd){serial_fd, POLLIN, 0}; }
        int input_offset = count;
        for (int i = 0; i < input_count; i++) watched[count++] = (struct pollfd){inputs[i].fd, POLLIN, 0};
        if (devices.fd >= 0) {
            devices_index = count;
            watched[count++] = (struct pollfd){devices.fd, POLLIN, 0};
        }
#ifdef CF_ENABLE_V4L2_CAPTURE
        if (live_mode() && live_capture_fd() >= 0) {
            capture_index = count;
            watched[count++] = (struct pollfd){live_capture_fd(), POLLIN | (capture_source_events ? POLLPRI : 0), 0};
        }
        if (live_mode() && cf_linux_cec_source_fd && cf_linux_cec_source_complete) {
            int fd = cf_linux_cec_source_fd(&cec_source_deadline);
            if (fd >= 0) {
                cec_source_index = count;
                watched[count++] = (struct pollfd){fd, POLLIN, 0};
            }
        }
#endif
        uint64_t now = now_ms(), deadline = state.overlay_until;
        for (int i = 0; i < input_count; i++) if (inputs[i].repeat_code && (!deadline || inputs[i].repeat_at < deadline)) deadline = inputs[i].repeat_at;
#ifdef CF_ENABLE_V4L2_CAPTURE
        uint64_t video_deadline = capture_poll_deadline();
        if (video_deadline && (!deadline || video_deadline < deadline)) deadline = video_deadline;
        uint64_t audio_deadline = audio_requested && cf_linux_audio_deadline ? cf_linux_audio_deadline() : 0;
        if (audio_deadline && (!deadline || audio_deadline < deadline)) deadline = audio_deadline;
        if (cec_source_deadline && (!deadline || cec_source_deadline < deadline)) deadline = cec_source_deadline;
        if (live_mode() && (state.overlay_until || settings_receiver_until) &&
            (!deadline || receiver_poll_due < deadline)) deadline = receiver_poll_due;
#endif
        int timeout = deadline ? (deadline <= now ? 0 : (int)(deadline - now)) : -1;
        int result = poll(watched, (nfds_t)count, timeout); bool dirty = false;
        if (result < 0) { if (errno == EINTR) continue; break; }
#ifdef CF_ENABLE_V4L2_CAPTURE
        if (cec_source_index >= 0)
            report_cec_source(cf_linux_cec_source_complete(watched[cec_source_index].revents));
#endif
        if (serial_index >= 0 && watched[serial_index].revents & (POLLIN | POLLHUP | POLLERR)) {
            unsigned char bytes[256]; ssize_t got = read(serial_fd, bytes, sizeof(bytes));
            if (got > 0) for (ssize_t i = 0; i < got && state.running; i++) { if (feed_line(&line, bytes[i])) { render(); dirty = false; } }
            else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
                if (line.used || line.overflow) dirty |= feed_line(&line, '\n');
                if (serial_fd != STDIN_FILENO) close(serial_fd);
                serial_fd = -1;
                if (headless && script) state.running = false;
            }
        }
        bool input_dropped = false;
        for (int i = 0; i < input_count; i++) {
            Input *input = &inputs[i];
            short revents = watched[input_offset + i].revents;
            if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
                cf_input_device_close(input);
                input_dropped = true;
            } else if (revents & POLLIN) {
                ssize_t got = read(input->fd, input->bytes + input->used, sizeof(struct input_event) - input->used);
                if (got > 0) {
                    input->used += (size_t)got;
                    if (input->used == sizeof(struct input_event)) {
                        struct input_event event;
                        memcpy(&event, input->bytes, sizeof(event));
                        input->used = 0;
                        dirty |= handle_input_event(input, &event, now_ms());
                    }
                } else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
                    cf_input_device_close(input);
                    input_dropped = true;
                }
            }
        }
        bool input_changed = devices_index >= 0 && cf_input_devices_changed(&devices, watched[devices_index].revents);
        if (input_dropped || input_changed) {
            int previous = input_count;
            input_count = cf_input_devices_reconcile(inputs, input_count, input_path);
            if (input_count != previous || input_dropped) {
                printf("CFUI INPUTS {\"active\":%d}\n", input_count);
                fflush(stdout);
            }
        }
        uint64_t after_input = now_ms();
        for (int i = 0; i < input_count; i++) dirty |= handle_repeat(&inputs[i], after_input);
#ifdef CF_ENABLE_V4L2_CAPTURE
        if (!state.running || stop_requested) break;
        dirty |= process_capture_poll(capture_index < 0 ? NULL : &watched[capture_index]);
        if (state.running && audio_requested && cf_linux_audio_tick && audio_deadline && audio_deadline <= after_input)
            cf_linux_audio_tick();
        if (live_mode() && (state.overlay_until || settings_receiver_until)) {
            uint64_t receiver_now = now_ms();
            if (receiver_now >= receiver_poll_due) dirty |= poll_receiver_state(receiver_now);
        }
#endif
        if (state.overlay_until && now_ms() >= state.overlay_until) { state.overlay_until = 0; dirty = true; }
        if (dirty) render();
    }
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) {
        if (cf_linux_cec_source_request) cf_linux_cec_source_request(0);
        stop_live_capture();
        free(capture_pixels);
    }
#endif
    bool normal = close_display();
#ifdef CLEANFRAME_DRM
    normal = normal && !kms_failed;
#endif
#ifdef CF_ENABLE_V4L2_CAPTURE
    if (live_mode()) printf("CFUI EXIT {\"normal\":%s,\"simulated_av\":false,\"video_backend\":\"v4l2\"}\n", normal ? "true" : "false");
    else
#endif
    printf("CFUI EXIT {\"normal\":%s,\"simulated_av\":true}\n", normal ? "true" : "false");
    fflush(stdout);
    for (int i = 0; i < input_count; i++) cf_input_device_close(&inputs[i]);
    cf_input_devices_close(&devices);
    if (serial_fd >= 0 && serial_fd != STDIN_FILENO) close(serial_fd);
    free(font.data);
    return normal ? 0 : 2;
}
