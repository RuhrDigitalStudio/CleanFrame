# CleanFrame

Eine aufgeräumte Quellenübersicht für Apple TV an HDMI 1 und Switch oder Wii
an HDMI 3. Im Q60B-Aufbau bleibt HDMI 2 für die Sonos Beam reserviert.

| Projekt | Was du ausprobieren kannst | Voraussetzungen und Start |
| --- | --- | --- |
| **CleanFrame HDMI** | Tizen-App für HDMI-Quellenwahl, Vollbild und Rückkehr zur Übersicht | [App bauen, signieren und installieren](targets/samsung-tv/README.md) |
| **CleanFrame OS** | Eigenständige ARM-Linux-Oberfläche mit Quellenwahl, Bild und Ton. Lokal mit QEMU getestet. | [OS bauen, starten und testen](docs/CleanFrame-OS.md) |

## CleanFrame HDMI

![CleanFrame HDMI mit den Quellen Apple TV und Switch/Wii](docs/images/app-quellen.png)

*Browser-Aufnahme der App mit nachgebildeten Tizen-Schnittstellen.*

## CleanFrame OS

![CleanFrame OS mit Quellenwahl und Bild-/Ton-Einstellungen](docs/images/os-quellen.png)

*Bildschirmaufnahme des ARMv7-QEMU-Gasts.*

[Bild-Einstellungen](docs/images/os-bild.png) ·
[Ton-Einstellungen](docs/images/os-ton.png) ·
[Virtueller HDMI-Eingang](docs/images/os-hdmi.png)

## Ziel am Q60B

CleanFrame OS soll die Quellenübersicht schneller bereitstellen und die
Quellen schneller wechseln als Tizen. Zum Vergleich gehören ein sichtbares
HDMI-Bild und der erste Ton aus der Beam. Die Entwicklung verwendet
reproduzierbare Emulatorprüfungen. Ein Start auf der Nike-L-Platine, der
Rückweg nach einem frühen Bootfehler und Sonos-eARC unter CleanFrame OS
stehen noch aus. [Hardwarestand und offene Prüfungen](targets/q60b/README.md)

## Quellcode und Hinweise

Die App liegt in [`targets/samsung-tv/app`](targets/samsung-tv/app).
Die native Oberfläche liegt in [`ui`](ui), der Linux-A/V-Build in
[`targets/linux-av`](targets/linux-av). Herstellerabbilder, Signaturschlüssel
und private Gerätedaten gehören in lokale Arbeitsordner. Die
[Lizenzhinweise](licenses/README.md) nennen die eingebundenen Komponenten.
Eine gemeinsame Lizenz für den eigenen CleanFrame-Code ist in diesem
Entwicklungsstand noch festzulegen.
