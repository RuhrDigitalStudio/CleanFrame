# Optionales PCM mit sechs oder acht Kanälen

Für eine Linux-Plattform mit passenden ALSA-Treibern kann der vorhandene Audiopfad pro HDMI-Eingang ein festes Kanalprofil anfordern:

```ini
AUDIO1=hw:0,1,0
AUDIO3=hw:0,1,2
AUDIO_OUT=hw:0,0,1
AUDIO_PROFILE1=pcm-6ch
AUDIO_PROFILE3=pcm-8ch
```

Diese Adressen sind **Beispiele**; die realen Capture-/Playback-Geräte müssen vom Boardtreiber bereitgestellt werden. Leeres Profil oder `pcm-stereo` behält die bisherigen Stereoargumente bei. Der getrennte `iec958-subframe-le`-Pfad bleibt unverändert. `AUDIO_RATE1/3` gehört zu IEC958; die neuen PCM-Profile fordern immer 48.000 Hz an.

Die neuen Profile verwenden `S16_LE`, interleaved, mit exakt sechs beziehungsweise acht Samplepositionen pro Frame. Ein Sampleindex wird zum gleichen Ausgabeindex transportiert; eine vom Treiber bestätigte Zuordnung zu Front/Center/LFE/Surround ist damit **nicht** nachgewiesen. Es gibt keine Erkennung des Eingangsformats, kein Downmix, keine Matrix-, MAT-/Atmos-Decodierung und keinen zusätzlichen Codec. Für 24-/32-Bit-PCM sind diese Profile nicht implementiert.

Nur numerische ALSA-Endpunkte `hw:C,D` oder `hw:C,D,S` werden für diese Profile zugelassen. `default`, `plug`, `plughw`, Kartennamen und Konfigurationsausdrücke werden abgewiesen. `alsaloop` erhält `-c 6` beziehungsweise `-c 8` und zusätzlich `-a 2`: So übernimmt sein automatischer Slave-Modus nicht unbemerkt eine andere Kanalzahl. Ein nicht unterstütztes Kanal-/Sampleformat beendet den neuen Pfad; es wird kein Stereo-Ersatzpfad gestartet. Ein gestarteter Prozess ist noch kein erfolgreicher Audiofluss.

**Abtastratengrenze:** Die eingebundene alsaloop-Version 1.2.8 verwendet intern `snd_pcm_hw_params_set_rate_near`. Deshalb bedeutet `-r 48000` eine Anforderung und keine allgemeine Garantie der tatsächlich ausgehandelten Rate. Die bestehende PCM-Behandlung unterschiedlicher Gerätraten bleibt erhalten. Nur die nachfolgend geprüften Testendpunkte werden auf tatsächlich 48.000 Hz kontrolliert. Für abweichende Hardware sind Rate, Takt, Latenz und Lautsprecherlayout separat zu prüfen. [ALSA-Originalimplementierung](https://github.com/alsa-project/alsa-utils/blob/v1.2.8/alsaloop/pcmjob.c).

## Gastprüfung

`check-pcm-multichannel.c` wird zusammen mit `controls.c` gebaut und ohne Argumente nur im isolierten `snd-aloop`-Gast ausgeführt. Er prüft beide echten Produktionsprofile über Kernel-Loopback: Quelle `hw:0,0,0` → Capture `hw:0,1,0` → Produktionsroute → Playback `hw:0,0,1` → Aufnahme `hw:0,1,1`. Er benötigt `/proc`, die drei vorhandenen ALSA-Werkzeuge und mindestens zwei Loopback-Substreams; alle Dateien liegen unter einem eigenen temporären RAM-Verzeichnis.

Jeder Kanal erhält eine unabhängige deterministische Samplefolge mit positiven und negativen Werten. Pro Kanal müssen drei exakte 128-Frame-Ausschnitte am richtigen Sampleindex ankommen. Zusätzlich müssen drei vollständige interleaved Ausschnitte passen, damit voneinander verschobene Kanäle nicht bestehen. Die tatsächlichen Kernelparameter für Capture/Playback werden separat auf Rate 48.000, Kanalzahl und `S16_LE` geprüft.

Negative Gastfälle fixieren die Ausgabeseite auf Stereo. Die angeforderte Sechs-/Achtkanalroute muss dann abbrechen und darf weder Ton noch einen Downmix erzeugen. Danach werden Beendigung und Reaping geprüft. Konvertierende Gerätealiase und unbekannte Profile dürfen überhaupt keinen Kindprozess erzeugen. Der getrennte Testprozess besitzt einen 18-Sekunden-Wächter für seine eigene Prozessgruppe.

`--self-test` prüft den Datenprüfer ohne Gerätezugriff: korrekte Kanäle bestehen; Stille, vertauschte, fehlende, duplizierte und vorzeicheninvertierte Kanäle werden erkannt. Diese portable Prüfung ist bereits lokal ausführbar. Ein Gastlauf muss zusätzlich tatsächlich bestehen; Compilerfolg allein belegt keinen Audiotransport.

**Geprüfter Stand vom 1. Dezember 2026:** Die portable Prüfung bestand mit 14 Prüfungen. Der anschließende echte ARMv7-QEMU-Gastlauf bestand mit **38 Prüfungen**: sechs und acht Kanäle, jeweils drei vollständige Markerfenster und drei exakte Fenster in jedem einzelnen Kanal, Kernel-Readback von 48.000 Hz sowie die beschriebenen Ablehnungs-/Stillefälle. Die vorhandenen Stereo-, CEC- und IEC958-Prüfungen liefen im kombinierten Gast ebenfalls erfolgreich. Das ist weiterhin ein Nachweis für virtuelle Kernel-Endpunkte.

Erfolgsmarker: `CFMC RESULT` mit `ok:true`, `failures:0`, `channels_tested:[6,8]`. Dazu gehören `CFMC DATA` mit `full_windows=3` und `channel_mask=63` beziehungsweise `255` sowie `CFMC CHANNEL` mit `exact_windows=3` für jeden Index. Diese Nachweise betreffen **virtuelles Kernel-PCM**, keinen Samsung-HDMI-Treiber, keine physische eARC-Verbindung und keine Sonos-Lautsprecherwiedergabe.

## Wiederaufnahme bei belegtem Ausgang

Im laufenden Viewer wird der Kindprozess etwa alle 200 ms geprüft. Endet
eine Stereo- oder Mehrkanal-PCM-Route unerwartet, wartet der Viewer 300 ms
und versucht dieselbe Konfiguration erneut. Pro Quellenwahl sind drei
Wiederholungen möglich. Home, Quellenwechsel und das Ende des Bildpfads
verwerfen ausstehende Versuche. Eine IEC958-Bitstream-Route startet bei
ausdrücklicher Quellenwahl.

Der Gasttest hält den konfigurierten Ausgang zunächst offen. Nach dem
ersten Fehler und der Freigabe müssen drei vollständige Markersequenzen auf
allen sechs Kanälen ankommen. Die Quelle bleibt dabei ausgewählt. Ein
zweiter Durchlauf verlässt die Quelle vor der nächsten Wiederholung und
prüft, dass danach kein Audioprozess mehr startet. Unter ARMv7 mit Linux
5.4.77 und im A72-Gast mit Linux 6.1 bestanden jeweils alle 50 PCM-Prüfungen.
[ARMv7-Protokoll](../../out/q60b-pcm-retry/qa-5477-direct/serial.log) ·
[A72-Protokoll](../../out/q60b-pcm-retry/qa-a72-direct/serial.log)
