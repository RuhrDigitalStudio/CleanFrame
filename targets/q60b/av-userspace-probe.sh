#!/bin/sh
# Inspect a fixed set of service properties, open device names and library paths.
set -eu
properties=Id,Name,Names,LoadState,ActiveState,SubState,Result,Type,BusName,FragmentPath,DropInPaths
properties=$properties,Requires,Wants,After,Before,BindsTo,PartOf,Triggers,TriggeredBy,RequiredBy,WantedBy
properties=$properties,MainPID,ExecMainStartTimestampMonotonic,ActiveEnterTimestampMonotonic,ExecStartPre,ExecStart,ExecStartPost
units="
avocd-launcher.service
tvs_deamon.service
tvs_lite.service
hdmicec-service.service
hdmicec-service.path
org.tizen.tv.hdmicec.busname
pulseaudio.service
factory-init.service
fconfigd.service
vconf-setup.service
org.tizen.AISControlManager.service
dbus.service
dbus.socket
systemd-tmpfiles-setup.service
"

inspect_process() (
    label=$1
    pid=$2
    case "$pid" in ''|0|*[!0-9]*) exit 0 ;; esac
    executable=$(readlink "/proc/$pid/exe" 2>/dev/null) || exit 0
    case "$executable" in
        /usr/bin/*|/usr/lib/*|/usr/apps/org.tizen.tv-viewer/bin/*|/bin/*) ;;
        *) exit 0 ;;
    esac
    [ -r "$executable" ] || exit 0
    digest=$(sha256sum "$executable")
    printf 'PROCESS\t%s\t%s\t%s\t%s\n' "$label" "$pid" "$executable" "${digest%% *}"
    for fd in "/proc/$pid/fd/"*; do
        file=$(readlink "$fd" 2>/dev/null) || continue
        case "$file" in
            /dev/dri/*|/dev/video[0-9]*|/dev/snd/*|/dev/tztv*|/dev/sdp*|/sys/fs/kdbus/*|/opt/data/fconfig/fconfig.db)
                printf 'DEVICE\t%s\t%s\t%s\n' "$label" "$pid" "$file"
                ;;
        esac
    done
    if [ -r "/proc/$pid/maps" ]; then
        awk -v owner="$label" -v pid="$pid" '
            $6 ~ /^\/(usr\/)?lib\/lib(avoc|tv-viewer|tvs-|tvsapi|vconf|fconfig|gst|tbm|drm|pulse|asound|deviced|res-lookup)[-A-Za-z0-9_.]*\.so([-A-Za-z0-9_.]*)$/ {
                if (!seen[$6]++) printf "LIBRARY\t%s\t%s\t%s\n", owner, pid, $6
            }' "/proc/$pid/maps" 2>/dev/null || true
    fi
)

for unit in $units; do
    metadata=$(systemctl show --no-pager --property="$properties" "$unit" 2>/dev/null) || true
    printf 'UNIT_BEGIN\t%s\n' "$unit"
    printf '%s\n' "$metadata" | sed '/^ExecStart\(Pre\|Post\)\?=/d'
    printf 'UNIT_END\n'
    printf '%s\n' "$metadata" | sed -n "s|^\(ExecStart\(Pre\|Post\)\?\)={ path=\([^ ;]*\).*|LAUNCH\t$unit\t\1\t\3|p"
    pid=$(printf '%s\n' "$metadata" | sed -n 's/^MainPID=//p')
    inspect_process "$unit" "$pid"
done

for pid in $(pidof tv-viewer 2>/dev/null || true); do
    inspect_process tv-viewer "$pid"
done

printf 'AV_USERSPACE_COMPLETE\n'
