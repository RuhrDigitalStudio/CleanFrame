"""One bounded, separate QEMU-only higher-resolution capture/scanout check."""
import argparse, hashlib, json, queue, runpy, socket, subprocess, threading, time
from pathlib import Path
from PIL import Image

here = Path(__file__).resolve().parent
project = here.parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--image", type=Path, required=True)
parser.add_argument("--qemu", type=Path, required=True)
parser.add_argument("--out", type=Path, required=True, help="Separate output directory for logs/screenshots")
parser.add_argument("--height", type=int, choices=(1080, 2160), required=True)
args = parser.parse_args()
image_dir = args.image.resolve()
out = args.out.resolve()
qemu = args.qemu.resolve()
if out == image_dir or image_dir in out.parents:
    parser.error("Evidence output must be separate from the input image")
if not qemu.is_file():
    parser.error("Supply an existing QEMU executable")
info = json.loads((image_dir / "probe-info.json").read_bytes())
expected_arg = "--qa-kms-export-vivid-scanout-" + str(args.height) + "p-once"
if info.get("probe_arguments") != [expected_arg] or info.get("kernel_release") != "6.1.0-50-arm64":
    parser.error("Image does not match the requested isolated higher-resolution probe")
for name, key in (("Image", "kernel_sha256"), ("initramfs.cpio.gz", "initramfs_sha256")):
    with (image_dir / name).open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != info[key]:
            parser.error("Input image hash mismatch: " + name)
out.mkdir(parents=True, exist_ok=True)
expected = (1920, 1080) if args.height == 1080 else (3840, 2160)
smoke = runpy.run_path(str(project / "tools/smoke.py"))
with socket.socket() as reserve:
    reserve.bind(("127.0.0.1", 0)); port = reserve.getsockname()[1]
command = [str(qemu), "-machine", "virt,highmem=off,gic-version=3", "-cpu", "cortex-a72", "-smp", "4", "-m", "1424",
           "-global", "virtio-mmio.force-legacy=false", "-kernel", str(image_dir / "Image"), "-initrd", str(image_dir / "initramfs.cpio.gz"),
           "-append", "console=ttyAMA0 rdinit=/init loglevel=3 panic=-1 cleanframe.reverse_prime_qa=1 cleanframe.reverse_prime_scanout=1",
           "-device", "virtio-gpu-device,xres=3840,yres=2160", "-device", "virtio-keyboard-device", "-nic", "none",
           "-display", "none", "-monitor", "none", "-serial", "stdio", "-no-reboot",
           "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off"]
(out / "command.json").write_text(json.dumps(command, indent=2) + "\n")
process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
deadline = time.monotonic() + 35
watchdog = threading.Timer(36, process.kill); watchdog.start()
messages = queue.Queue(); lines = []; screens = []; error = None; connection = None; result = None; timing_restore = None
def read_output():
    for data in iter(process.stdout.readline, b""):
        messages.put(data)
    messages.put(None)
reader = threading.Thread(target=read_output, daemon=True); reader.start()
try:
    connection = smoke["connect_qmp"](port, process, deadline)
    qmp = smoke["Qmp"](connection, deadline)
    while time.monotonic() < deadline:
        try: data = messages.get(timeout=.1)
        except queue.Empty:
            if process.poll() is not None: break
            continue
        if data is None: break
        line = data.decode(errors="replace").rstrip("\r\n"); lines.append(line)
        if line.startswith("CFREVERSE SCANOUT "):
            state = json.loads(line[len("CFREVERSE SCANOUT "):])
            image = out / f"scanout-{state['frame']}.ppm"
            time.sleep(.15)
            qmp.execute("screendump", {"filename": str(image)})
            pixels = Image.open(image).convert("RGB")
            pixels.save(image.with_suffix(".png"))
            width, height = state["capture_width"], state["capture_height"]
            sample = list(pixels.crop((0, 0, width, height)).resize((96, 54)).get_flattened_data())
            bins = {tuple(channel // 32 for channel in p) for p in sample if max(p) >= 64}
            bright = sum(max(p) >= 80 for p in sample) / len(sample)
            screens.append({"frame": state["frame"], "v4l2_sequence": state["v4l2_sequence"], "width": pixels.width,
                            "height": pixels.height, "capture_roi": [0, 0, width, height], "rgb_bins": len(bins),
                            "bright_fraction": round(bright, 4), "pixel_content_passed": len(bins) >= 6 and bright > .60 and
                            (width, height) == expected and (pixels.width, pixels.height) == expected,
                            "sha256": hashlib.sha256(image.read_bytes()).hexdigest(), "png": image.with_suffix(".png").name})
        if line.startswith("CFREVERSE TIMING_RESTORE "):
            timing_restore = json.loads(line[len("CFREVERSE TIMING_RESTORE "):])
        if line.startswith("CFREVERSE RESULT "):
            result = json.loads(line[len("CFREVERSE RESULT "):])
    process.wait(timeout=3)
except Exception as failure:
    error = type(failure).__name__ + ": " + str(failure)
finally:
    if process.poll() is None: process.kill(); process.wait(timeout=3)
    watchdog.cancel(); reader.join(timeout=1)
    if connection: connection.close()
    while not messages.empty():
        data = messages.get()
        if data: lines.append(data.decode(errors="replace").rstrip("\r\n"))
(out / "serial.log").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
report = {"passed": process.returncode == 0 and result is not None and result.get("passed") is True and
          result.get("scanout_commits") == 3 and result.get("scanout_restored") is True and
          timing_restore is not None and timing_restore.get("restored") is True and len(screens) == 3 and
          all(s["pixel_content_passed"] for s in screens), "expected_capture": list(expected), "probe_result": result,
          "timing_restore": timing_restore, "screenshots": screens, "error": error, "qemu_exit": process.returncode,
          "tv_contact": False, "physical_hardware": False, "performance_test": False, "sustained_60fps_proven": False, "probe_sha256": info["probe_sha256"], "input_image_sha256": info["initramfs_sha256"]}
(out / "run-result.json").write_text(json.dumps(report, indent=2) + "\n")
print(json.dumps(report))

if not report["passed"]:
    raise SystemExit(1)
