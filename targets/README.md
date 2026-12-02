# CleanFrame mit HDMI und Sonos

## Samsung Q60B mit Tizen

Das signierte Widget **CleanFrame HDMI** hat die eigene Paketkennung
`CFHdmiLab1.Viewer`. Die vorhandene Quellenübersicht hat eine andere Kennung.
Der Viewer ermittelt die physischen Anschlüsse über Tizen und zeigt den
gewählten Eingang mit `tvwindow` im Vollbild an. Apple TV liegt auf HDMI 1,
Switch/Wii auf HDMI 3. HDMI 2 ist in diesem Aufbau der eARC-Anschluss der Beam
und erscheint deshalb nicht in der Quellenwahl. Die Zurück-Taste führt zur
Quellenwahl. Version 0.1.1 verfolgt Änderungen des HDMI-Signals auch nach dem
Öffnen. Sobald Tizen das Bild der aufgewachten Switch meldet, verschwindet
die Meldung über das fehlende Signal. Bestätigt Tizen ein aktives Signal auf
dem bereits gewählten Anschluss, öffnet der Viewer das Bild ohne einen
weiteren Befehl zum Umschalten. Die Browserprüfung deckt beide Abläufe mit
nachgebildeten TV-Rückmeldungen ab.

Die TV-Fernbedienung und der eingestellte Samsung-Tonausgang regeln die Sonos.
Das Widget greift die Lautstärketasten nicht ab und setzt weder Stummstatus
noch Lautstärke beim Quellenwechsel. Die TV-API gibt für die vorherige
Fenstersichtbarkeit keinen verlässlichen Wert zurück. Der Viewer prüft vor dem
Schließen, ob der Eingang inzwischen außerhalb der App gewechselt wurde.

Das lokal erstellte, unsignierte Paket liegt in `out/samsung-tv/`.
[Build, Signierung und Installation](samsung-tv/README.md)

## Eigenständiges Linux

Der [lokale Q60B-Build aus dem Live-Dump](q60b/README.md) verbindet den
eigenen ARM32-Userspace mit einem Hardware-Inventar für Nike-L. Er enthält
separat das originale Kernel-Image, die Gerätebäume und die gesicherten
Module. Seine Emulatortests verwenden den generischen Linux-Kernel.

Das ARMv7-Initramfs in `out/linux-av/initramfs.cpio.gz` enthält den nativen
Viewer, BusyBox und ALSA. Es erwartet einen bereits funktionierenden
Board-Kernel. Für den Nike-L im Q60B liegen hier kein verifiziertes
Board-Support-Paket mit HDMI-, Panel- und eARC-Treibern und kein bestätigter
Start- und Wiederherstellungsweg für einen eigenen Kernel vor. Die Modellangaben
für die Quellcodeanfrage bei Samsung lauten `GQ50Q60BAUXZG`, Firmware
`T-NKLBDEUC-1720.7` und Board-Kennung `samsung,sdp-nikel`. Von Interesse sind
Kernelquellen, Build-Konfiguration und Gerätebaum dieser Firmware sowie eine
Herstellerangabe zum alternativen Start und zur Wiederherstellung. Das
[Samsung Open Source Release Center](https://opensource.samsung.com/) war
bei der Prüfung am 1. Dezember 2026 nicht abfragbar.

| Funktion | Linux-Schnittstelle |
|---|---|
| Externes Bild | Ein V4L2-Capture-Gerät pro Eingang, sofern der Treiber ihn als eigenes Gerät bereitstellt. Bilder werden im Linux-Framebuffer ausgegeben. |
| Ton zur Soundbar | Standard ist Stereo-PCM mit 48 kHz. Optional leitet der [IEC958-Relay](linux-av/IEC958.md) explizit konfigurierte Subframe-Daten unverändert zwischen zwei passenden Hardware-Endpunkten weiter; ohne Konvertierung und mit Abbruch bei Pufferfehlern. Er implementiert keine Dolby-/Atmos-Codecs oder eARC-Aushandlung. Beim Wechsel und auf Home endet die vorherige Route. Ein passender Board-Treiber und der tatsächliche Empfang durch die Soundbar bleiben erforderlich. |
| Lauter, Leiser und Stumm | Linux-CEC-Adapter mit bereits zugewiesener TV-Adresse. Der Viewer zeigt einen Zahlenwert nur nach gültiger Lautstärkeantwort des Audiosystems. |
| Quelle aufwecken | Mit `CEC_SOURCE1` und `CEC_SOURCE3` kann die Auswahl jeweils einmal `Set Stream Path` an die gemessene physische CEC-Adresse senden. Der Viewer wartet parallel auf das erste Bild. |
| Panelhelligkeit | Backlight-Klasse des Board-Treibers mit Wertebereich und Rücklesen der Einstellung. |
| Bedienung | Linux-Eingabegeräte über evdev. Die Umsetzung der physischen Samsung-Fernbedienung in Linux-Tastencodes liegt beim Board-Treiber. |

Die Zuordnung steht in `linux-av/hardware.conf`. Leere Werte lassen die
jeweilige Funktion unkonfiguriert. Für einen Neubau mit bekannten Endpunkten
akzeptiert `linux-av/build.py` eine separate Datei über `--board-config`.
Die Zuordnung des Q60B lässt sich aus den Nummern der Testgeräte nicht ableiten.
Die CEC-Quellenadressen stehen in Punktnotation wie `1.0.0.0`.
Die Oberfläche verwendet weiterhin die Videopuffer als Nachweis für ein Bild.
Bei Home, Einstellungen oder einem Quellenwechsel endet die Beobachtung des
vorherigen CEC-Auftrags. Der Adapter kann bereits eingereihte Nachrichten
noch senden. [Linux-CEC-Schnittstelle](https://docs.kernel.org/userspace-api/media/cec/cec-ioc-receive.html)
Die optionalen [PCM-Profile für 6 oder 8 Kanäle](linux-av/MULTICHANNEL.md)
fordern die Kanalzahl ausdrücklich an. Sie versprechen keine physische
Lautsprecherzuordnung oder Atmos-Unterstützung; die tatsächliche Abtastrate
muss am Treiber geprüft werden.

## Test auf dem PC

Der [Einsatzstand für den Q60B](q60b/README.md) enthält die
gemessenen Startzeiten, Quellenwechsel, Renderleistung und die noch offenen
Gerätenachweise. Die zusätzliche A72-Abbildung unter
`out/linux-av-a72-compat/qa-image` verwendet dieselbe ARM32-Oberfläche.
Mit installiertem QEMU startet diese Prüfung die beiden virtuellen Eingänge
auf vier emulierten Cortex-A72:

```sh
python3 targets/linux-av/check-vivid.py --cpu-profile a72 --qemu qemu-system-aarch64 --image-dir out/linux-av-a72-compat/qa-image
```

**Start-AV-Test.cmd** startet die mitgelieferte AV-Abbildung mit vier emulierten
Cortex-A72 in QEMU. Fehlt das A72-Verzeichnis, verwendet der Starter die
A15-AV-Abbildung. Mit `Start-AV-Test.cmd --headless` läuft der Gast ohne
grafisches QEMU-Fenster. Darin erzeugt der
Linux-Treiber `vivid` die Bilder zweier virtueller Eingänge. Über Home oder H
kehrt man zur Auswahl zurück. Beim Ton prüft eine virtuelle ALSA-Verbindung
den Datenweg. Im QEMU-Test wird kein Ton an den Raumlautsprecher ausgegeben.

Für den Neubau unter Linux werden Python 3 und ein statisch linkender
ARMv7-Hardfloat-Crosscompiler benötigt. Der Python-Packer prüft die
Debian-Pakete anhand der hinterlegten SHA256-Werte. Unter Windows ist als
Compiler auch das portable Zig über `--zig PFAD` verwendbar.

```sh
python3 targets/linux-av/build.py --test-vivid
python3 targets/linux-av/check-vivid.py --qemu qemu-system-arm
```

Der [Linux-Integrationstest](../out/linux-av/verified/result.json) prüft
Vollbild auf beiden virtuellen Eingängen, die Stereo-Testsignale und das
Schließen der alten Bild- und Tonverbindung vor Home. Die
[Browserprüfung](../out/samsung-tv/qa/result.json) prüft das Samsung-Widget
mit nachgebildeten TV-APIs. Der Wert unter `HTAudioIn` lässt sich mit
`tools/sonos-status.py` bei einer angeschlossenen Beam auch separat lesend prüfen.

In den Linux-Einstellungen wechselt Links/Rechts zwischen **Bild** und **Ton**.
Mit Runter wählst du einen verfügbaren Eintrag. Helligkeit wird mit OK
bestätigt. Zurück verwirft die Vorschau. Unter Ton regelt Links/Rechts die
Lautstärke des erkannten CEC-Empfängers. OK schaltet Stumm um, wenn der
entsprechende Eintrag ausgewählt ist. Home führt zur Quellenwahl. Die Anzeige
von ARC oder eARC setzt einen lesbaren, konfigurierten extcon-Anbieter voraus.

Optional steuern Pfeile, OK, Zurück und Wiedergabe/Pause das Apple TV bei
laufendem HDMI-1-Bild. Dazu müssen `CEC`, die bestätigte physische
`CEC_SOURCE1`-Adresse und `CEC_APPLE_TV_LOGICAL` mit `4`, `8` oder `11`
konfiguriert sein. Home öffnet weiterhin die Quellenwahl. Die Lautstärke
bleibt beim CEC-Tonempfänger. Die Q60B-Vorgaben lassen die Zuordnungen offen.

Das lokale Release-Paket lässt sich nach den Builds und Prüfungen reproduzierbar
zusammenstellen. Der Befehl funktioniert mit einem absoluten Skriptpfad auch
außerhalb des Projektverzeichnisses:

```sh
python3 tools/package-release.py --check-only
python3 tools/package-release.py
```

Das Ergebnis ist `out/CleanFrame-HDMI-und-Sonos.zip`. Der Packer prüft die
Bild-/Viewer-Hashes gegen die Linux- und A72-Prüfberichte sowie den Inhalt des
bereits signierten Widgets. Fehlende Pflichtdateien oder abweichende Hashes
brechen den Vorgang ab. Gepackt werden Quelltexte, die freigegebenen lokalen
Artefakte und die promovierten JSON-/PNG-Belege unter
`out/linux-av/verified/messungen/`; Schlüssel, temporäre Dateien und entpackte
Build-Caches bleiben draußen. Der Befehl baut, signiert und installiert nichts.

Ob die echte Beam Ton empfängt und welches Format ankommt, zeigt die Sonos-App
im Heimkinoraum. [Sonos-Anleitung zum Audioformat](https://support.sonos.com/de-de/article/check-your-sonos-home-theater-audio-format)

Der lokale [5.1-Kanaltest](../out/av-testmedien/CleanFrame-5.1.mp4) spielt
zwölf Sekunden lang sechs leise Testtöne nacheinander. Im Bild steht jeweils
der aktive Kanal. Das Ergebnis am Apple TV hängt auch von Player und
Ausgabeformat ab. Meldet die Beam während der Wiedergabe beispielsweise
Mehrkanal-PCM 5.1, erfordert das an dieser Verbindung eARC. PCM 2.0 oder
Dolby Digital 5.1 lassen die Frage offen. Die Statusabfrage kennzeichnet
das getrennt vom direkt ausgehandelten Linkzustand.
[Von Sonos unterstützte Audioformate](https://support.sonos.com/de-de/article/supported-home-theater-audio-formats)
