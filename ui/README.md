# Native CleanFrame emulator UI

This is a C99/POSIX Linux framebuffer program for a standalone ARMv7 emulator
image. It has no X11, Wayland, SDL, browser, network or Samsung-library dependency.
It is **not a Samsung TV port**. HDMI video, source power, volume, mute and
picture/audio settings are local simulated state. The visible badge and every
serial state record say so. No real AV device is accessed.

Build with the image's compiler:

```sh
arm-linux-gnueabihf-gcc -static -O2 -Wall -Wextra -std=c99 \
  cleanframe-os/ui/cleanframe-ui.c -o cleanframe-ui
./cleanframe-ui --self-test
```

`--self-test` returns before font/framebuffer/input access. It checks actual
state transitions, preview/commit/cancel, volume bounds, partial serial input,
overlong line recovery, key mapping and RGB565/32bpp packing. Tests emit the
ordinary action/state records, then a final `CFUI SELFTEST` JSON record.

The UI has been cross-compiled for ARM and successfully started in the real
ARMv7 QEMU guest with a 1280x800 virtual framebuffer. This verifies the native
guest/display path, not physical Samsung hardware or real HDMI/audio. The
complete keyboard smoke-test and release evidence are maintained separately
by the image/QA tooling; a successful boot alone is not a full test pass.

## Runtime and font

The init image must supply an uncompressed PSF1/PSF2 console font. The agreed
default is `/usr/share/consolefonts/Lat15-TerminusBold16.psf` from the Debian
console font package. Build tooling owns extraction/decompression and the
corresponding distribution license. The program does not download fonts or
embed a custom glyph table. UI strings use ASCII German transliterations and
assume the font's standard ASCII glyph order. A font around8x16 fits the layout.

Options:

| Option/environment | Meaning |
| --- | --- |
| `--fb PATH` / `CLEANFRAME_FB` | Default `/dev/fb0` |
| `--font PATH` / `CLEANFRAME_FONT` | Default font path above |
| `--input PATH` | Read only the specified evdev path. By default monitor `/dev/input` for up to 32 existing and newly connected evdev devices. |
| `--script PATH` | Read newline commands from this file instead of serial stdin; evdev still works |
| `--headless` | Memory-only960x540 canvas, no framebuffer/input discovery |
| `--dump-ppm PATH` | Write the current canvas as P6 PPM on each render, useful for host QA |
| `--self-test` | CPU-only state and packing tests; no font required |

Framebuffer dimensions, stride, offsets and RGB channel layout are obtained
using GET ioctls. Packed true-color16bpp RGB565-compatible and32bpp formats are
supported with declared channel offsets; unsupported formats fail clearly.
The UI preserves16:9 geometry through letterboxing. It does not set modes.
It draws only when input/state changes or a visible volume overlay expires;
there is no idle refresh loop or animation timer.

## Controls

The UI polls evdev and serial stdin together. Input devices are opened read-only
without grabbing them. Disconnected devices are retired without busy looping;
hotplug discovery after startup is not implemented. Partial evdev records and
partial serial lines are retained. stdin remains in the init console's normal
canonical mode: finish serial commands with Enter.

| Keyboard/QMP | Serial command | Behavior |
| --- | --- | --- |
| Arrow keys | `left`, `right`, `up`, `down` | Home selection; settings category/row; edit preview |
| Enter | `ok` | Select source or settings; start edit; commit preview |
| Escape/Backspace/Back | `back` | Cancel edit or return Home |
| Home/H | `home` | Return to source cards, preserving focus |
| Plus/equal, minus, volume keys | `volume_up`, `volume_down` | Simulated volume0..100; own repeat after350ms, every80ms |
| M/mute key | `mute` | Toggle simulated mute; held-key repeats ignored |
| P/power key | `power` | Toggle highlighted Home source or current video's simulated signal |
| — | `settings` | Open Bild/Ton settings |
| — | `source1`, `source3` | Select simulated source directly |
| — | `signal_on`, `signal_off` | Set current source's simulated signal |
| — | `quit` | Normal exit |

Initially Apple TV/HDMI1 has simulated signal, Switch/Wii/HDMI3 has none.
Arrow and volume holds use the same owned repeat scheduler; kernel evdev value2
events are ignored to avoid double repeat. Missed timer intervals coalesce to
one step. Key release or device disconnect cancels that device's repeat.
Volume starts35. Sources show a clearly marked placeholder, never captured or
decoded HDMI. In settings, highlight alone does nothing. Enter starts editing,
left/right changes a preview, Enter commits and Escape discards it. All settings
are explicitly demo values and are not persisted.

## Serial QA contract

Every line has a stable prefix and one JSON object. Arbitrary command text is
never echoed into JSON or executed. Unknown/oversize commands produce a fixed
error and leave state unchanged.

- `CFUI READY`: dimensions, bpp, input count, headless and `simulated_av:true`.
- `CFUI STATE`: sequence, action, page(`home`, `video`, `settings`), focus0..2,
  source1/3, signal, volume, muted, tab(`Bild`/`Ton`), row(-1means category),
  editing and preview, `simulated_av:true`.
- `CFUI ACTION`: source selection or committed demo setting; `simulated:true`.
- `CFUI FRAME`: completed CPU/framebuffer copy, current sequence/page number.
  This is not a physical display/video/audio verification.
- `CFUI ERROR`, `CFUI EXIT`, `CFUI SELFTEST`: bounded diagnostic records.

For host rendering with a supplied distro font:

```sh
printf 'right\nok\npower\nvolume_up\nmute\nhome\nquit\n' > demo.commands
./cleanframe-ui --headless --font /path/to/Lat15-TerminusBold16.psf \
  --script demo.commands --dump-ppm demo.ppm
```

An emulator integration test must also inject actual QMP keyboard events and
capture the QEMU display. Serial-driven/headless success alone is not proof
that the virtual framebuffer and evdev path work together.
