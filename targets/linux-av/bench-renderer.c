/* SPDX-License-Identifier: MIT
 * No device/display/audio access. Time actual production conversion + renderer
 * writing to a guarded RAM framebuffer; never equate that to physical present.
 * build-renderer-bench.py supplies the original UI and capture implementation.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#ifdef _WIN32
#include <windows.h>
#endif

static uint64_t bench_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter); QueryPerformanceFrequency(&frequency);
    return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000000000ULL +
        (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000000000ULL / (uint64_t)frequency.QuadPart;
#else
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value)) return 0;
    return (uint64_t)value.tv_sec * 1000000000ULL + (uint64_t)value.tv_nsec;
#endif
}

#ifdef CF_BENCH_HOST_PURE
#include CF_BENCH_GENERATED
#else
#define CLEANFRAME_V4L2 1
#define main cf_original_ui_main_not_called
#include CF_BENCH_UI_SOURCE
#undef main
#endif

#ifndef V4L2_PIX_FMT_YUYV
#define V4L2_PIX_FMT_YUYV ((uint32_t)'Y' | (uint32_t)'U' << 8 | (uint32_t)'Y' << 16 | (uint32_t)'V' << 24)
#endif
#ifndef V4L2_PIX_FMT_RGB24
#define V4L2_PIX_FMT_RGB24 ((uint32_t)'R' | (uint32_t)'G' << 8 | (uint32_t)'B' << 16 | (uint32_t)'3' << 24)
#endif

static int failed;
static volatile uint64_t observed_checksum;
static const unsigned probes[][2] = {{0, 0}, {1, 0}, {7, 2}, {29, 13}, {71, 37},
                                    {113, 79}, {257, 131}, {511, 211}, {UINT_MAX, UINT_MAX}};
enum { PROBE_COUNT = sizeof(probes) / sizeof(probes[0]), FRAME_STIMULI = 180 };
struct output_reference {
    uint32_t samples[PROBE_COUNT];
    uint32_t first_pixel[FRAME_STIMULI];
    uint64_t frame_checksum;
};

static uint32_t pack_expected(uint32_t rgb) {
    if (display.bpp == 32) return (display.alpha.length ? 0xff000000U : 0U) | rgb;
    unsigned r = (((rgb >> 16) & 255) * 31 + 127) / 255;
    unsigned g = (((rgb >> 8) & 255) * 63 + 127) / 255;
    unsigned b = ((rgb & 255) * 31 + 127) / 255;
    return r << 11 | g << 5 | b;
}

static uint32_t framebuffer_pixel(unsigned x, unsigned y) {
    size_t pixel_bytes = (unsigned)display.bpp / 8;
    size_t offset = (y + display.yoffset) * (size_t)display.stride + (x + display.xoffset) * pixel_bytes;
    uint32_t actual = 0;
    memcpy(&actual, display.map + offset, pixel_bytes);
    return actual;
}

static size_t reference_index(unsigned x, unsigned y) {
    unsigned sx = (unsigned)((uint64_t)x * capture.layout.width / (unsigned)display.width);
    unsigned sy = (unsigned)((uint64_t)y * capture.layout.height / (unsigned)display.height);
    return (size_t)sy * capture.layout.width + sx;
}

static int convert_frame(const unsigned char *input, size_t bytes, size_t pixels, bool half_output) {
#ifdef CF_BENCH_HAS_HALF_OUTPUT
    if (half_output) return cf_capture_convert_half(&capture.layout, input, bytes, capture_pixels, pixels);
#else
    if (half_output) return -1;
#endif
    return cf_capture_convert(&capture.layout, input, bytes, capture_pixels, pixels);
}

static bool prepare_reference(struct output_reference *reference, const unsigned char *input,
                              size_t input_size, size_t output_pixels, bool half_output, bool check_full_frame) {
    size_t count = (size_t)capture.layout.width * capture.layout.height;
    uint32_t *full = malloc(count * sizeof(*full));
    if (!full) return false;
    if (cf_capture_convert(&capture.layout, input, input_size, full, count) != 0) {
        free(full);
        return false;
    }

    for (unsigned i = 0; i < PROBE_COUNT; ++i) {
        unsigned x = probes[i][0] == UINT_MAX ? (unsigned)display.width - 1 : probes[i][0];
        unsigned y = probes[i][1] == UINT_MAX ? (unsigned)display.height - 1 : probes[i][1];
        reference->samples[i] = pack_expected(full[reference_index(x, y)]);
    }

    if (check_full_frame) {
        if (convert_frame(input, input_size, output_pixels, half_output) != 0) {
            free(full);
            return false;
        }
        capture_at = now_ms();
        render();
        uint64_t hash = 1469598103934665603ULL;
        for (unsigned y = 0; y < (unsigned)display.height; ++y) {
            for (unsigned x = 0; x < (unsigned)display.width; ++x) {
                uint32_t actual = framebuffer_pixel(x, y);
                if (actual != pack_expected(full[reference_index(x, y)])) {
                    free(full);
                    return false;
                }
                hash = (hash ^ actual) * 1099511628211ULL;
            }
        }
        reference->frame_checksum = hash;
    }
    free(full);

    /* Only the first input luma/component changes during timed iterations.
     * The unscaled converter gives its independent expectation from one pair
     * or one packed pixel, without adding reference work to timed samples. */
    CFCaptureLayout first = capture.layout;
    first.width = first.format == V4L2_PIX_FMT_YUYV ? 2 : 1;
    first.height = 1;
    first.stride = first.format == V4L2_PIX_FMT_YUYV ? 4 : 3;
    unsigned char raw[4];
    memcpy(raw, input, first.stride);
    for (unsigned i = 0; i < FRAME_STIMULI; ++i) {
        uint32_t rgb[2];
        raw[0] = (unsigned char)(32 + i);
        if (cf_capture_convert(&first, raw, first.stride, rgb, 2) != 0) return false;
        reference->first_pixel[i] = pack_expected(rgb[0]);
    }
    return true;
}

static int verify_output(const struct output_reference *reference, unsigned frame) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned i = 0; i < PROBE_COUNT; ++i) {
        unsigned x = probes[i][0] == UINT_MAX ? (unsigned)display.width - 1 : probes[i][0];
        unsigned y = probes[i][1] == UINT_MAX ? (unsigned)display.height - 1 : probes[i][1];
        uint32_t actual = framebuffer_pixel(x, y);
        uint32_t expected = reference->samples[i];
        if (reference_index(x, y) == 0) expected = reference->first_pixel[frame % FRAME_STIMULI];
        if (actual != expected) return 0;
        hash = (hash ^ actual) * 1099511628211ULL;
    }
    /* Explicit x/y offsets and row padding must remain untouched. */
    for (int y = 0; y < display.height + (int)display.yoffset; ++y) {
        size_t start = (size_t)y * display.stride;
        size_t left = display.xoffset * (unsigned)(display.bpp / 8);
        size_t right = left + (size_t)display.width * (unsigned)(display.bpp / 8);
        if (y < (int)display.yoffset) {
            for (int byte = 0; byte < display.stride; ++byte)
                if (display.map[start + (size_t)byte] != 0xa5) return 0;
        } else {
            for (size_t byte = 0; byte < left; ++byte)
                if (display.map[start + byte] != 0xa5) return 0;
            for (size_t byte = right; byte < (size_t)display.stride; ++byte)
                if (display.map[start + byte] != 0xa5) return 0;
        }
    }
    observed_checksum ^= hash;
    return 1;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t aa = *(const uint64_t *)a, bb = *(const uint64_t *)b;
    return aa < bb ? -1 : aa != bb;
}

static int run_case(unsigned sw, unsigned sh, unsigned dw, unsigned dh,
                    int bpp, int alpha, int rgb24, unsigned frame_limit, unsigned milliseconds, bool half_output) {
    size_t input_size = (size_t)sw * sh * (rgb24 ? 3u : 2u);
    unsigned cw = half_output ? dw : sw, ch = half_output ? dh : sh;
    size_t output_pixels = (size_t)cw * ch;
    bool check_full_frame = sw == dw * 2 && sh == dh * 2;
    struct output_reference reference = {0};
    unsigned char *input = malloc(input_size);
    memset(&display, 0, sizeof(display));
    memset(&capture, 0, sizeof(capture));
    memset(&state, 0, sizeof(state));
    state.page = VIDEO;
    display.width = (int)dw; display.height = (int)dh; display.bpp = bpp;
    display.xoffset = 3; display.yoffset = 2;
    display.stride = (int)((dw + 3u) * (unsigned)bpp / 8u + 64u);
    display.map_size = (size_t)display.stride * (dh + display.yoffset);
    display.map = malloc(display.map_size);
    display.pixels = malloc((size_t)dw * dh * sizeof(uint32_t));
    capture_pixels = malloc(output_pixels * sizeof(*capture_pixels));
    if (!input || !display.map || !display.pixels || !capture_pixels) {
        free(input); free(display.map); free(display.pixels); free(capture_pixels);
        puts("CFPERF ERROR allocation_failed"); return 0;
    }
    memset(display.map, 0xa5, display.map_size);
    memset(display.pixels, 0, (size_t)dw * dh * sizeof(uint32_t));
    display.red = (struct fb_bitfield){bpp == 32 ? 16u : 11u, bpp == 32 ? 8u : 5u, 0};
    display.green = (struct fb_bitfield){bpp == 32 ? 8u : 5u, bpp == 32 ? 8u : 6u, 0};
    display.blue = (struct fb_bitfield){0, bpp == 32 ? 8u : 5u, 0};
    display.alpha = (struct fb_bitfield){bpp == 32 ? 24u : 0u, bpp == 32 ? (unsigned)alpha : 0u, 0};
    capture.layout = (CFCaptureLayout){sw, sh, sw * (rgb24 ? 3u : 2u),
                                      rgb24 ? V4L2_PIX_FMT_RGB24 : V4L2_PIX_FMT_YUYV, 1, 0};
#ifdef CF_BENCH_HAS_HALF_OUTPUT
    capture.half_output = half_output;
#endif
    /* Sentinel only: production render's freshness test performs no fd I/O. */
    capture.fd = 0; capture_has_frame = true; live_requested = true;
    for (unsigned y = 0; y < sh; ++y) for (unsigned x = 0; x < sw; x += rgb24 ? 1u : 2u) {
        unsigned char *p = input + (size_t)y * capture.layout.stride + (size_t)x * (rgb24 ? 3u : 2u);
        if (rgb24) { p[0] = (unsigned char)(x + y); p[1] = (unsigned char)(x / 3u); p[2] = (unsigned char)y; }
        else { p[0] = (unsigned char)(16 + (x / 8u + y) % 220u); p[1] = (unsigned char)(16 + (x / 4u) % 225u);
               p[2] = (unsigned char)(16 + (x / 8u + y + 1) % 220u); p[3] = (unsigned char)(16 + (y / 2u) % 225u); }
    }
    if (!prepare_reference(&reference, input, input_size, output_pixels, half_output, check_full_frame)) {
        free(input); free(display.map); free(display.pixels); free(capture_pixels);
        puts("CFPERF ERROR reference_failed");
        return 0;
    }
    uint64_t durations[4096], conversion_total = 0, render_total = 0;
    unsigned converted = 0, ram_frames = 0, verified = 0, overruns = 0;
    uint64_t start = bench_ns(), deadline = start + (uint64_t)milliseconds * 1000000ULL;
    for (unsigned frame = 0; frame < frame_limit; ++frame) {
        uint64_t begin = bench_ns();
        if (frame && begin >= deadline) break;
        /* Unique per-frame stimulus prevents a cached frame becoming proof. */
        input[0] = (unsigned char)(32 + frame % FRAME_STIMULI);
        if (convert_frame(input, input_size, output_pixels, half_output)) break;
        converted++;
        uint64_t converted_at = bench_ns();
        capture_at = now_ms();
        render();
        uint64_t rendered_at = bench_ns();
        ram_frames++;
        if (!verify_output(&reference, frame)) { failed = 1; break; }
        verified++;
        uint64_t end = bench_ns();
        durations[frame] = end - begin;
        conversion_total += converted_at - begin;
        render_total += rendered_at - converted_at;
        if (end - begin > 1000000000ULL / 60) overruns++;
    }
    uint64_t elapsed = bench_ns() - start;
    int ok = converted > 0 && converted == verified && ram_frames == verified && !failed;
    if (verified) qsort(durations, verified, sizeof(durations[0]), cmp_u64);
    /* A sampled YUYV pixel uses Y0, Cb and Cr. A sampled RGB24 pixel also
     * needs three bytes. Actual loads and cache traffic can be wider. */
    uint64_t source_bytes = half_output ? (uint64_t)output_pixels * 3u :
        (uint64_t)sw * sh * (rgb24 ? 3u : 2u);
    uint64_t capture_rgb_bytes = (uint64_t)output_pixels * 4u;
    uint64_t target_bytes = (uint64_t)dw * dh * 4u;
    /* Absolute lower bound: convert input read/RGB write + direct present
     * RGB read/framebuffer write. Any canvas, clears, scaling/cache or DMA are
     * additional work. This is a byte budget, NOT measured memory traffic. */
    uint64_t minimum_bytes = source_bytes + capture_rgb_bytes + target_bytes +
                             (uint64_t)dw * dh * (unsigned)bpp / 8u;
    printf("CFPERF RESULT {\"passed\":%s,\"source_width\":%u,\"source_height\":%u,"
           "\"target_width\":%u,\"target_height\":%u,\"converted_width\":%u,\"converted_height\":%u,"
           "\"half_output\":%s,\"reference_full_frame_verified\":%s,\"reference_full_frame_checksum\":%llu,"
           "\"capture_format\":\"%s\","
           "\"output_format\":\"%s\",\"frames_converted\":%u,\"ram_frames_written\":%u,"
           "\"frames_verified\":%u,\"elapsed_ns\":%llu,\"conversion_ns\":%llu,\"render_ns\":%llu,"
           "\"processed_fps\":%.5f,\"p50_frame_ms\":%.5f,\"p95_frame_ms\":%.5f,"
           "\"deadline_overruns_60hz\":%u,\"measured_capture_drops\":null,"
           "\"minimum_logical_bytes_per_frame\":%llu,\"minimum_logical_bytes_per_second_60hz\":%llu,"
           "\"input_fixture\":true,\"ram_framebuffer\":true,\"hardware_present_fence\":false,"
           "\"timed_verification_included\":true,"
           "\"physically_shown\":false,\"hdr\":false,\"hdcp_tested\":false,\"audio_tested\":false,"
           "\"checksum_observed\":%llu}\n", ok ? "true" : "false", sw, sh, dw, dh, cw, ch,
           half_output ? "true" : "false", check_full_frame ? "true" : "false",
           (unsigned long long)reference.frame_checksum,
           rgb24 ? "RGB24" : "YUYV_8bit_BT709_limited", bpp == 32 ? (alpha ? "ARGB8888" : "XRGB8888") : "RGB565",
           converted, ram_frames, verified, (unsigned long long)elapsed,
           (unsigned long long)conversion_total, (unsigned long long)render_total,
           elapsed ? (double)verified * 1000000000.0 / (double)elapsed : 0,
           verified ? (double)durations[verified / 2] / 1000000.0 : 0,
           verified ? (double)durations[(verified * 95u + 99u) / 100u - 1u] / 1000000.0 : 0,
           overruns, (unsigned long long)minimum_bytes, (unsigned long long)(minimum_bytes * 60),
           (unsigned long long)observed_checksum);
    fflush(stdout);
    capture.fd = -1; capture_has_frame = false;
    free(input); free(display.map); free(display.pixels); free(capture_pixels);
    display.map = NULL; display.pixels = NULL; capture_pixels = NULL;
    return ok;
}

int main(int argc, char **argv) {
    unsigned frames = 4096, milliseconds = 2000;
    int bpp = 32, alpha = 0, rgb24 = 0, which = 0;
    bool half_output = false;
    for (int i = 1; i < argc; ++i) {
        if (i + 1 == argc) return 2;
        const char *name = argv[i++], *text = argv[i];
        char *end; unsigned long n = strtoul(text, &end, 10);
        if (!strcmp(name, "--format")) { if (!strcmp(text, "yuyv")) rgb24 = 0; else if (!strcmp(text, "rgb24")) rgb24 = 1; else return 2; }
        else if (*end || !*text) return 2;
        else if (!strcmp(name, "--frames") && n >= 1 && n <= 4096) frames = (unsigned)n;
        else if (!strcmp(name, "--milliseconds") && n >= 100 && n <= 10000) milliseconds = (unsigned)n;
        else if (!strcmp(name, "--bpp") && (n == 16 || n == 32)) bpp = (int)n;
        else if (!strcmp(name, "--alpha") && (n == 0 || n == 8)) alpha = (int)n;
        else if (!strcmp(name, "--case") && n <= 4) which = (int)n;
        else if (!strcmp(name, "--half-output") && n <= 1) half_output = n != 0;
        else return 2;
    }
    if (half_output && which != 4) return 2;
#ifndef CF_BENCH_HAS_HALF_OUTPUT
    if (half_output) return 2;
#endif
    int ok = 1;
    if (!which || which == 1) ok &= run_case(1920, 1080, 1920, 1080, bpp, alpha, rgb24, frames, milliseconds, false);
    if (!which || which == 2) ok &= run_case(3840, 2160, 3840, 2160, bpp, alpha, rgb24, frames, milliseconds, false);
    if (!which || which == 3) ok &= run_case(1920, 1080, 3840, 2160, bpp, alpha, rgb24, frames, milliseconds, false);
    if (which == 4) ok &= run_case(3840, 2160, 1920, 1080, bpp, alpha, rgb24, frames, milliseconds, half_output);
    return ok ? 0 : 1;
}
