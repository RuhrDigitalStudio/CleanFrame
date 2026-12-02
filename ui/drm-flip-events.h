/* SPDX-License-Identifier: MIT */
#ifndef CLEANFRAME_DRM_FLIP_EVENTS_H
#define CLEANFRAME_DRM_FLIP_EVENTS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef __user
#define __user
#endif
#include "../targets/linux-av/qa-drm-uapi-v6.1/drm.h"

enum cf_drm_flip_event_result {
    CF_DRM_FLIP_INVALID = -1,
    CF_DRM_FLIP_ABSENT = 0,
    CF_DRM_FLIP_MATCH = 1
};

/* Check one complete read batch for exactly one pending flip. All bytes stay
 * available for the caller to dispatch other events. Unknown event types only
 * have their common header checked. Use a cookie unique to this DRM fd. */
static inline enum cf_drm_flip_event_result
cf_drm_match_flip(const void *events, size_t length, uint64_t cookie, uint32_t crtc)
{
    if (!events && length)
        return CF_DRM_FLIP_INVALID;
    const unsigned char *cursor = events;
    enum cf_drm_flip_event_result result = CF_DRM_FLIP_ABSENT;
    while (length) {
        struct drm_event header;
        if (length < sizeof(header))
            return CF_DRM_FLIP_INVALID;
        memcpy(&header, cursor, sizeof(header));
        if (header.length < sizeof(header) || header.length > length)
            return CF_DRM_FLIP_INVALID;

        switch (header.type) {
        case DRM_EVENT_FLIP_COMPLETE: {
            struct drm_event_vblank event;
            if (header.length != sizeof(event) || result == CF_DRM_FLIP_MATCH)
                return CF_DRM_FLIP_INVALID;
            memcpy(&event, cursor, sizeof(event));
            if (event.user_data != cookie || event.crtc_id != crtc)
                return CF_DRM_FLIP_INVALID;
            result = CF_DRM_FLIP_MATCH;
            break;
        }
        case DRM_EVENT_VBLANK:
            if (header.length != sizeof(struct drm_event_vblank))
                return CF_DRM_FLIP_INVALID;
            break;
        case DRM_EVENT_CRTC_SEQUENCE:
            if (header.length != sizeof(struct drm_event_crtc_sequence))
                return CF_DRM_FLIP_INVALID;
            break;
        default:
            break;
        }
        cursor += header.length;
        length -= header.length;
    }
    return result;
}

#endif
