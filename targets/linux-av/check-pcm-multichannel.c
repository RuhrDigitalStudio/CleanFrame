/* SPDX-License-Identifier: MIT
 * Optional6/8-channel ordinary PCM QA. This is not MAT or physical eARC.
 * Guest: cc -std=c99 -O2 -Wall -Wextra -pthread check-pcm-multichannel.c controls.c -o check-pcm-multichannel
 * Portable oracle only: cc -DCF_MC_ORACLE_ONLY check-pcm-multichannel.c -o check-mc-oracle
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MC_RATE 48000u
#define MC_FRAMES (MC_RATE * 2u)
#define MC_START (MC_RATE / 4u)
#define MC_MARKER (MC_RATE * 3u / 2u)
#define MC_WINDOW 128u
static unsigned mc_checks, mc_failures;

static int mc_check(int ok, const char *name)
{
    ++mc_checks;
    if (!ok) ++mc_failures;
    printf("CFMC CHECK %s %s\n", name, ok ? "PASS" : "FAIL");
    fflush(stdout);
    return ok;
}

static void mc_put(unsigned char *p, int value)
{
    uint16_t u = (uint16_t)(int16_t)value;
    p[0] = (unsigned char)u; p[1] = (unsigned char)(u >> 8);
}

static unsigned char *mc_pcm(unsigned channels)
{
    unsigned char *bytes = calloc(MC_FRAMES, channels * 2u);
    if (!bytes) return NULL;
    uint32_t random[8];
    for (unsigned c = 0; c < channels; ++c) random[c] = 0x43464f53u ^ (0x9e3779b9u * (c + 1u));
    for (unsigned frame = 0; frame < MC_MARKER; ++frame) {
        for (unsigned c = 0; c < channels; ++c) {
            random[c] = random[c] * 1664525u + 1013904223u;
            int sample = (int)((random[c] >> 16) & 16383u) - 8192;
            mc_put(bytes + ((MC_START + frame) * channels + c) * 2u, sample);
        }
    }
    return bytes;
}

/* Independent channel-index matches catch swaps, lost channels, duplication
 * and sign inversion. Full interleaved matches additionally require channels
 * to remain synchronized in the same frame; per-channel matches alone cannot. */
static unsigned mc_markers(unsigned channels, const unsigned char *expected,
                           const unsigned char *actual, size_t count, unsigned matches[8])
{
    const unsigned anchors[] = {1024u, 18000u, 40000u};
    size_t stride = channels * 2u;
    unsigned full = 0;
    memset(matches, 0, 8u * sizeof(*matches));
    if (!actual || count % stride) return 0;
    for (unsigned anchor = 0; anchor < 3; ++anchor) {
        const unsigned char *needle = expected + (MC_START + anchors[anchor]) * stride;
        int full_found = 0;
        for (size_t pos = 0; pos + MC_WINDOW * stride <= count; pos += stride) {
            if (!memcmp(actual + pos, needle, MC_WINDOW * stride)) { full_found = 1; break; }
        }
        full += (unsigned)full_found;
        for (unsigned c = 0; c < channels; ++c) {
            for (size_t pos = 0; pos + MC_WINDOW * stride <= count; pos += stride) {
                unsigned frame;
                for (frame = 0; frame < MC_WINDOW; ++frame)
                    if (memcmp(actual + pos + frame * stride + c * 2u,
                               needle + frame * stride + c * 2u, 2)) break;
                if (frame == MC_WINDOW) { ++matches[c]; break; }
            }
        }
    }
    return full;
}

static unsigned mc_mask(unsigned channels, const unsigned matches[8])
{
    unsigned mask = 0;
    for (unsigned c = 0; c < channels; ++c) if (matches[c] == 3) mask |= 1u << c;
    return mask;
}

static int mc_self_test(void)
{
    for (unsigned channels = 6; channels <= 8; channels += 2) {
        size_t bytes = MC_FRAMES * channels * 2u;
        unsigned char *expected = mc_pcm(channels), *changed = malloc(bytes);
        if (!expected || !changed) { free(expected); free(changed); return 1; }
        unsigned matches[8], all = (1u << channels) - 1u;
        mc_check(mc_markers(channels, expected, expected, bytes, matches) == 3 && mc_mask(channels, matches) == all, "all_channel_exact_positive");
        memset(changed, 0, bytes);
        mc_check(mc_markers(channels, expected, changed, bytes, matches) == 0 && mc_mask(channels, matches) == 0, "silence_rejected");
        memcpy(changed, expected, bytes);
        for (unsigned frame = 0; frame < MC_FRAMES; ++frame) {
            unsigned char *p = changed + frame * channels * 2u;
            unsigned char saved[2]; memcpy(saved, p, 2); memcpy(p, p + 2, 2); memcpy(p + 2, saved, 2);
        }
        mc_check(mc_markers(channels, expected, changed, bytes, matches) == 0 && mc_mask(channels, matches) == (all & ~3u), "swapped_channels_rejected");
        memcpy(changed, expected, bytes);
        for (unsigned frame = 0; frame < MC_FRAMES; ++frame) memset(changed + (frame * channels + 3u) * 2u, 0, 2);
        mc_check(mc_markers(channels, expected, changed, bytes, matches) == 0 && mc_mask(channels, matches) == (all & ~(1u << 3)), "one_dropped_channel_rejected");
        memcpy(changed, expected, bytes);
        for (unsigned frame = 0; frame < MC_FRAMES; ++frame) {
            unsigned char *p = changed + frame * channels * 2u;
            memcpy(p, p + 2, 2);
        }
        mc_check(mc_markers(channels, expected, changed, bytes, matches) == 0 && mc_mask(channels, matches) == (all & ~1u), "duplicated_channel_rejected");
        memcpy(changed, expected, bytes);
        for (unsigned frame = 0; frame < MC_FRAMES; ++frame) {
            unsigned char *p = changed + (frame * channels + 2u) * 2u;
            int value = (int16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
            mc_put(p, -value);
        }
        mc_check(mc_markers(channels, expected, changed, bytes, matches) == 0 && mc_mask(channels, matches) == (all & ~(1u << 2)), "polarity_change_rejected");
        mc_check(mc_markers(channels, expected, expected, MC_START * channels * 2u, matches) == 0, "frame_count_alone_rejected");
        free(changed); free(expected);
    }
    printf("CFMC SELFTEST {\"ok\":%s,\"checks\":%u,\"failures\":%u,\"device_access\":false}\n",
           mc_failures ? "false" : "true", mc_checks, mc_failures);
    return mc_failures ? 1 : 0;
}

#ifndef CF_MC_ORACLE_ONLY
/* Reuse the existing guest test's guarded loopback/process lifecycle helpers.
 * Its renamed standalone entry is never invoked; stereo tests remain separate.
 * No production source is included here, and controls.c is linked normally. */
#define main cf_pcm_stereo_entry_unused
#include "check-pcm.c"
#undef main

extern void cf_linux_audio_tick(void);

static pid_t mc_spawn(int capture, const char *device, const char *file, unsigned channels)
{
    pid_t pid = fork();
    if (pid != 0) return pid;
    const char *program = capture ? "/usr/bin/arecord" : "/usr/bin/aplay";
    char count[8]; snprintf(count, sizeof(count), "%u", channels);
    if (capture)
        execl(program, program, "-q", "-D", device, "-t", "raw", "-f", "S16_LE",
              "-r", "48000", "-c", count, "-d", "2", file, (char *)NULL);
    else
        execl(program, program, "-q", "-D", device, "-t", "raw", "-f", "S16_LE",
              "-r", "48000", "-c", count, file, (char *)NULL);
    _exit(127);
}

static int mc_file(const unsigned char *bytes, size_t size)
{
    FILE *file = fopen(input_path, "wb");
    if (!file) return 0;
    int ok = fwrite(bytes, 1, size, file) == size;
    if (fclose(file)) ok = 0;
    return ok;
}

static unsigned char *mc_read(const char *path, size_t maximum, size_t *count)
{
    *count = 0;
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    unsigned char *bytes = malloc(maximum + 1);
    if (bytes) *count = fread(bytes, 1, maximum + 1, file);
    fclose(file);
    if (!bytes || *count > maximum) { free(bytes); return NULL; }
    return bytes;
}

static int mc_hw_params(const char *path, unsigned channels)
{
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    char line[256]; int format = 0, rate = 0, count = 0, access = 0;
    while (fgets(line, sizeof(line), file)) {
        unsigned value;
        if (!strcmp(line, "format: S16_LE\n")) format = 1;
        if (!strcmp(line, "access: RW_INTERLEAVED\n")) access = 1;
        if (sscanf(line, "rate: %u", &value) == 1) rate = value == MC_RATE;
        if (sscanf(line, "channels: %u", &value) == 1) count = value == channels;
    }
    fclose(file);
    return format && rate && count && access;
}

static int mc_wait_params(const char *path, unsigned channels, unsigned timeout)
{
    long long deadline = now_ms() + timeout;
    do {
        if (mc_hw_params(path, channels)) return 1;
        pause_ms(10);
    } while (now_ms() < deadline);
    return 0;
}

static int mc_no_children(void)
{
    char path[128]; long pid;
    snprintf(path, sizeof(path), "/proc/self/task/%ld/children", (long)getpid());
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    int empty = fscanf(file, "%ld", &pid) == EOF;
    fclose(file);
    return empty;
}

static int mc_run_channels(unsigned channels)
{
    size_t maximum = MC_FRAMES * channels * 2u;
    unsigned char *expected = mc_pcm(channels);
    if (!mc_check(expected && mc_file(expected, maximum), "marker_file_created")) { free(expected); return 0; }
    const char *profile_key = channels == 6 ? "CLEANFRAME_AUDIO_PROFILE1" : "CLEANFRAME_AUDIO_PROFILE3";
    int port = channels == 6 ? 1 : 3;
    setenv(profile_key, channels == 6 ? "pcm-6ch" : "pcm-8ch", 1);
    recorder = mc_spawn(1, "hw:0,1,1", output_path, channels);
    if (!mc_check(recorder > 0, "capture_child_started")) { free(expected); return 0; }
    cf_linux_audio_route(port);
    pid_t route = await_route_child(1500);
    if (!mc_check(route > 0, "production_route_child_alive")) { free(expected); return 0; }
    generator = mc_spawn(0, "hw:0,0,0", input_path, channels);
    if (!mc_check(generator > 0, "producer_started")) { free(expected); return 0; }
    int capture_params = mc_wait_params("/proc/asound/card0/pcm1c/sub0/hw_params", channels, 800);
    int playback_params = mc_hw_params("/proc/asound/card0/pcm0p/sub1/hw_params", channels);
    mc_check(capture_params, "capture_actual_params");
    mc_check(playback_params, "playback_actual_params");
    printf("CFMC PARAMS channels=%u requested_rate=48000 actual_rate=%s format=S16_LE test_endpoints_virtual=1\n",
           channels, capture_params && playback_params ? "48000" : "unknown");
    mc_check(wait_child(&recorder, 3500), "capture_completed");
    mc_check(wait_child(&generator, 1000), "producer_completed");
    size_t count; unsigned matches[8];
    unsigned char *actual = mc_read(output_path, maximum, &count);
    unsigned full = mc_markers(channels, expected, actual, count, matches);
    unsigned mask = mc_mask(channels, matches);
    printf("CFMC DATA channels=%u bytes=%lu full_windows=%u channel_mask=%u\n", channels, (unsigned long)count, full, mask);
    for (unsigned c = 0; c < channels; ++c) printf("CFMC CHANNEL channels=%u index=%u exact_windows=%u\n", channels, c, matches[c]);
    mc_check(full == 3 && mask == ((1u << channels) - 1u), "independent_channels_and_interleaving");
    free(actual);
    cf_linux_audio_route(0);
    errno = 0;
    mc_check(waitpid(route, NULL, WNOHANG) < 0 && errno == ECHILD && route_child() == 0, "home_route_reaped");

    // Lock the playback peer to stereo: an explicit6/8ch route must refuse,
    // rather than downmix or adopt2 channels. Input still carries real markers.
    recorder = mc_spawn(1, "hw:0,1,1", silent_path, 2);
    if (!mc_check(recorder > 0, "stereo_constraint_capture_started")) { free(expected); return 0; }
    if (!mc_check(mc_wait_params("/proc/asound/card0/pcm1c/sub1/hw_params", 2, 600), "stereo_constraint_ready")) { free(expected); return 0; }
    cf_linux_audio_route(port);
    generator = mc_spawn(0, "hw:0,0,0", input_path, channels);
    if (!mc_check(generator > 0, "negative_producer_started")) { free(expected); return 0; }
    pause_ms(600);
    mc_check(child_running(generator), "negative_marker_input_alive");
    pid_t invalid = route_child();
    mc_check(invalid == 0 || (invalid > 0 && !child_running(invalid)), "unsupported_channel_endpoint_refused");
    cf_linux_audio_route(0);
    stop_child(&recorder); stop_child(&generator);
    actual = mc_read(silent_path, maximum, &count);
    mc_check(actual && all_silent(actual, count), "unsupported_endpoint_no_audio_or_downmix");
    mc_check(route_child() == 0 && mc_no_children(), "unsupported_route_reaped");
    free(actual); free(expected);
    unlink(input_path); unlink(output_path); unlink(silent_path);
    return mc_failures == 0;
}

static int mc_observe_failed_route(void)
{
    long long deadline = now_ms() + 1200;
    do {
        pid_t pid = route_child();
        if (pid < 0) return 0;
        if (pid > 0 && !child_running(pid)) {
            cf_linux_audio_tick();
            if (route_child() == 0) return 1;
        }
        pause_ms(10);
    } while (now_ms() < deadline);
    return 0;
}

static int mc_run_output_retry(void)
{
    const unsigned channels = 6;
    const char *playback_params = "/proc/asound/card0/pcm0p/sub1/hw_params";
    const char *capture_params = "/proc/asound/card0/pcm1c/sub0/hw_params";
    const size_t maximum = MC_FRAMES * channels * 2u;
    unsigned char *expected = mc_pcm(channels);
    pid_t blocker = 0;
    if (!mc_check(expected && mc_file(expected, maximum), "retry_marker_file_created")) goto done;

    blocker = mc_spawn(0, "hw:0,0,1", "/dev/zero", channels);
    if (!mc_check(blocker > 0 && mc_wait_params(playback_params, channels, 600), "retry_playback_busy")) goto done;
    cf_linux_audio_route(1);
    if (!mc_check(mc_observe_failed_route(), "retry_initial_child_failed_and_reaped")) goto done;
    pause_ms(150);
    stop_child(&blocker);

    recorder = mc_spawn(1, "hw:0,1,1", output_path, channels);
    if (!mc_check(recorder > 0, "retry_recorder_started")) goto done;
    long long deadline = now_ms() + 1000;
    int params_ready = 0;
    do {
        cf_linux_audio_tick();
        params_ready = mc_hw_params(capture_params, channels) && mc_hw_params(playback_params, channels);
        if (params_ready) break;
        pause_ms(10);
    } while (now_ms() < deadline);
    if (!mc_check(params_ready, "retry_same_source_reopened_endpoints")) goto done;
    generator = mc_spawn(0, "hw:0,0,0", input_path, channels);
    if (!mc_check(generator > 0, "retry_producer_started")) goto done;
    mc_check(wait_child(&recorder, 3500), "retry_capture_completed");
    mc_check(wait_child(&generator, 1000), "retry_producer_completed");
    size_t count;
    unsigned matches[8];
    unsigned char *actual = mc_read(output_path, maximum, &count);
    unsigned full = mc_markers(channels, expected, actual, count, matches);
    free(actual);
    mc_check(full == 3 && mc_mask(channels, matches) == ((1u << channels) - 1u), "retry_recovers_exact_markers");
    cf_linux_audio_route(0);

    blocker = mc_spawn(0, "hw:0,0,1", "/dev/zero", channels);
    if (!mc_check(blocker > 0 && mc_wait_params(playback_params, channels, 600), "cancel_retry_playback_busy")) goto done;
    cf_linux_audio_route(1);
    if (!mc_check(mc_observe_failed_route(), "cancel_retry_scheduled_after_failure")) goto done;
    cf_linux_audio_route(0);
    stop_child(&blocker);
    deadline = now_ms() + 500;
    int no_route = 1;
    do {
        cf_linux_audio_tick();
        if (route_child() != 0 || !mc_no_children()) { no_route = 0; break; }
        pause_ms(10);
    } while (now_ms() < deadline);
    mc_check(no_route, "home_cancels_pending_audio_retry");

done:
    cf_linux_audio_route(0);
    stop_child(&blocker);
    stop_child(&recorder);
    stop_child(&generator);
    free(expected);
    return mc_failures == 0;
}

static int mc_run(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!loopback_only()) { puts("CFMC RESULT {\"ok\":false,\"skipped\":true,\"real_earc\":false}"); return 77; }
    snprintf(directory, sizeof(directory), "/tmp/cf-mc-XXXXXX");
    if (!mc_check(mkdtemp(directory) != NULL, "private_ram_directory")) return 1;
    snprintf(input_path, sizeof(input_path), "%s/in.raw", directory);
    snprintf(output_path, sizeof(output_path), "%s/out.raw", directory);
    snprintf(silent_path, sizeof(silent_path), "%s/silent.raw", directory);
    atexit(cleanup);
    setenv("CLEANFRAME_AUDIO1", "hw:0,1,0", 1);
    setenv("CLEANFRAME_AUDIO3", "hw:0,1,0", 1);
    setenv("CLEANFRAME_AUDIO_OUT", "hw:0,0,1", 1);
    if (!mc_run_channels(6)) return 1;
    if (!mc_run_channels(8)) return 1;
    setenv("CLEANFRAME_AUDIO_PROFILE1", "pcm-6ch", 1);
    if (!mc_run_output_retry()) return 1;
    setenv("CLEANFRAME_AUDIO1", "plughw:0,1,0", 1);
    cf_linux_audio_route(1); mc_check(mc_no_children(), "conversion_capture_alias_rejected");
    setenv("CLEANFRAME_AUDIO1", "hw:0,1,0", 1);
    setenv("CLEANFRAME_AUDIO_OUT", "default", 1);
    cf_linux_audio_route(1); mc_check(mc_no_children(), "conversion_playback_alias_rejected");
    setenv("CLEANFRAME_AUDIO_OUT", "hw:0,0,1", 1);
    setenv("CLEANFRAME_AUDIO_PROFILE1", "pcm-9ch", 1);
    cf_linux_audio_route(1); mc_check(mc_no_children(), "unsupported_profile_rejected");
    printf("CFMC RESULT {\"ok\":%s,\"checks\":%u,\"failures\":%u,\"channels_tested\":[6,8],\"real_earc\":false}\n",
           mc_failures ? "false" : "true", mc_checks, mc_failures);
    return mc_failures ? 1 : 0;
}
#endif

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return mc_self_test();
#ifdef CF_MC_ORACLE_ONLY
    fprintf(stderr, "oracle-only build; use --self-test\n"); return 2;
#else
    if (argc != 1) return 2;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) { if (setpgid(0, 0) < 0) _exit(1); exit(mc_run()); }
    if (setpgid(child, child) < 0 && errno != EACCES && errno != ESRCH) { kill(child, SIGKILL); waitpid(child, NULL, 0); return 1; }
    long long deadline = now_ms() + 18000;
    int status;
    while (now_ms() < deadline) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (result < 0 && errno != EINTR) break;
        pause_ms(20);
    }
    kill(-child, SIGTERM); pause_ms(200); kill(-child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    puts("CFMC RESULT {\"ok\":false,\"reason\":\"supervisor_timeout\",\"real_earc\":false}"); return 1;
#endif
}
