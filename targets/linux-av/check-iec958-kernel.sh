#!/bin/sh
# Disposable QEMU/snd-aloop guest only. A refusal is expected: this kernel's
# loopback format mask has no IEC958_SUBFRAME_LE. No physical HDMI/eARC proof.
# Called by /bin/sh separately from PID1; continue after the relay so the shell
# cannot exec-optimize its final command and violate the relay's parent guard.
set -u
export PATH=/bin:/usr/bin
umask 077

fail()
{
    echo "CFHW IEC958_KERNEL_REJECTION passed=0 reason=$1 test_endpoints_virtual=1 physical_earc=0"
    exit 1
}

[ "$#" -eq 0 ] || fail unexpected_arguments
[ "$$" -gt 1 ] || fail requires_non_init_parent
[ -x /usr/bin/cf-iec958-relay ] || fail relay_missing
[ -x /bin/busybox ] || fail busybox_missing
[ -r /proc/asound/card0/id ] || fail loopback_id_missing
IFS= read -r card_id </proc/asound/card0/id || fail loopback_id_unreadable
[ "$card_id" = Loopback ] || fail not_virtual_loopback
[ -d /sys/module/snd_aloop ] || fail loopback_module_missing
[ -c /dev/snd/pcmC0D1c ] && [ -c /dev/snd/pcmC0D0p ] || fail loopback_nodes_missing

directory=$(/bin/busybox mktemp -d /tmp/cf-iec958-XXXXXX) || fail temporary_directory
trap 'rm -f "$directory/relay.log"; rmdir "$directory"' EXIT
trap 'exit 1' HUP INT TERM
status=0
/bin/busybox timeout -s TERM -k 1 5 /usr/bin/cf-iec958-relay \
    --capture hw:0,1,0 --playback hw:0,0,1 \
    --format IEC958_SUBFRAME_LE --rate 48000 >"$directory/relay.log" 2>&1 || status=$?

# Loader errors, SIGTERM/watchdog exits and a different ALSA failure must fail.
size=$(/bin/busybox wc -c <"$directory/relay.log") || fail output_unreadable
[ "$size" -le 8192 ] || fail oversized_output
cat "$directory/relay.log"
echo "CFHW IEC958_KERNEL_EXIT status=$status log_bytes=$size"
[ "$status" -eq 1 ] || fail unexpected_exit
/bin/busybox grep -F -x -q \
    'CFHW IEC958_CONFIG_ERROR stream=capture parameter=format result=-22 requested=IEC958_SUBFRAME_LE' \
    "$directory/relay.log" || fail missing_exact_format_refusal
/bin/busybox grep -F -x -q \
    'CFHW IEC958_STOP reason=capture_config result=-22 frames=0' \
    "$directory/relay.log" || fail wrong_stop_result
if /bin/busybox grep -E -q '^CFHW IEC958_(READY|FRAMES)( |$)' "$directory/relay.log"; then
    fail unexpected_transport_or_fallback
fi
echo 'CFHW IEC958_KERNEL_REJECTION passed=1 result=-22 frames=0 no_fallback=1 test_endpoints_virtual=1 physical_earc=0'
exit 0
