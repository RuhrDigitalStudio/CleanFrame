/* SPDX-License-Identifier: MIT
 * Pure production-pump QA: no ALSA adapter, device access or hardware output.
 * Link iec958-relay.c with CF_IEC958_COPY_ONLY and CF_IEC958_NO_MAIN.
 * The opaque subframe fixture exercises ALL bits, not an audio decoder.
 */
#include "iec958-relay.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifndef ESTRPIPE
/* Linux-only ALSA suspend error, carried opaquely by the portable copy engine. */
#define ESTRPIPE 86
#endif

#define TEST_FRAMES 769u
typedef struct {
    unsigned char input[TEST_FRAMES * CF_IEC958_FRAME_BYTES];
    unsigned char output[TEST_FRAMES * CF_IEC958_FRAME_BYTES];
    unsigned captured, written, reads, writes, verifies, waits, progress_calls;
    unsigned read_limit, write_limit, read_again, write_again, read_zero, write_zero;
    unsigned read_interrupt, write_interrupt;
    unsigned fail_verify_at, fail_read_at, fail_write_at;
    unsigned stop_after_frames;
    int verify_error, read_error, write_error, wait_error;
    int overread, overwrite, stop_wait, invariant_error;
    uint64_t progress_frames;
    volatile sig_atomic_t stop;
} Fixture;

static unsigned checks, failures;
static void check(int ok, const char *name)
{
    checks++;
    if (!ok) failures++;
    printf("CFIEC958 CHECK %s %s\n", name, ok ? "PASS" : "FAIL");
}

static void reset(Fixture *f)
{
    memset(f, 0, sizeof(*f));
    /* Vary low preamble/control-like bits and the upper data bits independently.
     * Distinct sequential frames expose swaps, repeats, truncation and padding. */
    for (unsigned frame = 0; frame < TEST_FRAMES; ++frame) {
        for (unsigned byte = 0; byte < CF_IEC958_FRAME_BYTES; ++byte)
            f->input[frame * CF_IEC958_FRAME_BYTES + byte] =
                (unsigned char)((frame * 37u) ^ (frame >> 3u) ^ (byte * 71u));
        f->input[frame * CF_IEC958_FRAME_BYTES] = (unsigned char)frame;
        f->input[frame * CF_IEC958_FRAME_BYTES + 1u] = (unsigned char)(frame >> 8u);
    }
    memset(f->output, 0xcc, sizeof(f->output));
}

static int verify(void *opaque)
{
    Fixture *f = opaque;
    if (++f->verifies > 2000u) { f->stop = 1; return -ETIMEDOUT; }
    if (f->fail_verify_at && f->verifies >= f->fail_verify_at) return f->verify_error;
    return 0;
}

static long read_frames(void *opaque, void *bytes, unsigned count)
{
    Fixture *f = opaque;
    f->reads++;
    /* The pump must finish its existing block before acquiring another. */
    if (f->written != f->captured) f->invariant_error = 1;
    if (f->fail_read_at == f->reads) return f->read_error;
    if (f->overread) return (long)count + 1;
    if (f->read_interrupt) { f->read_interrupt--; return -EINTR; }
    if (f->read_again) { f->read_again--; return -EAGAIN; }
    if (f->read_zero) { f->read_zero--; return 0; }
    if (f->read_limit && count > f->read_limit) count = f->read_limit;
    if (count > TEST_FRAMES - f->captured) count = TEST_FRAMES - f->captured;
    if (!count) { f->stop = 1; return 0; }
    memcpy(bytes, f->input + f->captured * CF_IEC958_FRAME_BYTES,
           count * CF_IEC958_FRAME_BYTES);
    f->captured += count;
    return count;
}

static long write_frames(void *opaque, const void *bytes, unsigned count)
{
    Fixture *f = opaque;
    f->writes++;
    if (f->fail_write_at == f->writes) return f->write_error;
    if (f->overwrite) return (long)count + 1;
    if (f->write_interrupt) { f->write_interrupt--; return -EINTR; }
    if (f->write_again) { f->write_again--; return -EAGAIN; }
    if (f->write_zero) { f->write_zero--; return 0; }
    if (f->write_limit && count > f->write_limit) count = f->write_limit;
    if (count > f->captured - f->written) { f->invariant_error = 1; return -EIO; }
    if (memcmp(bytes, f->input + f->written * CF_IEC958_FRAME_BYTES,
               count * CF_IEC958_FRAME_BYTES)) f->invariant_error = 1;
    memcpy(f->output + f->written * CF_IEC958_FRAME_BYTES, bytes,
           count * CF_IEC958_FRAME_BYTES);
    f->written += count;
    if (f->written == TEST_FRAMES ||
        (f->stop_after_frames && f->written >= f->stop_after_frames)) f->stop = 1;
    return count;
}

static int wait_ready(void *opaque, int playback)
{
    Fixture *f = opaque;
    f->waits++;
    if (playback != 0 && playback != 1) f->invariant_error = 1;
    if (f->stop_wait) f->stop = 1;
    return f->wait_error;
}

static void progress(void *opaque, uint64_t frames)
{
    Fixture *f = opaque;
    if (frames < f->progress_frames || frames > f->written) f->invariant_error = 1;
    f->progress_frames = frames;
    f->progress_calls++;
}

static CFIec958IO operations(Fixture *f)
{
    CFIec958IO io = {f, verify, read_frames, write_frames, wait_ready, progress};
    return io;
}

static void complete(Fixture *f, const char *name)
{
    uint64_t frames = UINT64_MAX;
    CFIec958IO io = operations(f);
    int rc = cf_iec958_copy(&io, &f->stop, &frames);
    check(rc == 0 && frames == TEST_FRAMES && f->written == TEST_FRAMES &&
          !f->invariant_error && !memcmp(f->input, f->output, sizeof(f->input)), name);
}

static void error_case(int kind, int error, const char *name)
{
    Fixture f;
    uint64_t frames = UINT64_MAX;
    reset(&f);
    if (kind == 0) { f.fail_verify_at = 1; f.verify_error = error; }
    if (kind == 1) { f.fail_read_at = 1; f.read_error = error; }
    if (kind == 2) { f.fail_write_at = 1; f.write_error = error; }
    CFIec958IO io = operations(&f);
    int rc = cf_iec958_copy(&io, &f.stop, &frames);
    check(rc == error && frames == 0 && f.written == 0 && !f.invariant_error &&
          (kind != 0 || (f.reads == 0 && f.writes == 0)) &&
          (kind != 1 || (f.reads == 1 && f.writes == 0)) &&
          (kind != 2 || f.writes == 1), name);
}

static void config_tests(void)
{
    unsigned card = 0, dev = 0, sub = 0;
    check(cf_iec958_device("hw:0,1,2", &card, &dev, &sub) == 0 &&
          card == 0 && dev == 1 && sub == 2, "numeric_hw_parse");
    CFIec958Config config = {"hw:0,1,0", "hw:0,0,1", 48000};
    check(cf_iec958_validate(&config) == 0, "explicit_exact_transport_configuration");
    const char *bad[] = {"default", "plughw:0,0", "hw:Loopback,0", "hw:0,0;reboot",
                         "hw:-1,0", "hw:0,0,0,1", "hw:0,", " hw:0,0", "hw:0,0 ",
                         "hw:429496729600,0", "", NULL};
    for (unsigned i = 0; bad[i]; ++i) {
        config.capture = bad[i];
        check(cf_iec958_validate(&config) < 0, "no_plugin_alias_or_configuration_injection");
    }
    config.capture = "hw:0,1,0";
    config.playback = "plughw:0,0";
    check(cf_iec958_validate(&config) < 0, "no_playback_conversion_plugin");
    config.playback = "hw:0,0,1";
    config.rate = 0;
    check(cf_iec958_validate(&config) < 0, "reject_unspecified_rate");
    config.rate = 1;
    check(cf_iec958_validate(&config) < 0, "reject_non_audio_rate");
    config.rate = UINT_MAX;
    check(cf_iec958_validate(&config) < 0, "reject_overflow_rate");
    check(cf_iec958_validate(NULL) < 0, "reject_missing_configuration");
}

int main(void)
{
    Fixture f;
    uint64_t frames;
    CFIec958IO io;
    config_tests();
    reset(&f); complete(&f, "all_bits_unchanged_multiple_blocks_tail");
    reset(&f); f.read_limit = 7; f.write_limit = 3;
    complete(&f, "partial_reads_writes_contiguous_no_conversion");
    reset(&f); f.read_again = 2; f.write_again = 2;
    complete(&f, "eagain_retains_exact_unwritten_frames");
    check(f.waits >= 4, "eagain_waits_instead_of_busy_loop");
    reset(&f); f.read_interrupt = 2; f.write_interrupt = 2;
    complete(&f, "eintr_rechecks_state_without_frame_loss");
    reset(&f); f.read_zero = 1; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) == -EIO && f.writes == 0,
          "zero_read_stops_no_silence_padding");
    reset(&f); f.write_zero = 1; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) == -EIO && f.writes == 1,
          "zero_write_stops_no_retry_conversion");
    reset(&f); f.stop = 1; io = operations(&f); frames = UINT64_MAX;
    check(cf_iec958_copy(&io, &f.stop, &frames) == 0 && frames == 0 &&
          f.reads == 0 && f.writes == 0, "already_stopped_no_io");
    reset(&f); f.read_again = 1; f.stop_wait = 1; io = operations(&f); frames = UINT64_MAX;
    check(cf_iec958_copy(&io, &f.stop, &frames) == 0 && frames == 0 &&
          f.reads == 1 && f.writes == 0, "stop_during_wait_no_late_write");
    reset(&f); f.read_again = 1; f.wait_error = -ENODEV; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) == -ENODEV && f.writes == 0,
          "wait_device_loss_stops_without_recovery");
    error_case(0, -ESTRPIPE, "state_suspended_no_io_no_recovery");
    error_case(0, -ENODEV, "state_disconnected_no_io_no_fallback");
    error_case(1, -EPIPE, "capture_xrun_no_silence_recovery");
    error_case(2, -EPIPE, "playback_xrun_no_retry_recovery");
    error_case(1, -ENODEV, "capture_unplug_stops");
    error_case(2, -ESTRPIPE, "playback_suspend_stops");
    reset(&f); f.write_limit = 3; f.fail_write_at = 2; f.write_error = -EPIPE;
    io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) == -EPIPE && frames == 3 &&
          f.written == 3 && f.writes == 2 && f.reads == 1 &&
          !memcmp(f.input, f.output, 3 * CF_IEC958_FRAME_BYTES) &&
          f.output[3 * CF_IEC958_FRAME_BYTES] == 0xcc && !f.invariant_error,
          "partial_write_then_xrun_keeps_confirmed_count_no_padding");
    reset(&f); f.fail_read_at = 2; f.read_error = -ENODEV; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) == -ENODEV &&
          frames == CF_IEC958_PERIOD && f.reads == 2 && f.writes == 1 &&
          !memcmp(f.input, f.output, CF_IEC958_PERIOD * CF_IEC958_FRAME_BYTES) &&
          !f.invariant_error, "disconnect_after_block_no_duplicate_output");
    reset(&f); f.write_limit = 3; f.stop_after_frames = 3; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) == 0 && frames == 3 &&
          f.writes == 1 && f.reads == 1 && !f.invariant_error,
          "stop_after_partial_write_never_submits_remaining_block");
    reset(&f); f.fail_verify_at = 2; f.verify_error = -EPIPE; io = operations(&f);
    int rc = cf_iec958_copy(&io, &f.stop, &frames);
    check(rc == -EPIPE && f.written <= CF_IEC958_PERIOD && !f.invariant_error,
          "subsequent_state_drift_stops_before_further_frames");
    reset(&f); f.overread = 1; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) < 0 && f.writes == 0,
          "reject_invalid_read_count_no_buffer_overread");
    reset(&f); f.overwrite = 1; io = operations(&f);
    check(cf_iec958_copy(&io, &f.stop, &frames) < 0 && f.writes == 1,
          "reject_invalid_write_count_no_unsigned_underflow");
    reset(&f); io = operations(&f);
    check(cf_iec958_copy(NULL, &f.stop, &frames) == -EINVAL, "missing_operations_rejected");
    check(cf_iec958_copy(&io, NULL, &frames) == -EINVAL, "missing_stop_rejected");
    check(cf_iec958_copy(&io, &f.stop, NULL) == -EINVAL, "missing_counter_rejected");
    io.verify = NULL;
    check(cf_iec958_copy(&io, &f.stop, &frames) == -EINVAL, "missing_state_verifier_rejected");
    io = operations(&f); io.progress = NULL;
    check(cf_iec958_copy(&io, &f.stop, &frames) == 0 && frames == TEST_FRAMES,
          "progress_is_optional_not_data_dependency");
    printf("CFIEC958 RESULT {\"passed\":%s,\"checks\":%u,\"failed\":%u,"
           "\"test_endpoints_virtual\":true,\"production_copy_engine\":true,"
           "\"physical_iec958\":false,\"physical_hdmi\":false,\"physical_earc\":false,"
           "\"alsa_parameter_adapter_tested\":false}\n",
           failures ? "false" : "true", checks, failures);
    return failures ? 1 : 0;
}
