"""Bounded serial-only QEMU finite-stream check; no QMP or physical devices."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--qemu', required=True, type=Path)
p.add_argument('--image', required=True, type=Path)
p.add_argument('--out', required=True, type=Path)
p.add_argument('--height', type=int, choices=(1080, 2160))
p.add_argument('--self-test', action='store_true')
p.add_argument('--stability-60s', action='store_true', help='Distinct opt-in 2160p / 60-second-or-3600-flip check')
a = p.parse_args()
if a.self_test == bool(a.height):
    p.error('Choose either --self-test or --height')
if a.stability_60s and (a.self_test or a.height != 2160):
    p.error('--stability-60s requires --height 2160')
image, out, qemu = a.image.resolve(), a.out.resolve(), a.qemu.resolve()
if not qemu.is_file():
    p.error('Supply an existing QEMU executable')
if image == out or image in out.parents:
    p.error('Evidence must be separate from the input image')
info = json.loads((image / 'probe-info.json').read_bytes())
argument = '--self-test' if a.self_test else f'--qa-stream-{a.height}p-' + ('60s' if a.stability_60s else '5s')
maximum_ms, maximum_events = (60000, 3600) if a.stability_60s else (5000, 180)
host_timeout = 95 if a.stability_60s else 40
if info.get('probe_arguments') != [argument] or info.get('kernel_release') != '6.1.0-50-arm64':
    p.error('Wrong isolated probe image')
for name, key in [('Image', 'kernel_sha256'), ('initramfs.cpio.gz', 'initramfs_sha256')]:
    if hashlib.sha256((image / name).read_bytes()).hexdigest() != info[key]:
        p.error('Input changed: ' + name)
if out.exists():
    p.error('Use a new evidence directory for each independent guest')
out.mkdir(parents=True)
command = [str(qemu), '-machine', 'virt,highmem=off,gic-version=3', '-cpu', 'cortex-a72',
           '-smp', '4', '-m', '1424', '-global', 'virtio-mmio.force-legacy=false',
           '-kernel', str(image / 'Image'), '-initrd', str(image / 'initramfs.cpio.gz'),
           '-append', 'console=ttyAMA0 rdinit=/init loglevel=3 panic=-1 cleanframe.reverse_prime_qa=1 cleanframe.reverse_prime_scanout=1 cleanframe.reverse_prime_stream=1',
           '-device', 'virtio-gpu-device,xres=3840,yres=2160', '-device', 'virtio-keyboard-device',
           '-nic', 'none', '-display', 'none', '-monitor', 'none', '-serial', 'stdio', '-no-reboot']
(out / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
started = time.monotonic()
error, code = None, None
try:
    completed = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=host_timeout)
    raw, code = completed.stdout, completed.returncode
except subprocess.TimeoutExpired as failure:
    raw = failure.stdout or b''
    error = 'Host deadline exceeded; owned QEMU killed and waited by subprocess.run'
serial = raw.decode(errors='replace')
(out / 'serial.log').write_text(serial, encoding='utf-8', newline='\n')
markers = {}
for line in serial.splitlines():
    for kind in ('SELFTEST', 'STREAM_RESULT', 'TIMING_RESTORE', 'RESTORE', 'RESULT'):
        prefix = f'CFREVERSE {kind} '
        if line.startswith(prefix):
            try: markers[kind] = json.loads(line[len(prefix):])
            except json.JSONDecodeError: error = 'Malformed result marker'
passed = code == 0 and error is None and 'CFPROBE EXIT status=0' in serial
if a.self_test:
    passed = passed and bool(markers.get('SELFTEST', {}).get('passed'))
else:
    stream, final = markers.get('STREAM_RESULT', {}), markers.get('RESULT', {})
    passed = passed and stream.get('passed') is True and stream.get('height') == a.height
    passed = passed and stream.get('physical_present_fence') is False
    passed = passed and stream.get('physical_tv') is False and stream.get('warmup_completions') == 3
    passed = passed and stream.get('max_window_ms') == maximum_ms and stream.get('max_flip_events') == maximum_events
    passed = passed and 0 < stream.get('flip_complete_events', 0) <= maximum_events
    # One last sampled capture can reach the deadline before being submitted.
    passed = passed and stream.get('flip_complete_events', 0) <= stream.get('steady_frames_sampled', -1) <= stream.get('flip_complete_events', 0) + 1
    passed = passed and 0 < stream.get('elapsed_ns', 0) <= maximum_ms * 1_000_000
    if a.stability_60s:
        passed = passed and ((stream.get('reason') == 'frame_limit' and stream.get('flip_complete_events') == 3600) or
                             (stream.get('reason') == 'duration' and stream.get('elapsed_ns', 0) >= 59_000_000_000))
    passed = passed and stream.get('pending_cookie_on_exit') is False
    passed = passed and markers.get('TIMING_RESTORE', {}).get('restored') is True
    passed = passed and markers.get('RESTORE', {}).get('restored') is True
    passed = passed and final.get('passed') is True and final.get('cleanup_complete') is True
report = dict(passed=bool(passed), qemu_exit=code, error=error, host_elapsed_seconds=time.monotonic()-started,
              markers=markers, no_qmp=True, physical_tv=False, physical_hdmi=False,
              host_timeout_seconds=host_timeout, stability_60s=a.stability_60s,
              probe_sha256=info.get('probe_sha256'), initramfs_sha256=info['initramfs_sha256'])
(out / 'run-result.json').write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report))
raise SystemExit(0 if passed else 1)
