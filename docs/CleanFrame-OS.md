# CleanFrame OS

CleanFrame OS startet einen nativen ARMv7-Viewer. Er zeichnet die Oberfläche
über fbdev oder DRM/KMS und kann konfigurierbare V4L2-, ALSA- und
CEC-Schnittstellen verwenden.

## Auf dem PC starten

Unter Windows benötigst du Python 3.13 mit `py` sowie QEMU oder 7-Zip für
den Downloadweg des Starters. Der erste Lauf lädt die benötigten,
prüfsummengebundenen Werkzeuge und Pakete. Im Repository-Stamm:

```bat
Start-CleanFrame.cmd
```

Steht `qemu-system-arm.exe` bereits zur Verfügung, kann `QEMU_ARM` den
Pfad angeben. `Start-CleanFrame.cmd smoke` prüft die Oberfläche. Die
Windows-Demo simuliert HDMI und Ton.

Unter Linux benötigst du einen Pfad ohne Leerzeichen, Python 3, Git,
GNU make, die Buildroot-Hostwerkzeuge und `qemu-system-arm`. Der erste
Build lädt Buildroot-Quellen und die ARM-Werkzeugkette.

```sh
bash build.sh --mode buildroot
bash run.sh --mode buildroot
```

Pfeile und Enter wählen Quelle oder Menü. **Home** oder **H** bringt dich
zur Übersicht. **Esc** verlässt die Bearbeitung, **+**, **−** und **M**
regeln Lautstärke und Stumm. **P** schaltet in der Demo das simulierte Signal.

## HDMI- und Tonpfad im Emulator prüfen

Für den Linux-A/V-Build benötigst du Python, einen statisch linkenden
ARM-Hardfloat-Crosscompiler und QEMU. Das Buildskript akzeptiert auch
`--zig PFAD`. Die Tests verwenden V4L2 Vivid für zwei Videogeräte und
ALSA Loopback für PCM.

```sh
python3 targets/linux-av/build.py --test-vivid
python3 targets/linux-av/check-vivid.py --qemu qemu-system-arm
```

Die Artefakte landen unter `out/`. Der Gast verwendet ein RAM-Dateisystem.
Seine Einstellungen gehen beim Ausschalten verloren.

Mit `Start-AV-Test.cmd` lässt sich ein bereits gebautes Testabbild mit
grafischer Ausgabe öffnen. Unter Windows verwendet der Packer dieselben
Quellen mit dem über `--zig` angegebenen Compiler.

![CleanFrame OS im Menü für Bild-Einstellungen](images/os-bild.png)

[Ton-Einstellungen](images/os-ton.png) ·
[Virtueller HDMI-Eingang](images/os-hdmi.png) ·
[UI-Quellcode und Build-Varianten](../ui/README.md) ·
[A/V-Konfiguration](../targets/README.md)

## Einsatz auf dem Samsung Q60B

Der Hardware-Port ist in Entwicklung. Die [Q60B-Übersicht](../targets/q60b/README.md)
nennt die benötigten Treiber, den Stand von HDMI und Sonos-eARC und die
offenen Nachweise für den Start und die Wiederherstellung. Der hier
dokumentierte Startweg führt über QEMU.
