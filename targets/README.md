# CleanFrame HDMI and Sonos

## Tizen app

The [CleanFrame HDMI setup guide](samsung-tv/README.md) covers packaging, signing and installing the English and German builds. The app maps Apple TV to HDMI 1 and Switch or Wii to HDMI 3. In the target setup HDMI 2 serves the Sonos Beam through eARC. Tizen controls audio output, volume and mute.

The app watches for signal changes after opening an input. An explicitly active signal on the requested input can skip a redundant source selection. Closing checks that the current source still belongs to the app before it hides the video or restores the previous input.

## Standalone Linux

The [Q60B status](q60b/README.md) describes the Nike-L hardware requirements. The Linux initramfs includes the native viewer, BusyBox and ALSA. It requires a working board kernel and drivers for each enabled function.

| Feature | Linux interface |
| --- | --- |
| Video input | V4L2 capture device per HDMI input, drawn through fbdev or DRM/KMS |
| Sound | 48 kHz stereo PCM by default. Optional [six- and eight-channel PCM](linux-av/MULTICHANNEL.md) and [IEC958 subframe transport](linux-av/IEC958.md) require suitable ALSA endpoints. |
| Volume and mute | Linux CEC with the TV and audio-system addresses configured. The viewer shows a numeric volume only after a valid receiver reply. |
| Source wake | A configured physical CEC address lets source selection send `Set Stream Path` while the viewer waits for a video buffer. |
| Panel brightness | The Linux backlight class with range and write readback |
| Remote | Linux evdev exposed by the relevant board and remote drivers |

Use [`linux-av/hardware.conf`](linux-av/hardware.conf) as a template. Pass a separate configuration with `build.py --board-config PATH`. Empty values leave the feature unconfigured. Physical CEC addresses use dotted notation such as `1.0.0.0`.

For optional Apple TV navigation with HDMI 1 active, configure `CEC`, the verified `CEC_SOURCE1` physical address and `CEC_APPLE_TV_LOGICAL` as `4`, `8` or `11`. Arrow keys, OK, Back and Play/Pause can then be forwarded. Home returns to the source menu. Volume remains routed to the CEC audio system.

## QEMU tests

The [OS guide](../docs/CleanFrame-OS.md) covers the standard build and test. An optional [Cortex-A72 image](linux-av/A72-COMPAT.md) runs the same ARM32 viewer through ARM64 compatibility mode. Vivid and ALSA Loopback supply virtual picture and sound.

In the Linux settings, Left/Right changes the **Bild** or **Ton** category. Down selects a control, OK applies a brightness preview, and Back cancels it. In sound settings, Left/Right adjusts volume on the detected CEC receiver. OK toggles mute in the relevant row. The displayed ARC/eARC status requires a configured, readable extcon endpoint.

## Physical Sonos checks

The Sonos app shows the incoming format in the home theater room. [Sonos audio-format guide](https://support.sonos.com/en-us/article/check-your-sonos-home-theater-audio-format)

`tools/sonos-status.py` can read `HTAudioIn` from an explicitly supplied local Beam IP address. `tools/make-surround-check.py` can generate a test clip with six individually identified tones. The actual output depends on the player and TV settings. Multichannel PCM 5.1 received by the Beam provides an eARC-specific check for this setup. Stereo PCM and Dolby Digital 5.1 can also traverse ARC. [Supported Sonos formats](https://support.sonos.com/en-us/article/supported-home-theater-audio-formats)
