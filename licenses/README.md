# Third-party notices

[PROVENANCE.json](PROVENANCE.json) records the source, version, byte length and SHA-256 of each notice.

| Component | Notices | Source |
| --- | --- | --- |
| Linux 6.12.117 | [COPYING](linux/COPYING), [GPL-2.0](linux/GPL-2.0), [Linux syscall note](linux/Linux-syscall-note) | Kernel tree used by the local builder |
| BusyBox 1.37.0 | [License](busybox/LICENSE) | BusyBox source tree used by the local builder |
| musl 1.2.5 | [Copyright](musl/COPYRIGHT-1.2.5) | Upstream v1.2.5 release, confirmed against the Bootlin toolchain manifest |
| Console font from console-setup-linux 1.221 | [Debian notice](font/console-setup-1.221-copyright), [Terminus Font OFL 1.1](font/Terminus-Font-OFL-1.1.txt) | Matching Debian package documentation and the Terminus section of `copyright.fonts` |
| GCC 13.3.0 runtime | [Runtime Library Exception](gcc-runtime/COPYING.RUNTIME), [GPLv3](gcc-runtime/COPYING3) | Upstream release notices for statically linked runtime support |

The font package points its documentation to `keyboard-configuration`. The matching version 1.221 supplied the full 3,958-byte Debian notice. The Terminus excerpt contains the complete SIL Open Font License 1.1. The Debian notice also covers fonts outside the minimal image.

The tracked notices preserve their original bytes. Build metadata records versions and configurations. Upstream source archives are available from [Linux](https://cdn.kernel.org/pub/linux/kernel/v6.x/), [BusyBox](https://busybox.net/downloads/), [musl](https://musl.libc.org/releases/) and [Bootlin](https://toolchains.bootlin.com/downloads/releases/sources/).
