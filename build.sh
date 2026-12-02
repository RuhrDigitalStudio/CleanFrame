#!/usr/bin/env bash
# Build local QEMU artifacts only. Does not install tools or contact any TV.
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
mode=buildroot
cache=${CLEANFRAME_CACHE_DIR:-"$project/.cache/debian"}
out=
ui=
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
while (($#)); do
    case "$1" in
        --mode) mode=$2; shift 2 ;;
        --cache) cache=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --ui) ui=$2; shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --help|-h)
            echo 'Usage: build.sh [--mode debian|buildroot] [--cache DIR] [--out DIR] [--ui static-ARM-ELF] [--jobs N]'
            echo 'Debian: Python3 + arm-linux-gnueabihf-gcc (unless --ui is supplied).'
            echo 'Buildroot: normal Linux build prerequisites; pinned prebuilt Bootlin toolchain.'
            exit 0 ;;
        *) echo "Unknown build argument: $1" >&2; exit 2 ;;
    esac
done
case "$mode" in debian|buildroot) ;; *) echo 'Mode must be debian or buildroot' >&2; exit 2 ;; esac
out=${out:-"$project/out/$mode"}
mkdir -p "$out" "$cache"
out=$(cd -- "$out" && pwd -P)
cache=$(cd -- "$cache" && pwd -P)
export CLEANFRAME_CACHE_DIR=$cache
export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1767225600}
command -v python3 >/dev/null || { echo 'Missing Python3' >&2; exit 1; }
if [[ "$mode" == debian ]]; then
    if [[ -z "$ui" ]]; then
        compiler=${CROSS_CC:-arm-linux-gnueabihf-gcc}
        command -v "$compiler" >/dev/null || { echo "Missing compiler: $compiler (or pass --ui)" >&2; exit 1; }
        ui="$out/cleanframe-ui"
        "$compiler" -std=c99 -O2 -Wall -Wextra -static \
            "-ffile-prefix-map=$project=/src/cleanframe-os" \
            "$project/ui/cleanframe-ui.c" -o "$ui"
    fi
    exec python3 "$project/tools/pack_debian.py" --fetch --ui "$ui" --cache "$cache" --out "$out"
fi

version=2025.02.20
commit=2f9129e7909bff6d78ae8cfda3d0e73503dfcac6
source=${BUILDROOT_SOURCE_DIR:-"$project/.cache/buildroot-$version"}
case "$project:$out:$source" in *' '*) echo 'Buildroot requires project/output/source paths without spaces; copy this project into the Linux build workspace.' >&2; exit 1 ;; esac
command -v make >/dev/null || { echo 'Missing GNU make' >&2; exit 1; }
command -v git >/dev/null || { echo 'Missing git for pinned Buildroot source verification' >&2; exit 1; }
if [[ ! -e "$source" ]]; then
    mkdir -p "$source"
    git -C "$source" init -q
    git -C "$source" remote add origin https://gitlab.com/buildroot.org/buildroot.git
    git -C "$source" fetch --depth 1 origin "refs/tags/$version"
    git -C "$source" checkout -q --detach FETCH_HEAD
fi
if [[ -d "$source/.git" ]]; then
    [[ "$(git -C "$source" rev-parse HEAD)" == "$commit" ]] || { echo 'Unexpected Buildroot commit' >&2; exit 1; }
    [[ -z "$(git -C "$source" status --porcelain --untracked-files=no)" ]] || { echo 'Buildroot tracked source has local changes' >&2; exit 1; }
    source_info=(--source-mode verified-git-commit --source-commit "$commit")
else
    # An explicitly supplied release archive is trusted input from the operator;
    # it is version-checked here but must be checksum-verified before extraction.
    [[ -n "${BUILDROOT_SOURCE_DIR:-}" ]] || { echo 'Cached Buildroot source has no git provenance' >&2; exit 1; }
    grep -Fx "export BR2_VERSION := $version" "$source/Makefile" >/dev/null || { echo 'Unexpected Buildroot archive version' >&2; exit 1; }
    source_info=(--source-mode operator-verified-release-archive)
fi
chmod +x "$project/configs/post-build.sh"
config="$out/cleanframe_defconfig"
python3 - "$project" "$config" <<'PY'
from pathlib import Path
import sys
project = Path(sys.argv[1])
text = (project / "configs/cleanframe_arm_virt_defconfig").read_text()
Path(sys.argv[2]).write_text(text.replace("@PROJECT@", str(project)), newline="\n")
PY
export BR2_DL_DIR=${BR2_DL_DIR:-"$project/.cache/buildroot-dl"}
make -C "$source" O="$out/build" BR2_DEFCONFIG="$config" defconfig
make -C "$source" O="$out/build" -j"$jobs"
python3 "$project/tools/record_buildroot.py" --project "$project" --build "$out/build" --out "$out" "${source_info[@]}"
