/* SPDX-License-Identifier: MIT
 * Guest-only data-path test. Linux snd-aloop is NOT an HDMI/eARC receiver.
 * Build: cc -std=c99 -O2 -Wall -Wextra -pthread check-pcm.c controls.c -o check-pcm
 * Requires /usr/bin/{aplay,arecord,alsaloop}, procfs and snd-aloop card0 with
 * at least two substreams. Nothing runs unless card0's actual ID is Loopback.
 * Files are private and temporary; a separate parent bounds the process group.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern void cf_linux_audio_route(int port);

#define RATE 48000u
#define FRAMES (RATE * 3u)
#define BYTES (FRAMES * 4u)
#define MARKER_START (RATE / 4u)
#define MARKER_FRAMES (RATE * 2u)
#define WINDOW_FRAMES 128u

static pid_t generator, recorder;
static char directory[128], input_path[192], output_path[192], silent_path[192];
static int failed;

static long long now_ms(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) < 0) return -1;
    return (long long)value.tv_sec * 1000 + value.tv_nsec / 1000000;
}

static void pause_ms(unsigned milliseconds)
{
    struct timespec delay = {(time_t)(milliseconds / 1000), (long)(milliseconds % 1000) * 1000000};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}

static int check(int truth, const char *code)
{
    printf("CFPCM CHECK %s %s\n", code, truth ? "PASS" : "FAIL");
    fflush(stdout);
    if (!truth) failed = 1;
    return truth;
}

/* Only ever signal/reap our own still-unreaped child; never a guessed PID. */
static void stop_child(pid_t *child)
{
    if (*child <= 0) return;
    int status;
    pid_t pid = *child, result;
    do { result = waitpid(pid, &status, WNOHANG); } while (result < 0 && errno == EINTR);
    if (result == 0) {
        kill(pid, SIGINT);
        for (unsigned n = 0; n < 20; ++n) {
            do { result = waitpid(pid, &status, WNOHANG); } while (result < 0 && errno == EINTR);
            if (result != 0) { *child = 0; return; }
            pause_ms(10);
        }
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    *child = 0;
}

static void cleanup(void)
{
    /* Stop the real production route before touching our test workers. */
    cf_linux_audio_route(0);
    stop_child(&generator);
    stop_child(&recorder);
    if (*input_path) unlink(input_path);
    if (*output_path) unlink(output_path);
    if (*silent_path) unlink(silent_path);
    if (*directory) rmdir(directory);
}

static int loopback_only(void)
{
    char name[64];
    FILE *file = fopen("/proc/asound/card0/id", "r");
    if (!file) return 0;
    int ok = fgets(name, sizeof(name), file) != NULL;
    fclose(file);
    if (!ok || (strcmp(name, "Loopback\n") && strcmp(name, "Loopback"))) return 0;
    const char *nodes[] = {"/dev/snd/pcmC0D0p", "/dev/snd/pcmC0D1c", NULL};
    for (unsigned n = 0; nodes[n]; ++n) {
        struct stat st;
        if (stat(nodes[n], &st) < 0 || !S_ISCHR(st.st_mode)) return 0;
    }
    return access("/usr/bin/aplay", X_OK) == 0 && access("/usr/bin/arecord", X_OK) == 0 &&
           access("/usr/bin/alsaloop", X_OK) == 0;
}

static pid_t spawn_pcm(int capture, const char *file, int seconds)
{
    pid_t pid = fork();
    if (pid != 0) return pid;
    /* All addresses explicit: ALSA user configuration cannot select a speaker. */
    const char *program = capture ? "/usr/bin/arecord" : "/usr/bin/aplay";
    const char *device = capture ? "hw:0,1,1" : "hw:0,0,0";
    char duration[16];
    snprintf(duration, sizeof(duration), "%d", seconds);
    if (capture)
        execl(program, program, "-q", "-D", device, "-t", "raw", "-f", "S16_LE",
              "-r", "48000", "-c", "2", "-d", duration, file, (char *)NULL);
    else
        execl(program, program, "-q", "-D", device, "-t", "raw", "-f", "S16_LE",
              "-r", "48000", "-c", "2", file, (char *)NULL);
    _exit(127);
}

static int wait_child(pid_t *child, unsigned milliseconds)
{
    long long deadline = now_ms() + milliseconds;
    while (*child > 0) {
        int status = 0;
        pid_t result = waitpid(*child, &status, WNOHANG);
        if (result == *child) {
            *child = 0;
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) { *child = 0; return 0; }
        if (now_ms() >= deadline) return 0;
        pause_ms(10);
    }
    return 0;
}

static pid_t route_child(void)
{
    char path[128], comm[32];
    snprintf(path, sizeof(path), "/proc/self/task/%ld/children", (long)getpid());
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    long number;
    pid_t found = 0;
    while (fscanf(file, "%ld", &number) == 1) {
        if (number <= 0 || number > INT_MAX) continue;
        snprintf(path, sizeof(path), "/proc/%ld/comm", number);
        FILE *child = fopen(path, "r");
        if (!child) continue;
        int ok = fgets(comm, sizeof(comm), child) != NULL;
        fclose(child);
        if (ok && (!strcmp(comm, "alsaloop\n") || !strcmp(comm, "alsaloop"))) {
            if (found) { found = -1; break; }
            found = (pid_t)number;
        }
    }
    fclose(file);
    return found;
}

static int child_running(pid_t pid)
{
    char path[96], line[512];
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    int ok = fgets(line, sizeof(line), file) != NULL;
    fclose(file);
    char *end = ok ? strrchr(line, ')') : NULL;
    return end && end[1] == ' ' && end[2] && end[2] != 'Z' && end[2] != 'X';
}

/* Wait only until our spawned executable is actually observed alive. This is
 * process readiness, not proof of working audio; the PCM oracle below supplies
 * that proof. Poll immediately: fast startup never pays a fixed 100ms delay. */
static pid_t await_route_child(unsigned milliseconds)
{
    long long deadline = now_ms() + milliseconds;
    for (;;) {
        pid_t pid = route_child();
        if (pid > 0 && child_running(pid)) return pid;
        if (pid < 0 || now_ms() >= deadline) return -1;
        pause_ms(10);
    }
}

static void put_s16le(unsigned char *bytes, int value)
{
    uint16_t u = (uint16_t)(int16_t)value;
    bytes[0] = (unsigned char)u;
    bytes[1] = (unsigned char)(u >> 8);
}

static unsigned char *make_pcm(void)
{
    unsigned char *bytes = calloc(1, BYTES);
    if (!bytes) return NULL;
    uint32_t random = 0x43464f53u;
    for (unsigned i = 0; i < MARKER_FRAMES; ++i) {
        random = random * 1664525u + 1013904223u;
        int left = (int)((random >> 16) & 16383u) - 8192;
        unsigned offset = (MARKER_START + i) * 4u;
        put_s16le(bytes + offset, left);
        put_s16le(bytes + offset + 2, -left);
    }
    return bytes;
}

static int write_pcm(const unsigned char *bytes)
{
    FILE *file = fopen(input_path, "wb");
    if (!file) return 0;
    int ok = fwrite(bytes, 1, BYTES, file) == BYTES;
    if (fclose(file)) ok = 0;
    return ok;
}

static unsigned char *read_pcm(const char *path, size_t *length)
{
    *length = 0;
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    /* Cap reads even when an external tool unexpectedly grows a file. */
    unsigned char *bytes = malloc(BYTES + 1u);
    if (bytes) *length = fread(bytes, 1, BYTES + 1u, file);
    fclose(file);
    if (!bytes || *length > BYTES) { free(bytes); return NULL; }
    return bytes;
}

/* Validate three independent exact 128-frame stereo PCM windows, not duration
 * or file size. Frame drift/drop between windows is allowed, but interpolation
 * or arbitrary samples cannot pass. Loopback clocks should preserve these. */
static unsigned marker_matches(const unsigned char *expected, const unsigned char *actual, size_t length)
{
    const unsigned offsets[] = {1024u, 12000u, 48000u};
    unsigned matches = 0;
    if (!actual || length % 4) return 0;
    for (unsigned n = 0; n < sizeof(offsets) / sizeof(offsets[0]); ++n) {
        const unsigned char *needle = expected + (MARKER_START + offsets[n]) * 4u;
        for (size_t position = 0; position + WINDOW_FRAMES * 4u <= length; position += 4) {
            if (!memcmp(actual + position, needle, WINDOW_FRAMES * 4u)) { ++matches; break; }
        }
    }
    return matches;
}

static int all_silent(const unsigned char *bytes, size_t length)
{
    if (!bytes) return 0;
    for (size_t n = 0; n < length; ++n) if (bytes[n]) return 0;
    return 1;
}

static int data_self_test(void)
{
    unsigned char *expected = make_pcm();
    if (!expected) return 1;
    check(marker_matches(expected, expected, BYTES) == 3, "marker_accepts_exact_stereo");
    unsigned char *zero = calloc(1, BYTES);
    check(zero && marker_matches(expected, zero, BYTES) == 0, "marker_rejects_silence");
    if (zero) memset(zero, 0x12, BYTES);
    check(zero && marker_matches(expected, zero, BYTES) == 0, "marker_rejects_unrelated_audio");
    check(marker_matches(expected, expected, 4096) == 0, "marker_rejects_frame_count_only");
    check(all_silent(expected, BYTES) == 0, "silence_rejects_marker");
    if (zero) memset(zero, 0, BYTES);
    check(zero && all_silent(zero, BYTES), "silence_accepts_zero");
    free(zero); free(expected);
    printf("CFPCM SELFTEST {\"ok\":%s,\"hardware_access\":false}\n", failed ? "false" : "true");
    return failed ? 1 : 0;
}

static int run_test(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!loopback_only()) {
        printf("CFPCM RESULT {\"ok\":false,\"skipped\":true,\"reason\":\"snd_aloop_card0_or_tools_missing\",\"real_earc\":false}\n");
        return 77;
    }
    printf("CFPCM START snd_aloop_card0=1 real_earc=0 rate=48000 channels=2 format=S16_LE\n");
    snprintf(directory, sizeof(directory), "/tmp/cf-pcm-XXXXXX");
    if (!check(mkdtemp(directory) != NULL, "private_ram_directory")) return 1;
    snprintf(input_path, sizeof(input_path), "%s/in.raw", directory);
    snprintf(output_path, sizeof(output_path), "%s/out.raw", directory);
    snprintf(silent_path, sizeof(silent_path), "%s/silent.raw", directory);
    atexit(cleanup);
    unsigned char *expected = make_pcm();
    if (!check(expected && write_pcm(expected), "deterministic_stereo_file")) { free(expected); return 1; }
    if (!check(setenv("CLEANFRAME_AUDIO1", "hw:0,1,0", 1) == 0 &&
               setenv("CLEANFRAME_AUDIO3", "hw:0,1,0", 1) == 0 &&
               setenv("CLEANFRAME_AUDIO_OUT", "hw:0,0,1", 1) == 0, "test_route_environment")) {
        free(expected); return 1;
    }

    recorder = spawn_pcm(1, output_path, 3);
    if (!check(recorder > 0, "recorder_spawn")) { free(expected); return 1; }
    cf_linux_audio_route(1);
    pid_t route = await_route_child(1500);
    if (!check(route > 0, "normal_route_alive")) { free(expected); return 1; }
    generator = spawn_pcm(0, input_path, 0);
    if (!check(generator > 0, "generator_spawn")) { free(expected); return 1; }
    check(wait_child(&recorder, 4300), "recorder_completed");
    check(wait_child(&generator, 1000), "generator_completed");
    size_t count = 0;
    unsigned char *captured = read_pcm(output_path, &count);
    unsigned matches = marker_matches(expected, captured, count);
    printf("CFPCM DATA captured_bytes=%lu marker_windows=%u exact_stereo_frames_per_window=%u\n",
           (unsigned long)count, matches, WINDOW_FRAMES);
    check(matches == 3, "pcm_content_through_production_route");
    free(captured);

    cf_linux_audio_route(0);
    errno = 0;
    check(route > 0 && waitpid(route, NULL, WNOHANG) < 0 && errno == ECHILD, "home_route_reaped_child");
    check(route_child() == 0, "home_no_alsaloop_child");

    /* A definitely nonexistent device must not turn into a default speaker or
     * continue the previous route. Keep an independent input marker playing. */
    setenv("CLEANFRAME_AUDIO1", "hw:31,0,0", 1);
    recorder = spawn_pcm(1, silent_path, 2);
    if (!check(recorder > 0, "bad_source_recorder_spawn")) { free(expected); return 1; }
    cf_linux_audio_route(1);
    generator = spawn_pcm(0, input_path, 0);
    if (!check(generator > 0, "bad_source_generator_spawn")) { free(expected); return 1; }
    pause_ms(700);
    check(child_running(generator), "bad_source_marker_input_running");
    pid_t invalid_route = route_child();
    check(invalid_route == 0 || (invalid_route > 0 && !child_running(invalid_route)), "bad_source_route_not_running");
    cf_linux_audio_route(0);
    check(route_child() == 0, "bad_source_reaped");
    stop_child(&recorder);
    stop_child(&generator);
    count = 0;
    captured = read_pcm(silent_path, &count);
    printf("CFPCM SILENCE captured_bytes=%lu\n", (unsigned long)count);
    /* ALSA may block with no playback peer: an existing empty raw file is also
     * silence; absence/read failure is an error, never a successful sample. */
    check(all_silent(captured, count), "bad_source_output_silent");
    free(captured); free(expected);
    printf("CFPCM RESULT {\"ok\":%s,\"marker_windows\":%u,\"real_earc\":false,\"route\":\"normal_cf_linux_audio_route\"}\n",
           failed ? "false" : "true", matches);
    return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return data_self_test();
    if (argc != 1) { fprintf(stderr, "usage: check-pcm [--self-test]\n"); return 2; }
    /* The test owns a new process group. If anything hangs, only its own
     * workers get terminated. Parent remains outside it and emits failure. */
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        if (setpgid(0, 0) < 0) _exit(1);
        int result = run_test();
        exit(result);
    }
    if (setpgid(child, child) < 0 && errno != EACCES && errno != ESRCH) {
        kill(child, SIGKILL); waitpid(child, NULL, 0); return 1;
    }
    long long deadline = now_ms() + 12000;
    int status = 0;
    while (now_ms() < deadline) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (result < 0 && errno != EINTR) break;
        pause_ms(20);
    }
    kill(-child, SIGTERM);
    pause_ms(200);
    kill(-child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    puts("CFPCM RESULT {\"ok\":false,\"reason\":\"supervisor_timeout\",\"real_earc\":false}");
    return 1;
}
