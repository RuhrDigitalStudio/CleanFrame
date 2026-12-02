/* SPDX-License-Identifier: MIT */
#ifndef CLEANFRAME_V4L2_DMABUF_QUEUE_H
#define CLEANFRAME_V4L2_DMABUF_QUEUE_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <time.h>
#include <linux/videodev2.h>

#define CF_DMABUF_QUEUE_MAX 8u

typedef struct {
    int fd;
    uint32_t length;
} CFDmabufBuffer;

typedef struct {
    int video_fd;
    unsigned count;
    uint32_t queued, minimum_payload;
    bool requested, streaming, faulted;
    CFDmabufBuffer buffers[CF_DMABUF_QUEUE_MAX];
} CFDmabufQueue;

/* Initialize the queue with {0}. The caller retains the exclusively used
 * nonblocking video fd, its configured single-planar format, and the distinct
 * external DMA-BUF objects until release succeeds. All calls return 0 or -1
 * with errno. Keep the queue available for release after any failure. */
static inline int
cf_v4l2_dmabuf_request(CFDmabufQueue *queue, int video_fd,
                      const CFDmabufBuffer *buffers, unsigned count,
                      uint32_t minimum_payload)
{
    if (!queue || !buffers || video_fd < 0 || count < 2 ||
        count > CF_DMABUF_QUEUE_MAX || !minimum_payload) {
        errno = EINVAL;
        return -1;
    }
    if (queue->requested) {
        errno = EBUSY;
        return -1;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (buffers[i].fd < 0 || buffers[i].fd == video_fd ||
            buffers[i].length < minimum_payload) {
            errno = EINVAL;
            return -1;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (buffers[i].fd == buffers[j].fd) {
                errno = EINVAL;
                return -1;
            }
        }
    }
    int flags = fcntl(video_fd, F_GETFL);
    if (flags < 0)
        return -1;
    if (!(flags & O_NONBLOCK) || (flags & O_ACCMODE) != O_RDWR) {
        errno = EINVAL;
        return -1;
    }
    struct v4l2_requestbuffers request = {
        .count = count, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_DMABUF
    };
    if (ioctl(video_fd, VIDIOC_REQBUFS, &request) < 0)
        return -1;
    queue->video_fd = video_fd;
    queue->requested = true;
    if (request.count < 2 || request.count > count) {
        errno = ENOBUFS;
        return -1;
    }
    queue->count = request.count;
    queue->minimum_payload = minimum_payload;
    for (unsigned i = 0; i < queue->count; ++i)
        queue->buffers[i] = buffers[i];
    return 0;
}

/* Submit only owned indices that the capture driver no longer holds. The
 * caller must also prove that display/DMA readers have retired that buffer. */
static inline int cf_v4l2_dmabuf_enqueue(CFDmabufQueue *queue, unsigned index)
{
    if (!queue || !queue->requested || index >= queue->count) {
        errno = EINVAL;
        return -1;
    }
    if (queue->faulted) {
        errno = EPROTO;
        return -1;
    }
    uint32_t bit = 1u << index;
    if (queue->queued & bit) {
        errno = EBUSY;
        return -1;
    }
    struct v4l2_buffer buffer = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_DMABUF,
        .index = index, .m.fd = queue->buffers[index].fd,
        .length = queue->buffers[index].length
    };
    if (ioctl(queue->video_fd, VIDIOC_QBUF, &buffer) < 0)
        return -1;
    queue->queued |= bit;
    return 0;
}

static inline int cf_v4l2_dmabuf_start(CFDmabufQueue *queue)
{
    if (!queue || !queue->requested || !queue->queued || queue->streaming || queue->faulted) {
        errno = EINVAL;
        return -1;
    }
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(queue->video_fd, VIDIOC_STREAMON, &type) < 0)
        return -1;
    queue->streaming = true;
    return 0;
}

static inline bool
cf_v4l2_dmabuf_valid_frame(const CFDmabufQueue *queue, const struct v4l2_buffer *frame)
{
    if (frame->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || frame->memory != V4L2_MEMORY_DMABUF ||
        frame->index >= queue->count || !(queue->queued & (1u << frame->index)))
        return false;
    const CFDmabufBuffer *buffer = &queue->buffers[frame->index];
    return frame->m.fd == buffer->fd && frame->length >= queue->minimum_payload &&
        frame->length <= buffer->length && frame->bytesused <= frame->length &&
        (frame->bytesused >= queue->minimum_payload || (frame->flags & V4L2_BUF_FLAG_ERROR));
}

/* Returns only an identified dequeued buffer. The caller checks FLAG_ERROR
 * before using its payload. A fatal driver error can hide a dequeued index,
 * so a faulted queue requires release before any further exchange. */
static inline int cf_v4l2_dmabuf_dequeue(CFDmabufQueue *queue, struct v4l2_buffer *frame)
{
    if (!queue || !frame || !queue->streaming) {
        errno = EINVAL;
        return -1;
    }
    if (queue->faulted) {
        errno = EPROTO;
        return -1;
    }
    struct v4l2_buffer pulled = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_DMABUF
    };
    if (ioctl(queue->video_fd, VIDIOC_DQBUF, &pulled) < 0) {
        if (errno != EAGAIN && errno != EINTR)
            queue->faulted = true;
        return -1;
    }
    if (!cf_v4l2_dmabuf_valid_frame(queue, &pulled)) {
        queue->faulted = true;
        errno = EPROTO;
        return -1;
    }
    queue->queued &= ~(1u << pulled.index);
    *frame = pulled;
    return 0;
}

/* Stop capture and drop the queue's imports. On failure keep remaining
 * ownership for retry. The caller owns close of the video and DMA-BUF fds
 * and independently retires display references before freeing the pool. */
static inline int cf_v4l2_dmabuf_release(CFDmabufQueue *queue)
{
    if (!queue || !queue->requested)
        return 0;
    if (queue->streaming || queue->queued) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(queue->video_fd, VIDIOC_STREAMOFF, &type) < 0)
            return -1;
        queue->streaming = false;
        queue->queued = 0;
    }
    struct v4l2_requestbuffers clear = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_DMABUF
    };
    if (ioctl(queue->video_fd, VIDIOC_REQBUFS, &clear) < 0)
        return -1;
    *queue = (CFDmabufQueue){0};
    return 0;
}

#endif
