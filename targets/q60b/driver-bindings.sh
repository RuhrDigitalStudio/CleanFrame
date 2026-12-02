#!/bin/sh
# Read sysfs bindings. This probe never opens device nodes or sets attributes.
set -eu
sys=${1:-/sys}

emit() (
    endpoint=$1
    entry=$2
    [ -e "$entry" ] || exit 0
    node=$(readlink -f "$entry") || exit 0
    [ -e "$node/device" ] && node=$(readlink -f "$node/device")
    case "$node" in "$sys/devices/"*) ;; *) exit 0 ;; esac

    while [ "$node" != "$sys/devices" ]; do
        if [ -L "$node/driver" ]; then
            driver=$(readlink -f "$node/driver")
            module=unknown
            if [ -L "$driver/module" ]; then
                owner=$(readlink -f "$driver/module")
                module=${owner##*/}
            fi
            of_node=none
            if [ -L "$node/of_node" ]; then
                of_node=$(readlink -f "$node/of_node")
            fi
            printf 'BINDING\t%s\t%s\t%s\t%s\t%s\n' \
                "$endpoint" "${node#"$sys"}" "${driver#"$sys"}" "$module" "${of_node#"$sys"}"

            for link in "$node"/supplier:*; do
                [ -L "$link" ] || continue
                supplier=$(readlink -f "$link/supplier" 2>/dev/null) || continue
                [ -e "$supplier" ] || continue
                printf 'SUPPLIER\t%s\t%s\n' "${node#"$sys"}" "${supplier#"$sys"}"
            done
            exit 0
        fi
        node=${node%/*}
    done
    printf 'UNBOUND\t%s\n' "$endpoint"
)

for entry in "$sys/class/drm"/card* "$sys/class/video4linux"/video21 \
    "$sys/class/video4linux"/video28 "$sys/class/sound"/card* \
    "$sys/class/backlight"/* "$sys/class/cec"/cec* "$sys/class/extcon"/extcon*; do
    [ -e "$entry" ] || continue
    emit "${entry#"$sys/class"/}" "$entry"
done

for entry in "$sys/bus/platform/devices/"*; do
    [ -e "$entry" ] || continue
    name=${entry##*/}
    case "$name" in
        *hdmi*|*earc*|*alsa*|*audio*|*drm*|*tcon*|*lvds*|*panel*|*cec*|*pwm*)
            emit "platform/$name" "$entry"
            ;;
    esac
done

printf 'BINDINGS_COMPLETE\n'
