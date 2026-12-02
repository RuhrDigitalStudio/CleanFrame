#!/bin/sh
# Buildroot passes TARGET_DIR as $1 and our absolute project directory as $2.
set -eu
target=$1
project=$2
: "${HOST_DIR:?Buildroot HOST_DIR missing}"
compiler=
for candidate in "$HOST_DIR"/bin/*-gcc; do
    [ -x "$candidate" ] || continue
    case "$("$candidate" -dumpmachine)" in
        arm*-linux*) compiler=$candidate; break ;;
    esac
done
[ -n "$compiler" ] || { echo 'No Buildroot ARM compiler found' >&2; exit 1; }
install -d "$target/usr/bin" "$target/usr/share/consolefonts"
"$compiler" -std=c99 -O2 -Wall -Wextra -static \
    "-ffile-prefix-map=$project=/src/cleanframe-os" \
    "$project/ui/cleanframe-ui.c" -o "$target/usr/bin/cleanframe-ui"
install -m 755 "$project/configs/init" "$target/init"
cache=${CLEANFRAME_CACHE_DIR:-"$project/.cache/debian"}
python3 "$project/tools/pack_debian.py" --cache "$cache" --fetch \
    --font-only "$target/usr/share/consolefonts/Lat15-TerminusBold16.psf"
printf '%s\n' 'NAME="CleanFrame OS"' 'ID=cleanframe' \
    'PRETTY_NAME="CleanFrame OS QEMU Prototype"' > "$target/etc/os-release"
