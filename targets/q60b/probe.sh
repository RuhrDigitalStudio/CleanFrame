#!/bin/sh
# Inspect Linux class entries without opening a device or configuring a driver.
set -eu
sys=${1:-/sys}
dev=${2:-/dev}
proc=${3:-/proc}
device_tree="$sys/firmware/devicetree/base"
release=$(uname -r)
board=unknown
if [ -r "$device_tree/compatible" ]; then
    if tr '\000' '\n' <"$device_tree/compatible" | grep -Fxq 'samsung,sdp-nikel'; then
        board=nike-l
    else
        board=other
    fi
fi
printf 'CFBOARD identity board=%s kernel=%s\n' "$board" "$release"

for class in graphics drm video4linux sound cec; do
    for path in "$sys/class/$class/"*; do
        [ -e "$path" ] || continue
        [ -r "$path/dev" ] || continue
        entry=${path##*/}
        driver=none
        if [ -L "$path/device/driver" ]; then
            driver_path=$(readlink "$path/device/driver")
            driver=${driver_path##*/}
        fi
        name=$entry
        if [ -r "$path/name" ]; then
            name=$(tr '\r\n' '  ' <"$path/name")
        fi
        node="$(sed -n 's/^DEVNAME=//p' "$path/uevent" 2>/dev/null || true)"
        present=0
        if [ -n "$node" ] && [ -c "$dev/$node" ]; then present=1; fi
        of_compatible=none
        if [ -r "$path/device/of_node/compatible" ]; then
            of_compatible=$(tr '\000' ';' <"$path/device/of_node/compatible")
        fi
        printf 'CFBOARD endpoint class=%s id=%s driver=%s present=%s devname=%s compatible=%s name=%s\n' \
            "$class" "$entry" "$driver" "$present" "${node:-none}" "$of_compatible" "$name"
    done
done

read_backlight_attr() (
    if value=$(cat "$1" 2>/dev/null); then
        case "$value" in
            ''|*[!0-9]*) ;;
            *) printf '%s\n' "$value"; return ;;
        esac
    fi
    echo unknown
)
found_backlight=0
for path in "$sys/class/backlight/"*; do
    [ -d "$path" ] || continue
    found_backlight=1
    printf 'CFBOARD backlight id=%s requested=%s actual=%s max=%s power=%s\n' \
        "${path##*/}" "$(read_backlight_attr "$path/brightness")" \
        "$(read_backlight_attr "$path/actual_brightness")" \
        "$(read_backlight_attr "$path/max_brightness")" "$(read_backlight_attr "$path/bl_power")"
done
if [ "$found_backlight" -eq 0 ]; then
    echo 'CFBOARD backlight_unavailable'
fi

for path in "$sys/class/drm/"card*-*; do
    [ -r "$path/status" ] || continue
    status=$(cat "$path/status" 2>/dev/null) || continue
    enabled=$(cat "$path/enabled" 2>/dev/null) || enabled=unknown
    mode=$(head -n 1 "$path/modes" 2>/dev/null) || mode=
    printf 'CFBOARD connector id=%s connection=%s enabled=%s first_mode=%s\n' \
        "${path##*/}" "$status" "$enabled" "${mode:-none}"
done

report_hdmi_audio() (
    controller=
    for path in "$sys/class/extcon/"*; do
        [ -r "$path/name" ] || continue
        IFS= read -r name 2>/dev/null <"$path/name" || continue
        [ "$name" = tztv_hdmi_sw ] || continue
        if [ -n "$controller" ]; then
            echo 'CFBOARD hdmi_audio cable=ARC state=ambiguous'
            echo 'CFBOARD hdmi_audio cable=EARC state=ambiguous'
            return
        fi
        controller=$path
    done
    for label in ARC EARC; do
        state=absent
        cable=
        if [ -n "$controller" ]; then
            for path in "$controller/"cable.*; do
                [ -r "$path/name" ] || continue
                IFS= read -r name 2>/dev/null <"$path/name" || continue
                [ "$name" = "$label" ] || continue
                if [ -n "$cable" ]; then
                    state=ambiguous
                    break
                fi
                cable=$path
            done
        fi
        if [ "$state" != ambiguous ] && [ -n "$cable" ] && [ -e "$cable/state" ]; then
            if value=$(cat "$cable/state" 2>/dev/null); then
                case "$value" in
                    0|1) state=$value ;;
                    *) state=malformed ;;
                esac
            else
                state=unreadable
            fi
        fi
        printf 'CFBOARD hdmi_audio cable=%s state=%s\n' "$label" "$state"
    done
)
report_hdmi_audio

audio="$proc/asound"
if [ -r "$audio/pcm" ]; then
    for path in "$audio/cards" "$audio/pcm" "$audio/modules" "$audio"/card*/pcm*/sub*/hw_params; do
        [ -r "$path" ] || continue
        printf 'CFBOARD alsa_begin file=%s\n' "${path#"$audio/"}"
        head -c 8192 "$path" 2>/dev/null || true
        printf 'CFBOARD alsa_end\n'
    done
else
    echo 'CFBOARD alsa_unavailable'
fi
echo 'CFBOARD inventory_complete'
