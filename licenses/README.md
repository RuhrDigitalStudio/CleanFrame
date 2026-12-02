# Hinweise zu mitgelieferten Komponenten

Diese Sammlung enthält die Lizenztexte und Copyright-Hinweise für die
verwendeten Zielkomponenten. Sie verändert weder Abbilder noch Programmquellen.
Herkunft, Version, Dateigröße und SHA256 stehen in [PROVENANCE.json](PROVENANCE.json).

| Komponente | Dateien | Herkunft |
| --- | --- | --- |
| Linux 6.12.117 | [COPYING](linux/COPYING), [GPL-2.0](linux/GPL-2.0), [Linux-syscall-note](linux/Linux-syscall-note) | Unverändert aus dem tatsächlich verwendeten Kernel-Quellbaum des lokalen Builders |
| BusyBox 1.37.0 | [LICENSE](busybox/LICENSE) | Unverändert aus dem tatsächlich verwendeten BusyBox-Quellbaum; enthält den vollständigen GPLv2-Text und den Versionshinweis |
| musl 1.2.5 | [COPYRIGHT](musl/COPYRIGHT-1.2.5) | Vollständige Originaldatei aus dem Upstream-Tag v1.2.5 einschließlich Autoren und zusätzlichen Komponentenhinweisen; Version im Bootlin-Toolchainmanifest bestätigt |
| Konsolenschrift aus console-setup-linux 1.221 | [Vollständiges Paket-Copyright](font/console-setup-1.221-copyright), [Terminus Font / OFL 1.1](font/Terminus-Font-OFL-1.1.txt) | Exakte zugehörige Debian-Paketdokumentation; zusätzlicher vollständiger Terminus-Abschnitt aus copyright.fonts |
| GCC 13.3.0 Laufzeitunterstützung | [Runtime Library Exception](gcc-runtime/COPYING.RUNTIME), [GPLv3](gcc-runtime/COPYING3) | Unveränderte Originaltexte des passenden GCC-Releasetags; für die statisch verwendete Laufzeitunterstützung, kein mitgelieferter Compiler |

Das Font-Paket enthält seine Dokumentation als Symlink auf
`keyboard-configuration`. Deshalb wurden die Hinweise aus dem **gleich
versionierten Paket 1.221** gewonnen, dessen SHA256 gegen die lokal vorhandenen
Debian-Paketmetadaten geprüft wurde. Die 3958 Bytes der vollständigen
Copyright-Datei wurden unverändert übernommen. Zusätzlich liegt ausschließlich
der zur Terminus-Schrift gehörende Abschnitt einschließlich der vollständigen
SIL Open Font License 1.1 vor; Hinweise für andere BDF-Schriften wurden nicht
übernommen. Die Aussagen des Debian-Paket-Copyrights und der ursprünglichen
Schriftlizenz bleiben jeweils im Original erhalten.

Das vollständige Paket-Copyright erwähnt auch Paketbestandteile, die das
Minimalabbild nicht enthält. Es ist hier absichtlich vollständig aufbewahrt;
der Umfang des Gastabbilds wird dadurch nicht erweitert. Hostwerkzeuge wie
QEMU, Python, der GCC-Compiler oder GDB sind nicht Bestandteil dieser
Zielkomponenten-Sammlung.

Dies sind Lizenztexte und Herkunftsnachweise, keine vollständigen Quellarchive.
Die verwendeten Versionen und Buildkonfigurationen sind im Projekt und seinen
Build-Metadaten dokumentiert. Upstream-Quellen: [Linux](https://cdn.kernel.org/pub/linux/kernel/v6.x/),
[BusyBox](https://busybox.net/downloads/), [musl](https://musl.libc.org/releases/),
[Bootlin-Toolchainquellen](https://toolchains.bootlin.com/downloads/releases/sources/).
