/* SPDX-License-Identifier: MIT
 * Optional OFFLINE fixture adapter for the unchanged production byte pump.
 * Link iec958-relay.c with CF_IEC958_COPY_ONLY/CF_IEC958_NO_MAIN. No ALSA I/O.
 */
#include "iec958-relay.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIMIT (8u * 1024u * 1024u)
typedef struct {
    unsigned char *source, *target;
    unsigned total, captured, written, reads, writes, verifies;
    volatile sig_atomic_t stop;
} Files;

static int verify_file(void *opaque)
{
    Files *f = opaque;
    return ++f->verifies > LIMIT ? -EIO : 0;
}
static long read_file(void *opaque, void *bytes, unsigned count)
{
    Files *f = opaque;
    if (++f->reads % 7u == 0) return -EAGAIN;
    if (f->written != f->captured) return -EIO;
    if (count > 197u) count = 197u;
    if (count > f->total - f->captured) count = f->total - f->captured;
    if (!count) return -EIO;
    memcpy(bytes, f->source + f->captured * CF_IEC958_FRAME_BYTES,
           count * CF_IEC958_FRAME_BYTES);
    f->captured += count;
    return count;
}
static long write_file(void *opaque, const void *bytes, unsigned count)
{
    Files *f = opaque;
    if (++f->writes % 7u == 0) return -EAGAIN;
    if (count > 31u) count = 31u;
    if (!count || count > f->captured - f->written) return -EIO;
    memcpy(f->target + f->written * CF_IEC958_FRAME_BYTES, bytes,
           count * CF_IEC958_FRAME_BYTES);
    f->written += count;
    if (f->written == f->total) f->stop = 1;
    return count;
}
static int wait_file(void *opaque, int playback) { (void)opaque; (void)playback; return 0; }

int main(int argc, char **argv)
{
    if (argc != 3 || !strcmp(argv[1], argv[2])) return 2;
    FILE *input = fopen(argv[1], "rb");
    if (!input) return 2;
    if (fseek(input, 0, SEEK_END)) { fclose(input); return 2; }
    long length = ftell(input);
    if (length <= 0 || (unsigned long)length > LIMIT || length % CF_IEC958_FRAME_BYTES ||
        fseek(input, 0, SEEK_SET)) { fclose(input); return 2; }
    Files f = {0};
    f.total = (unsigned)length / CF_IEC958_FRAME_BYTES;
    f.source = malloc((size_t)length); f.target = malloc((size_t)length);
    if (!f.source || !f.target) { fclose(input); free(f.source); free(f.target); return 2; }
    size_t read = fread(f.source, 1, (size_t)length, input);
    int input_error = ferror(input); fclose(input);
    if (input_error || read != (size_t)length) { free(f.source); free(f.target); return 2; }
    CFIec958IO io = {&f, verify_file, read_file, write_file, wait_file, NULL};
    uint64_t frames = 0;
    int rc = cf_iec958_copy(&io, &f.stop, &frames);
    int equal = rc == 0 && frames == f.total && f.written == f.total &&
                !memcmp(f.source, f.target, (size_t)length);
    if (equal) {
        FILE *output = fopen(argv[2], "wb");
        if (!output) equal = 0;
        else {
            if (fwrite(f.target, 1, (size_t)length, output) != (size_t)length) equal = 0;
            if (fclose(output)) equal = 0;
        }
    }
    printf("CFIEC958 FILE_RESULT {\"passed\":%s,\"frames\":%llu,\"bytes\":%ld,"
           "\"read_calls\":%u,\"write_calls\":%u,\"production_copy_engine\":true,"
           "\"device_io\":false}\n", equal ? "true" : "false",
           (unsigned long long)frames, length, f.reads, f.writes);
    free(f.source); free(f.target);
    return equal ? 0 : 1;
}
