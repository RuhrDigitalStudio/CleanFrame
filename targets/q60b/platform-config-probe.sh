#!/bin/sh
# Inspect two product settings, cached DRM data and the stock TCON file roster.
set -eu
db=/opt/data/fconfig/fconfig.db
[ ! -s "$db-wal" ] && [ ! -s "$db-journal" ]
before=$(sha256sum "$db")
features=$(sqlite3 -batch -readonly "file:$db?mode=ro&immutable=1" "
    SELECT * FROM fc_table
    WHERE key IN ('com.samsung/featureconf/product.hdmi_arc_port',
                  'com.samsung/featureconf/product.av_func_earc_support')
    ORDER BY key;")
[ "$(sha256sum "$db")" = "$before" ]
[ ! -s "$db-wal" ] && [ ! -s "$db-journal" ]
printf 'DB_SHA %s\n' "${before%% *}"
printf '%s\n' "$features" | sed 's/^/FEATURE /'

for dev in /sys/class/extcon/extcon*; do
    [ -r "$dev/name" ] || continue
    [ "$(cat "$dev/name")" = tztv_hdmi_sw ] || continue
    for cable in "$dev"/cable.*; do
        [ -r "$cable/name" ] && [ -r "$cable/state" ] || continue
        name=$(cat "$cable/name")
        case "$name" in
            HDMI1|HDMI2|HDMI3|ARC|EARC)
                printf 'EXTCON %s %s\n' "$name" "$(cat "$cable/state")"
                ;;
        esac
    done
done

edid=/sys/class/drm/card0-LVDS-1/edid
if [ -r "$edid" ]; then
    printf 'PANEL_EDID_BYTES %s\n' "$(head -c 1024 "$edid" | wc -c)"
else
    printf 'PANEL_EDID_BYTES unavailable\n'
fi

find /factory_peq/tcon_data -maxdepth 1 -type f -printf 'PANEL_FILE %f %s\n' | LC_ALL=C sort
printf 'PLATFORM_CONFIG_COMPLETE\n'
