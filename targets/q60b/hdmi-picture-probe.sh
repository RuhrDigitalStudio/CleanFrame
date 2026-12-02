#!/bin/sh
# Read the current input and compositor state through the existing stock APIs.
set -eu

avoc() {
    gdbus call --timeout 2 --system --dest org.tizen.tv.avoc --object-path /org/tizen/tv/avoc \
        --method "org.tizen.tv.avoc.AvOutputControl.$1"
}

context() {
    source=$(vconftool get memory/eden/source/current_source |
        sed -n 's/.*"uuid":"SOURCE_TYPE_HDMI\([123]\)".*/\1/p')
    signal=$(vconftool get memory/tv-viewer/mainscreen_signal_state |
        sed -n 's/.*value = \([01]\) (Int32).*/\1/p')
    printf 'SOURCE_%s %s\nSIGNAL_%s %s\n' "$1" "${source:-other}" "$1" "${signal:-unknown}"
    links=
    for dev in /sys/class/extcon/extcon*; do
        [ -r "$dev/name" ] && [ -r "$dev/state" ] || continue
        [ "$(cat "$dev/name")" = tztv_hdmi_sw ] || continue
        links=$(cat "$dev/state")
        break
    done
    for cable in ARC EARC; do
        value=$(printf '%s\n' "$links" | sed -n "s/^$cable=\([01]\)$/\1/p")
        printf '%s_%s %s\n' "$cable" "$1" "${value:-unknown}"
    done
    for method in GetHdrStatus GetHdrType GetPictureInformation; do
        if value=$(avoc "$method"); then
            printf '%s_%s %s\n' "$method" "$1" "$value"
        else
            printf '%s_%s unavailable\n' "$method" "$1"
        fi
    done
}

context BEFORE

helper=/opt/usr/share/q60b-cleanframe/diagnostics/native-signal/Q60BNativeSignalInfo.dll
expected=9ee30b11c672091ef2efe2754fd68995c90599891a1c74e1ef185daf933bd748
if [ -r "$helper" ] && [ "$(sha256sum "$helper" | awk '{print $1}')" = "$expected" ] &&
        output=$(/usr/bin/dotnet "$helper"); then
    printf '%s\n' "$output" | awk '/^\{/ { print "NATIVE_SIGNAL " $0 }'
else
    printf 'NATIVE_SIGNAL unavailable\n'
fi

if summary=$(DISPLAY=:0 XDG_RUNTIME_DIR=/run/user/5001 /usr/bin/enlightenment_info -hwc_wins); then
    printf '%s\n' "$summary" |
        awk '/^ *[0-9]+ +0x/ && $5=="VD" && $6=="VD" && $7=="A" { print "VIDEO_PLANE", $11, $12, $13 }'
    printf 'HWC_STATUS ok\n'
else
    printf 'HWC_STATUS unavailable\n'
fi

panel=/sys/class/drm/card0-LVDS-1
if [ -r "$panel/status" ] && [ -r "$panel/enabled" ] && [ -r "$panel/modes" ]; then
    printf 'LVDS %s %s %s\n' "$(cat "$panel/status")" "$(cat "$panel/enabled")" "$(head -n 1 "$panel/modes")"
else
    printf 'LVDS unavailable\n'
fi

context AFTER
printf 'HDMI_PICTURE_COMPLETE\n'
