/* SPDX-License-Identifier: MIT */
#ifndef CF_IEC958_RELAY_H
#define CF_IEC958_RELAY_H
#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#define CF_IEC958_CHANNELS 2u
#define CF_IEC958_FRAME_BYTES 8u
#define CF_IEC958_PERIOD 256u
#define CF_IEC958_BUFFER 1024u
typedef struct {
    const char *capture, *playback;
    unsigned rate;
} CFIec958Config;
/* No aliases, card names, plughw, configuration snippets or default device. */
int cf_iec958_device(const char *text, unsigned *card, unsigned *device, unsigned *subdevice);
int cf_iec958_validate(const CFIec958Config *config);

/* Injectable byte-copy boundary. Production adapter checks both actual ALSA
 * states on every iteration; wait is bounded50ms. Frames are always8 bytes.
 * Negative read/write/wait/verify errors stop immediately. No recovery hook. */
typedef struct {
    void *context;
    int (*verify)(void *context);
    long (*read_frames)(void *context, void *bytes, unsigned frames);
    long (*write_frames)(void *context, const void *bytes, unsigned frames);
    int (*wait)(void *context, int playback);
    void (*progress)(void *context, uint64_t frames);
} CFIec958IO;
int cf_iec958_copy(const CFIec958IO *io, volatile sig_atomic_t *stop, uint64_t *frames);
/* Open only explicitly selected hardware, configure/read back exact parameters,
 * run copy, drop/close both on every exit. Never recover, drain, pad or resample. */
int cf_iec958_relay(const CFIec958Config *config, volatile sig_atomic_t *stop);
#endif
