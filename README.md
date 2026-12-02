# CleanFrame

A focused HDMI source menu for Apple TV on HDMI 1 and Switch or Wii on HDMI 3. In the Q60B setup, HDMI 2 is reserved for the Sonos Beam.

The project has two parts. **CleanFrame HDMI** runs as an app on Samsung Tizen and uses the TV's own HDMI playback and audio controls. **CleanFrame OS** is the standalone Linux project, with its own source picker, video rendering and settings UI.

| Project | What you can try | Setup |
| --- | --- | --- |
| **CleanFrame HDMI** | Tizen TV app for source selection, full-screen HDMI and returning to the menu. English and German builds are available. | [Build, sign and install the app](targets/samsung-tv/README.md) |
| **CleanFrame OS** | Standalone ARM Linux with a native source menu and picture and sound controls. Tested locally in QEMU. | [Build, run and test the OS](docs/CleanFrame-OS.md) |

## CleanFrame HDMI

- Choose Apple TV or Switch/Wii with the Samsung remote and open that input in full screen.
- See whether an input has a signal. If a console starts sending video after the HDMI input is opened, the app clears the no-signal message when Tizen detects the picture.
- Press **Back** to return to the source menu. The app checks whether Tizen or another app has since changed the input before it attempts to restore the previous source.
- Use the Samsung remote as usual for volume and mute. Tizen routes audio to the configured output, including the Beam in the Q60B setup.

Choose the English or German release, then sign and run the widget with your own Samsung TV certificate profile. [Downloads](https://github.com/RuhrDigitalStudio/CleanFrame/releases) · [Install and run on a TV](targets/samsung-tv/README.md#install-on-a-samsung-tv)

![English CleanFrame HDMI source menu with Apple TV and Switch or Wii](docs/images/app-quellen.png)

*Browser test of the app using simulated Tizen APIs.*

[German app screenshot](docs/images/app-sources-de.png)

## CleanFrame OS

- **Source picker and settings.** The native UI renders through fbdev or DRM/KMS. Home returns to the picker. Picture and sound settings use the controls exposed by the configured Linux drivers.
- **Video and audio.** The viewer accepts standard V4L2 inputs, supports direct DMA-BUF scanout on compatible paths and can relay PCM through ALSA. The QEMU tests exercise two virtual video inputs, audio routing and return to Home.
- **Remote and receiver controls.** Configured HDMI-CEC devices can receive source wake and playback commands. The volume overlay shows the level reported by the audio receiver.

Start the Windows demo with `Start-CleanFrame.cmd` from the checkout. The build guide also covers Linux and the separate A/V test image. [PC setup and controls](docs/CleanFrame-OS.md)

![CleanFrame OS source menu in QEMU](docs/images/os-quellen.png)

*ARMv7 QEMU screenshot. The current OS prototype uses German on-screen labels.*

[Picture settings](docs/images/os-bild.png) · [Sound settings](docs/images/os-ton.png) · [Virtual HDMI input](docs/images/os-hdmi.png)

## Q60B development goal

CleanFrame OS aims to reach a usable source menu and switch HDMI sources faster than Tizen. The planned comparison measures cold boot, return to Home, first visible HDMI picture and first sound from the Beam on the same TV. The tested OS environment today is QEMU. Native boot on the Nike-L board, early-boot recovery, real HDMI playback and Sonos eARC on CleanFrame OS still need device tests. [Q60B status and prerequisites](targets/q60b/README.md)

### Development update · December 2, 2026

The local CleanFrame OS development build can now start the source menu with
an initially inactive DRM output and no fbdev device. In ARMv7 QEMU with
Linux 5.4.77, it selected a mode advertised by the virtual connector. On
exit, the connector returned to its original inactive state. This update
reports local development builds ahead of the public source snapshot.

| Area | Verified in QEMU |
| --- | --- |
| Cold-start display | Screenshots confirmed the source menu, Picture and Sound settings, and return to Home. |
| HDMI workflow | Both virtual inputs showed V4L2 test frames after cold start. Returning to Home closed the active capture stream and reaped its PCM relay process. |
| Direct scanout | A separate 47-check regression run passed on an already active DRM display. It covered both virtual sources, DMA-BUF scanout and pixel-exact restoration of the previous display. |
| Recovery and timing | The emulator started a known-good fallback image after simulated startup failures. An earlier six-run comparison of two emulator boot configurations measured median times of about 0.86–0.87 seconds to the first verified source-menu pixels. |

These results cover the virtual display, test inputs and ALSA loopback. The
physical Q60B still needs a reversible boot and recovery test, real HDMI
playback on inputs 1 and 3, Beam eARC playback, and a timing comparison
against Tizen. The installable TV release remains the [English and German
Tizen app](https://github.com/RuhrDigitalStudio/CleanFrame/releases).

## Source code and third-party notices

The Tizen app is in [`targets/samsung-tv/app`](targets/samsung-tv/app), the native UI in [`ui`](ui), and the Linux A/V build in [`targets/linux-av`](targets/linux-av). This repository provides source code, build and test procedures, and UI screenshots. Keep firmware, hardware dumps, private device information and signing profiles outside the repository. See the [third-party notices](licenses/README.md). A license for the original CleanFrame code has yet to be selected.
