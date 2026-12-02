# CleanFrame

A focused HDMI source menu for Apple TV on HDMI 1 and Switch or Wii on HDMI 3. In the Q60B setup, HDMI 2 is reserved for the Sonos Beam.

| Project | What you can try | Setup |
| --- | --- | --- |
| **CleanFrame HDMI** | Tizen TV app for source selection, full-screen HDMI and returning to the menu. English and German builds are available. | [Build, sign and install the app](targets/samsung-tv/README.md) |
| **CleanFrame OS** | Standalone ARM Linux with a native source menu and picture and sound controls. Tested locally in QEMU. | [Build, run and test the OS](docs/CleanFrame-OS.md) |

## CleanFrame HDMI

![English CleanFrame HDMI source menu with Apple TV and Switch or Wii](docs/images/app-quellen.png)

*Browser test of the app using simulated Tizen APIs.*

[German app screenshot](docs/images/app-sources-de.png) · [App downloads](https://github.com/RuhrDigitalStudio/CleanFrame/releases)

## CleanFrame OS

![CleanFrame OS source menu in QEMU](docs/images/os-quellen.png)

*ARMv7 QEMU screenshot. The current OS prototype uses German on-screen labels.*

[Picture settings](docs/images/os-bild.png) · [Sound settings](docs/images/os-ton.png) · [Virtual HDMI input](docs/images/os-hdmi.png)

## Q60B development goal

CleanFrame OS aims to make the source menu ready and switch HDMI sources faster than Tizen. The comparison measures first visible HDMI picture and first sound from the Beam. Native boot on the Nike-L board, recovery from an early boot failure and physical Sonos eARC under CleanFrame OS remain unverified. [Q60B status and prerequisites](targets/q60b/README.md)

## Source code and third-party notices

The Tizen app is in [`targets/samsung-tv/app`](targets/samsung-tv/app), the native UI in [`ui`](ui), and the Linux A/V build in [`targets/linux-av`](targets/linux-av). This repository provides source code, build and test procedures, and UI screenshots. Keep firmware, hardware dumps, private device information and signing profiles outside the repository. See the [third-party notices](licenses/README.md). A license for the original CleanFrame code has yet to be selected.
