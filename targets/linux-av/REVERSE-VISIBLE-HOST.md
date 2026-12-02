# Reproduce the isolated high-resolution virtual scanout checks

This is an opt-in QEMU test, separate from the product image and normal starter.
It uses a static ARM32 `check-reverse-prime` built from the reviewed QA source
and the stock A72/COMPAT QA image prepared by `prepare-a72-qa.py`.
No Samsung firmware, TV tools, disk image, network or device passthrough is used.

From `cleanframe-os`, substitute the actual explicit host paths:

```sh
python3 targets/linux-av/prepare-a72-probe.py \
  --base-image out/linux-av-a72-compat/qa-image \
  --program PATH/TO/check-reverse-prime-arm \
  --arg=--qa-kms-export-vivid-scanout-1080p-once \
  --seconds 25 --out out/qa-reverse-1080-image

python3 targets/linux-av/check-reverse-visible.py \
  --qemu PATH/TO/qemu-system-aarch64 \
  --image out/qa-reverse-1080-image \
  --height 1080 --out out/qa-reverse-1080-evidence
```

Only after that succeeds with full capture-timing/format and CRTC restoration,
repeat with the `2160p-once` argument, `--height 2160`, and separate image/evidence
directories. The candidate itself requires an enumerated progressive timing
near 60 Hz and an exact advertised KMS mode; it refuses unsupported layouts.

The probe initializer mounts only guest proc/sysfs/devtmpfs and loads the
matching ARM64 modules from the QA image. Its explicit capture topology is:

```
vivid n_devs=2 node_types=1,1 num_inputs=1,1 input_types=3,3 allocators=0,0
snd-aloop index=0 pcm_substreams=4
```

The host runner supplies these two **synthetic QA permission flags** on the
guest command line; they are not device boot or security settings:

```
cleanframe.reverse_prime_qa=1 cleanframe.reverse_prime_scanout=1
```

It also explicitly uses modern virtio MMIO
(`-global virtio-mmio.force-legacy=false`) and
`virtio-gpu-device,xres=3840,yres=2160`. The latter sets the virtual output
preference; advertised DRM modes and actual capture readback remain required.
The CPU is Cortex-A72 with four virtual CPUs and 1424 MiB configured memory.

`check-reverse-visible.py` validates input hashes, runs only its bounded QEMU
child, and writes screenshots/logs into the separate evidence directory. It
captures three held frames through QMP and checks their actual dimensions and
color content. Success additionally requires the candidate's successful
cleanup and restoration reports. The guest watchdog is 25 seconds; the host
has a separate 35-second bound and terminates only its owned guest on failure.
Host screenshot analysis needs Python Pillow. The input image is not changed.

Both 1920×1080 and 3840×2160 have passed this three-frame test in the recorded
development guest. This proves virtual capture into DRM-owned shared memory
and visible virtual scanout. It does not prove sustained 4K60, continuous
buffer reuse/fencing, physical HDMI/eARC, or Samsung Nike-L compatibility.

## Finite continuous buffer-reuse check

The newer probe also offers a separate short continuous test. Prepare another
image, using `--arg=--qa-stream-1080p-5s --seconds 30`, and run:

```sh
python3 targets/linux-av/check-reverse-stream.py \
  --qemu PATH/TO/qemu-system-aarch64 \
  --image out/qa-reverse-stream-1080-image \
  --height 1080 --out out/qa-reverse-stream-1080-evidence
```

Run the probe's `--self-test` first by preparing a separate image with that
argument and using the runner's `--self-test` in place of `--height`.
Only after clean restoration, repeat with `--qa-stream-2160p-5s`, height 2160,
and a separate image. Repeat the 2160p runner with a new evidence directory
to obtain a second independent guest boot with identical image and settings.

This serial-only runner performs no QMP requests or screenshot pulls. It adds
the third synthetic flag `cleanframe.reverse_prime_stream=1`. The guest has a
30-second watchdog and the host a separate 40-second deadline. Three matching
DRM flip-complete warmups are excluded. The measured section stops at **five
seconds or 180 matching flip completions**, whichever comes first. At about
60 completions/s the actual measured window is therefore about three seconds.
Each frame includes 576 sampled pixel comparisons. A prior displayed buffer is
requeued only after the matching driver flip-completion event. Restoration
and owned-buffer cleanup remain mandatory success conditions.

Recorded runs: 1080p produced 180 completions in 3.000280400 seconds; two
independent 2160p boots produced 180 in 2.991715600 and 3.003109696 seconds.
All three had zero steady capture-sequence gaps/duplicates and successful
timing/format/CRTC restoration. These rates describe virtual driver-completion
ordering. Strict interval-over-period counters include ordinary timing jitter;
they do not count physical missed refreshes. This bounded test does not prove
physical presentation fences, prolonged 4K60 stability or any TV hardware path.

A distinct optional stability action uses the fixed candidate argument
`--qa-stream-2160p-60s`. Prepare a new image with `--seconds 85`, then invoke
`check-reverse-stream.py --height 2160 --stability-60s` with explicit QEMU,
image and new evidence paths. It stops at 60 seconds or 3,600 matching flip
completions. Its internal alarm is 80 seconds, the separate guest watchdog is
85 seconds, and the host deadline is 95 seconds; it makes no QMP requests. Success
requires the matching budget metadata, the completed frame limit or at least
59 seconds of the duration window, and the same complete restoration checks.
It remains an isolated synthetic-driver stability test.

The recorded stability run completed its 60.000-second bounded window with
3,594 matching flip completions (59.9/s) and 3,595 sampled frames, including one
final sampled frame that was not submitted at the time boundary. It recorded
17 V4L2 sequence gaps, 11 sequence duplicates and 25 capture intervals longer
than 1.5 nominal periods. Timing/format and original CRTC restoration succeeded,
all owned resources were cleaned, and no pending flip remained. These nonzero
sequence counters prevent a claim of uninterrupted or drop-free 4K60.
