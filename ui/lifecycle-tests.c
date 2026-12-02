/* Mock only: exercise the real UI command/event lifecycle, no device access. */
#define CLEANFRAME_V4L2 1
#define main cleanframe_ui_entry
#include "cleanframe-ui.c"
#undef main
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

static unsigned close_count, route_off_count, open_count, frame_reads, checks;
static unsigned cec_requests[2], cec_cancellations;
static unsigned playback_keys, playback_discards;
static int mock_playback_result = -ENODEV;
static const char *last_playback_key;
static bool playback_pending;
static unsigned status_requests, volume_keys, brightness_writes, hdmi_link_reads;
static int mock_status_request = -ENODEV, mock_status_read = -ENODATA, mock_brightness = -ENODEV;
static int mock_volume_action = -ENODEV, mock_brightness_commit = -ENODEV, mock_hdmi_link = -ENODEV;
static int last_volume_key, last_brightness_write;
static bool require_before_page_change;
static int retry_mock_open_error;
static const char *retry_mock_open_stage;
static unsigned source_subscriptions, source_event_reads;
static int mock_source_subscribe = -ENOTTY, mock_source_event;
static int last_capture_slot;
static bool last_refresh_timings;
#define CHECK(expression) do { assert(expression); checks++; } while (0)

int cf_linux_cec_source_request(int port) {
    if (port == 0) cec_cancellations++;
    else {
        CHECK(port == 1 || port == 3);
        cec_requests[port == 3]++;
    }
    return -ENODEV;
}

int cf_linux_cec_playback_key(const char *action) {
    playback_keys++;
    last_playback_key = action;
    if (!mock_playback_result) playback_pending = true;
    return mock_playback_result;
}

void cf_linux_cec_playback_cancel(void) {
    if (playback_pending) playback_discards++;
    playback_pending = false;
}

int cf_linux_volume_request_status(void) {
    status_requests++;
    return mock_status_request;
}

int cf_linux_volume_read(int *percent, int *muted) {
    if (!mock_status_read) { *percent = 62; *muted = 1; }
    return mock_status_read;
}

int cf_linux_volume_action(int action) {
    last_volume_key = action;
    volume_keys++;
    return mock_volume_action;
}

int cf_linux_brightness(int value) {
    if (value >= 0) {
        brightness_writes++;
        last_brightness_write = value;
        if (mock_brightness_commit >= 0 && mock_brightness_commit <= 100)
            mock_brightness = mock_brightness_commit;
        return mock_brightness_commit;
    }
    return mock_brightness;
}

int cf_linux_hdmi_audio_link(void) {
    hdmi_link_reads++;
    return mock_hdmi_link;
}

void cf_linux_audio_route(int slot) {
    CHECK(slot == 0);
    if (require_before_page_change) CHECK(state.page == VIDEO);
    route_off_count++;
}
void cf_capture_init(CFCapture *value) { memset(value, 0, sizeof(*value)); value->fd = -1; }
int cf_capture_close(CFCapture *value) {
    if (value->fd >= 0) {
        if (require_before_page_change) CHECK(state.page == VIDEO);
        CHECK(route_off_count == close_count + 1);
        close_count++;
    }
    cf_capture_init(value); return 0;
}
int cf_capture_open(CFCapture *value, const char *path, bool refresh_timings) {
    CHECK(!strcmp(path, "/dev/video0") || !strcmp(path, "/dev/video1"));
    open_count++;
    last_capture_slot = !strcmp(path, "/dev/video0") ? 1 : 3;
    last_refresh_timings = refresh_timings;
    if (retry_mock_open_error) {
        cf_capture_init(value); value->error = retry_mock_open_stage;
        errno = retry_mock_open_error; return -1;
    }
    cf_capture_init(value); value->fd = 777; value->streaming = 1;
    value->layout.width = 2; value->layout.height = 2; return 0;
}
int cf_capture_next(CFCapture *value, uint32_t *pixels, size_t count) {
    (void)value; (void)pixels; (void)count;
    frame_reads++;
    return 0;
}
int cf_capture_subscribe_source_change(int fd) {
    CHECK(fd == capture.fd && fd >= 0);
    source_subscriptions++;
    return mock_source_subscribe;
}
int cf_capture_source_changed(int fd) {
    CHECK(fd == capture.fd && fd >= 0);
    source_event_reads++;
    return mock_source_event;
}
static void seed_video(int source) {
    init_state(); state.page = VIDEO; state.active = source;
    live_requested = true; capture_paths[0] = "/dev/video0"; capture_paths[1] = "/dev/video1";
    cf_capture_init(&capture); capture.fd = 777; capture.streaming = 1;
    capture_attempted = source; capture_has_frame = true; capture_at = now_ms();
    capture_pixels = calloc(4, sizeof(*capture_pixels)); CHECK(capture_pixels);
    audio_requested = true; require_before_page_change = true;
}

static void lifecycle_retry_tests(void) {
    seed_video(0); require_before_page_change = false;
    reset_capture_retry();
    fail_live_capture("capture_disconnected", ENODEV, 1000);
    CHECK(capture.fd == -1 && !audio_requested && !capture_has_frame && !capture_pixels);
    CHECK(capture_attempted == 0 && capture_retry_at == 1500 && capture_retry_step == 1);
    CHECK(capture_poll_deadline() == 1500);
    unsigned opens = open_count;
    CHECK(!sync_capture_at(1499) && open_count == opens);
    retry_mock_open_error = ENODEV; retry_mock_open_stage = "capture_open_failed";
    CHECK(sync_capture_at(1500) && open_count == opens + 1);
    CHECK(capture_retry_at == 2500 && capture_retry_step == 2);
    CHECK(!sync_capture_at(2499) && open_count == opens + 1);
    CHECK(sync_capture_at(2500) && capture_retry_at == 4500);
    CHECK(sync_capture_at(4500) && capture_retry_at == 8500);
    CHECK(sync_capture_at(8500) && capture_retry_at == 13500 && capture_retry_step == 4);
    CHECK(sync_capture_at(13500) && capture_retry_at == 18500 && capture_retry_step == 4);
    /* A source can wake after the capped wait; no command/relaunch required. */
    retry_mock_open_error = 0;
    CHECK(sync_capture_at(18500) && capture.fd == 777 && capture_retry_at == 0);
    CHECK(!capture_has_frame && capture_poll_deadline() == 23500);
    CHECK(!capture_timeout_at(23499));
    CHECK(capture_timeout_at(23500) && capture.fd == -1 && capture_retry_at == 28500);
    CHECK(!capture_timeout_at(23501));
    CHECK(command("home") && capture_poll_deadline() == 0 && capture_retry_at == 0);
    opens = open_count; CHECK(!sync_capture_at(999999) && open_count == opens);
    CHECK(command("source1") && sync_capture_at(30000) && capture.fd == 777);
    fail_live_capture("capture_dequeue_failed", EIO, 30001);
    CHECK(capture_retry_at == 30501);
    /* Explicit same-source selection bypasses an outstanding backoff. */
    CHECK(command("source1") && sync_capture_at(30002) && capture.fd == 777);
    CHECK(capture_retry_step == 0 && capture_retry_at == 0);
    capture_has_frame = true; capture_at = 31000;
    CHECK(capture_poll_deadline() == 33000 && !capture_timeout_at(32999));
    CHECK(capture_timeout_at(33000) && capture.fd == -1 && capture_retry_at == 33500);
    CHECK(command("source1") && sync_capture_at(33001) && capture.fd == 777);
    fail_live_capture("capture_frame_truncated", EIO, 33002);
    CHECK(capture_retry_at == 0 && capture_poll_deadline() == 0);
    CHECK(!sync_capture_at(999999));
    CHECK(!capture_transient_error("capture_format_not_supported", EIO));
    CHECK(capture_transient_error("capture_hdr_or_colorimetry_not_supported", ENOTSUP));
    CHECK(!capture_transient_error("capture_hdr_or_colorimetry_not_supported", EIO));
    CHECK(!capture_transient_error("capture_layout_invalid", ENODEV));
    CHECK(!capture_transient_error("explicit_video_node_required", ENOENT));
    CHECK(!capture_transient_error("capture_open_failed", EACCES));
    CHECK(!capture_transient_error("capture_open_failed", EINVAL));
    CHECK(!capture_transient_error("capture_open_failed", ENOMEM));
    CHECK(capture_transient_error("capture_streamon_failed", ENOLINK));
    CHECK(command("source3"));
    retry_mock_open_error = EACCES; retry_mock_open_stage = "capture_open_failed";
    CHECK(sync_capture_at(40000) && capture_attempted == 1 && capture_retry_at == 0);
    CHECK(command("source3")); retry_mock_open_error = ENODEV;
    CHECK(sync_capture_at(41000) && capture_retry_at == 41500);
    CHECK(command("settings") && capture_poll_deadline() == 0 && capture_retry_at == 0);
    CHECK(cec_requests[0] == 3 && cec_requests[1] == 2 && cec_cancellations == 2);
    opens = open_count; sync_capture_at(999999); CHECK(open_count == opens);
    CHECK(command("source1") && sync_capture_at(42000));
    CHECK(capture_retry_at == 42500);
    state.running = false; CHECK(capture_poll_deadline() == 0);
    sync_capture_at(999999); CHECK(open_count == opens + 1 && capture_retry_at == 0);
    retry_mock_open_error = 0; retry_mock_open_stage = NULL;
    stop_live_capture(); free(capture_pixels); capture_pixels = NULL;
    reset_capture_retry(); capture_attempted = -1; capture_error = NULL;
    close_count = route_off_count = open_count = 0;
    init_state();
}

static void check_pixel_delivery(void) {
    uint32_t source[64], canvas[64];
    for (unsigned i = 0; i < 64; ++i) source[i] = 0x123400 + i;
    capture_pixels = source; display.pixels = canvas;
    /* Compare optimized scaling to the original floor-based nearest sample.
     * The sentinels detect stale borders after changes of input aspect ratio. */
    for (int sw = 1; sw <= 8; ++sw) for (int sh = 1; sh <= 8; ++sh) {
        capture.layout.width = sw; capture.layout.height = sh;
        for (int dw = 1; dw <= 8; ++dw) for (int dh = 1; dh <= 8; ++dh) {
            display.width = dw; display.height = dh;
            memset(canvas, 0xee, sizeof(canvas));
            draw_capture_pixels();
            int width = dw, height = dh;
            if (dw * sh > dh * sw) width = dh * sw / sh;
            else height = dw * sh / sw;
            int left = (dw - width) / 2, top = (dh - height) / 2;
            for (int y = 0; y < dh; ++y) for (int x = 0; x < dw; ++x) {
                uint32_t expected = 0;
                if (x >= left && x < left + width && y >= top && y < top + height)
                    expected = source[((y - top) * sh / height) * sw + (x - left) * sw / width];
                CHECK(expected == canvas[y * dw + x]);
            }
        }
    }
    uint8_t mapping[96], reference[96];
    display.width = 3; display.height = 2; display.xoffset = 1; display.yoffset = 1;
    display.pixels = source; display.map = mapping; display.stride = 27;
    for (int format = 0; format < 4; ++format) {
        display.bpp = format == 3 ? 16 : 32;
        display.red = (struct fb_bitfield){format == 3 ? 11u : format == 2 ? 0u : 16u, format == 3 ? 5u : 8u, 0};
        display.green = (struct fb_bitfield){format == 3 ? 5u : 8u, format == 3 ? 6u : 8u, 0};
        display.blue = (struct fb_bitfield){format == 2 ? 16u : 0u, format == 3 ? 5u : 8u, 0};
        display.alpha = (struct fb_bitfield){24, format == 1 ? 8u : 0u, 0};
        memset(mapping, 0xaa, sizeof(mapping)); memcpy(reference, mapping, sizeof(mapping));
        for (int y = 0; y < 2; ++y) for (int x = 0; x < 3; ++x) {
            uint32_t rgb = source[y * 3 + x];
            uint32_t packed = component(rgb >> 16, display.red) | component((rgb >> 8) & 255, display.green)
                            | component(rgb & 255, display.blue) | component(255, display.alpha);
            memcpy(reference + (y + 1) * 27 + (x + 1) * (display.bpp / 8), &packed, display.bpp / 8);
        }
        present(source); CHECK(!memcmp(reference, mapping, sizeof(mapping)));
    }
    display.bpp = 32; display.red = (struct fb_bitfield){16,8,0};
    display.green = (struct fb_bitfield){8,8,0}; display.blue = (struct fb_bitfield){0,8,0};
    display.alpha = (struct fb_bitfield){0,0,0}; display.pixels = canvas;
    capture.layout.width = 3; capture.layout.height = 2;
    capture.fd = 777; capture_at = now_ms(); capture_has_frame = true;
    state.page = VIDEO; state.overlay_until = 0;
    memset(canvas, 0xee, sizeof(canvas)); render();
    CHECK(canvas[0] == 0xeeeeeeee);
    CHECK(!memcmp(mapping + 27 + 4, source, 12) && !memcmp(mapping + 54 + 4, source + 3, 12));
    state.overlay_until = now_ms() + 1000; render();
    CHECK(canvas[0] == source[0] && source[0] == 0x123400);
    capture.fd = -1; capture_has_frame = false; state.overlay_until = 0;
    display.map = NULL; display.pixels = NULL; capture_pixels = NULL;
}

static void check_doubled_frame(void) {
    enum { SW = 1920, SH = 1080, FIT_WIDTH = 2 * SW, DW = FIT_WIDTH + 1, DH = 2 * SH };
    size_t source_count = (size_t)SW * SH, canvas_count = (size_t)DW * DH;
    uint32_t *source = malloc(source_count * sizeof(*source));
    uint32_t *canvas = malloc(canvas_count * sizeof(*canvas));
    CHECK(source && canvas);
    for (size_t i = 0; i < source_count; ++i) source[i] = 0x123400u + (uint32_t)i;
    memset(canvas, 0xee, canvas_count * sizeof(*canvas));
    capture_pixels = source; display.pixels = canvas;
    capture.layout.width = SW; capture.layout.height = SH;
    display.width = DW; display.height = DH;
    draw_capture_pixels();
    for (int y = 0; y < DH; ++y) {
        const uint32_t *input = source + (size_t)(y * SH / DH) * SW;
        const uint32_t *output = canvas + (size_t)y * DW;
        for (int x = 0; x < FIT_WIDTH; ++x)
            CHECK(output[x] == input[x * SW / FIT_WIDTH]);
        CHECK(output[FIT_WIDTH] == 0);
    }
    display.pixels = NULL; capture_pixels = NULL;
    free(canvas); free(source);
}

enum { SETTINGS_GLYPH_SIZE = 8 };

static void check_settings_audio_pixels(int x, int y, const char *label, uint32_t color) {
    enum { WIDTH = 176 };
    uint32_t background = display.pixels[y * LW + x];
    uint32_t reference[WIDTH * SETTINGS_GLYPH_SIZE];
    for (size_t i = 0; i < sizeof(reference) / sizeof(*reference); ++i) reference[i] = background;
    Display saved = display;
    display.pixels = reference;
    display.width = WIDTH;
    display.height = SETTINGS_GLYPH_SIZE;
    text(0, 0, 1, color, label);
    display = saved;

    bool painted = false;
    for (unsigned pixel = 0; pixel < WIDTH; ++pixel)
        painted |= reference[WIDTH + pixel] != background;
    CHECK(painted);
    for (unsigned row = 0; row < SETTINGS_GLYPH_SIZE; ++row)
        CHECK(!memcmp(reference + row * WIDTH, display.pixels + (y + row) * LW + x,
                      WIDTH * sizeof(*reference)));
}

static void settings_key(Input *remote, unsigned key) {
    uint64_t now = now_ms();
    CHECK(handle_key(remote, key, 1, now));
    handle_key(remote, key, 0, now);
}

static void check_settings_brightness(void) {
    Input remote = {0};
    init_state();
    status_requests = volume_keys = brightness_writes = hdmi_link_reads = 0;
    mock_brightness = 42;
    mock_brightness_commit = 41;
    state.focus = 2;
    settings_key(&remote, KEY_ENTER);
    CHECK(state.page == SETTINGS && state.tab == 0 && state.row == -1 && !state.editing);
    CHECK(!status_requests && !hdmi_link_reads);
    settings_key(&remote, KEY_ENTER);
    CHECK(state.row == -1 && !state.editing && !brightness_writes);
    settings_key(&remote, KEY_DOWN);
    CHECK(state.row == 0);
    settings_key(&remote, KEY_ENTER);
    CHECK(state.editing && state.preview == 42);
    settings_key(&remote, KEY_RIGHT);
    CHECK(state.preview == 43 && !brightness_writes && mock_brightness == 42);
    settings_key(&remote, KEY_BACK);
    CHECK(state.page == SETTINGS && state.row == 0 && !state.editing && !brightness_writes);

    settings_key(&remote, KEY_ENTER);
    CHECK(state.editing && state.preview == 42);
    settings_key(&remote, KEY_RIGHT);
    settings_key(&remote, KEY_ENTER);
    CHECK(!state.editing && brightness_writes == 1 && last_brightness_write == 43);
    CHECK(live_brightness == 41 && mock_brightness == 41);
    settings_key(&remote, KEY_UP);
    CHECK(state.row == -1);

    settings_key(&remote, KEY_DOWN);
    settings_key(&remote, KEY_ENTER);
    settings_key(&remote, KEY_RIGHT);
    CHECK(state.editing && state.preview == 42);
    settings_key(&remote, KEY_HOME);
    CHECK(state.page == HOME && !state.editing && brightness_writes == 1 && mock_brightness == 41);

    mock_brightness = -ENODEV;
    CHECK(command("settings") && state.tab == 0 && state.row == -1);
    settings_key(&remote, KEY_DOWN);
    settings_key(&remote, KEY_ENTER);
    CHECK(state.row == -1 && !state.editing && brightness_writes == 1 && !volume_keys);
    settings_key(&remote, KEY_HOME);
    mock_brightness_commit = -ENODEV;
}

static void check_settings_status(void) {
    /* A distinct bitmap for each printable ASCII symbol, without a font file. */
    uint8_t glyphs[128 * SETTINGS_GLYPH_SIZE] = {0};
    for (unsigned c = 33; c < 127; ++c) glyphs[c * SETTINGS_GLYPH_SIZE + 1] = (uint8_t)(c << 1);
    font = (Font){.data = glyphs, .length = sizeof(glyphs), .count = 128,
        .width = SETTINGS_GLYPH_SIZE, .height = SETTINGS_GLYPH_SIZE, .bytes_per_glyph = SETTINGS_GLYPH_SIZE};
    CHECK(open_display(NULL, NULL, true));
    const size_t tabs_bytes = 44 * LW * sizeof(*display.pixels);
    uint8_t *tabs = malloc(tabs_bytes);
    CHECK(tabs);

    Input remote = {0};
    init_state();
    status_requests = volume_keys = brightness_writes = hdmi_link_reads = 0;
    mock_status_request = 0;
    mock_status_read = -EAGAIN;
    mock_volume_action = 0;
    mock_brightness = 42;
    mock_hdmi_link = 2;
    CHECK(command("settings") && state.tab == 0 && state.row == -1 && !status_requests && !hdmi_link_reads);
    render();
    CHECK(display.pixels[145 * LW + 42] == BLUE);
    settings_key(&remote, KEY_RIGHT);
    CHECK(state.tab == 1 && state.row == -1 && status_requests == 1 && hdmi_link_reads == 1);
    CHECK(live_hdmi_audio_link == 2 && settings_receiver_until > receiver_poll_due);
    CHECK(receiver_percent == -1 && receiver_muted == -1);
    settings_key(&remote, KEY_DOWN);
    settings_key(&remote, KEY_ENTER);
    CHECK(state.row == -1 && !volume_keys);
    CHECK(!poll_receiver_state(receiver_poll_due) && settings_receiver_until);
    render();
    check_settings_audio_pixels(720, 233, "Abfrage laeuft", DIM);
    check_settings_audio_pixels(720, 380, "eARC", WHITE);
    CHECK(display.pixels[145 * LW + 262] == BLUE);
    memcpy(tabs, display.pixels + 145 * LW, tabs_bytes);
    mock_status_read = 0;
    CHECK(poll_receiver_state(receiver_poll_due) && !settings_receiver_until);
    CHECK(receiver_percent == 62 && receiver_muted == 1 && !state.overlay_until);
    render();
    check_settings_audio_pixels(720, 233, "62 %", WHITE);
    check_settings_audio_pixels(720, 305, "Ein", WHITE);
    CHECK(!memcmp(tabs, display.pixels + 145 * LW, tabs_bytes));

    settings_key(&remote, KEY_ENTER);
    CHECK(state.row == -1 && !volume_keys);
    settings_key(&remote, KEY_DOWN);
    CHECK(state.row == 0);
    mock_status_read = -ENODATA;
    CHECK(read_receiver_state() == -ENODATA && receiver_percent == -1 && settings_audio_available);
    settings_key(&remote, KEY_RIGHT);
    CHECK(volume_keys == 1 && last_volume_key == 1 && state.tab == 1 && !state.overlay_until);
    mock_status_read = 0;
    poll_receiver_state(receiver_poll_due);
    settings_key(&remote, KEY_LEFT);
    CHECK(volume_keys == 2 && last_volume_key == -1 && state.tab == 1);
    poll_receiver_state(receiver_poll_due);
    settings_key(&remote, KEY_DOWN);
    CHECK(state.row == 1);
    uint64_t pressed = now_ms();
    CHECK(handle_key(&remote, KEY_ENTER, 1, pressed));
    CHECK(!handle_key(&remote, KEY_ENTER, 2, pressed + 500));
    CHECK(!handle_repeat(&remote, pressed + 1000));
    handle_key(&remote, KEY_ENTER, 0, pressed + 1000);
    CHECK(volume_keys == 3 && last_volume_key == 0 && state.tab == 1);
    poll_receiver_state(receiver_poll_due);
    settings_key(&remote, KEY_DOWN);
    settings_key(&remote, KEY_RIGHT);
    CHECK(state.row == 1 && volume_keys == 3);
    settings_key(&remote, KEY_HOME);
    CHECK(state.page == HOME && !settings_receiver_until && !brightness_writes);

    mock_status_read = -EAGAIN;
    mock_hdmi_link = 1;
    CHECK(command("settings") && state.tab == 0 && state.row == -1);
    settings_key(&remote, KEY_RIGHT);
    CHECK(status_requests == 2 && hdmi_link_reads == 2 && live_hdmi_audio_link == 1);
    CHECK(poll_receiver_state(settings_receiver_until) && !settings_receiver_until && receiver_percent == -1);
    render();
    check_settings_audio_pixels(720, 233, "Nicht verfuegbar", DIM);
    check_settings_audio_pixels(720, 380, "ARC", WHITE);
    CHECK(!memcmp(tabs, display.pixels + 145 * LW, tabs_bytes));
    settings_key(&remote, KEY_LEFT);
    CHECK(state.tab == 0 && state.row == -1);

    mock_status_request = -ENODEV;
    mock_status_read = -ENODATA;
    mock_hdmi_link = 0;
    settings_key(&remote, KEY_RIGHT);
    CHECK(status_requests == 3 && hdmi_link_reads == 3 && live_hdmi_audio_link == 0);
    CHECK(!settings_receiver_until && state.row == -1 && receiver_percent == -1);
    settings_key(&remote, KEY_DOWN);
    settings_key(&remote, KEY_ENTER);
    CHECK(state.row == -1 && volume_keys == 3 && !brightness_writes);
    render();
    check_settings_audio_pixels(720, 380, "Nicht verbunden", WHITE);
    settings_key(&remote, KEY_LEFT);
    mock_hdmi_link = -ENODEV;
    settings_key(&remote, KEY_RIGHT);
    CHECK(status_requests == 4 && hdmi_link_reads == 4 && live_hdmi_audio_link < 0);
    CHECK(volume_keys == 3 && !brightness_writes);
    free(tabs);
    CHECK(close_display());
    display.pixels = NULL;
    font = (Font){0};
}

static void check_playback_navigation(void) {
    const struct {
        unsigned code;
        const char *action;
    } keys[] = {
        {KEY_LEFT, "left"}, {KEY_RIGHT, "right"}, {KEY_UP, "up"}, {KEY_DOWN, "down"},
        {KEY_ENTER, "ok"}, {KEY_BACK, "back"}, {KEY_PLAYPAUSE, "play_pause"}
    };
    Input remote = { .q60b_remote = true };
    mock_playback_result = 0;
    seed_video(0);
    uint64_t now = now_ms();
    unsigned sent = playback_keys;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        handle_key(&remote, keys[i].code, 1, now);
        sent++;
        CHECK(playback_keys == sent && !strcmp(last_playback_key, keys[i].action));
        CHECK(state.page == VIDEO && state.active == 0 && capture_current());
        handle_key(&remote, keys[i].code, 0, now);
        CHECK(playback_keys == sent);
    }

    unsigned volume = volume_keys, source = cec_requests[0];
    CHECK(handle_key(&remote, KEY_F10, 1, now));
    CHECK(volume_keys == volume + 1 && last_volume_key == 1 && playback_keys == sent);
    handle_key(&remote, KEY_F10, 0, now);
    CHECK(handle_key(&remote, 626, 1, now));
    CHECK(cec_requests[0] == source + 1 && playback_keys == sent && state.active == 0);

    handle_key(&remote, KEY_RIGHT, 1, now);
    sent++;
    CHECK(playback_keys == sent && !strcmp(last_playback_key, "right"));
    CHECK(!handle_key(&remote, KEY_RIGHT, 2, now + 100) && playback_keys == sent);
    handle_repeat(&remote, now + 350);
    sent++;
    CHECK(playback_keys == sent && !strcmp(last_playback_key, "right"));
    unsigned dropped = playback_discards;
    int focus = state.focus;
    CHECK(handle_key(&remote, KEY_F5, 1, now + 351));
    CHECK(state.page == HOME && !playback_pending && playback_discards == dropped + 1);
    CHECK(!handle_repeat(&remote, now + 1000) && playback_keys == sent && state.focus == focus);
    handle_key(&remote, KEY_RIGHT, 0, now + 1001);
    CHECK(handle_key(&remote, KEY_RIGHT, 1, now + 1002));
    CHECK(state.focus == focus + 1 && playback_keys == sent);
    handle_key(&remote, KEY_RIGHT, 0, now + 1003);
    CHECK(command("settings"));
    CHECK(handle_key(&remote, KEY_RIGHT, 1, now + 1004));
    CHECK(state.page == SETTINGS && state.tab == 1 && playback_keys == sent);
    handle_key(&remote, KEY_RIGHT, 0, now + 1005);

    seed_video(0);
    now = now_ms();
    mock_playback_result = -EAGAIN;
    handle_key(&remote, KEY_BACK, 1, now);
    sent++;
    CHECK(playback_keys == sent && !strcmp(last_playback_key, "back") && state.page == VIDEO);
    handle_key(&remote, KEY_BACK, 0, now);
    mock_playback_result = -ENODEV;
    CHECK(handle_key(&remote, KEY_BACK, 1, now));
    sent++;
    CHECK(playback_keys == sent && state.page == HOME);

    mock_playback_result = 0;
    seed_video(0);
    now = now_ms();
    handle_key(&remote, KEY_ENTER, 1, now);
    sent++;
    CHECK(playback_keys == sent && playback_pending);
    dropped = playback_discards;
    CHECK(command("source3"));
    CHECK(!playback_pending && playback_discards == dropped + 1);
    CHECK(sync_capture());
    capture_at = now_ms();
    capture_has_frame = true;
    CHECK(capture_current() && state.active == 1);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (keys[i].code == KEY_BACK) continue;
        handle_key(&remote, keys[i].code, 1, now_ms());
        handle_key(&remote, keys[i].code, 0, now_ms());
        CHECK(playback_keys == sent && state.page == VIDEO && state.active == 1);
    }
    CHECK(handle_key(&remote, KEY_BACK, 1, now_ms()));
    CHECK(state.page == HOME && playback_keys == sent);

    seed_video(0);
    now = now_ms();
    capture_has_frame = false;
    handle_key(&remote, KEY_ENTER, 1, now);
    CHECK(playback_keys == sent && state.page == VIDEO && live_capture_fd() >= 0);
    capture_has_frame = true;
    handle_key(&remote, KEY_ENTER, 1, now);
    sent++;
    CHECK(playback_keys == sent && playback_pending);
    dropped = playback_discards;
    require_before_page_change = false;
    CHECK(capture_timeout_at(capture_at + 2000));
    CHECK(!playback_pending && playback_discards == dropped + 1 && !capture_current());
    CHECK(state.page == VIDEO && state.active == 0);
    handle_key(&remote, KEY_RIGHT, 1, now);
    handle_key(&remote, KEY_RIGHT, 0, now);
    CHECK(playback_keys == sent);
    CHECK(handle_key(&remote, KEY_BACK, 1, now));
    CHECK(state.page == HOME && playback_keys == sent);
}

static void check_capture_source_change(void) {
    uint64_t now = now_ms();
    unsigned subscriptions = source_subscriptions;
    mock_source_subscribe = 0;
    CHECK(command("source1") && sync_capture_at(now));
    CHECK(source_subscriptions == subscriptions + 1 && last_capture_slot == 1 && !last_refresh_timings);
    CHECK(capture_pixels && !audio_requested && !capture_has_frame);
    capture_pixels[0] = 0xffffff;
    capture_at = now_ms();
    capture_has_frame = audio_requested = true;
    uint32_t *original = capture_pixels;
    unsigned events = source_event_reads;
    CHECK(!capture_source_event_at(POLLIN, now) && source_event_reads == events);
    mock_source_event = 0;
    CHECK(!capture_source_event_at(POLLPRI, now) && source_event_reads == events + 1);
    CHECK(capture_pixels == original && capture_current() && audio_requested);

    mock_source_event = 1;
    unsigned closes = close_count, routes_off = route_off_count, opens = open_count;
    CHECK(capture_source_event_at(POLLPRI | POLLIN, now));
    CHECK(state.page == VIDEO && state.active == 0 && capture_attempted == -1);
    CHECK(capture.fd == -1 && !capture_pixels && !capture_current() && !audio_requested);
    CHECK(close_count == closes + 1 && route_off_count == routes_off + 1 && open_count == opens);
    CHECK(!capture_retry_at && source_event_reads == events + 2);
    CHECK(!capture_source_event_at(POLLPRI, now) && source_event_reads == events + 2);

    retry_mock_open_error = ENOLINK;
    retry_mock_open_stage = "capture_signal_unavailable";
    CHECK(sync_capture_at(now));
    CHECK(open_count == opens + 1 && last_capture_slot == 1 && last_refresh_timings);
    CHECK(capture_retry_at == now + 500 && !capture_pixels && !audio_requested);
    CHECK(!sync_capture_at(now + 499) && open_count == opens + 1);
    retry_mock_open_error = EBUSY;
    retry_mock_open_stage = "capture_dv_timings_failed";
    CHECK(sync_capture_at(now + 500));
    CHECK(open_count == opens + 2 && last_capture_slot == 1 && last_refresh_timings);
    CHECK(capture_retry_at == now + 1500 && !capture_pixels && !audio_requested);
    CHECK(!sync_capture_at(now + 1499) && open_count == opens + 2);
    retry_mock_open_error = 0;
    retry_mock_open_stage = NULL;
    CHECK(sync_capture_at(now + 1500) && source_subscriptions == subscriptions + 2);
    CHECK(open_count == opens + 3 && capture.fd >= 0 && last_capture_slot == 1 && last_refresh_timings);
    CHECK(capture_pixels && capture_pixels[0] == 0 && !capture_current() && !audio_requested);

    fail_live_capture("capture_disconnected", ENODEV, now + 1501);
    uint64_t next = capture_retry_at;
    CHECK(next > now + 1501 && sync_capture_at(next));
    CHECK(capture.fd >= 0 && last_capture_slot == 1 && !last_refresh_timings);

    CHECK(capture_source_event_at(POLLPRI, next + 1));
    CHECK(command("source3") && sync_capture_at(next + 1));
    CHECK(capture.fd >= 0 && last_capture_slot == 3 && !last_refresh_timings);
    CHECK(capture_source_event_at(POLLPRI, next + 2));
    CHECK(command("home") && !sync_capture_at(next + 3));
    CHECK(state.page == HOME && capture.fd == -1 && !capture_pixels && !audio_requested);
    CHECK(command("source1") && sync_capture_at(next + 4));
    CHECK(capture.fd >= 0 && last_capture_slot == 1 && !last_refresh_timings);
    mock_source_event = -EIO;
    events = source_event_reads;
    CHECK(!capture_source_event_at(POLLPRI, next + 4));
    CHECK(source_event_reads == events + 1 && capture.fd >= 0);
    mock_source_event = 1;
    CHECK(!capture_source_event_at(POLLPRI, next + 4) && source_event_reads == events + 1);
    CHECK(command("home"));

    mock_source_subscribe = -ENOTTY;
    CHECK(command("source3") && sync_capture_at(next + 5));
    unsigned unsupported_events = source_event_reads;
    CHECK(!capture_source_event_at(POLLPRI, next + 6));
    CHECK(source_event_reads == unsupported_events && capture.fd >= 0);
    CHECK(capture_poll_deadline() == next + 5005);
    CHECK(capture_timeout_at(next + 5005));
    CHECK(!capture_current() && capture.fd == -1 && capture_retry_at == next + 5505);
    CHECK(command("home"));
    mock_source_event = 0;
}

static void check_capture_poll_after_input(void) {
    seed_video(0);
    mock_source_subscribe = 0;
    capture_source_events = true;
    const struct pollfd ready = {capture.fd, POLLIN | POLLPRI, POLLIN};
    unsigned reads = frame_reads;
    CHECK(!process_capture_poll(&ready) && frame_reads == reads + 1);
    reads = frame_reads;
    const struct pollfd old_source = {capture.fd, POLLIN | POLLPRI, POLLIN | POLLPRI};
    unsigned events = source_event_reads, stops = route_off_count;
    Input remote = {0};
    CHECK(handle_key(&remote, KEY_HOME, 1, now_ms()));
    CHECK(!process_capture_poll(&old_source));
    CHECK(state.page == HOME && !audio_requested && route_off_count == stops + 1);
    CHECK(frame_reads == reads && source_event_reads == events);

    seed_video(0);
    stops = route_off_count;
    CHECK(command("source3"));
    CHECK(!process_capture_poll(&old_source));
    CHECK(state.page == VIDEO && state.active == 1 && !audio_requested && route_off_count == stops + 1);
    CHECK(frame_reads == reads && source_event_reads == events);

    CHECK(sync_capture());
    CHECK(capture.fd == ready.fd && last_capture_slot == 3);
    CHECK(!process_capture_poll(&ready) && frame_reads == reads + 1);
    CHECK(command("home"));
    mock_source_subscribe = -ENOTTY;
}

int main(void) {
    lifecycle_retry_tests();
    seed_video(0);
    CHECK(command("home"));
    CHECK(state.page == HOME && !capture_has_frame && !capture_current());
    CHECK(capture.fd == -1 && capture_attempted == -1 && !capture_pixels && !audio_requested);
    CHECK(close_count == 1 && route_off_count == 1);
    /* No intervening main-loop tick: Home then the same source must reopen. */
    CHECK(command("source1")); CHECK(sync_capture()); CHECK(open_count == 1 && capture.fd == 777);
    state.page = VIDEO; require_before_page_change = true; audio_requested = true;
    CHECK(command("source3")); CHECK(close_count == 2 && !capture_has_frame);
    CHECK(sync_capture()); CHECK(open_count == 2 && capture_attempted == 1);
    require_before_page_change = false; stop_live_capture(); free(capture_pixels); capture_pixels = NULL;

    seed_video(1);
    Lines input = {{0}, 0, false}; const char *serial = "home\n";
    for (; *serial; ++serial) feed_line(&input, (unsigned char)*serial);
    CHECK(state.page == HOME && capture.fd == -1 && !capture_has_frame);
    CHECK(close_count == 4 && route_off_count == 4);
    seed_video(0);
    Input remote = {0};
    CHECK(handle_key(&remote, KEY_HOME, 1, now_ms()));
    CHECK(state.page == HOME && capture.fd == -1 && !capture_has_frame);
    CHECK(close_count == 5 && route_off_count == 5);
    seed_video(0); CHECK(command("settings"));
    CHECK(state.page == SETTINGS && capture.fd == -1 && !capture_has_frame);
    CHECK(close_count == 6 && route_off_count == 6);

    /* Actual render function: full framebuffer, black aspect-fit side bars. */
    seed_video(0); require_before_page_change = false;
    capture.layout.width = capture.layout.height = 2;
    for (unsigned i = 0; i < 4; ++i) capture_pixels[i] = 0x224466;
    display.width = 8; display.height = 6; display.scale_num = display.scale_den = 1;
    display.pixels = calloc(48, sizeof(*display.pixels)); CHECK(display.pixels);
    draw_video();
    for (unsigned y = 0; y < 6; ++y) for (unsigned x = 0; x < 8; ++x)
        CHECK(display.pixels[y * 8 + x] == ((x == 0 || x == 7) ? 0U : 0x224466U));
    CHECK(!state.overlay_until);
    stop_live_capture(); free(capture_pixels); free(display.pixels);
    check_pixel_delivery();
    check_doubled_frame();
    check_settings_brightness();
    check_settings_status();
    check_playback_navigation();
    check_capture_source_change();
    check_capture_poll_after_input();
    printf("CFLIFECYCLE SELFTEST {\"passed\":true,\"assertions\":%u,\"device_access\":false,\"capture\":\"mock\",\"fullscreen_render\":true,\"settings_visual\":true}\n", checks);
    return 0;
}
