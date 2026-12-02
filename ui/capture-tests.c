/* MIT. Pure synthetic pixel/layout fixtures; never opens a device. */
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <linux/videodev2.h>
#include "capture-v4l2.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

static int checks;
#define CHECK(value) do { checks++; if (!(value)) { fprintf(stderr, "capture test failed line%d\n", __LINE__); return 1; } } while (0)
int main(void) {
    uint32_t output[12];
    CFCaptureLayout layout = {2, 1, 4, V4L2_PIX_FMT_YUYV, 0, 0};
    uint8_t black_white[] = {16, 128, 235, 128};
    CHECK(cf_capture_convert(&layout, black_white, sizeof(black_white), output, 12) == 0);
    CHECK(output[0] == 0x000000 && output[1] == 0xffffff);
    layout.full_range = 1;
    uint8_t full[] = {0, 128, 255, 128};
    CHECK(cf_capture_convert(&layout, full, sizeof(full), output, 12) == 0);
    CHECK(output[0] == 0 && output[1] == 0xffffff);
    layout.full_range = 0;
    uint8_t red[] = {81, 90, 81, 240};
    CHECK(cf_capture_convert(&layout, red, sizeof(red), output, 12) == 0);
    CHECK((output[0] >> 16) >= 250 && ((output[0] >> 8) & 255) <= 3 && (output[0] & 255) <= 3);
    layout.bt709 = 1;
    uint8_t red709[] = {63, 102, 63, 240};
    CHECK(cf_capture_convert(&layout, red709, sizeof(red709), output, 12) == 0);
    CHECK((output[0] >> 16) >= 250 && ((output[0] >> 8) & 255) <= 4 && (output[0] & 255) <= 4);
    layout = (CFCaptureLayout){2, 2, 8, V4L2_PIX_FMT_RGB24, 0, 0};
    uint8_t padded[] = {255,0,0,0,255,0,99,99,0,0,255,255,255,255};
    CHECK(cf_capture_convert(&layout, padded, sizeof(padded), output, 12) == 0);
    CHECK(output[0] == 0xff0000 && output[1] == 0x00ff00 && output[2] == 0x0000ff && output[3] == 0xffffff);
    layout.format = V4L2_PIX_FMT_BGR24;
    CHECK(cf_capture_convert(&layout, padded, sizeof(padded), output, 12) == 0);
    CHECK(output[0] == 0x0000ff && output[2] == 0xff0000);
    CHECK(cf_capture_convert(&layout, padded, sizeof(padded) - 1, output, 12) < 0);
    CHECK(cf_capture_convert(&layout, padded, sizeof(padded), output, 3) < 0);
    CHECK(cf_capture_convert(&layout, NULL, sizeof(padded), output, 12) < 0);
    CHECK(cf_capture_convert(&layout, padded, sizeof(padded), NULL, 12) < 0);
    layout.stride = 5; CHECK(!cf_capture_layout_valid(&layout, sizeof(padded)));
    layout.stride = UINT32_MAX; CHECK(!cf_capture_layout_valid(&layout, sizeof(padded)));
    layout = (CFCaptureLayout){3, 1, 6, V4L2_PIX_FMT_YUYV, 0, 0};
    CHECK(!cf_capture_layout_valid(&layout, 6));
    layout.width = 0; CHECK(!cf_capture_layout_valid(&layout, 6));
    layout.width = 4098; CHECK(!cf_capture_layout_valid(&layout, SIZE_MAX));
    layout = (CFCaptureLayout){2, 2161, 4, V4L2_PIX_FMT_YUYV, 0, 0};
    CHECK(!cf_capture_layout_valid(&layout, SIZE_MAX));
    layout = (CFCaptureLayout){2, 1, 4, V4L2_PIX_FMT_MJPEG, 0, 0};
    CHECK(!cf_capture_layout_valid(&layout, 4));
    layout = (CFCaptureLayout){2, 1, 4, V4L2_PIX_FMT_YUYV, 2, 0};
    CHECK(!cf_capture_layout_valid(&layout, 4));
    layout.bt709 = 0; layout.full_range = -1; CHECK(!cf_capture_layout_valid(&layout, 4));
    CFCapture capture;
    cf_capture_init(&capture);
    CHECK(capture.fd == -1 && capture.count == 0 && !capture.streaming);
    CHECK(cf_capture_close(&capture) == 0);
    /* Reject non-device paths before open; these checks perform no device I/O. */
    CHECK(cf_capture_open(&capture, "/etc/passwd", false) < 0 && errno == EINVAL && capture.fd == -1);
    CHECK(cf_capture_open(&capture, "/dev/video0/../null", false) < 0 && errno == EINVAL);
    CHECK(cf_capture_open(&capture, "/dev/video", false) < 0 && errno == EINVAL);
    CHECK(cf_capture_open(&capture, "/dev/video-1", false) < 0 && errno == EINVAL);
    printf("CFV4L2 SELFTEST {\"passed\":true,\"checks\":%d,\"device_access\":false,\"fixtures\":[\"YUYV601-limited\",\"YUYV709-limited\",\"YUYV-full\",\"RGB24-stride\",\"BGR24-stride\"]}\n", checks);
    return 0;
}
