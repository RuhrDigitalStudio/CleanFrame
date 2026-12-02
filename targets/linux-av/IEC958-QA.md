# Optional digital-transport verification

These tests never identify an eARC receiver, negotiate eARC, decode Atmos, or
prove physical audio. The live TV and Sonos are not contacted. The relay accepts
explicit hardware mappings only; enabling it on an arbitrary real board is a
separate integration decision.

## Production pump, portable test

`check-iec958.c` links the actual `cf_iec958_copy`, numeric-device parser and
configuration validator from `iec958-relay.c`, excluding its ALSA adapter. Its
45 checks exercise every byte of 769 stereo subframe frames, partial reads and
writes, EAGAIN/EINTR, exact confirmed counts, state drift, XRUN, disconnect,
suspend and cancellation. The mock has no recovery, conversion, padding or
real-device operation. It does not test the ALSA configuration adapter.

```sh
cc -std=c99 -O2 -Wall -Wextra -Werror \
  -DCF_IEC958_NO_MAIN -DCF_IEC958_COPY_ONLY \
  check-iec958.c iec958-relay.c -o check-iec958
./check-iec958
```

On Windows the same commands can use `zig cc` and an `.exe` output. Success is
`CFIEC958 RESULT` with `passed:true`, `checks:45`, `failed:0`. The ARM test guest
can run the identical suite without external ALSA libraries.

## Real ALSA rejection in the disposable guest

`check-iec958-kernel.sh` only accepts card0 named `Loopback`, the loaded
`snd_aloop` module and exact character devices. The production relay must fail
at the specific IEC958 format-selection call, report result `-22`, exit1, write
zero frames and emit no READY/FRAMES marker. Missing libraries or other errors
must fail the test. The script runs separately from PID1 with a bounded relay.

This kernel's snd-aloop supports PCM formats but not IEC958_SUBFRAME_LE. Thus
the kernel test proves fail-closed behavior and exercises the real ARM dynamic
loader/libasound API; it cannot provide a successful IEC958 kernel transfer.

## Optional encoded AC-3 fixture

FFmpeg is optional and is never needed for the normal image build. The separate
file adapter uses the same production byte pump with 197-frame reads, 31-frame
writes and forced EAGAIN. It has no ALSA imports or device output.

```sh
cc -std=c99 -O2 -Wall -Wextra -Werror \
  -DCF_IEC958_NO_MAIN -DCF_IEC958_COPY_ONLY \
  check-iec958-file.c iec958-relay.c -o check-iec958-file
python3 check-iec958-burst.py --self-test
python3 check-iec958-burst.py --ffmpeg /path/to/ffmpeg \
  --copy-helper ./check-iec958-file --evidence-dir /new/empty/path
```

The Python helper generates a 48kHz 997Hz tone, encodes AC-3, and asks FFmpeg
to mux eight IEC61937 S/PDIF bursts. It independently frames those payload
words as IEC958_SUBFRAME_LE, following ALSA's documented implementation layout:
16-bit words in bits12–27, left Z/X and right Y preambles, 192-frame channel
status and even parity. Consumer status marks non-audio, 48kHz and 16-bit words.
Only this test fixture performs framing; the production relay just copies bytes.

Twelve independent layout/negative checks include known vectors and corrupt
preamble, parity, channel status, validity/auxiliary bits, channel ordering,
block boundary and truncation. After the pump, it checks all subframe bits and
SHA-256, extracts the original IEC61937 bytes, demuxes AC-3 and decodes both
original and recovered AC-3 to compare identical, non-silent PCM. This is not a
conformance certification of every IEC958/IEC61937 feature.

The evidence directory preserves commands, logs, subframes, both encoded
streams, both decoded PCM streams and `result.json` with artifact hashes.
The initial verified `encoded-iec958-b` case processed 12,288 stereo frames /
98,304 bytes with equal input/output SHA-256
`557e8a2a9c99e95b09659a64099f02c848bc252651c67640132d7f3c409e8492`.

Primary implementation references:

- [ALSA pcm_iec958 framing](https://github.com/alsa-project/alsa-lib/blob/v1.2.8/src/pcm/pcm_iec958.c)
- [ALSA IEC958 channel-status definitions](https://github.com/alsa-project/alsa-lib/blob/v1.2.8/include/asoundef.h)
- [FFmpeg S/PDIF muxer source](https://github.com/FFmpeg/FFmpeg/blob/master/libavformat/spdifenc.c)
