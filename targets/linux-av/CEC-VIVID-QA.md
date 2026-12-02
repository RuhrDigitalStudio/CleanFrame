# Virtual CEC integration test

`check-cec-vivid.c` includes the unchanged production `controls.c` and exercises
its key/status workers through real Linux CEC ioctls and the vivid emulated bus.
It is a separate optional QA executable, not part of the default guest setup.
No TV, Beam, physical CEC/audio endpoint or eARC negotiation is involved.

The [first A72 test evidence](../../out/linux-av/verified/messungen/a72-cec.json)
records **16 checks passed**, kernel delivery and cleanup:

- Volume35→36 after Up,36→35 after Down, and mute reported true.
- Receiver volume127 remains unknown rather than becoming a displayed number.
- Two Up, one Down and one Mute generated exactly four press/release pairs.
- Four status requests had four acknowledged replies; production worker/status
  correlation succeeded. Workers were joined and owned virtual roles released.

The [2 December retest](../../../.local/cf-os-tools/dec02-cec-source-vivid/repeat-results.json)
passed **22 checks in each of three independent QEMU starts**. It also
verified two received broadcast `Set Stream Path` messages (to physical
addresses `1.0.0.0` and `3.2.0.0`), duplicate suppression while the first
transmit was pending, and closure of the application's pending descriptor
on cancellation. The four volume press/release pairs and four status replies
still passed in each run. The tests exercise only the virtual CEC bus.

The [settings status test](../../../.local/cf-os-tools/dec02-settings-cec-vivid/run-result.json)
passed **25 checks** on the same virtual bus. Two pending refresh requests
produced one `Give Audio Status` exchange and no volume or mute key.
The synthetic receiver reported level 35 and mute off before the first
explicit volume key. The subsequent key tests produced four press/release
pairs, bringing the total to five status replies with five acknowledgements.

The [Apple playback test](../../out/q60b-apple-cec/qa-cec-confirmed/result.json)
passed **38 checks** using the same Linux CEC ioctls and the synthetic vivid
bus. The audio and source-switching checks passed before the output was
reassigned from AudioSystem5 to Playback4. A bus monitor confirmed one press
and one release for each of the four directions, OK, Back and Play/Pause,
all sent from TV0 to Playback4. The playback endpoint reported physical
address `1.0.0.0` and Apple vendor ID `00:10:FA`. The Play/Pause operand
was `0x61`. A mismatched configured physical address and a different
advertised vendor ID each yielded zero control frames. Passing volume and
mute actions to the playback API also yielded zero control frames. Physical
Apple TV behavior and Sonos/eARC remain unverified.
[Serial log](../../out/q60b-apple-cec/qa-cec-confirmed/serial.log)

Only fresh adapters with driver `vivid`, exact cap0/out0 names and physical
addresses0/0x1000 are accepted. Existing logical addresses cause refusal.
The test claims TV0 and AudioSystem5 on that guarded pair, then releases the
audio role and claims Playback4 on the same virtual output. Its userspace
audio endpoint models the receiver response. Linux supplies the playback
identity replies for the configured logical role and vendor.

For a separately prepared disposable guest, load vivid with:

```sh
n_devs=1 node_types=0x101 num_inputs=1 input_types=3 num_outputs=1 output_types=1
```

Build and run with the normal static ARM compiler:

```sh
zig cc -target arm-linux-musleabihf -mcpu=cortex_a15 -std=c99 \
  -D_DEFAULT_SOURCE -O2 -static -pthread -Wall -Wextra -Werror \
  check-cec-vivid.c -o check-cec-vivid-arm
/usr/bin/check-cec-vivid --synthetic-only --tv /dev/cec0 --audio /dev/cec1
```

Prepare the isolated guest from the workspace with the ARM executable
built above, or with the saved executable for the confirmed run.

```powershell
py -3.13 -B cleanframe-os/targets/linux-av/prepare-a72-probe.py `
  --base-image cleanframe-os/out/q60b-evdev-hotplug/qa-a72-image `
  --program cleanframe-os/out/q60b-apple-cec/check-cec-vivid-final-arm `
  --vivid-cec --seconds 28 --arg=--synthetic-only --arg=--tv --arg=/dev/cec0 `
  --arg=--audio --arg=/dev/cec1 --out cleanframe-os/out/q60b-apple-cec-retest
```

The current executable has a 25-second inner deadline. The confirmed
playback run used a 28-second guest watchdog and a 37-second host timeout.
The result includes the QEMU command, kernel and probe hashes, source
hashes, and all seven key traces. For a retest, use its command with the
new guest's `Image` and `initramfs.cpio.gz`. Success requires
`CFCEC RESULT` with `passed=true`, `CFPROBE EXIT status=0`, and QEMU exit 0.

The earlier settings status run used a 15-second inner deadline, an
18-second guest watchdog and a 24-second host timeout. Its executable SHA-256 is
`fd443cd2776d63c944b2b5844c39906c9bd1d29eec687f7f623bd15705b07b14`.

Primary references: [vivid CEC documentation](https://docs.kernel.org/admin-guide/media/vivid.html#cec-consumer-electronics-control),
[exact6.1 virtual bus implementation](https://github.com/gregkh/linux/blob/v6.1.176/drivers/media/test-drivers/vivid/vivid-cec.c),
[CEC follower/initiator modes](https://docs.kernel.org/userspace-api/media/cec/cec-ioc-g-mode.html).
