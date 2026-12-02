/* SPDX-License-Identifier: MIT
 * Explicit IEC958 subframe transport, not a codec/transcoder or eARC driver.
 * No auto-conversion, silence synthesis, frame skipping or XRUN recovery.
 */
#define _POSIX_C_SOURCE 200809L
#include "iec958-relay.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int component_number(const char **cursor, unsigned *value)
{
    const char *p = *cursor;
    if (*p < '0' || *p > '9') return -EINVAL;
    unsigned n = 0;
    while (*p >= '0' && *p <= '9') {
        if (n > (65535u - (unsigned)(*p - '0')) / 10u) return -EINVAL;
        n = n * 10u + (unsigned)(*p++ - '0');
    }
    *value = n; *cursor = p; return 0;
}

int cf_iec958_device(const char *text, unsigned *card, unsigned *device, unsigned *subdevice)
{
    if (!text || !card || !device || !subdevice || strncmp(text, "hw:", 3)) return -EINVAL;
    const char *p = text + 3;
    unsigned c, d, s = 0;
    if (component_number(&p, &c) || *p++ != ',' || component_number(&p, &d)) return -EINVAL;
    if (*p == ',') { ++p; if (component_number(&p, &s)) return -EINVAL; }
    if (*p) return -EINVAL;
    *card = c; *device = d; *subdevice = s; return 0;
}

int cf_iec958_validate(const CFIec958Config *config)
{
    unsigned a, b, c;
    if (!config || cf_iec958_device(config->capture, &a, &b, &c) ||
        cf_iec958_device(config->playback, &a, &b, &c)) return -EINVAL;
    switch (config->rate) {
    case 32000: case 44100: case 48000: case 88200: case 96000: case 176400: case 192000: return 0;
    default: return -EINVAL;
    }
}

int cf_iec958_copy(const CFIec958IO *io, volatile sig_atomic_t *stop, uint64_t *frames)
{
    if (!io || !stop || !frames || !io->verify || !io->read_frames || !io->write_frames || !io->wait)
        return -EINVAL;
    unsigned char bytes[CF_IEC958_PERIOD * CF_IEC958_FRAME_BYTES];
    *frames = 0;
    while (!*stop) {
        int rc = io->verify(io->context);
        if (rc < 0) return rc;
        if (*stop) break;
        long count = io->read_frames(io->context, bytes, CF_IEC958_PERIOD);
        if (count == -EINTR) continue;
        if (count == -EAGAIN) {
            if (*stop) break;
            rc = io->wait(io->context, 0);
            if (rc < 0 && rc != -EINTR) return rc;
            continue;
        }
        if (count < 0) return (int)count;
        if (!count || count > (long)CF_IEC958_PERIOD) return -EIO;
        unsigned written = 0;
        while (written < (unsigned)count && !*stop) {
            rc = io->verify(io->context);
            if (rc < 0) return rc;
            if (*stop) break;
            long n = io->write_frames(io->context, bytes + written * CF_IEC958_FRAME_BYTES,
                                      (unsigned)count - written);
            if (n == -EINTR) continue;
            if (n == -EAGAIN) {
                if (*stop) break;
                rc = io->wait(io->context, 1);
                if (rc < 0 && rc != -EINTR) return rc;
                continue;
            }
            if (n < 0) return (int)n;
            if (!n || n > count - (long)written) return -EIO;
            written += (unsigned)n; *frames += (uint64_t)n;
            if (io->progress) io->progress(io->context, *frames);
        }
    }
    return 0;
}

#ifndef CF_IEC958_COPY_ONLY
#include <alsa/asoundlib.h>
#include <poll.h>
#include <sys/prctl.h>
#include <unistd.h>

typedef struct {
    snd_pcm_t *capture, *playback;
    unsigned rate;
    uint64_t logged_frames;
} AlsaRelay;

static int configure_pcm(snd_pcm_t **handle, const char *device, snd_pcm_stream_t stream, unsigned rate)
{
    unsigned card, number, subdevice;
    if (cf_iec958_device(device, &card, &number, &subdevice)) return -EINVAL;
    int rc = snd_pcm_open(handle, device, stream, SND_PCM_NONBLOCK |
                          SND_PCM_NO_AUTO_RESAMPLE | SND_PCM_NO_AUTO_CHANNELS |
                          SND_PCM_NO_AUTO_FORMAT | SND_PCM_NO_SOFTVOL);
    if (rc < 0) return rc;
    if (snd_pcm_type(*handle) != SND_PCM_TYPE_HW) return -ENOTSUP;
    snd_pcm_info_t *info;
    snd_pcm_info_alloca(&info);
    if ((rc = snd_pcm_info(*handle, info)) < 0) return rc;
    if (snd_pcm_info_get_card(info) < 0 || (unsigned)snd_pcm_info_get_card(info) != card ||
        snd_pcm_info_get_device(info) != number || snd_pcm_info_get_subdevice(info) != subdevice)
        return -ENODEV;
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    if ((rc = snd_pcm_hw_params_any(*handle, hw)) < 0 ||
        (rc = snd_pcm_hw_params_set_rate_resample(*handle, hw, 0)) < 0 ||
        (rc = snd_pcm_hw_params_set_access(*handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) return rc;
    rc = snd_pcm_hw_params_set_format(*handle, hw, SND_PCM_FORMAT_IEC958_SUBFRAME_LE);
    if (rc < 0) {
        printf("CFHW IEC958_CONFIG_ERROR stream=%s parameter=format result=%d requested=IEC958_SUBFRAME_LE\n",
               stream == SND_PCM_STREAM_CAPTURE ? "capture" : "playback", rc);
        fflush(stdout); return rc;
    }
    if ((rc = snd_pcm_hw_params_set_channels(*handle, hw, CF_IEC958_CHANNELS)) < 0 ||
        (rc = snd_pcm_hw_params_set_rate(*handle, hw, rate, 0)) < 0 ||
        (rc = snd_pcm_hw_params_set_period_size(*handle, hw, CF_IEC958_PERIOD, 0)) < 0 ||
        (rc = snd_pcm_hw_params_set_buffer_size(*handle, hw, CF_IEC958_BUFFER)) < 0 ||
        (rc = snd_pcm_hw_params(*handle, hw)) < 0 ||
        (rc = snd_pcm_hw_params_current(*handle, hw)) < 0) return rc;
    unsigned actual_rate, channels, resample;
    snd_pcm_format_t format;
    snd_pcm_access_t access;
    snd_pcm_uframes_t period, buffer;
    int direction = 0;
    if ((rc = snd_pcm_hw_params_get_rate(hw, &actual_rate, &direction)) < 0 || direction || actual_rate != rate ||
        (rc = snd_pcm_hw_params_get_channels(hw, &channels)) < 0 || channels != CF_IEC958_CHANNELS ||
        (rc = snd_pcm_hw_params_get_format(hw, &format)) < 0 || format != SND_PCM_FORMAT_IEC958_SUBFRAME_LE ||
        (rc = snd_pcm_hw_params_get_access(hw, &access)) < 0 || access != SND_PCM_ACCESS_RW_INTERLEAVED ||
        (rc = snd_pcm_hw_params_get_rate_resample(*handle, hw, &resample)) < 0 || resample ||
        (rc = snd_pcm_hw_params_get_period_size(hw, &period, &direction)) < 0 || direction || period != CF_IEC958_PERIOD ||
        (rc = snd_pcm_hw_params_get_buffer_size(hw, &buffer)) < 0 || buffer != CF_IEC958_BUFFER ||
        snd_pcm_frames_to_bytes(*handle, 1) != CF_IEC958_FRAME_BYTES)
        return rc < 0 ? rc : -ENOTSUP;
    snd_pcm_sw_params_t *sw;
    snd_pcm_sw_params_alloca(&sw);
    if ((rc = snd_pcm_sw_params_current(*handle, sw)) < 0 ||
        (rc = snd_pcm_sw_params_set_avail_min(*handle, sw, CF_IEC958_PERIOD)) < 0 ||
        (rc = snd_pcm_sw_params_set_start_threshold(*handle, sw,
              stream == SND_PCM_STREAM_PLAYBACK ? CF_IEC958_BUFFER / 2 : 1)) < 0 ||
        (rc = snd_pcm_sw_params_set_stop_threshold(*handle, sw, CF_IEC958_BUFFER)) < 0 ||
        (rc = snd_pcm_sw_params_set_silence_threshold(*handle, sw, 0)) < 0 ||
        (rc = snd_pcm_sw_params_set_silence_size(*handle, sw, 0)) < 0 ||
        (rc = snd_pcm_sw_params(*handle, sw)) < 0 ||
        (rc = snd_pcm_prepare(*handle)) < 0) return rc;
    snd_pcm_uframes_t silence_threshold, silence_size;
    if ((rc = snd_pcm_sw_params_current(*handle, sw)) < 0 ||
        (rc = snd_pcm_sw_params_get_silence_threshold(sw, &silence_threshold)) < 0 ||
        (rc = snd_pcm_sw_params_get_silence_size(sw, &silence_size)) < 0 ||
        silence_threshold || silence_size) return rc < 0 ? rc : -ENOTSUP;
    return 0;
}

static int state_error(snd_pcm_t *handle)
{
    snd_pcm_state_t state = snd_pcm_state(handle);
    if (state == SND_PCM_STATE_XRUN) return -EPIPE;
    if (state == SND_PCM_STATE_SUSPENDED) return -ESTRPIPE;
    if (state == SND_PCM_STATE_DISCONNECTED) return -ENODEV;
    return state == SND_PCM_STATE_PREPARED || state == SND_PCM_STATE_RUNNING ? 0 : -EIO;
}
static int verify_streams(void *opaque)
{
    AlsaRelay *relay = opaque;
    int rc = state_error(relay->capture);
    return rc < 0 ? rc : state_error(relay->playback);
}
static long read_frames(void *opaque, void *bytes, unsigned count)
{
    return snd_pcm_readi(((AlsaRelay *)opaque)->capture, bytes, count);
}
static long write_frames(void *opaque, const void *bytes, unsigned count)
{
    return snd_pcm_writei(((AlsaRelay *)opaque)->playback, bytes, count);
}
static int wait_pcm(void *opaque, int playback)
{
    AlsaRelay *relay = opaque;
    snd_pcm_t *handle = playback ? relay->playback : relay->capture;
    struct pollfd fds[16];
    int count = snd_pcm_poll_descriptors_count(handle);
    if (count <= 0 || count > 16) return -ENOTSUP;
    int rc = snd_pcm_poll_descriptors(handle, fds, (unsigned)count);
    if (rc < 0) return rc;
    rc = poll(fds, (nfds_t)count, 50);
    if (rc < 0) return -errno;
    unsigned short revents = 0;
    if (rc && (rc = snd_pcm_poll_descriptors_revents(handle, fds, (unsigned)count, &revents)) < 0) return rc;
    int state = verify_streams(relay);
    if (state < 0) return state;
    return revents & (POLLERR | POLLHUP | POLLNVAL) ? -EIO : 0;
}
static void progress(void *opaque, uint64_t frames)
{
    AlsaRelay *relay = opaque;
    if (!relay->logged_frames || frames - relay->logged_frames >= (uint64_t)relay->rate * 10u) {
        printf("CFHW IEC958_FRAMES frames=%llu bytes=%llu format=IEC958_SUBFRAME_LE\n",
               (unsigned long long)frames, (unsigned long long)(frames * CF_IEC958_FRAME_BYTES));
        fflush(stdout); relay->logged_frames = frames;
    }
}
int cf_iec958_relay(const CFIec958Config *config, volatile sig_atomic_t *stop)
{
    int rc = cf_iec958_validate(config);
    if (rc < 0 || !stop) return rc < 0 ? rc : -EINVAL;
    AlsaRelay relay = {0}; relay.rate = config->rate;
    uint64_t frames = 0;
    const char *stage = "capture_config";
    rc = configure_pcm(&relay.capture, config->capture, SND_PCM_STREAM_CAPTURE, config->rate);
    if (rc < 0) goto cleanup;
    stage = "playback_config";
    rc = configure_pcm(&relay.playback, config->playback, SND_PCM_STREAM_PLAYBACK, config->rate);
    if (rc < 0) goto cleanup;
    if (*stop) { rc = 0; stage = "signal"; goto cleanup; }
    stage = "capture_start";
    if ((rc = snd_pcm_start(relay.capture)) < 0) goto cleanup;
    printf("CFHW IEC958_READY rate=%u channels=2 format=IEC958_SUBFRAME_LE frame_bytes=8 resample=0\n", config->rate);
    fflush(stdout);
    CFIec958IO io = {&relay, verify_streams, read_frames, write_frames, wait_pcm, progress};
    stage = "copy";
    rc = cf_iec958_copy(&io, stop, &frames);
    if (*stop && !rc) stage = "signal";
cleanup:
    /* No drain, restart or recover: pending bytes are discarded only at stop. */
    if (relay.capture) { snd_pcm_drop(relay.capture); snd_pcm_close(relay.capture); }
    if (relay.playback) { snd_pcm_drop(relay.playback); snd_pcm_close(relay.playback); }
    printf("CFHW IEC958_STOP reason=%s result=%d frames=%llu\n", stage, rc, (unsigned long long)frames);
    fflush(stdout);
    return rc;
}

#ifndef CF_IEC958_NO_MAIN
static volatile sig_atomic_t stopped;
static void signal_stop(int signal_number) { (void)signal_number; stopped = 1; }
int main(int argc, char **argv)
{
    CFIec958Config config = {0}; unsigned seen = 0;
    if (argc != 9) goto usage;
    for (int i = 1; i < argc; i += 2) {
        unsigned flag;
        if (!strcmp(argv[i], "--capture")) { flag = 1; config.capture = argv[i + 1]; }
        else if (!strcmp(argv[i], "--playback")) { flag = 2; config.playback = argv[i + 1]; }
        else if (!strcmp(argv[i], "--format")) {
            flag = 4; if (strcmp(argv[i + 1], "IEC958_SUBFRAME_LE")) goto usage;
        } else if (!strcmp(argv[i], "--rate")) {
            flag = 8; char *end; errno = 0;
            if (!argv[i + 1][0] || strspn(argv[i + 1], "0123456789") != strlen(argv[i + 1])) goto usage;
            unsigned long number = strtoul(argv[i + 1], &end, 10);
            if (errno || *end || number > UINT_MAX) goto usage;
            config.rate = (unsigned)number;
        } else goto usage;
        if (seen & flag) goto usage;
        seen |= flag;
    }
    if (seen != 15 || cf_iec958_validate(&config)) goto usage;
    struct sigaction action; memset(&action, 0, sizeof(action)); action.sa_handler = signal_stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL)) return 1;
    pid_t parent = getppid();
    if (parent <= 1 || prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent) return 1;
    return cf_iec958_relay(&config, &stopped) < 0 ? 1 : 0;
usage:
    fprintf(stderr, "usage: cf-iec958-relay --capture hw:C,D,S --playback hw:C,D,S --format IEC958_SUBFRAME_LE --rate HZ\n");
    return 2;
}
#endif
#endif
