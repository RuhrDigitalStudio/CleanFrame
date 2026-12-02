# Samsung Q60B / Nike-L

The target is the **GQ50Q60BAUXZG** running **T-NKLBDEUC 1720.7**. The intended setup uses Apple TV on HDMI 1, Switch or Wii on HDMI 3, and a Sonos Beam over eARC.

| Area | Verified so far | Required on the physical Q60B |
| --- | --- | --- |
| Boot and recovery | ARMv7 QEMU with Linux 5.4.77. Emulator fallback to a known image. | A Nike-L-compatible kernel, a confirmed temporary boot path and a recovery test after an early boot failure. |
| HDMI | Both virtual sources and KMS output in QEMU. | Working HDMI and panel drivers with the intended input formats and normal HDCP operation. |
| Sonos | PCM transport in an ALSA loopback test. | Hardware eARC negotiation and a received audio format confirmed by the Beam. |
| Controls | Home, source selection and settings in QEMU. | Physical remote, standby, picture and sound checks on the TV. |
| Performance | Local emulator measurements. | Compare the same boot, switching and interaction sequences against Tizen on the TV. |

## Local build

The [generic OS setup](../../docs/CleanFrame-OS.md) works with public dependencies. `build.py` validates a matching hardware reference supplied separately by the developer. `prepare-armv7-qa.py` builds an emulator image using a previously verified Linux 5.4.77 test kernel.

```sh
python3 targets/q60b/build.py --help
python3 targets/linux-av/prepare-armv7-qa.py --help
```

For device benchmarks, [`compare-device-timing.py`](compare-device-timing.py) compares matching annotated runs. Record the start and end frames under the same conditions and report first HDMI picture and first audible Beam output separately.
