# Umgekehrter DMA-BUF-Pfad: ausschließlich virtuelle QA

`check-reverse-prime.c` ist ein getrenntes Experiment, kein aktivierter Produktpfad. Es benötigt einen isolierten QEMU-`virt`-Gast mit `virtio_gpu`, vivid mit `allocators=0`, einem einzigen virtuellen Display-Anschluss und dem geprüften Kernel `6.1.0-50-arm64`. Es besitzt keine TV-, HDCP-, Sonos- oder Firmware-Schnittstelle.

Für die Integration in den Linux-Viewer und die getrennten Tests mit ein- und
ausgeschaltetem Direktmodus siehe [Q60B-Einsatzstand](../../Q60B-Einsatzstand.md#direktausgabe-im-linux-viewer).

## Warum diese Richtung

Linux 6.1.176 lehnt den Import fremder PRIME-Puffer in virtio-gpu mit `ENODEV` ab. Dagegen besitzen die vom Treiber selbst angelegten Shmem-Objekte `vmap`/`vunmap`; vivid unterstützt DMA-BUF-Queues und kann über `vb2_vmalloc` in einen solchen exportierten Puffer schreiben. [virtio PRIME](https://github.com/gregkh/linux/blob/v6.1.176/drivers/gpu/drm/virtio/virtgpu_prime.c), [virtio Shmem](https://github.com/gregkh/linux/blob/v6.1.176/drivers/gpu/drm/virtio/virtgpu_object.c), [vb2-vmalloc](https://github.com/gregkh/linux/blob/v6.1.176/drivers/media/common/videobuf2/videobuf2-vmalloc.c).

Das Probeprogramm legt drei eigene lineare 32-Bit-KMS-Dumb-Puffer an, exportiert sie als DMA-BUF und übergibt die FDs an `V4L2_MEMORY_DMABUF`. **DRM XRGB8888/XR24 entspricht auf Little-Endian hier V4L2 XBGR32**, also B,G,R,X im Speicher. V4L2 XRGB32 wäre eine andere Bytefolge. Format, Dimensionen und Pitch müssen vom Treiber unverändert bestätigt werden; es gibt keinen Format-/Stride-Ersatzpfad. [vivid-Formate](https://github.com/gregkh/linux/blob/v6.1.176/drivers/media/test-drivers/vivid/vivid-vid-common.c).

Die gemeinsame [V4L2-DMA-BUF-Warteschlange](../../ui/v4l2-dmabuf-queue.h)
übernimmt Anfordern, Einreihen, Start, Entnahme und Freigabe am bereits
konfigurierten Video-FD. Sie prüft Index, zugeordneten DMA-BUF-FD und
Puffergrenzen und weist doppelte Einreihungen ab. Bei einem fatalen
Entnahmefehler sperrt sie den weiteren Austausch bis zur Freigabe.
Der Aufrufer behält Format, Timing und alle FDs. Er gibt einen angezeigten
Puffer erst nach dem passenden DRM-Abschluss zur erneuten Aufnahme frei.
[Linux-V4L2-Pufferaustausch](https://docs.kernel.org/userspace-api/media/v4l/vidioc-qbuf.html)

## Lokal bauen

Aus diesem Verzeichnis mit einem vorhandenen ARM-Crosscompiler:

```sh
arm-linux-gnueabihf-gcc -std=c99 -O2 -Wall -Wextra -Werror -static \
  -I qa-drm-uapi-v6.1 check-reverse-prime.c -o check-reverse-prime
```

Alternativ dieselben Argumente mit `zig cc -target arm-linux-musleabihf -mcpu=cortex_a15`. Die drei unveränderten DRM-UAPI-Header liegen unter `qa-drm-uapi-v6.1`; Herkunft, Hashes und originale Lizenzhinweise bleiben erhalten. Die leere `__user`-Definition entspricht der Annotation, die beim normalen Kernel-`headers_install` entfernt wird; die ABI-Strukturen werden nicht nachgebaut.

Ohne Argumente beziehungsweise mit `--info` erfolgen keine Gerätezugriffe. `--self-test` prüft Formatkonstanten und den Pixelprüfer ohne Gerätezugriff. Gerätestufen sind ausschließlich für den beschriebenen Wegwerfgast vorgesehen:

| CLI | Zusätzlich nötige Kernel-Kommandozeile | Wirkung |
| --- | --- | --- |
| `--qa-kms-export-vivid-once` | `cleanframe.reverse_prime_qa=1` | Eigene Puffer, Export, Capture, Inhaltsprüfung; keine Anzeigezuordnung |
| `--qa-kms-export-vivid-scanout-once` | zusätzlich `cleanframe.reverse_prime_scanout=1` | Bis zu drei unveränderliche Capture-Puffer nacheinander auf dem einzigen virtuellen CRTC anzeigen |
| `--qa-query-modes` | nur `cleanframe.reverse_prime_qa=1` | DV-Timing-Caps, Timing-Liste und angebotene DRM-Modi lesen; keine Puffer-/Timing-/Scanout-Setter |
| `--qa-kms-export-vivid-scanout-1080p-once` | zusätzlich `cleanframe.reverse_prime_scanout=1` | Festes synthetisches 1920×1080-Capture und drei gehaltene Bilder |
| `--qa-kms-export-vivid-scanout-2160p-once` | zusätzlich `cleanframe.reverse_prime_scanout=1` | Festes synthetisches 3840×2160-Capture und drei gehaltene Bilder |
| `--qa-stream-1080p-5s` / `--qa-stream-2160p-5s` | zusätzlich zu beiden Flags `cleanframe.reverse_prime_stream=1` | Getrennte endliche Durchsatzprüfung; maximal fünf Messsekunden oder 180 passende Flip-Abschlussereignisse |
| `--qa-stream-2160p-60s` | dieselben drei Flags | Ein fester Stabilitätslauf; maximal 60 Messsekunden oder 3.600 passende Flip-Abschlussereignisse |

Vor Änderungen müssen außerdem QEMU-Device-Tree, Kernelversion, UID, virtio-gpu-Treibername und vivid-Treibername passen. Nur `/dev/dri/card0` und `/dev/video0` werden benutzt. Der Helfer darf nicht PID 1 sein; der äußere Gastcontroller muss ihn zusätzlich zeitlich begrenzen.

## Nachweise und Grenzen

Die erste tatsächliche Gastprüfung bestand: drei DRM-Puffer, drei PRIME-Exporte und drei DMA-BUF-Queues; ein Capture-Puffer wurde dequeued. Beide mmap-Ansichten enthielten dieselben Bildbytes; alle 576 Stichproben waren gegenüber der initialen Füllung verändert, mit acht RGB-Farbgruppen. Die vollständige Freigabe wurde bestätigt. Das ist ein tatsächlicher gemeinsamer Pufferpfad, kein Erfolg aus einem CPU-Mock.

Der gewöhnliche Scanout-Modus speichert ursprünglichen CRTC, Framebuffer und Modus. Er benutzt einen passenden angebotenen Modus bis 1920×1080 und zeigt jeden dequeued Puffer etwa 900 ms. Angezeigte Puffer werden nicht erneut für Capture eingereiht. Ist der Displaymodus größer als das Capture-Bild, liegt das Bild unverändert oben links; der übrige Bereich bleibt initialisiert. Ein QMP-Screenshot muss genau diese angegebene Bildregion prüfen. Es findet keine Skalierung statt. Danach werden der ursprüngliche Zustand wieder gesetzt und zurückgelesen, bevor eigene Framebuffer und GEM-Puffer freigegeben werden. Ein fehlgeschlagener Rückweg macht die Prüfung ungültig.

Die getrennten Größenwahlen verlangen zuerst ein tatsächlich enumeriertes progressives vivid-DV-Timing mit etwa 60 Hz und einen angebotenen DRM-Modus in **exakt** derselben Größe. Es werden keine Timing-Konstanten geraten und keine unangebotenen Displaymodi erfunden. Die Eingangs-DV-Timings werden gesetzt und zurückgelesen; danach müssen Capture-Format, Größe und Pitch exakt passen. Nach STREAMOFF werden auch die ursprünglichen DV-Timings und das ursprüngliche Capture-Format wiederhergestellt. Die tatsächliche Getter-Prüfung meldete vivid bis 4096×2160 und 775 MHz, darunter 1080p60 und 3840×2160p60. Mit dem entsprechend konfigurierten virtuellen Monitor wurden beide Displaymodi angeboten.

**Tatsächlich sichtbare Größenprüfung:** 1920×1080 und 3840×2160 bestanden jeweils mit drei Capture-Bildern, drei echten virtuellen KMS-Zuordnungen und drei unterschiedlichen QMP-Screenshots. Die UHD-Bilder enthielten die vivid-Farbbalken und die Auflösungsanzeige; die separaten Pixelprüfungen meldeten 21 Farbgruppen und etwa 87,33 Prozent helle Stichproben. Timing-, CRTC- und Pufferwiederherstellung bestanden. Dies sind drei gehaltene Bilder, keine kontinuierliche 4K60-Messung.

`CFREVERSE STAGE`, `LAYOUT`, `SCANOUT`, `RESTORE` und `RESULT` zeigen die tatsächlich erreichte Stufe und Fehlernummer. `ADDFB2` allein ist kein sichtbarer Bildnachweis. Ein bestandener gemeinsamer Pufferpfad allein ist ebenso wenig ein erfolgreicher Scanout; sichtbare Pixel müssen separat geprüft werden.

Das Experiment spart bei der Capture-zu-Framebuffer-Übergabe im Probeprogramm eine zusätzliche Benutzerraum-Pixelkopie und Farbkonvertierung. Es ist **kein durchgehend kopierfreier Hardwarepfad**: vivid erzeugt die Testpixel auf der CPU, und virtio-gpu überträgt Pufferinhalt an den Host. Es gibt keine physische 4K60-, HDR-, HDCP-, HDMI-RX- oder TV-Kompatibilitätsaussage.

## Getrennte endliche Durchsatzprüfung

Die Stream-CLIs führen keine 900-ms-Bildhaltepausen aus. Nach der initialen Inhaltsprüfung und Zuordnung werden drei passende Flip-Abschlussereignisse als Anlaufphase ausgeschlossen; dafür gilt ein Zwei-Sekunden-Limit. Anlaufduplikate der V4L2-Sequenznummer werden gesondert protokolliert. Anschließend gilt für die kurzen Modi die Grenze fünf Sekunden oder 180 abgeschlossene Flips. Der eigene 2160p-Stabilitätsmodus verwendet dieselbe Pufferlogik mit 60 Sekunden beziehungsweise 3.600 Abschlüssen. Anfangseinrichtung und Anlaufphase sind keine Bestandteile der gemeldeten Durchsatzzeit.

Der Stabilitätsmodus hält seinen SIGALRM-Abbruch nach 80 Sekunden auch während der Wiederherstellung aktiv. Das ist ein kooperativer Abbruch, keine Garantie gegen einen blockierenden Kernel. Der unabhängige Gastcontroller muss deshalb zusätzlich begrenzen; der Host-Runner verwendet 95 Sekunden. Es gibt keine frei wählbare unbegrenzte Laufzeit und keine Änderung der bisherigen Fünf-Sekunden-Modi.

Ein Puffer durchläuft ausdrücklich `QUEUED → HELD → PENDING → DISPLAYED`. Erst ein vollständig gelesenes `DRM_EVENT_FLIP_COMPLETE` mit genau passendem Cookie und CRTC bestätigt den Ersatz des bisherigen Bildpuffers. Erst danach wird der bisher angezeigte Puffer wieder per QBUF freigegeben. Bei nicht unterstützter Flip-API, falschem/fehlendem Ereignis oder Zeitüberschreitung wird kein unsicherer Ersatzpfad benutzt. Die Wiederherstellung erfolgt vor der Zerstörung eigener Puffer.

Der gemeinsame [Ereignisprüfer](../../ui/drm-flip-events.h) prüft den vollständigen
DRM-Lesepuffer, bevor er einen passenden Abschluss meldet. Verkürzte Datensätze,
falsche Kennungen und doppelte Abschlüsse führen zu einem Fehler. Andere gültige
Ereignisse bleiben im übergebenen Puffer für den Aufrufer erhalten. Der
Selbsttest prüft auch gemischte Ereignisse an einer ungeraden Speicheradresse
und einen abgeschnittenen letzten Datensatz.
[Linux-DRM-Ereignisse](https://docs.kernel.org/gpu/drm-uapi.html)

`CFREVERSE STREAM_RESULT` zählt **DRM-Treiber-Abschlussereignisse pro Gast-Monotoniezeit**, keine physisch beobachteten Panel-Refreshes. Ein Ereignis darf zur sicheren Freigabe am Fensterende noch abgewartet werden; nach dem Messfenster eintreffende Ereignisse erhöhen den Durchsatz nicht. Pro laufendem Bild sind 576 Pixelstichproben samt Aliasvergleich enthalten, keine vollständige zusätzliche Pixelkopie. Der erste Puffer wird vor dem Messfenster vollständig zwischen seinen mmap-Aliasen verglichen.

`elapsed_ns` ist auf das jeweilige Messfenster begrenzt; die gesamte Host-Laufzeit steht separat im Laufbericht. Beim Zeitlimit kann ein letzter Puffer bereits geprüft sein, ohne noch als abgeschlossener Flip zu zählen: `steady_frames_sampled` darf deshalb einen größer als `flip_complete_events` sein. Nur tatsächlich abgeschlossene, im Messfenster liegende Flips zählen zur Rate.

V4L2-Sequenzlücken und -duplikate sowie Capture-Abstände über 1,5 erwarteten Bildperioden und Flip-Abstände über einer erwarteten Periode werden getrennt gezählt. Virtio-DRM-Ereignisse sind normale Treiber-Abschlüsse ohne nachgewiesenen physischen Präsentationszaun (`physical_present_fence:false`). Dadurch wird weder echte Displayfrequenz noch dauerhaftes 4K60 oder physisches Zero-Copy belegt. QMP-Screenshots gehören zur vorherigen Bildprüfung und dürfen den gemessenen kurzen Stream nicht zusätzlich belasten.

### Tatsächlich gemessene kurze Läufe

Die folgenden getrennten QEMU-Gaststarts liefen ohne QMP-Screenshots während der Messung. Alle erreichten 180 passende Flip-Abschlüsse, jeweils mit drei ausgeschlossenen Anlaufabschlüssen:

| Synthetisches Bild | Messzeit | DRM-Abschlüsse/s |
| --- | ---: | ---: |
| 1920×1080 | 3,000280400 s | 59,99439 |
| 3840×2160, Start 1 | 2,991715600 s | 60,16615 |
| 3840×2160, Start 2 | 3,003109696 s | 59,93787 |

In allen drei Läufen: keine Sequenzlücken oder -duplikate nach der Anlaufphase, keine Capture-Abstände über 1,5 Bildperioden, keine ausstehenden Flip-Cookies; ursprüngliche DV-Timings, Capture-Format und CRTC sowie vollständige Freigabe wurden bestätigt. Die strengeren Flip-Abstandsüberschreitungen einer einzelnen Sollperiode lagen bei 56/60/52. Diese Jitter-Zähler sind keine physisch verpassten Refreshes. Ein Ratewert knapp über 60 ist bei diesem kurzen, ereignisbegrenzten Fenster keine Aussage über zusätzliche sichtbare Bilder.

Die reproduzierbaren Einzelberichte liegen relativ zum Projekt unter `ui/out/a72-drm-probe/stream-v4-{1080-run,2160-run-01,2160-run-02}/run-result.json`. Die elf CPU-Selbstprüfungen liefen ebenfalls im ARM-Gast erfolgreich. Die Rate belegt ausschließlich diesen synthetischen QEMU-Pfad; sie ersetzt weder Langzeitstabilität noch einen realen HDMI-Eingang oder einen Samsung-Treiber.

Mit dem gemeinsamen Ereignisprüfer bestand der ARM-Gast alle 16 CPU-Checks.
Der erneute 1080p-Lauf erreichte 180 passende Abschlüsse in 2,9985 Sekunden
mit vollständig wiederhergestelltem Capture-Timing und CRTC.
[Selbsttest](../../../.local/flip-events-qa-selftest-run/run-result.json) ·
[1080p-Prüfung](../../../.local/flip-events-qa-stream-run/run-result.json)

Nach Übernahme der gemeinsamen Capture-Warteschlange bestand der ARM-Gast
28 Selbstprüfungen. Der kontinuierliche Lauf erreichte 180 passende
Abschlüsse in 2,9998 Sekunden ohne Lücken oder Duplikate in der
Capture-Sequenz. Der getrennte Bildtest bestätigte drei verschiedene
1080p-Ausgaben. In beiden Läufen wurden Capture-Timing und CRTC
wiederhergestellt und alle eigenen Puffer freigegeben.
[Selbsttest](../../../.local/dmabuf-queue-qa-selftest-run/run-result.json) ·
[1080p-Stream](../../../.local/dmabuf-queue-qa-stream-run/run-result.json) ·
[Bildtest](../../../.local/dmabuf-queue-qa-visible-run/run-result.json)

### Einmaliger 60-Sekunden-Stabilitätslauf

Der anschließend tatsächlich ausgeführte UHD-Lauf maß **3.594 passende Flip-Abschlüsse in 60,000 Sekunden, entsprechend 59,9 Abschlüssen/s**. Drei Anlaufabschlüsse wurden ausgeschlossen; 3.595 Capture-Bilder wurden im Messfenster stichprobenartig geprüft. Der zusätzliche geprüfte Puffer am Zeitlimit wurde nicht als abgeschlossener Flip gezählt. Der gesamte Host-Lauf dauerte 64,728 Sekunden, ohne QMP-Aufnahmen während der Messung.

Dieser längere Lauf war **nicht frei von Kontinuitätsfehlern**: 17 Lücken in der V4L2-Sequenz, elf Sequenzduplikate und 25 Capture-Abstände über 1,5 Sollperioden wurden gemessen. 1.530 Flip-Abstände überschritten streng eine Sollperiode; auch das sind Jitter-Zähler ohne physischen Refresh-Nachweis. Aus diesen Zählern allein lässt sich die Ursache zwischen virtuellem Capture, Gast-/Host-Scheduling und Anzeigeweg nicht trennen.

Es blieb kein Flip-Cookie ausstehend. Die ursprünglichen DV-Timings, das Capture-Format und der CRTC wurden wiederhergestellt, eigene Puffer vollständig freigegeben und QEMU beendete sich mit Status 0. `passed:true` bedeutet hier, dass die begrenzte Messung und ihre Wiederherstellung bestanden haben; es bedeutet keine lückenlose Bildfolge oder Produktfreigabe.

Nachweis: `ui/out/a72-drm-probe/stream-v5-2160-stability-run/run-result.json` und `serial.log`. Der Bericht hat SHA-256 `58a4128d1b3effa2b52914cf43995bd154ecbc997fa35363977ef3f0fcb0530a`; das getestete statische ARM32-Programm `f0da2f48a924e4abd2acf6b9fb7d58dc7e3d4f1c0771c9bb1665ab17c806f072`. Diese einmalige Minute belegt ausschließlich die endliche virtuelle Pipeline unter den protokollierten Bedingungen, keine Dauerstabilität, physischen HDMI-Eingang oder Kompatibilität zum Samsung-Board.
