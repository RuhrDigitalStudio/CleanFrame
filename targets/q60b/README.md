# Samsung Q60B / Nike-L

Zielgerät ist der **GQ50Q60BAUXZG** mit Firmware **T-NKLBDEUC 1720.7**.
CleanFrame OS soll Apple TV und Switch/Wii, die Sonos Beam, die native
Quellenübersicht und die Bild-/Toneinstellungen direkt bedienen.

| Bereich | Bisher geprüft | Für den Betrieb am TV erforderlich |
| --- | --- | --- |
| Start und Rückweg | ARMv7-QEMU mit Linux 5.4.77. Rückfall auf ein bekanntes Abbild im Emulator. | Mit Nike-L kompatibler Kernel, bestätigter temporärer Startweg und getestete Wiederherstellung nach frühem Bootfehler. |
| HDMI | Beide virtuellen Quellen und die KMS-Ausgabe im Gast. | Belegter HDMI- und Panel-Treiberpfad auf der Platine mit Apple TV, Switch/Wii, den benötigten Formaten und regulärem HDCP. |
| Sonos | PCM im virtuellen ALSA-Test. | Aushandlung des Hardware-eARC-Links und ein von der Beam bestätigtes Audioformat. |
| Bedienung | Home, Quellenwahl und Einstellungen im Emulator. | Physische Fernbedienung, Standby, Bild und Ton am Gerät prüfen. |
| Geschwindigkeit | Emulatorzeiten für lokale Optimierungen. | Dieselben Start- und Umschaltstrecken auf dem physischen Q60B gegen Tizen messen. |

## Lokaler Build

Die generische [OS-Anleitung](../../docs/CleanFrame-OS.md) benötigt keinen
Samsung-Dump. `build.py` dient der separaten Gegenprüfung mit einer
passenden lokalen Hardware-Referenz und erwartet deren verifizierte
Eingänge. `prepare-armv7-qa.py` baut ein reproduzierbares QEMU-Abbild mit
einem zuvor geprüften Linux-5.4.77-Testkernel. Samsung-Binärdateien gehören
zur separaten Geräte-Referenz außerhalb des Repositories.

```sh
python3 targets/q60b/build.py --help
python3 targets/linux-av/prepare-armv7-qa.py --help
```

Für den späteren Gerätevergleich wertet
[`compare-device-timing.py`](compare-device-timing.py) markierte Frames aus.
Startpunkte und Endpunkte werden paarweise unter denselben Bedingungen
aufgenommen. Der Vergleich hält HDMI-Bild und ersten hörbaren Beam-Ton
getrennt fest.
