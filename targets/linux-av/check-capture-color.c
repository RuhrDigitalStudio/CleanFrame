/* SPDX-License-Identifier: MIT. Pure metadata checks; no device access. */
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <string.h>
#include "../../ui/capture-v4l2.h"

static unsigned checks, failures;
static void check(int ok, const char *name) {
    checks++; if (!ok) failures++;
    printf("CFCOLOR CHECK %s %s\n", name, ok ? "PASS" : "FAIL");
}
static unsigned component(int weighted) {
    int rounded = (weighted + 128) / 256;
    return rounded < 0 ? 0u : rounded > 255 ? 255u : (unsigned)rounded;
}
static int yuyv_matrix_matches(int bt709, int full_range) {
    static const int matrices[2][2][4] = {
        {{409, 100, 208, 516}, {459, 55, 136, 541}},
        {{359, 88, 183, 454}, {403, 48, 120, 475}},
    };
    static const unsigned samples[] = {0, 16, 63, 127, 128, 129, 191, 240, 255};
    static const unsigned luma[] = {0, 1, 15, 16, 17, 63, 81, 127, 128, 145, 191, 234, 235, 236, 254, 255};
    const int *m = matrices[full_range][bt709];
    CFCaptureLayout layout = {.format = V4L2_PIX_FMT_YUYV, .width = 8, .height = 2,
                              .stride = 21, .bt709 = bt709, .full_range = full_range};
    for (unsigned i = 0; i < sizeof(samples) / sizeof(*samples); ++i) {
        for (unsigned j = 0; j < sizeof(samples) / sizeof(*samples); ++j) {
            uint8_t input[43] = {0};
            uint32_t output[17] = {[16] = UINT32_MAX};
            for (unsigned n = 0; n < 16; n += 2) {
                uint8_t *pair = input + 1 + (n / 8) * 21 + (n % 8) * 2;
                pair[0] = luma[n]; pair[1] = samples[i];
                pair[2] = luma[n + 1]; pair[3] = samples[j];
            }
            if (cf_capture_convert(&layout, input + 1, sizeof(input) - 1, output, 16) != 0 ||
                output[16] != UINT32_MAX) return 0;
            int u = (int)samples[i] - 128, v = (int)samples[j] - 128;
            for (unsigned n = 0; n < 16; ++n) {
                int y = full_range ? (int)luma[n] * 256 : ((int)luma[n] - 16) * 298;
                uint32_t expected = component(y + m[0] * v) << 16 |
                    component(y - m[1] * u - m[2] * v) << 8 |
                    component(y + m[3] * u);
                if (output[n] != expected) return 0;
            }
        }
    }
    return 1;
}

enum { HALF_WIDTH = 10, HALF_HEIGHT = 6, HALF_PIXELS = HALF_WIDTH * HALF_HEIGHT / 4 };

static int half_matches_sampled(const CFCaptureLayout *layout, const uint8_t *input,
                                size_t bytes, const uint32_t *expected) {
    uint32_t full[HALF_WIDTH * HALF_HEIGHT];
    uint32_t half[HALF_PIXELS + 2] = {[0] = UINT32_MAX, [HALF_PIXELS + 1] = UINT32_MAX};
    if (cf_capture_convert(layout, input, bytes, full, HALF_WIDTH * HALF_HEIGHT) != 0 ||
        cf_capture_convert_half(layout, input, bytes, half + 1, HALF_PIXELS) != 0 ||
        half[0] != UINT32_MAX || half[HALF_PIXELS + 1] != UINT32_MAX) return 0;
    for (unsigned y = 0; y < HALF_HEIGHT / 2; ++y) {
        for (unsigned x = 0; x < HALF_WIDTH / 2; ++x) {
            unsigned index = y * (HALF_WIDTH / 2) + x;
            if (half[index + 1] != full[2 * y * HALF_WIDTH + 2 * x] ||
                (expected && half[index + 1] != expected[index])) return 0;
        }
    }
    return 1;
}

static int yuyv_half_matches(int bt709, int full_range) {
    const unsigned stride = HALF_WIDTH * 2 + 5;
    CFCaptureLayout layout = {.format = V4L2_PIX_FMT_YUYV, .width = HALF_WIDTH,
        .height = HALF_HEIGHT, .stride = stride, .bt709 = bt709, .full_range = full_range};
    uint8_t storage[1 + stride * HALF_HEIGHT];
    memset(storage, 0xee, sizeof(storage));
    uint8_t *input = storage + 1;
    for (unsigned y = 0; y < HALF_HEIGHT; ++y) {
        for (unsigned x = 0; x < HALF_WIDTH; x += 2) {
            uint8_t *pair = input + y * stride + x * 2;
            pair[0] = 9 + x * 15 + y * 18;
            pair[1] = 105 + x * 6 + y * 3;
            pair[2] = 255 - pair[0];
            pair[3] = 165 - x * 6 + y * 4;
        }
    }
    return half_matches_sampled(&layout, input, stride * (HALF_HEIGHT - 1) + HALF_WIDTH * 2, NULL);
}

static void check_rgb_half(void) {
    static const struct {
        const char *name;
        uint32_t format;
        unsigned bpp, red, green, blue;
    } cases[] = {
        {"half_rgb24", V4L2_PIX_FMT_RGB24, 3, 0, 1, 2},
        {"half_bgr24", V4L2_PIX_FMT_BGR24, 3, 2, 1, 0},
        {"half_xbgr32", V4L2_PIX_FMT_XBGR32, 4, 2, 1, 0},
        {"half_abgr32", V4L2_PIX_FMT_ABGR32, 4, 2, 1, 0},
        {"half_bgrx32", V4L2_PIX_FMT_BGRX32, 4, 3, 2, 1},
        {"half_bgra32", V4L2_PIX_FMT_BGRA32, 4, 3, 2, 1},
        {"half_rgbx32", V4L2_PIX_FMT_RGBX32, 4, 0, 1, 2},
        {"half_rgba32", V4L2_PIX_FMT_RGBA32, 4, 0, 1, 2},
        {"half_xrgb32", V4L2_PIX_FMT_XRGB32, 4, 1, 2, 3},
        {"half_argb32", V4L2_PIX_FMT_ARGB32, 4, 1, 2, 3},
    };
    for (unsigned n = 0; n < sizeof(cases) / sizeof(*cases); ++n) {
        const unsigned row_bytes = HALF_WIDTH * cases[n].bpp, stride = row_bytes + 5;
        CFCaptureLayout layout = {.format = cases[n].format, .width = HALF_WIDTH,
            .height = HALF_HEIGHT, .stride = stride};
        uint8_t storage[1 + stride * HALF_HEIGHT];
        uint32_t expected[HALF_PIXELS];
        memset(storage, 0xee, sizeof(storage));
        uint8_t *input = storage + 1;
        for (unsigned y = 0; y < HALF_HEIGHT; ++y) {
            for (unsigned x = 0; x < HALF_WIDTH; ++x) {
                unsigned red = 5 + x * 19 + y * 8;
                unsigned green = 45 + x * 9 + y * 17;
                unsigned blue = 180 - x * 11 + y * 6;
                uint8_t *pixel = input + y * stride + x * cases[n].bpp;
                pixel[cases[n].red] = red;
                pixel[cases[n].green] = green;
                pixel[cases[n].blue] = blue;
                if (!(x % 2) && !(y % 2))
                    expected[(y / 2) * (HALF_WIDTH / 2) + x / 2] = red << 16 | green << 8 | blue;
            }
        }
        check(half_matches_sampled(&layout, input, stride * (HALF_HEIGHT - 1) + row_bytes, expected),
              cases[n].name);
    }
}

static void check_half_bounds(void) {
    const CFCaptureLayout layout = {.format = V4L2_PIX_FMT_RGB24, .width = 4, .height = 4, .stride = 13};
    uint8_t input[13 * 3 + 12] = {5, 23, 71};
    uint32_t output[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    check(cf_capture_convert_half(&layout, input, sizeof(input) - 1, output, 4) < 0,
          "half_requires_complete_last_source_row");
    check(cf_capture_convert_half(&layout, input, sizeof(input), output, 3) < 0,
          "half_rejects_short_output");
    CFCaptureLayout bad = layout;
    bad.stride = 11;
    check(cf_capture_convert_half(&bad, input, sizeof(input), output, 4) < 0, "half_rejects_short_stride");
    bad = layout;
    bad.width = 3;
    check(cf_capture_convert_half(&bad, input, sizeof(input), output, 4) < 0, "half_rejects_odd_width");
    bad = layout;
    bad.height = 3;
    check(cf_capture_convert_half(&bad, input, sizeof(input), output, 4) < 0, "half_rejects_odd_height");
    bad = layout;
    bad.width = 1;
    check(cf_capture_convert_half(&bad, input, sizeof(input), output, 4) < 0, "half_rejects_one_pixel_width");
    bad = layout;
    bad.height = 1;
    check(cf_capture_convert_half(&bad, input, sizeof(input), output, 4) < 0, "half_rejects_one_pixel_height");
    bad = layout;
    bad.format = V4L2_PIX_FMT_NV12;
    check(cf_capture_convert_half(&bad, input, sizeof(input), output, 4) < 0, "half_rejects_unsupported_format");
    check(cf_capture_convert_half(NULL, input, sizeof(input), output, 4) < 0 &&
          cf_capture_convert_half(&layout, NULL, sizeof(input), output, 4) < 0 &&
          cf_capture_convert_half(&layout, input, sizeof(input), NULL, 4) < 0, "half_rejects_null_arguments");
    check(output[0] == UINT32_MAX && output[1] == UINT32_MAX &&
          output[2] == UINT32_MAX && output[3] == UINT32_MAX, "half_rejection_preserves_output");
    const CFCaptureLayout minimum = {.format = V4L2_PIX_FMT_RGB24, .width = 2, .height = 2, .stride = 7};
    check(cf_capture_convert_half(&minimum, input, 13, output, 1) == 0 &&
          output[0] == 0x051747 && output[1] == UINT32_MAX, "half_accepts_two_by_two");
}

int main(void) {
    const uint32_t yuyv = V4L2_PIX_FMT_YUYV, rgb = V4L2_PIX_FMT_RGB24;
    check(cf_capture_color_supported(yuyv, V4L2_COLORSPACE_REC709, V4L2_YCBCR_ENC_DEFAULT,
        V4L2_QUANTIZATION_DEFAULT, V4L2_XFER_FUNC_DEFAULT), "bt709_sdr_defaults");
    check(cf_capture_color_supported(yuyv, V4L2_COLORSPACE_SMPTE170M, V4L2_YCBCR_ENC_601,
        V4L2_QUANTIZATION_LIM_RANGE, V4L2_XFER_FUNC_709), "bt601_sdr_limited");
    check(cf_capture_color_supported(yuyv, V4L2_COLORSPACE_JPEG, V4L2_YCBCR_ENC_601,
        V4L2_QUANTIZATION_FULL_RANGE, V4L2_XFER_FUNC_SRGB), "jpeg_full_sdr");
    check(!cf_capture_color_supported(yuyv, V4L2_COLORSPACE_BT2020, V4L2_YCBCR_ENC_DEFAULT,
        V4L2_QUANTIZATION_DEFAULT, V4L2_XFER_FUNC_DEFAULT), "bt2020_default_not_misread_as_bt601");
    check(!cf_capture_color_supported(yuyv, V4L2_COLORSPACE_REC709, V4L2_YCBCR_ENC_709,
        V4L2_QUANTIZATION_LIM_RANGE, V4L2_XFER_FUNC_SMPTE2084), "pq_not_treated_as_sdr");
    check(!cf_capture_color_supported(yuyv, V4L2_COLORSPACE_BT2020, V4L2_YCBCR_ENC_BT2020,
        V4L2_QUANTIZATION_LIM_RANGE, V4L2_XFER_FUNC_SMPTE2084), "bt2020_pq_rejected");
    check(!cf_capture_color_supported(rgb, V4L2_COLORSPACE_BT2020, 0,
        V4L2_QUANTIZATION_FULL_RANGE, V4L2_XFER_FUNC_SMPTE2084), "rgb_pq_wcg_rejected");
    check(!cf_capture_color_supported(rgb, V4L2_COLORSPACE_DCI_P3, 0,
        V4L2_QUANTIZATION_FULL_RANGE, V4L2_XFER_FUNC_DCI_P3), "p3_rejected");
    check(!cf_capture_color_supported(yuyv, V4L2_COLORSPACE_REC709, V4L2_YCBCR_ENC_BT2020,
        V4L2_QUANTIZATION_DEFAULT, V4L2_XFER_FUNC_DEFAULT), "unsupported_explicit_ycbcr_matrix");
    check(!cf_capture_color_supported(yuyv, V4L2_COLORSPACE_SMPTE240M, V4L2_YCBCR_ENC_DEFAULT,
        V4L2_QUANTIZATION_DEFAULT, V4L2_XFER_FUNC_DEFAULT), "unsupported_smpte240m_default_matrix");
    check(cf_capture_color_supported(rgb, V4L2_COLORSPACE_SRGB, 0,
        V4L2_QUANTIZATION_DEFAULT, V4L2_XFER_FUNC_SRGB), "rgb_full_sdr");
    check(!cf_capture_color_supported(rgb, V4L2_COLORSPACE_SRGB, 0,
        V4L2_QUANTIZATION_LIM_RANGE, V4L2_XFER_FUNC_SRGB), "rgb_limited_requires_unimplemented_expansion");
    check(!cf_capture_color_supported(rgb, V4L2_COLORSPACE_SRGB, 0,
        V4L2_QUANTIZATION_FULL_RANGE, V4L2_XFER_FUNC_NONE), "linear_rgb_requires_unimplemented_transfer");
    check(!cf_capture_color_supported(yuyv, 0xffffffffu, 0, 0, 0), "unknown_color_space_rejected");
    check(!cf_capture_color_supported(yuyv, V4L2_COLORSPACE_REC709, 0, 0, 0xffffffffu), "unknown_transfer_rejected");
    check(yuyv_matrix_matches(0, 0), "bt601_limited_yuyv_pixels");
    check(yuyv_matrix_matches(0, 1), "bt601_full_yuyv_pixels");
    check(yuyv_matrix_matches(1, 0), "bt709_limited_yuyv_pixels");
    check(yuyv_matrix_matches(1, 1), "bt709_full_yuyv_pixels");
    check(yuyv_half_matches(0, 0), "half_bt601_limited_yuyv");
    check(yuyv_half_matches(0, 1), "half_bt601_full_yuyv");
    check(yuyv_half_matches(1, 0), "half_bt709_limited_yuyv");
    check(yuyv_half_matches(1, 1), "half_bt709_full_yuyv");
    check_rgb_half();
    check_half_bounds();
    printf("CFCOLOR RESULT {\"passed\":%s,\"checks\":%u,\"failed\":%u,"
        "\"device_io\":false,\"hdr_conversion\":false}\n", failures ? "false" : "true", checks, failures);
    return failures ? 1 : 0;
}
