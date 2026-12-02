/* SPDX-License-Identifier: MIT
 * EXPERIMENTAL, VIRTUAL QA ONLY. No product integration or physical display.
 * Explicit scanout modes perform genuine virtual KMS commits and restore them.
 * DRM-owned XR24 dumb buffers -> PRIME export -> vivid DMABUF capture.
 * Build with supplied unmodified Linux6.1.176 DRM UAPI headers, static ARM32.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
/* Kernel headers_install removes this sparse pointer annotation. Keeping the
 * original downloaded UAPI header unchanged needs the equivalent empty macro. */
#ifndef __user
#define __user
#endif
#include "drm.h"
#include "drm_mode.h"
#include "drm_fourcc.h"
#include "../../ui/drm-flip-events.h"
#include "../../ui/v4l2-dmabuf-queue.h"
#ifndef V4L2_PIX_FMT_XBGR32
#define V4L2_PIX_FMT_XBGR32 v4l2_fourcc('X','R','2','4')
#endif

#define COUNT 3u
#define MAX_SIZE (32u * 1024u * 1024u)
typedef struct {
    uint32_t handle, pitch, fb;
    uint64_t size;
    int prime;
    unsigned char *drm_map, *prime_map;
} Buffer;
typedef struct {
    unsigned samples, changed, color_bins;
    int alias_equal, passed;
} PixelProof;
typedef struct {
    uint32_t connector;
    struct drm_mode_crtc saved;
    struct drm_mode_modeinfo mode;
    int attempted, restored;
    unsigned commits;
} Scanout;
typedef struct {
    struct v4l2_dv_timings original, hd, uhd;
    struct v4l2_format original_format;
    int hd_found, uhd_found, touched, restored;
} Timings;
static volatile sig_atomic_t stopped;
static void stop_requested(int signal_number) { (void)signal_number; stopped = 1; }
static int call(int fd, unsigned long request, void *argument)
{
    int result;
    do { result = ioctl(fd, request, argument); } while (result < 0 && errno == EINTR && !stopped);
    return result;
}
static long long milliseconds(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) < 0) return 0;
    return (long long)value.tv_sec * 1000 + value.tv_nsec / 1000000;
}
static int read_small(const char *path, char *bytes, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t length = read(fd, bytes, capacity - 1);
    close(fd);
    if (length <= 0 || (size_t)length == capacity - 1) return -1;
    bytes[length] = 0;
    return (int)length;
}
static int virtual_guard(int show)
{
#if !defined(__linux__) || !defined(__arm__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    return 0;
#else
    char text[4096]; struct utsname kernel;
    if (getuid() != 0 || geteuid() != 0 || getpid() == 1 || uname(&kernel) < 0 ||
        strcmp(kernel.release, "6.1.0-50-arm64")) return 0;
    int length = read_small("/proc/device-tree/compatible", text, sizeof(text));
    if (length <= 0 || !memmem(text, (size_t)length, "linux,dummy-virt", 16)) return 0;
    if (read_small("/proc/cmdline", text, sizeof(text)) < 0) return 0;
    const char *flag = "cleanframe.reverse_prime_qa=1", *found = strstr(text, flag);
    if (!found || (found != text && found[-1] != ' ') ||
        (found[strlen(flag)] && found[strlen(flag)] != ' ' && found[strlen(flag)] != '\n')) return 0;
    if (show) {
        flag = "cleanframe.reverse_prime_scanout=1"; found = strstr(text, flag);
        if (!found || (found != text && found[-1] != ' ') ||
            (found[strlen(flag)] && found[strlen(flag)] != ' ' && found[strlen(flag)] != '\n')) return 0;
    }
    if (read_small("/sys/module/vivid/parameters/allocators", text, sizeof(text)) < 0 ||
        text[0] != '0' || (text[1] && text[1] != ',' && text[1] != '\n')) return 0;
    return 1;
#endif
}
static int stream_guard(void)
{
    char text[4096]; const char *flag="cleanframe.reverse_prime_stream=1";
    if (read_small("/proc/cmdline",text,sizeof(text))<0) return 0;
    const char *found=strstr(text,flag);
    return found && (found==text || found[-1]==' ') &&
        (!found[strlen(flag)] || found[strlen(flag)]==' ' || found[strlen(flag)]=='\n');
}
static int prepare_scanout(int fd, unsigned width, unsigned height, int exact, Scanout *scanout)
{
    uint32_t crtcs[16] = {0}, connectors[16] = {0};
    struct drm_mode_card_res resources = {0};
    resources.count_crtcs = 16; resources.crtc_id_ptr = (uintptr_t)crtcs;
    resources.count_connectors = 16; resources.connector_id_ptr = (uintptr_t)connectors;
    if (call(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) < 0 || resources.count_connectors != 1 ||
        !resources.count_crtcs || resources.count_crtcs > 16) return 0;
    struct drm_mode_modeinfo modes[64] = {0};
    uint32_t encoders[16] = {0}, properties[64] = {0}; uint64_t values[64] = {0};
    struct drm_mode_get_connector connector = {0};
    connector.connector_id = connectors[0]; connector.count_modes = 64; connector.modes_ptr = (uintptr_t)modes;
    connector.count_encoders = 16; connector.encoders_ptr = (uintptr_t)encoders;
    connector.count_props = 64; connector.props_ptr = (uintptr_t)properties; connector.prop_values_ptr = (uintptr_t)values;
    if (call(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) < 0 || connector.connection != 1 ||
        !connector.count_modes || connector.count_modes > 64 || connector.count_encoders > 16 || connector.count_props > 64) return 0;
    uint32_t encoder_id = connector.encoder_id ? connector.encoder_id : connector.count_encoders ? encoders[0] : 0;
    struct drm_mode_get_encoder encoder = {.encoder_id = encoder_id};
    if (!encoder_id || call(fd, DRM_IOCTL_MODE_GETENCODER, &encoder) < 0) return 0;
    uint32_t crtc_id = encoder.crtc_id;
    if (!crtc_id) for (unsigned i = 0; i < resources.count_crtcs; ++i)
        if (encoder.possible_crtcs & (1u << i)) { crtc_id = crtcs[i]; break; }
    if (!crtc_id) return 0;
    scanout->saved.crtc_id = crtc_id;
    if (call(fd, DRM_IOCTL_MODE_GETCRTC, &scanout->saved) < 0) return 0;
    scanout->connector = connector.connector_id;
    unsigned best = UINT_MAX;
    unsigned hd_listed = 0, uhd_listed = 0;
    for (unsigned i = 0; i < connector.count_modes; ++i) {
        if (modes[i].hdisplay == 1920 && modes[i].vdisplay == 1080) hd_listed++;
        if (modes[i].hdisplay == 3840 && modes[i].vdisplay == 2160) uhd_listed++;
        unsigned area = (unsigned)modes[i].hdisplay * modes[i].vdisplay;
        int fits = exact ? modes[i].hdisplay == width && modes[i].vdisplay == height :
                           modes[i].hdisplay >= width && modes[i].vdisplay >= height && modes[i].hdisplay <= 1920 && modes[i].vdisplay <= 1080;
        if (fits && area < best) { scanout->mode = modes[i]; best = area; }
    }
    // Keep an already active suitable mode, avoiding an unnecessary size change.
    if (!exact && scanout->saved.mode_valid && scanout->saved.mode.hdisplay >= width && scanout->saved.mode.vdisplay >= height &&
        scanout->saved.mode.hdisplay <= 1920 && scanout->saved.mode.vdisplay <= 1080) {
        scanout->mode = scanout->saved.mode; best = (unsigned)scanout->mode.hdisplay * scanout->mode.vdisplay;
    }
    printf("CFREVERSE DRM_MODES {\"mode_count\":%u,\"listed_1080p\":%s,\"listed_2160p\":%s,\"requested_width\":%u,\"requested_height\":%u,\"exact_requested\":%s,\"selected_width\":%u,\"selected_height\":%u}\n",
           connector.count_modes, hd_listed ? "true" : "false", uhd_listed ? "true" : "false", width, height,
           exact ? "true" : "false", scanout->mode.hdisplay, scanout->mode.vdisplay);
    if (best == UINT_MAX) errno = ENOTSUP;
    return best != UINT_MAX;
}
static unsigned timing_refresh_millihz(const struct v4l2_dv_timings *timing)
{
    if (timing->type != V4L2_DV_BT_656_1120 || timing->bt.interlaced) return 0;
    uint64_t horizontal = (uint64_t)timing->bt.width + timing->bt.hfrontporch + timing->bt.hsync + timing->bt.hbackporch;
    uint64_t vertical = (uint64_t)timing->bt.height + timing->bt.vfrontporch + timing->bt.vsync + timing->bt.vbackporch;
    if (!horizontal || !vertical || horizontal > 10000 || vertical > 10000 || timing->bt.pixelclock > 1000000000ULL) return 0;
    return (unsigned)(timing->bt.pixelclock * 1000u / (horizontal * vertical));
}
static int query_timings(int video, Timings *timings)
{
    struct v4l2_dv_timings_cap caps = {0};
    if (call(video, VIDIOC_DV_TIMINGS_CAP, &caps) < 0 || call(video, VIDIOC_G_DV_TIMINGS, &timings->original) < 0) return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < 256; ++i) {
        struct v4l2_enum_dv_timings value = {.index = i};
        if (call(video, VIDIOC_ENUM_DV_TIMINGS, &value) < 0) {
            if (errno != EINVAL) return 0;
            break;
        }
        ++count;
        unsigned rate = timing_refresh_millihz(&value.timings);
        if (rate < 58000 || rate > 62000) continue;
        if (value.timings.bt.width == 1920 && value.timings.bt.height == 1080 &&
            (!timings->hd_found || rate == 60000)) { timings->hd = value.timings; timings->hd_found = 1; }
        if (value.timings.bt.width == 3840 && value.timings.bt.height == 2160 &&
            (!timings->uhd_found || rate == 60000)) { timings->uhd = value.timings; timings->uhd_found = 1; }
    }
    if (count == 256) { errno = EOVERFLOW; return 0; }
    printf("CFREVERSE TIMING_CAP {\"max_width\":%u,\"max_height\":%u,\"max_pixelclock\":%llu,\"enumerated\":%u,\"progressive_1080_near60\":%s,\"progressive_2160_near60\":%s,\"current_width\":%u,\"current_height\":%u}\n",
           caps.bt.max_width, caps.bt.max_height, (unsigned long long)caps.bt.max_pixelclock, count,
           timings->hd_found ? "true" : "false", timings->uhd_found ? "true" : "false",
           timings->original.bt.width, timings->original.bt.height);
    return 1;
}
static int timings_equal(const struct v4l2_dv_timings *a, const struct v4l2_dv_timings *b)
{
    return a->type == b->type && a->bt.width == b->bt.width && a->bt.height == b->bt.height &&
        a->bt.interlaced == b->bt.interlaced && a->bt.pixelclock == b->bt.pixelclock &&
        a->bt.hfrontporch == b->bt.hfrontporch && a->bt.hsync == b->bt.hsync && a->bt.hbackporch == b->bt.hbackporch &&
        a->bt.vfrontporch == b->bt.vfrontporch && a->bt.vsync == b->bt.vsync && a->bt.vbackporch == b->bt.vbackporch;
}
static int restore_timings(int video, Timings *timings)
{
    if (!timings->touched) return 1;
    struct v4l2_dv_timings original = timings->original, current = {0};
    struct v4l2_format format = timings->original_format, readback = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (call(video, VIDIOC_S_DV_TIMINGS, &original) < 0 || call(video, VIDIOC_G_DV_TIMINGS, &current) < 0 ||
        !timings_equal(&current, &timings->original) || call(video, VIDIOC_S_FMT, &format) < 0 ||
        call(video, VIDIOC_G_FMT, &readback) < 0 || readback.fmt.pix.width != timings->original_format.fmt.pix.width ||
        readback.fmt.pix.height != timings->original_format.fmt.pix.height || readback.fmt.pix.pixelformat != timings->original_format.fmt.pix.pixelformat)
        return 0;
    timings->restored = 1; return 1;
}
static int show_owned(int fd, Scanout *scanout, uint32_t framebuffer)
{
    struct drm_mode_crtc active = {.crtc_id = scanout->saved.crtc_id, .fb_id = framebuffer, .mode_valid = 1};
    active.mode = scanout->mode; active.count_connectors = 1; active.set_connectors_ptr = (uintptr_t)&scanout->connector;
    scanout->attempted = 1;
    if (call(fd, DRM_IOCTL_MODE_SETCRTC, &active) < 0) return 0;
    ++scanout->commits; return 1;
}
static int restore_scanout(int fd, Scanout *scanout)
{
    if (!scanout->attempted) return 1;
    struct drm_mode_crtc restore = scanout->saved;
    restore.count_connectors = restore.mode_valid ? 1 : 0;
    restore.set_connectors_ptr = restore.mode_valid ? (uintptr_t)&scanout->connector : 0;
    struct drm_mode_crtc current = {.crtc_id = restore.crtc_id};
    if (call(fd, DRM_IOCTL_MODE_SETCRTC, &restore) == 0 && call(fd, DRM_IOCTL_MODE_GETCRTC, &current) == 0 &&
        current.fb_id == scanout->saved.fb_id && current.mode_valid == scanout->saved.mode_valid &&
        current.x == scanout->saved.x && current.y == scanout->saved.y &&
        (!current.mode_valid || (current.mode.hdisplay == restore.mode.hdisplay && current.mode.vdisplay == restore.mode.vdisplay &&
         current.mode.clock == restore.mode.clock && current.mode.htotal == restore.mode.htotal && current.mode.vtotal == restore.mode.vtotal))) {
        scanout->restored = 1; return 1;
    }
    // Recovery failure is a failed experiment. Disable only this owned virtual
    // CRTC before destroying our buffers; never retain an active freed buffer.
    struct drm_mode_crtc disable = {.crtc_id = scanout->saved.crtc_id};
    call(fd, DRM_IOCTL_MODE_SETCRTC, &disable);
    return 0;
}
static PixelProof pixels_checked(const unsigned char *a, const unsigned char *b,
                                 unsigned width, unsigned height, unsigned pitch, int full_alias)
{
    PixelProof proof = {0}; unsigned seen[27] = {0};
    if (!a || !b || width < 32 || height < 18 || pitch < width * 4u) return proof;
    proof.alias_equal = !full_alias || !memcmp(a, b, (size_t)pitch * height);
    for (unsigned gy = 0; gy < 18; ++gy) for (unsigned gx = 0; gx < 32; ++gx) {
        unsigned x = (2 * gx + 1) * width / 64u, y = (2 * gy + 1) * height / 36u;
        const unsigned char *p = a + (size_t)y * pitch + x * 4u;
        if (memcmp(p, b + (size_t)y * pitch + x * 4u, 4)) proof.alias_equal = 0;
        unsigned blue = p[0], green = p[1], red = p[2];
        proof.samples++;
        if (blue != 0x1b || green != 0x1b || red != 0x1b) proof.changed++;
        unsigned rb = red / 86u, gb = green / 86u, bb = blue / 86u;
        seen[rb * 9u + gb * 3u + bb] = 1;
    }
    for (unsigned i = 0; i < 27; ++i) proof.color_bins += seen[i];
    proof.passed = proof.alias_equal && proof.color_bins >= 6 && proof.changed * 10u >= proof.samples * 9u;
    return proof;
}
static PixelProof pixels(const unsigned char *a, const unsigned char *b,
                         unsigned width, unsigned height, unsigned pitch)
{
    return pixels_checked(a,b,width,height,pitch,1);
}
static int sync_cpu(int fd, uint64_t flags)
{
    struct dma_buf_sync sync = {.flags = flags};
    return call(fd, DMA_BUF_IOCTL_SYNC, &sync);
}
static uint64_t nanoseconds(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) < 0) return 0;
    return (uint64_t)value.tv_sec * 1000000000ULL + (unsigned long)value.tv_nsec;
}
static int wait_flip(int fd, uint64_t cookie, uint32_t crtc, uint64_t deadline)
{
    unsigned reads = 0;
    while (!stopped && nanoseconds() < deadline && reads < 32) {
        struct pollfd watched = {.fd = fd, .events = POLLIN};
        int ready = poll(&watched,1,20);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || watched.revents & (POLLERR|POLLHUP|POLLNVAL)) { errno=EIO; return 0; }
        if (!ready) continue;
        unsigned char events[4096]; ssize_t count = read(fd,events,sizeof(events));
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (count <= 0) { errno=EIO; return 0; }
        ++reads;
        enum cf_drm_flip_event_result match = cf_drm_match_flip(events, (size_t)count, cookie, crtc);
        if (match == CF_DRM_FLIP_INVALID) { errno=EPROTO; return 0; }
        if (match == CF_DRM_FLIP_MATCH) return 1;
    }
    errno=ETIMEDOUT; return 0;
}
static int dequeue_until(CFDmabufQueue *queue, struct v4l2_buffer *frame, uint64_t deadline)
{
    while (!stopped && nanoseconds() < deadline) {
        struct pollfd watched = {.fd=queue->video_fd,.events=POLLIN};
        int ready=poll(&watched,1,20);
        if (ready<0 && errno==EINTR) continue;
        if (ready<0 || watched.revents&(POLLERR|POLLHUP|POLLNVAL)) {errno=EIO;return 0;}
        if (ready && cf_v4l2_dmabuf_dequeue(queue,frame)==0) return 1;
        if (ready && errno!=EAGAIN && errno!=EINTR) return 0;
    }
    errno=ETIMEDOUT;return 0;
}
static uint64_t capture_timestamp_ns(const struct v4l2_buffer *frame)
{
    if ((frame->flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) != V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC ||
        frame->timestamp.tv_sec<0 || frame->timestamp.tv_usec<0 || frame->timestamp.tv_usec>=1000000) return 0;
    return (uint64_t)frame->timestamp.tv_sec*1000000000ULL+(uint64_t)frame->timestamp.tv_usec*1000u;
}
static int finite_stream(int drm,CFDmabufQueue *queue,Buffer *buffers,unsigned width,unsigned height,
                         Scanout *scanout,PixelProof *proof,unsigned *dequeued,unsigned refresh_millihz,
                         unsigned window_ms,unsigned maximum_events)
{
    enum {QUEUED=1,HELD,DISPLAYED,PENDING};
    unsigned ownership[COUNT]={QUEUED,QUEUED,QUEUED}, active=UINT_MAX;
    unsigned completed=0,retired=0,sampled=0,sequence_gaps=0,late_capture=0,late_flip=0;
    unsigned warmup=0,startup_duplicates=0,sequence_duplicates=0;
    uint64_t start=0,end=0,previous_flip=0,previous_capture=0,pending_cookie=0;
    uint32_t previous_sequence=0;
    unsigned period_rate=refresh_millihz ? refresh_millihz : 60000;
    uint64_t period=1000000000000ULL/period_rate;
    uint64_t window_ns=(uint64_t)window_ms*1000000ULL;
    const char *reason="setup";int ok=0;
    struct v4l2_buffer first;
    int flags=fcntl(drm,F_GETFL);
    if (flags<0 || fcntl(drm,F_SETFL,flags|O_NONBLOCK)<0) {reason="nonblocking_drm";goto finish;}
    if (!dequeue_until(queue,&first,nanoseconds()+3000000000ULL) || (first.flags&V4L2_BUF_FLAG_ERROR)) {reason="first_frame";goto finish;}
    ++*dequeued;active=first.index;ownership[active]=HELD;
    if (sync_cpu(buffers[active].prime,DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ)<0) {reason="first_cpu_begin";goto finish;}
    *proof=pixels(buffers[active].drm_map,buffers[active].prime_map,width,height,buffers[active].pitch);
    if (sync_cpu(buffers[active].prime,DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ)<0 || !proof->passed) {reason="first_pixels";goto finish;}
    if (!show_owned(drm,scanout,buffers[active].fb)) {reason="initial_modeset";goto finish;}
    ownership[active]=DISPLAYED;previous_sequence=first.sequence;previous_capture=capture_timestamp_ns(&first);
    if (!previous_capture) {reason="capture_clock_unknown";errno=EPROTO;goto finish;}
    uint64_t deadline=nanoseconds()+2000000000ULL;
    reason="warmup_timeout";
    while (!stopped && completed<maximum_events && nanoseconds()<deadline) {
        struct v4l2_buffer frame;
        if (!dequeue_until(queue,&frame,deadline)) {
            if (!stopped && nanoseconds()>=deadline) break;
            reason="capture_wait";goto finish;
        }
        if ((frame.flags&V4L2_BUF_FLAG_ERROR) || ownership[frame.index]!=QUEUED || frame.index==active) {reason="capture_ownership";errno=EPROTO;goto finish;}
        ++*dequeued;unsigned next=frame.index;ownership[next]=HELD;
        uint32_t delta=frame.sequence-previous_sequence;
        uint64_t timestamp=capture_timestamp_ns(&frame);
        if (delta>100000 || !timestamp || timestamp<previous_capture) {reason="capture_sequence_clock";errno=EPROTO;goto finish;}
        if (start) {
            if (!delta) ++sequence_duplicates;
            else sequence_gaps+=delta-1u;
            if (timestamp-previous_capture>period+period/2u) ++late_capture;
        } else if (!delta) ++startup_duplicates;
        previous_sequence=frame.sequence;previous_capture=timestamp;
        if (sync_cpu(buffers[next].prime,DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ)<0) {reason="steady_cpu_begin";goto finish;}
        PixelProof current=pixels_checked(buffers[next].drm_map,buffers[next].prime_map,width,height,buffers[next].pitch,0);
        if (sync_cpu(buffers[next].prime,DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ)<0 || !current.passed) {reason="steady_sampled_pixels";goto finish;}
        if (start) ++sampled;
        if (nanoseconds()>=deadline) break;
        pending_cookie=0xcf52000000000000ULL+(uint64_t)completed+warmup+1u;
        struct drm_mode_crtc_page_flip flip={.crtc_id=scanout->saved.crtc_id,.fb_id=buffers[next].fb,
                                             .flags=DRM_MODE_PAGE_FLIP_EVENT,.user_data=pending_cookie};
        if (call(drm,DRM_IOCTL_MODE_PAGE_FLIP,&flip)<0) {reason="page_flip_unsupported_or_failed";goto finish;}
        ownership[next]=PENDING;
        // A short extension permits safe retirement/cleanup at the budget edge;
        // completions after the measurement window are not counted as throughput.
        uint64_t event_deadline=nanoseconds()+1000000000ULL;
        if (!wait_flip(drm,pending_cookie,scanout->saved.crtc_id,event_deadline)) {reason="flip_completion_missing_or_invalid";goto finish;}
        pending_cookie=0;
        if (ownership[active]!=DISPLAYED || ownership[next]!=PENDING) {reason="retirement_ownership";errno=EPROTO;goto finish;}
        unsigned old=active;ownership[old]=HELD;active=next;ownership[active]=DISPLAYED;
        ++scanout->commits;uint64_t received=nanoseconds();
        if (received>deadline) break;
        int measured_flip=start!=0;
        if (!start) {
            ++warmup;
            if (warmup==3) {
                start=received;deadline=start+window_ns;reason="duration";
                printf("CFREVERSE STREAM_READY {\"width\":%u,\"height\":%u,\"warmup_completions\":3,\"max_ms\":%u,\"max_flip_events\":%u,\"physical_tv\":false}\n",width,height,window_ms,maximum_events);
            }
        } else {
            ++completed;
            if (previous_flip && received-previous_flip>period) ++late_flip;
            previous_flip=received;
        }
        if (cf_v4l2_dmabuf_enqueue(queue,old)<0) {reason="retired_buffer_requeue";goto finish;}
        ownership[old]=QUEUED;if (measured_flip) ++retired;
    }
    if (stopped) {reason="interrupted";errno=EINTR;goto finish;}
    if (!start) {reason="warmup_timeout";errno=ETIMEDOUT;goto finish;}
    if (completed==maximum_events) reason="frame_limit";
    ok=completed>=2;
    if (!ok) {reason="insufficient_completion_samples";errno=ENODATA;}
finish:
    end=nanoseconds();
    uint64_t measured=start && end>start ? end-start : 0;
    if (measured>window_ns) measured=window_ns;
    printf("CFREVERSE STREAM_RESULT {\"passed\":%s,\"reason\":\"%s\",\"width\":%u,\"height\":%u,\"elapsed_ns\":%llu,\"flip_complete_events\":%u,\"drm_flip_completions_per_second\":%.5f,\"warmup_completions\":%u,\"startup_sequence_duplicates\":%u,\"retired_buffer_requeues\":%u,\"steady_frames_sampled\":%u,\"v4l2_sequence_gaps\":%u,\"v4l2_sequence_duplicates\":%u,\"capture_intervals_over_1_5_period\":%u,\"flip_intervals_over_period\":%u,\"expected_period_ns\":%llu,\"pending_cookie_on_exit\":%s,\"max_window_ms\":%u,\"max_flip_events\":%u,\"initial_modeset_excluded\":true,\"timed_pixel_sampling_included\":true,\"physical_present_fence\":false,\"physical_tv\":false}\n",
           ok ? "true":"false",reason,width,height,(unsigned long long)measured,completed,
           measured ? (double)completed*1000000000.0/(double)measured : 0,warmup,startup_duplicates,retired,sampled,sequence_gaps,sequence_duplicates,late_capture,late_flip,
           (unsigned long long)period,pending_cookie ? "true":"false",window_ms,maximum_events);
    return ok;
}
static unsigned test_dmabuf_queue(void)
{
    unsigned checks = 0;
    CFDmabufQueue queue = {
        .video_fd = -1, .count = 2, .queued = 1, .minimum_payload = 128,
        .requested = true, .streaming = true, .buffers = {{5, 256}, {6, 256}}
    };
    const struct v4l2_buffer good = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_DMABUF,
        .m.fd = 5, .length = 256, .bytesused = 128
    };
    if (!cf_v4l2_dmabuf_valid_frame(&queue, &good)) return 0;
    ++checks;
    struct v4l2_buffer bad = good;
    bad.index = UINT_MAX;
    if (cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;
    bad.index = 1; bad.m.fd = 6;
    if (cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;
    bad.index = 0;
    if (cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;
    bad = good; bad.length = 257;
    if (cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;
    bad = good; bad.bytesused = 127;
    if (cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;
    bad.flags = V4L2_BUF_FLAG_ERROR;
    if (!cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;
    bad.bytesused = 257;
    if (cf_v4l2_dmabuf_valid_frame(&queue, &bad)) return 0;
    ++checks;

    if (cf_v4l2_dmabuf_enqueue(&queue, 0) != -1 || errno != EBUSY || queue.queued != 1)
        return 0;
    ++checks;
    struct v4l2_buffer output = {.index = UINT_MAX};
    /* No open device: a deliberately invalid fd exercises syscall failure. */
    if (cf_v4l2_dmabuf_dequeue(&queue, &output) != -1 || errno != EBADF ||
        !queue.faulted || queue.queued != 1 || output.index != UINT_MAX)
        return 0;
    ++checks;
    if (cf_v4l2_dmabuf_enqueue(&queue, 1) != -1 || errno != EPROTO)
        return 0;
    ++checks;
    if (cf_v4l2_dmabuf_release(&queue) != -1 || errno != EBADF ||
        !queue.requested || !queue.streaming || queue.queued != 1)
        return 0;
    ++checks;
    return checks;
}

static int self_test(void)
{
    unsigned char a[64u * 36u * 4u], b[sizeof(a)];
    const unsigned char bars[8][3] = {{191,191,191},{0,191,191},{191,191,0},{0,191,0},
                                     {191,0,191},{0,0,191},{191,0,0},{0,0,0}};
    unsigned checks = 0;
    if (DRM_FORMAT_XRGB8888 != V4L2_PIX_FMT_XBGR32) return 1;
    ++checks;
    memset(a, 0x1b, sizeof(a)); memcpy(b, a, sizeof(a));
    if (pixels(a,b,64,36,256).passed) return 1;
    ++checks;
    for (unsigned y = 0; y < 36; ++y) for (unsigned x = 0; x < 64; ++x) {
        unsigned char *p = a + (y * 64u + x) * 4u;
        memcpy(p, bars[x / 8u], 3); p[3] = 0;
    }
    memcpy(b,a,sizeof(a));
    PixelProof proof = pixels(a,b,64,36,256);
    if (!proof.passed || proof.samples != 576 || proof.color_bins < 6) return 1;
    ++checks;
    b[0] ^= 1;
    if (pixels(a,b,64,36,256).passed) return 1;
    ++checks;
    if (pixels(a,b,64,36,32).passed) return 1;
    ++checks;
    struct drm_event_vblank event={0};
    event.base.type=DRM_EVENT_FLIP_COMPLETE;event.base.length=sizeof(event);event.user_data=17;event.crtc_id=8;
    if (cf_drm_match_flip(&event, sizeof(event), 17, 8) != CF_DRM_FLIP_MATCH) return 1;
    ++checks;
    if (cf_drm_match_flip(&event, sizeof(event), 18, 8) != CF_DRM_FLIP_INVALID ||
        cf_drm_match_flip(&event, sizeof(event), 17, 9) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    if (cf_drm_match_flip(&event, sizeof(event) - 1, 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    event.base.length=7;
    if (cf_drm_match_flip(&event, sizeof(event), 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    event.base.length=sizeof(event);
    struct drm_event_vblank duplicate[2]={event,event};
    if (cf_drm_match_flip(duplicate, sizeof(duplicate), 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    event.base.type=DRM_EVENT_VBLANK;
    if (cf_drm_match_flip(&event, sizeof(event), 17, 8) != CF_DRM_FLIP_ABSENT) return 1;
    ++checks;
    const struct drm_event_crtc_sequence sequence = {
        .base = {.type = DRM_EVENT_CRTC_SEQUENCE, .length = sizeof(sequence)},
        .user_data = 19
    };
    const struct drm_event opaque = {.type = 0x80000000U, .length = sizeof(opaque)};
    const struct {
        struct drm_event_vblank vblank, flip;
        struct drm_event_crtc_sequence sequence;
        struct drm_event unknown;
    } mixed = {event, duplicate[0], sequence, opaque};
    union {
        uint64_t alignment;
        unsigned char bytes[sizeof(mixed) + 1];
    } unaligned;
    memcpy(unaligned.bytes + 1, &mixed, sizeof(mixed));
    if (cf_drm_match_flip(unaligned.bytes + 1, sizeof(mixed), 17, 8) != CF_DRM_FLIP_MATCH ||
        memcmp(unaligned.bytes + 1, &mixed, sizeof(mixed)) != 0) return 1;
    ++checks;
    if (cf_drm_match_flip(&mixed, sizeof(mixed) - 1, 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    event.base.length = sizeof(event.base);
    if (cf_drm_match_flip(&event, sizeof(event.base), 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    struct drm_event bad_sequence = sequence.base;
    bad_sequence.length = sizeof(bad_sequence);
    if (cf_drm_match_flip(&bad_sequence, sizeof(bad_sequence), 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    if (cf_drm_match_flip(NULL, 0, 17, 8) != CF_DRM_FLIP_ABSENT ||
        cf_drm_match_flip(NULL, sizeof(event), 17, 8) != CF_DRM_FLIP_INVALID) return 1;
    ++checks;
    unsigned queue_checks = test_dmabuf_queue();
    if (!queue_checks) return 1;
    checks += queue_checks;
    printf("CFREVERSE SELFTEST {\"passed\":true,\"checks\":%u,\"device_access\":false}\n", checks);
    return 0;
}
static int probe(int show, unsigned requested_height, int query_only, int stream)
{
    Buffer buffers[COUNT]; memset(buffers, 0, sizeof(buffers));
    for (unsigned i = 0; i < COUNT; ++i) buffers[i].prime = -1;
    int drm = -1, video = -1, result = 1, saved_error = 0;
    unsigned created = 0, exported = 0, queued = 0, dequeued = 0;
    int stream_completed = 0;
    const char *stage = "virtual_guard";
    PixelProof proof = {0}; int clean = 1;
    Scanout scanout = {0};
    Timings timings = {0};
    CFDmabufQueue capture_queue = {0};
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    struct v4l2_format format = {0};
#define STEP(name, expression) do { stage = name; errno = 0; if (!(expression)) { saved_error = errno; goto done; } \
    printf("CFREVERSE STAGE %s ok=1\n", stage); fflush(stdout); } while (0)
    STEP("virtual_guard", virtual_guard(show));
    if (stream) STEP("finite_stream_guard", stream_guard());
    signal(SIGALRM, stop_requested); signal(SIGTERM, stop_requested); signal(SIGINT, stop_requested); alarm(stream==2 ? 80 : stream ? 20 : requested_height ? 15 : 8);
    STEP("open_drm", (drm = open("/dev/dri/card0", O_RDWR | O_CLOEXEC)) >= 0);
    char driver[64] = {0}; struct drm_version version = {0};
    version.name = driver; version.name_len = sizeof(driver) - 1;
    STEP("virtio_gpu_identity", call(drm, DRM_IOCTL_VERSION, &version) == 0 &&
         version.name_len == strlen("virtio_gpu") && !memcmp(driver, "virtio_gpu", strlen("virtio_gpu")));
    struct drm_get_cap cap = {.capability = DRM_CAP_DUMB_BUFFER};
    STEP("dumb_capability", call(drm, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 1);
    cap.capability = DRM_CAP_PRIME; cap.value = 0;
    STEP("prime_export_capability", call(drm, DRM_IOCTL_GET_CAP, &cap) == 0 && (cap.value & DRM_PRIME_CAP_EXPORT));
    STEP("open_video", (video = open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC)) >= 0);
    struct v4l2_capability device = {0};
    STEP("vivid_identity", call(video, VIDIOC_QUERYCAP, &device) == 0 && !strcmp((const char *)device.driver, "vivid"));
    uint32_t caps = device.capabilities & V4L2_CAP_DEVICE_CAPS ? device.device_caps : device.capabilities;
    STEP("single_planar_streaming", (caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING));
    struct v4l2_fmtdesc desc = {0}; int found = 0;
    desc.type = type;
    for (desc.index = 0; desc.index < 256; ++desc.index) {
        if (call(video, VIDIOC_ENUM_FMT, &desc) < 0) break;
        if (desc.pixelformat == V4L2_PIX_FMT_XBGR32) { found = 1; break; }
    }
    STEP("xr24_capture_format", found);
    format.type = type;
    STEP("get_capture_geometry", call(video, VIDIOC_G_FMT, &format) == 0 && format.fmt.pix.width >= 64 &&
         format.fmt.pix.width <= 1920 && format.fmt.pix.height >= 64 && format.fmt.pix.height <= 1080);
    unsigned width = format.fmt.pix.width, height = format.fmt.pix.height;
    if (query_only || requested_height) {
        timings.original_format = format;
        STEP("query_advertised_dv_timings", query_timings(video, &timings));
    }
    if (query_only) {
        STEP("query_virtual_scanout_modes", prepare_scanout(drm, 64, 64, 0, &scanout));
        result = 0; stage = "queries_complete"; goto done;
    }
    if (requested_height) {
        width = requested_height == 1080 ? 1920 : 3840; height = requested_height;
        if (!(requested_height == 1080 ? timings.hd_found : timings.uhd_found)) { errno = ENOTSUP; stage = "requested_timing_not_advertised"; saved_error = errno; goto done; }
    }
    if (show) STEP("snapshot_single_virtual_scanout", prepare_scanout(drm, width, height, requested_height != 0, &scanout));
    if (requested_height) {
        struct v4l2_dv_timings wanted = requested_height == 1080 ? timings.hd : timings.uhd, readback = {0};
        timings.touched = 1; // Restore even if a failed ioctl might have applied.
        STEP("set_advertised_dv_timing", call(video, VIDIOC_S_DV_TIMINGS, &wanted) == 0);
        STEP("requested_timing_readback", call(video, VIDIOC_G_DV_TIMINGS, &readback) == 0 && timings_equal(&readback, &wanted));
        format.fmt.pix.width = width; format.fmt.pix.height = height;
        printf("CFREVERSE INPUT_TIMING {\"width\":%u,\"height\":%u,\"refresh_millihz\":%u,\"physical_input\":false}\n",
               width,height,timing_refresh_millihz(&readback));
    }
    unsigned fb_width = show ? scanout.mode.hdisplay : width;
    unsigned fb_height = show ? scanout.mode.vdisplay : height;
    for (unsigned i = 0; i < COUNT; ++i) {
        struct drm_mode_create_dumb create = {.width = fb_width, .height = fb_height, .bpp = 32};
        STEP("create_owned_dumb", call(drm, DRM_IOCTL_MODE_CREATE_DUMB, &create) == 0);
        buffers[i].handle = create.handle; buffers[i].pitch = create.pitch; buffers[i].size = create.size; ++created;
        STEP("dumb_geometry", create.handle && create.pitch >= fb_width * 4u && create.size <= MAX_SIZE &&
             create.size >= (uint64_t)create.pitch * fb_height && (!i || (create.pitch == buffers[0].pitch && create.size == buffers[0].size)));
        struct drm_prime_handle prime = {.handle = create.handle, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1};
        STEP("export_owned_prime", call(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0 && prime.fd >= 0);
        buffers[i].prime = prime.fd; ++exported;
        struct drm_mode_map_dumb mapping = {.handle = create.handle};
        STEP("map_owned_dumb_offset", call(drm, DRM_IOCTL_MODE_MAP_DUMB, &mapping) == 0 && mapping.offset <= INT64_MAX);
        buffers[i].drm_map = mmap(NULL, (size_t)create.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm, (off_t)mapping.offset);
        STEP("map_owned_dumb", buffers[i].drm_map != MAP_FAILED);
        buffers[i].prime_map = mmap(NULL, (size_t)create.size, PROT_READ | PROT_WRITE, MAP_SHARED, prime.fd, 0);
        STEP("map_exported_alias", buffers[i].prime_map != MAP_FAILED);
        STEP("initialize_cpu_begin", sync_cpu(prime.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW) == 0);
        memset(buffers[i].drm_map, 0x1b, (size_t)create.size);
        STEP("initial_alias_equal", !memcmp(buffers[i].drm_map, buffers[i].prime_map, (size_t)create.size));
        STEP("initialize_cpu_end", sync_cpu(prime.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW) == 0);
        struct drm_mode_fb_cmd2 fb = {.width = fb_width, .height = fb_height, .pixel_format = DRM_FORMAT_XRGB8888};
        fb.handles[0] = create.handle; fb.pitches[0] = create.pitch;
        STEP("register_owned_xr24_fb", call(drm, DRM_IOCTL_MODE_ADDFB2, &fb) == 0 && fb.fb_id);
        buffers[i].fb = fb.fb_id;
    }
    format.fmt.pix.pixelformat = V4L2_PIX_FMT_XBGR32;
    format.fmt.pix.field = V4L2_FIELD_NONE;
    format.fmt.pix.bytesperline = buffers[0].pitch;
    format.fmt.pix.sizeimage = buffers[0].pitch * height;
    STEP("set_matching_capture_format", call(video, VIDIOC_S_FMT, &format) == 0);
    STEP("capture_layout_readback", format.fmt.pix.pixelformat == V4L2_PIX_FMT_XBGR32 &&
         format.fmt.pix.width == width && format.fmt.pix.height == height && format.fmt.pix.field == V4L2_FIELD_NONE &&
         format.fmt.pix.bytesperline == buffers[0].pitch && format.fmt.pix.sizeimage >= buffers[0].pitch * height &&
         format.fmt.pix.sizeimage <= buffers[0].size);
    printf("CFREVERSE LAYOUT {\"width\":%u,\"height\":%u,\"pitch\":%u,\"sizeimage\":%u,\"drm_fourcc\":%u,\"v4l2_fourcc\":%u}\n",
           width,height,buffers[0].pitch,format.fmt.pix.sizeimage,DRM_FORMAT_XRGB8888,V4L2_PIX_FMT_XBGR32);
    CFDmabufBuffer pool[COUNT];
    for (unsigned i = 0; i < COUNT; ++i)
        pool[i] = (CFDmabufBuffer){.fd = buffers[i].prime, .length = (uint32_t)buffers[i].size};
    STEP("request_dmabuf_queue", cf_v4l2_dmabuf_request(&capture_queue, video, pool, COUNT,
                                                        buffers[0].pitch * height) == 0);
    for (unsigned i = 0; i < capture_queue.count; ++i) {
        STEP("queue_exported_dumb", cf_v4l2_dmabuf_enqueue(&capture_queue, i) == 0); ++queued;
    }
    STEP("capture_stream_on", cf_v4l2_dmabuf_start(&capture_queue) == 0);
    if (stream) {
        unsigned rate=timing_refresh_millihz(requested_height==1080 ? &timings.hd : &timings.uhd);
        STEP("finite_flip_completion_stream",finite_stream(drm,&capture_queue,buffers,width,height,&scanout,&proof,&dequeued,rate,
                                                            stream==2 ? 60000u : 5000u,stream==2 ? 3600u : 180u));
        stream_completed=1;
        result=0;stage="stream_complete";goto done;
    }
    for (unsigned iteration = 0; iteration < (show ? queued : 1u); ++iteration) {
    struct v4l2_buffer frame;
    STEP("dequeue_captured_owned_buffer",
         dequeue_until(&capture_queue, &frame, nanoseconds() + 3000000000ULL) &&
         !(frame.flags & V4L2_BUF_FLAG_ERROR)); ++dequeued;
    Buffer *b = &buffers[frame.index];
    STEP("captured_cpu_begin", sync_cpu(b->prime, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ) == 0);
    proof = pixels(b->drm_map, b->prime_map, width, height, b->pitch);
    STEP("captured_cpu_end", sync_cpu(b->prime, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ) == 0);
    STEP("shared_backing_pixel_content", proof.passed);
    if (show) {
        STEP("commit_owned_virtual_scanout", show_owned(drm, &scanout, b->fb));
        printf("CFREVERSE SCANOUT {\"frame\":%u,\"v4l2_sequence\":%u,\"width\":%u,\"height\":%u,\"capture_width\":%u,\"capture_height\":%u,\"pixel_x\":0,\"pixel_y\":0,\"hold_ms\":900,\"physical_tv\":false}\n",
               iteration, frame.sequence, fb_width, fb_height, width, height);
        // Dequeued frames are NEVER requeued while this probe displays them.
        // Thus capture cannot modify the currently scanned-out buffer.
        long long hold = milliseconds() + 900;
        while (!stopped && milliseconds() < hold) {
            struct timespec delay = {.tv_sec = 0, .tv_nsec = 10000000}; nanosleep(&delay, NULL);
        }
        STEP("scanout_hold_not_interrupted", !stopped);
    }
    }
    result = 0; stage = "complete";
done:
    if (stream!=2) alarm(0);
    int capture_stopped = cf_v4l2_dmabuf_release(&capture_queue) == 0;
    if (!capture_stopped) clean = 0;
    // Close capture before releasing shared memory, even on STREAMOFF error.
    if (video >= 0 && capture_stopped && !restore_timings(video, &timings)) clean = 0;
    if (timings.touched) printf("CFREVERSE TIMING_RESTORE {\"restored\":%s,\"physical_tv\":false}\n", timings.restored ? "true" : "false");
    if (video >= 0 && close(video) < 0) clean = 0;
    if (!restore_scanout(drm, &scanout)) clean = 0;
    if (show) printf("CFREVERSE RESTORE {\"attempted\":%s,\"restored\":%s,\"physical_tv\":false}\n",
                      scanout.attempted ? "true" : "false", scanout.restored ? "true" : "false");
    for (unsigned i = 0; i < created; ++i) {
        Buffer *b = &buffers[i];
        if (b->fb && call(drm, DRM_IOCTL_MODE_RMFB, &b->fb) < 0) clean = 0;
        if (b->drm_map && b->drm_map != MAP_FAILED && munmap(b->drm_map, (size_t)b->size) < 0) clean = 0;
        if (b->prime_map && b->prime_map != MAP_FAILED && munmap(b->prime_map, (size_t)b->size) < 0) clean = 0;
        if (b->prime >= 0 && close(b->prime) < 0) clean = 0;
        struct drm_mode_destroy_dumb destroy = {.handle = b->handle};
        if (b->handle && call(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) < 0) clean = 0;
    }
    if (drm >= 0 && close(drm) < 0) clean = 0;
    if (stream==2) alarm(0);
    printf("CFREVERSE RESULT {\"passed\":%s,\"stage\":\"%s\",\"errno\":%d,\"buffers_created\":%u,\"prime_exported\":%u,\"v4l2_queued\":%u,\"dequeued\":%u,\"alias_equal\":%s,\"sampled_pixels\":%u,\"changed_samples\":%u,\"rgb_bins\":%u,\"cleanup_complete\":%s,\"display_committed\":%s,\"scanout_commits\":%u,\"scanout_restored\":%s,\"atomic_test_only\":false,\"performance_measured\":%s,\"test_endpoints_virtual\":true,\"physical_tv\":false}\n",
           !result && clean ? "true" : "false", stage, saved_error, created, exported, queued, dequeued,
           proof.alias_equal ? "true" : "false", proof.samples, proof.changed, proof.color_bins, clean ? "true" : "false",
           scanout.commits ? "true" : "false", scanout.commits, scanout.restored ? "true" : "false",stream_completed ? "true":"false");
    return result || !clean;
#undef STEP
}
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
    if (argc == 2 && !strcmp(argv[1], "--qa-query-modes")) return probe(0,0,1,0);
    if (argc == 2 && !strcmp(argv[1], "--qa-kms-export-vivid-once")) return probe(0,0,0,0);
    if (argc == 2 && !strcmp(argv[1], "--qa-kms-export-vivid-scanout-once")) return probe(1,0,0,0);
    if (argc == 2 && !strcmp(argv[1], "--qa-kms-export-vivid-scanout-1080p-once")) return probe(1,1080,0,0);
    if (argc == 2 && !strcmp(argv[1], "--qa-kms-export-vivid-scanout-2160p-once")) return probe(1,2160,0,0);
    if (argc == 2 && !strcmp(argv[1], "--qa-stream-1080p-5s")) return probe(1,1080,0,1);
    if (argc == 2 && !strcmp(argv[1], "--qa-stream-2160p-5s")) return probe(1,2160,0,1);
    if (argc == 2 && !strcmp(argv[1], "--qa-stream-2160p-60s")) return probe(1,2160,0,2);
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "--info"))) {
        puts("CFREVERSE INFO {\"experimental_qa_only\":true,\"default_device_access\":false,\"tv_compatible\":false,\"format\":\"DRM_XRGB8888_V4L2_XBGR32\"}"); return 0;
    }
    return 2;
}
