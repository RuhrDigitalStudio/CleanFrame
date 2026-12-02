#!/usr/bin/env python3
"""Offline QEMU integration QA for Linux V4L2 vivid capture, not Samsung HDMI.

Uses real guest V4L2 ioctls and framebuffer pixels. The optional direct test
checks DMA-BUF scanout from two synthetic vivid inputs and UI restoration.
The fallback test uses the same inputs with an incompatible DRM mode.
These fixtures provide evidence only for the generic Linux guest.
Only Python stdlib and the project's QEMU smoke helpers are required.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import threading
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("cleanframe_smoke", ROOT / "tools" / "smoke.py")
SMOKE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(SMOKE)
Error = SMOKE.SmokeError
machine_profile = SMOKE.machine_profile


DIRECT_GEOMETRY = (1280, 720)
FALLBACK_GEOMETRY = (1024, 768)
DIRECT_VIVID_READY = "CFHW DIRECT_VIVID_READY width=1280 height=720 format=XBGR32 pitch=5120"
LINUX_ENOTSUP = 95  # Serial reports the guest errno, which differs from Windows.
BUILT_IN_AV_ARGS = (
    "vivid.n_devs=2 vivid.node_types=1,1 vivid.num_inputs=1,1 vivid.input_types=3,3 "
    "vivid.allocators=0,0 snd_aloop.index=0 snd_aloop.pcm_substreams=4"
)


def built_in_av_manifest(image):
    build = json.loads((image / "build-info.json").read_bytes())
    if (build.get("built_in_av") is not True or build.get("empty_qa_modules_list") is not True
            or build.get("kernel_architecture") != "ARMv7"
            or SMOKE.sha256(image / "zImage") != build["kernel_sha256"]
            or SMOKE.sha256(image / "initramfs.cpio.gz") != build["qa_initramfs_sha256"]):
        raise Error("Built-in A/V requires the separate stripped ARMv7 QA image")
    return build


def ui_events(lines, since, kinds):
    result = []
    pattern = re.compile(r"^CFUI (" + "|".join(kinds) + r") (\{.*\})$")
    for index, line in enumerate(lines[since:], since):
        match = pattern.match(line)
        if match:
            try:
                value = SMOKE.decode_json(match.group(2))
            except ValueError:
                continue
            if isinstance(value, dict):
                result.append({"line": index, "kind": match.group(1), "data": value})
    return result


def capture_events(lines, since=0):
    return ui_events(lines, since, ("CAPTURE_OPEN", "CAPTURE_FRAME", "CAPTURE_CLOSE"))


def direct_events(lines, since=0):
    return ui_events(lines, since, ("DIRECT_FRAME", "DIRECT_OVERLAY", "DIRECT_CLOSE", "DIRECT_FALLBACK",
                                   "DIRECT_CPU_MAPPING"))


def valid_direct(event, kind, slot):
    value = event["data"]
    if event["kind"] != kind or type(value.get("slot")) is not int or value["slot"] != slot or slot not in (1, 3):
        return False
    if kind == "DIRECT_FALLBACK":
        return type(value.get("errno")) is int and value["errno"] == LINUX_ENOTSUP
    if kind == "DIRECT_CLOSE":
        return value.get("restored_ui") is True and value.get("owned_fd_released") is True
    if kind == "DIRECT_CPU_MAPPING":
        return value.get("via") == "drm_owned"
    return kind in ("DIRECT_FRAME", "DIRECT_OVERLAY") and value.get("displayed") is True


def require_no_direct_fallback(lines, since):
    fallback = next((line for line in lines[since:] if line.startswith("CFUI DIRECT_FALLBACK")), None)
    if fallback:
        raise Error("Direct QA reached the software fallback: " + fallback)


def valid_capture(event, kind, slot):
    value = event["data"]
    if event["kind"] != kind or value.get("slot") != slot or slot not in (1, 3):
        return False
    if kind == "CAPTURE_CLOSE":
        return type(value.get("streamoff_result")) is int and value["streamoff_result"] == 0
    if not all(type(value.get(key)) is int and 1 <= value[key] <= 8192 for key in ("width", "height")):
        return False
    return value.get("real_device_requested") is True if kind == "CAPTURE_OPEN" else value.get("real_pixels") is True


def fixture_test(lines, name):
    matches = []
    prefix = "CFHW " + name + " "
    for line in lines:
        if line.startswith(prefix):
            fields = {}
            for token in line[len(prefix):].split():
                if "=" in token:
                    key, value = token.split("=", 1)
                    if key in fields:
                        return None
                    fields[key] = value
            matches.append(fields)
    if len(matches) != 1 or matches[0].get("passed") != "1":
        return None
    return matches[0]


def fixture_result(lines, prefix):
    matches = [line[len(prefix):] for line in lines if line.startswith(prefix)]
    if len(matches) != 1:
        return None
    try:
        proof = SMOKE.decode_json(matches[0])
    except ValueError:
        return None
    return proof if isinstance(proof, dict) else None


def display_ready(lines, backend):
    """Explicit DRM requests must never pass through an fbdev fallback."""
    proof = fixture_result(lines, "CFUI READY ")
    if not proof:
        return None
    expected = "drm" if backend == "drm" else "fbdev"
    if proof.get("display_backend") != expected:
        raise Error("Requested display backend %s, guest READY reported %r" %
                    (backend, proof.get("display_backend")))
    if proof.get("headless") is not False:
        raise Error("Display QA requires a real guest display output")
    return proof


def restored_exit(lines, since):
    """Require verified close before normal product exit, then init reap status."""
    tail = lines[since:]
    restored = fixture_result(tail, "CFUI DISPLAY_RESTORED ")
    exited = fixture_result(tail, "CFUI EXIT ")
    statuses = [line for line in tail if line.startswith("CLEANFRAME_UI_EXIT status=")]
    if restored and (restored.get("backend") != "drm" or restored.get("ok") is not True):
        raise Error("DRM restoration was not verified")
    if exited and (exited.get("normal") is not True or exited.get("simulated_av") is not False
                   or exited.get("video_backend") != "v4l2"):
        raise Error("Product did not exit the real V4L2 path normally")
    if statuses and statuses != ["CLEANFRAME_UI_EXIT status=0"]:
        raise Error("Product returned a nonzero or duplicate exit status")
    if not restored or not exited or not statuses:
        return None
    indices = [next(i for i, line in enumerate(tail) if line.startswith(prefix))
               for prefix in ("CFUI DISPLAY_RESTORED ", "CFUI EXIT ", "CLEANFRAME_UI_EXIT status=")]
    if not indices[0] < indices[1] < indices[2]:
        raise Error("DRM restore/normal exit/process reap ordering is invalid")
    return {"restored": restored, "exit": exited, "status": 0,
            "ordered_serial_lines": [since + i for i in indices],
            "proof_scope": "backend GETCRTC readback plus normal product process exit",
            "independent_fb0_takeover_verified": False}


def iec958_fixture(lines):
    proof = fixture_result(lines, "CFIEC958 RESULT ")
    if (not proof or proof.get("passed") is not True
            or type(proof.get("checks")) is not int or proof["checks"] < 1
            or type(proof.get("failed")) is not int or proof["failed"] != 0
            or proof.get("production_copy_engine") is not True
            or proof.get("physical_earc") is not False):
        return None
    return proof


def init_ready(lines):
    for line in lines:
        if line.startswith("CFHW ") and (" passed=0 " in line or line.endswith(" failed")):
            raise Error("Guest hardware check failed: " + line)
        if line == "CLEANFRAME_INIT_READY":
            return True
    return False


def pcm_events(lines, since=0):
    result = []
    for index, line in enumerate(lines[since:], since):
        match = re.match(r"^CFHW PCM_(START|STOP) (.+)$", line)
        if not match:
            continue
        fields = {}
        invalid = False
        for token in match.group(2).split():
            if "=" in token:
                key, value = token.split("=", 1)
                if key in fields:
                    invalid = True
                fields[key] = value
        if invalid or not re.fullmatch(r"[0-9]+", fields.get("pid", "")):
            continue
        pid = int(fields["pid"])
        if not 1 < pid <= 2147483647:
            continue
        if match.group(1) == "START" and fields.get("port") not in ("1", "3"):
            continue
        result.append({"line": index, "kind": match.group(1), "pid": pid,
                       "port": int(fields["port"]) if match.group(1) == "START" else None,
                       "fields": fields})
    return result


def video_pixels(path, source_width=16, source_height=9):
    """Require the vivid test picture across the aspect-fitted full framebuffer.

    This is deliberately a vivid color-bar assertion, not a general classifier
    for arbitrary video (which may legitimately be dark or monochrome).
    """
    value = path.read_bytes()
    match = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", value)
    if not match:
        raise Error("Unexpected QEMU PPM header")
    width, height = int(match.group(1)), int(match.group(2))
    pixels = value[match.end():]
    if len(pixels) != width * height * 3:
        raise Error("Truncated framebuffer pixels")
    if source_width <= 0 or source_height <= 0:
        raise Error("Invalid capture source geometry")
    scale = min(width / source_width, height / source_height)
    fit_width, fit_height = max(1, int(source_width * scale)), max(1, int(source_height * scale))
    x0, y0 = (width - fit_width) // 2, (height - fit_height) // 2
    x1, y1 = x0 + fit_width, y0 + fit_height
    bins, bright, samples = set(), 0, 0
    minimum_x, minimum_y, maximum_x, maximum_y = 1.0, 1.0, 0.0, 0.0
    band_bright, band_samples = [0] * 4, [0] * 4
    for y in range(y0, y1, max(1, fit_height // 100)):
        for x in range(x0, x1, max(1, fit_width // 180)):
            offset = (y * width + x) * 3
            pixel = tuple(pixels[offset:offset + 3])
            samples += 1
            bins.add(tuple(min(2, channel // 80) for channel in pixel))
            band = min(3, (x - x0) * 4 // fit_width)
            band_samples[band] += 1
            if max(pixel) >= 80:
                bright += 1
                band_bright[band] += 1
                fx, fy = (x - x0) / fit_width, (y - y0) / fit_height
                minimum_x, maximum_x = min(minimum_x, fx), max(maximum_x, fx)
                minimum_y, maximum_y = min(minimum_y, fy), max(maximum_y, fy)
    coverage = bright / samples if samples else 0
    bands = [value / count if count else 0 for value, count in zip(band_bright, band_samples)]
    # vivid's last color bar is black, so the rightmost quartile may be half dark.
    if (len(bins) < 6 or coverage < 0.65 or min(bands[:3]) < 0.65 or bands[3] < 0.35
            or minimum_x > 0.04 or maximum_x < 0.82 or minimum_y > 0.04 or maximum_y < 0.95):
        raise Error("Vivid picture is absent, stale, or a center preview instead of fullscreen video")
    return {"sampled_video_color_bins": len(bins), "bright_video_fraction": round(coverage, 4),
            "vertical_band_coverage": [round(value, 4) for value in bands],
            "fit_rectangle": {"x": x0, "y": y0, "width": fit_width, "height": fit_height},
            "bright_content_bounds_fraction": [round(minimum_x, 4), round(minimum_y, 4),
                                                round(maximum_x, 4), round(maximum_y, 4)],
            "video_sample_count": samples}


def ppm_pixels(path):
    value = path.read_bytes()
    match = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", value)
    if not match:
        raise Error("Unexpected QEMU PPM header")
    width, height = int(match.group(1)), int(match.group(2))
    pixels = value[match.end():]
    if width <= 0 or height <= 0 or len(pixels) != width * height * 3:
        raise Error("Truncated framebuffer pixels")
    return width, height, pixels


def pixel_identity(path):
    width, height, pixels = ppm_pixels(path)
    return {"width": width, "height": height, "rgb_sha256": hashlib.sha256(pixels).hexdigest()}


def direct_pixels(path, slot, overlay, page, geometry=DIRECT_GEOMETRY, settings_tab=None):
    width, height, pixels = ppm_pixels(path)
    if (width, height) != geometry:
        raise Error("Scanout image differs from the requested %dx%d mode" % geometry)

    def at(x, y):
        offset = (y * width + x) * 3
        return tuple(pixels[offset:offset + 3])

    logical_top = (height - 540 * width // 960) // 2

    def logical(x, y):
        return at(x * width // 960, logical_top + y * width // 960)

    if page is not None:
        # The right source card leaves the second point in the background on
        # Settings. On Home both points are unobstructed inside source cards.
        samples = [logical(x, 165) for x in (52, 502)]
        expected = (32, 44, 59) if page == "home" else (16, 21, 28)
        if samples[1] != expected or (settings_tab is None and samples[0] != expected):
            raise Error("Rendered pixels do not match the " + page + " page")
        # The longer Settings heading extends well past the end of "Quellen".
        extended_heading = any(logical(x, y) == (243, 246, 250)
                               for x in range(235, 315, 2) for y in range(29, 68, 2))
        if extended_heading != (page == "settings"):
            raise Error("Rendered heading does not match the " + page + " page")
        proof = {"visible_page": page, "page_color_samples": samples}
        if settings_tab is not None:
            borders = {tab: logical(x, 146) for tab, x in (("Bild", 92), ("Ton", 312))}
            if settings_tab not in borders or any(
                rgb != ((122, 181, 255) if tab == settings_tab else (32, 44, 59))
                for tab, rgb in borders.items()
            ):
                raise Error("Rendered settings tabs do not show " + settings_tab + " selected")
            # The virtual guest has no backlight row. Ton still renders
            # its unavailable volume status as a card.
            body = logical(52, 220)
            if body != ((32, 44, 59) if settings_tab == "Ton" else (16, 21, 28)):
                raise Error("Rendered settings body does not match the " + settings_tab + " tab")
            proof.update(visible_settings_tab=settings_tab, settings_tab_border_samples=borders,
                         settings_body_color=body)
        return proof

    # The first color bar occupies the left eighth. Two fixed fixture
    # intensities distinguish fresh pictures on HDMI 1 and HDMI 3.
    samples = [logical(x, y) for x in (36, 72) for y in (248, 292)]
    minimum, maximum = (170, 216) if slot == 1 else (231, 255)
    if not all(minimum <= min(pixel) <= max(pixel) <= maximum and max(pixel) - min(pixel) <= 5
               for pixel in samples):
        raise Error("Unexpected vivid color-bar intensity on slot %d: %s" % (slot, samples))

    # Test the live volume card's blue outline and dark inset above its text.
    border = logical(300, 390)
    inset = logical(226, 397)
    visible = border == (122, 181, 255) and inset == (16, 21, 28)
    if visible != overlay:
        raise Error("Volume overlay pixels do not match visibility %s" % overlay)
    return {"vivid_slot": slot, "vivid_neutral_bar_samples": samples, "volume_overlay_visible": visible}


def capture_display(qmp, evidence, name, deadline, require_video=False, source_geometry=(16, 9), expected=None,
                    vivid_slot=None, overlay=False, visible_page=None, screen_geometry=DIRECT_GEOMETRY,
                    settings_tab=None):
    ppm, png = evidence / (name + ".ppm"), evidence / (name + ".png")
    last_error, attempts = None, 0
    while time.monotonic() < deadline:
        attempts += 1
        qmp.execute("screendump", {"filename": str(ppm)})
        try:
            details = SMOKE.check_ppm(ppm, require_cleanframe=not require_video, png_path=png)
            if require_video:
                details.update(video_pixels(ppm, *source_geometry))
            if vivid_slot is not None or visible_page is not None:
                details.update(direct_pixels(ppm, vivid_slot, overlay, visible_page, screen_geometry, settings_tab))
            identity = pixel_identity(ppm)
            if expected is not None and identity != expected:
                raise Error("Restored display pixels or geometry differ from original framebuffer")
            return dict(details, capture_attempts=attempts, pixel_identity=identity)
        except (Error, FileNotFoundError) as error:
            last_error = str(error)
            time.sleep(min(0.1, max(0, deadline - time.monotonic())))
    raise Error("Framebuffer not ready: " + str(last_error))


def exercise(qmp, serial, deadline, evidence, checks, display_backend="fb", request_ui=None,
             previous_display=None, ui_start_line=0, ui_start_state=0, ui_start_event=0,
             direct=False, direct_fallback=False, require_owned_mapping=False):
    direct_fixture = direct or direct_fallback
    screen_geometry = FALLBACK_GEOMETRY if direct_fallback else DIRECT_GEOMETRY
    def limit(seconds=8):
        return min(deadline, time.monotonic() + seconds)
    def record(name, **detail):
        checks.append(dict(name=name, passed=True, **detail))
    def marker(kind, slot, since):
        return serial.wait(lambda log: next((event for event in capture_events(log.lines, since)
            if valid_capture(event, kind, slot)), None), limit(), kind + " slot " + str(slot))
    def direct_marker(kind, slot, since):
        def find(log):
            if direct:
                require_no_direct_fallback(log.lines, ui_start_line)
            return next((event for event in direct_events(log.lines, since)
                         if valid_direct(event, kind, slot)), None)
        return serial.wait(find, limit(), kind + " slot " + str(slot))
    def state(page, source=None, since=0, tab=None):
        return serial.state(lambda item: item.get("simulated_av") is False and
            item.get("video_backend") == "v4l2" and item.get("page") == page and
            (source is None or item.get("source") == source) and (tab is None or item.get("tab") == tab),
            limit(), "real V4L2 " + page + (" " + tab if tab else ""),
            max(since, ui_start_state))
    def screenshot(name, ui_state, require_video, source_geometry=(16, 9), vivid_slot=None, overlay=False):
        if not (direct and require_video):
            serial.wait(lambda log: next((event for event in log.events[ui_start_event:] if event["kind"] == "FRAME"
                and event["data"].get("sequence", -1) >= ui_state["sequence"]), None), limit(), "rendered " + name)
        page = ui_state["page"] if direct_fixture and not require_video else None
        details = capture_display(qmp, evidence, name, limit(5), require_video, source_geometry,
                                  vivid_slot=vivid_slot, overlay=overlay, screen_geometry=screen_geometry,
                                  visible_page=page, settings_tab=ui_state["tab"] if page == "settings" else None)
        if display_backend == "drm" and name in ("home", "final-home"):
            if not previous_display or details["pixel_identity"] == previous_display:
                raise Error("Original restoration fixture must differ from the product Home display")
        record(name + "_framebuffer", **details)
        return details

    def verify_settings_tab(ui_state, tab, screenshot_name):
        unknown = ("volume", "muted", "hdmi_audio_link")
        if (ui_state.get("tab") != tab or ui_state.get("row") != -1 or ui_state.get("editing") is not False
                or ui_state.get("audio_level_known") is not False
                or any(key not in ui_state or ui_state[key] is not None for key in unknown)):
            raise Error("Expected read-only " + tab + " with unavailable audio and HDMI status")
        screenshot(screenshot_name, ui_state, False)

    for test_name, description in (("CONTROLS_TEST", "virtual CEC/backlight fixtures"),
                                   ("PCM_TEST", "virtual snd-aloop PCM endpoints")):
        proof = serial.wait(lambda log, name=test_name: fixture_test(log.lines, name),
                            limit(), "required CFHW " + test_name + " passed=1")
        record(test_name.lower(), endpoints=description, proof=proof, physical_hardware_verified=False)
    digital = serial.wait(lambda log: iec958_fixture(log.lines), limit(), "IEC958 relay copy and error checks")
    record("iec958_copy_and_errors", proof=digital, physical_hardware_verified=False)
    rejection = serial.wait(lambda log: fixture_test(log.lines, "IEC958_KERNEL_REJECTION"), limit(),
                            "real relay rejection of unsupported ALSA endpoint")
    if (rejection.get("result"), rejection.get("frames"), rejection.get("no_fallback")) != ("-22", "0", "1"):
        raise Error("IEC958 kernel test did not confirm format rejection before any frames")
    record("iec958_unsupported_kernel_format", endpoints="snd-aloop", proof=rejection, physical_hardware_verified=False)
    surround = serial.wait(lambda log: fixture_result(log.lines, "CFMC RESULT "), limit(),
                           "six- and eight-channel PCM samples")
    if (surround.get("ok") is not True or surround.get("failures") != 0
            or surround.get("channels_tested") != [6, 8] or surround.get("real_earc") is not False):
        raise Error("Six- and eight-channel PCM tests did not pass")
    for channels in (6, 8):
        prefix = "CFMC CHANNEL channels=%d " % channels
        expected = {prefix + "index=%d exact_windows=3" % index for index in range(channels)}
        actual = [line for line in serial.lines if line.startswith(prefix)]
        if len(actual) != channels or set(actual) != expected:
            raise Error("Incomplete independent PCM channel samples for %d channels" % channels)
        params = "CFMC PARAMS channels=%d requested_rate=48000 actual_rate=48000 format=S16_LE test_endpoints_virtual=1" % channels
        if params not in serial.lines:
            raise Error("PCM hardware parameter read-back missing for %d channels" % channels)
    record("pcm_multichannel", endpoints="snd-aloop", proof=surround, sampled_windows_per_channel=3,
           measured_rate_hz=48000, physical_hardware_verified=False)
    for prefix, name in (("CFLIFECYCLE SELFTEST ", "viewer_lifecycle_and_pixels"), ("CFCOLOR RESULT ", "capture_color_metadata")):
        result = serial.wait(lambda log: fixture_result(log.lines, prefix), limit(), name)
        if result.get("passed") is not True:
            raise Error(name + " failed")
        record(name, proof=result, physical_hardware_verified=False)
    initial = state("home")
    if display_backend == "drm":
        if request_ui is None:
            raise Error("DRM QA requires a normal product command channel")
        ready = serial.wait(lambda log: display_ready(log.lines[ui_start_line:], display_backend), limit(), "DRM display READY")
        record("drm_display_selected", ready=ready, fallback_allowed=False,
               physical_hardware_verified=False)
        if direct_fixture:
            if ((ready.get("width"), ready.get("height")) != screen_geometry
                    or serial.lines.count(DIRECT_VIVID_READY) != 1):
                raise Error("Direct QA requires two configured vivid inputs and a %dx%d DRM mode" % screen_geometry)
            record("direct_vivid_fixture", marker=DIRECT_VIVID_READY, physical_hardware_verified=False)
    record("live_mode_home", state=initial)
    screenshot("home", initial, False)
    visits = [(1, "source1", "home"), (3, "source3", "settings" if direct else "home")]
    previous_page = initial
    exit_proof = None
    if direct:
        visits.append((1, "quit-source1", "quit"))
    for slot, label, leave in visits:
        if leave == "quit":
            screenshot("final-home", previous_page, False)
        if slot == 3:
            qmp.tap("right")
        with serial.condition:
            start_line, start_state = len(serial.lines), len(serial.states)
        if leave == "quit":
            request_ui("source1")
        else:
            qmp.tap("ret")
        opened = marker("CAPTURE_OPEN", slot, start_line)
        frame = marker("CAPTURE_FRAME", slot, start_line)
        current = state("video", slot, start_state)
        if current.get("volume") is not None:
            raise Error("Live mode must not present a simulated volume")
        geometry = (opened["data"]["width"], opened["data"]["height"])
        if direct_fixture:
            if geometry != DIRECT_GEOMETRY or (frame["data"]["width"], frame["data"]["height"]) != DIRECT_GEOMETRY:
                raise Error("Direct QA requested exact vivid geometry")
        if direct_fallback:
            rejected = direct_marker("DIRECT_FALLBACK", slot, start_line)
            if not rejected["line"] < opened["line"] < frame["line"]:
                raise Error("Expected direct rejection before the first software stream and frame")
            record(label + "_software_after_direct_rejection", event=rejected,
                   screen_geometry=screen_geometry, capture_geometry=geometry)
        if direct:
            presented = direct_marker("DIRECT_FRAME", slot, opened["line"] + 1)
            record(label + "_direct_scanout", event=presented)
        record(label + "_real_v4l2_stream", opened=opened, first_frame=frame, state=current)
        screenshot(label, current, True, geometry, vivid_slot=slot if direct_fixture else None)
        started = serial.wait(lambda log: next((event for event in pcm_events(log.lines, start_line)
            if event["kind"] == "START" and event["port"] == slot), None), limit(), "UI PCM_START slot " + str(slot))
        record(label + "_pcm_child_started", event=started,
               proof_scope="UI posix_spawn success; content checked separately by CFPCM test")
        if direct and (label == "source1" or (require_owned_mapping and label == "source3")):
            with serial.condition:
                volume_line = len(serial.lines)
            qmp.tap("equal")
            overlay = direct_marker("DIRECT_OVERLAY", slot, volume_line)
            mapping_proof = {}
            if require_owned_mapping:
                mapping = direct_marker("DIRECT_CPU_MAPPING", slot, volume_line)
                if mapping["line"] >= overlay["line"]:
                    raise Error("DRM-owned CPU mapping was not confirmed before the volume overlay")
                mapping_proof["cpu_mapping"] = mapping
            prefix = "direct-volume" if slot == 1 else "source3-direct-volume"
            screenshot(prefix + "-overlay", current, True, geometry, vivid_slot=slot, overlay=True)
            resumed = direct_marker("DIRECT_FRAME", slot, overlay["line"] + 1)
            screenshot(prefix + "-resumed", current, True, geometry, vivid_slot=slot)
            check_name = ("volume_overlay_and_direct_resume" if slot == 1
                          else "source3_volume_overlay_and_direct_resume")
            record(check_name, overlay=overlay, resumed=resumed,
                   physical_audio_verified=False, **mapping_proof)
        with serial.condition:
            close_line, close_state = len(serial.lines), len(serial.states)
        if leave == "home":
            qmp.tap("home")
        else:
            request_ui(leave)
        closed = marker("CAPTURE_CLOSE", slot, close_line)
        stopped = serial.wait(lambda log: next((event for event in pcm_events(log.lines, close_line)
            if event["kind"] == "STOP" and event["pid"] == started["pid"]), None), limit(),
            "matching UI PCM_STOP/reap slot " + str(slot))
        if leave == "quit":
            exit_proof = serial.wait(lambda log: restored_exit(log.lines, close_line), limit(),
                                     "DRM restored before normal product exit and init reap")
            route, route_line = exit_proof["exit"], exit_proof["ordered_serial_lines"][0]
        else:
            route = state(leave, since=close_state)
            with serial.condition:
                route_line = next((index for index, line in enumerate(serial.lines[close_line:], close_line)
                    if (event := SMOKE.parse_ui_line(line)) and event["kind"] == "STATE"
                    and event["data"].get("sequence") == route["sequence"]), None)
        if route_line is None or closed["line"] >= route_line:
            raise Error(leave + " was reported before capture STREAMOFF/release")
        if stopped["line"] >= route_line:
            raise Error(leave + " was reported before matching PCM child reap")
        with serial.condition:
            starts = [event for event in pcm_events(serial.lines, start_line)
                if event["kind"] == "START" and event["port"] == slot and event["line"] < route_line]
        if len(starts) != 1 or starts[0]["pid"] != started["pid"]:
            raise Error("Expected exactly one relevant UI PCM child per source")
        if closed["data"].get("owned_fd_released") is not True:
            raise Error("Owned capture descriptor release is not confirmed")
        if direct:
            released = direct_marker("DIRECT_CLOSE", slot, close_line)
            if released["line"] >= closed["line"]:
                raise Error("Direct buffer was not released before capture STREAMOFF")
            record(label + "_direct_close_before_" + leave, event=released)
        route_index = {leave + "_state_line": route_line}
        record(label + "_streamoff_before_" + leave, close=closed, state=route, **route_index)
        record(label + "_pcm_child_reaped_before_" + leave, event=stopped,
               physical_audio_verified=False, **route_index)
        previous_page = route
        if direct_fixture and leave == "home":
            screenshot(label + "-home", route, False)
        if leave == "settings":
            tab_states = [route]
            verify_settings_tab(route, "Bild", "settings")
            for key, tab, name in (("right", "Ton", "settings-ton"), ("left", "Bild", "settings-bild-back")):
                since = serial.cursor()
                qmp.tap(key)
                selected_tab = state("settings", since=since, tab=tab)
                verify_settings_tab(selected_tab, tab, name)
                tab_states.append(selected_tab)
            with serial.condition:
                home_start = len(serial.states)
            qmp.tap("home")
            previous_page = state("home", since=home_start)
            controls = ("CFUI ACTION {\"kind\":\"setting_commit\"", "CFUI CONTROL {\"kind\":\"volume_action\"",
                        "CFUI ERROR {\"code\":\"linux_brightness_write_unconfirmed\"")
            if any(line.startswith(controls) for line in serial.lines[route_line:]):
                raise Error("Navigating Bild and Ton issued an unexpected audio or backlight write")
            record("live_settings_tabs_read_only_navigation", states=tab_states)
    if not direct:
        screenshot("final-home", previous_page, False)
    if display_backend == "drm":
        if exit_proof is None:
            with serial.condition:
                exit_line = len(serial.lines)
            request_ui("quit")
            exit_proof = serial.wait(lambda log: restored_exit(log.lines, exit_line), limit(),
                                     "DRM restored before normal product exit and init reap")
        record("drm_normal_exit_restored", **exit_proof)
        restored = capture_display(qmp, evidence, "restored-display", limit(5), expected=previous_display)
        record("drm_previous_display_pixels_restored", **restored,
               independent_visual_restore_verified=True,
               proof_scope="exact original Settings framebuffer RGB pixels and mode dimensions",
               physical_hardware_verified=False)
        if direct:
            require_no_direct_fallback(serial.lines, ui_start_line)
        if direct_fallback:
            events = direct_events(serial.lines, ui_start_line)
            if len(events) != 2 or not all(valid_direct(event, "DIRECT_FALLBACK", slot)
                                            for event, slot in zip(events, (1, 3))):
                raise Error("Expected only one incompatible-mode rejection per source")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default=os.environ.get("QEMU_SYSTEM_ARM", "qemu-system-arm"))
    parser.add_argument("--image-dir", type=Path, default=ROOT / "out" / "linux-av" / "qa-image")
    parser.add_argument("--evidence-dir", type=Path)
    parser.add_argument("--cpu-profile", choices=("a15", "a72"), default="a15")
    parser.add_argument("--display-backend", choices=("fb", "drm"), default="fb",
                        help="Opt-in normal product DRM/KMS path; no fbdev fallback accepted")
    direct_mode = parser.add_mutually_exclusive_group()
    direct_mode.add_argument("--direct", action="store_true",
                             help="Test the opt-in DMA-BUF viewer at 1280x720 on vivid and virtio-gpu")
    direct_mode.add_argument("--direct-fallback", action="store_true",
                             help="Verify software playback when vivid and virtio-gpu geometry differ")
    parser.add_argument("--built-in-av", action="store_true",
                        help="Use the stripped ARMv7 QA image with built-in vivid and snd-aloop")
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    direct_requested = args.direct or args.direct_fallback
    if direct_requested and (args.display_backend != "drm" or not (args.cpu_profile == "a72" or args.built_in_av)):
        parser.error("Direct modes require --display-backend drm and either A72 or the built-in A/V image")
    if args.built_in_av and args.cpu_profile != "a15":
        parser.error("--built-in-av requires --cpu-profile a15")
    if not 15 <= args.timeout <= 300:
        parser.error("--timeout must be 15..300")
    qemu = shutil.which(args.qemu)
    image = args.image_dir.resolve()
    kernel_name, machine = machine_profile(args.cpu_profile)
    kernel, initramfs = image / kernel_name, image / "initramfs.cpio.gz"
    if not qemu or not kernel.is_file() or not initramfs.is_file():
        parser.error("Supply existing QEMU and an image directory containing " + kernel_name + " and initramfs.cpio.gz")
    built_in = built_in_av_manifest(image) if args.built_in_av else None
    evidence = (args.evidence_dir or image / ("verified-" + uuid.uuid4().hex[:8])).resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    if any(evidence.iterdir()):
        parser.error("Use a fresh empty evidence directory")
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    name = "cleanframe-vivid-" + uuid.uuid4().hex
    append = "console=ttyAMA0,115200 rdinit=/init loglevel=3 panic=-1 cleanframe.qa=1"
    if built_in:
        append += " " + BUILT_IN_AV_ARGS
    if args.display_backend == "drm":
        # A blinking kernel console cursor can alter the saved fbdev surface
        # between the before/after screenshots even if scanout is restored.
        append += " cleanframe.drm=1 vt.global_cursor_default=0"
    gpu = "virtio-gpu-device"
    if direct_requested:
        append += " cleanframe.direct=1"
        geometry = FALLBACK_GEOMETRY if args.direct_fallback else DIRECT_GEOMETRY
        gpu += ",xres=%d,yres=%d" % geometry
    command = [qemu, "-name", name, *machine, "-global", "virtio-mmio.force-legacy=false",
        "-kernel", str(kernel), "-initrd", str(initramfs), "-append", append,
        "-device", gpu, "-device", "virtio-keyboard-device", "-nic", "none", "-display", "none",
        "-monitor", "none", "-serial", "stdio", "-no-reboot", "-qmp", "tcp:127.0.0.1:" + str(port) + ",server=on,wait=off"]
    (evidence / "command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
    report = {"passed": False, "tv_contact": False, "physical_hdmi_verified": False,
        "test_video_source": "Linux vivid synthetic V4L2 devices", "real_v4l2_ioctl_path": False,
        "physical_audio_verified": False, "test_endpoints_virtual": True, "cpu_profile": args.cpu_profile,
        "requested_display_backend": args.display_backend,
        "direct_requested": direct_requested, "direct_scanout_verified": False,
        "built_in_av": args.built_in_av,
        "direct_fallback_verified": False,
        "physical_display_verified": False, "independent_fb0_takeover_verified": False,
        "independent_visual_restore_verified": False,
        "audio_test_endpoint": "snd-aloop virtual PCM loopback",
        "control_test_endpoints": "CEC and backlight fixtures",
        "kernel_sha256": SMOKE.sha256(kernel), "initramfs_sha256": SMOKE.sha256(initramfs),
        "qemu_sha256": SMOKE.sha256(qemu), "checks": [], "error": None}
    started = time.monotonic()
    deadline = started + args.timeout
    process = serial = connection = qmp = watchdog = None
    timed_out = threading.Event()
    try:
        process = subprocess.Popen(command, stdin=subprocess.PIPE if args.display_backend == "drm" else subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        report["qemu_pid"] = process.pid
        def stop_late():
            if process.poll() is None:
                timed_out.set()
                try:
                    process.kill()
                except OSError:
                    pass
        watchdog = threading.Timer(args.timeout, stop_late)
        watchdog.daemon = True
        watchdog.start()
        serial = SMOKE.SerialLog(process.stdout, started)
        connection = SMOKE.connect_qmp(port, process, min(deadline, started + 10))
        qmp = SMOKE.Qmp(connection, deadline)
        if qmp.execute("query-name").get("name") != name:
            raise Error("QMP endpoint belongs to another process")
        previous = None
        ui_start_line = ui_start_state = ui_start_event = 0
        if args.display_backend == "drm":
            serial.wait(lambda log: "CFHW DRM_PREVIOUS_DISPLAY" in log.lines,
                        min(deadline, started + 50), "original Settings framebuffer fixture")
            details = capture_display(qmp, evidence, "previous-display", min(deadline, time.monotonic() + 5))
            previous = details["pixel_identity"]
            report["checks"].append(dict(name="drm_previous_display_fixture", passed=True, **details,
                proof_scope="nontrivial original fb0 Settings pixels before DRM product launch"))
            with serial.condition:
                ui_start_line = len(serial.lines)
                ui_start_state = len(serial.states)
                ui_start_event = len(serial.events)
            process.stdin.write(b"start-drm\n")
            process.stdin.flush()
        serial.wait(lambda log: init_ready(log.lines),
                    min(deadline, started + 50), "guest init")
        if built_in:
            expected = "CFBOARD identity board=other kernel=" + built_in["kernel_release"]
            if expected not in serial.lines or any(line.startswith("CFHW MODULE_ERROR") for line in serial.lines):
                raise Error("Built-in A/V guest did not report the expected kernel and clean startup")
            report["observed_kernel_release"] = built_in["kernel_release"]
        def request_ui(action):
            if not process.stdin or process.poll() is not None:
                raise Error("Owned guest command pipe is unavailable")
            process.stdin.write((action + "\n").encode("ascii"))
            process.stdin.flush()
        exercise(qmp, serial, deadline, evidence, report["checks"], args.display_backend, request_ui,
                 previous, ui_start_line, ui_start_state, ui_start_event, args.direct, args.direct_fallback,
                 require_owned_mapping=args.direct and args.built_in_av)
        report["real_v4l2_ioctl_path"] = True
        report["direct_scanout_verified"] = args.direct
        report["direct_fallback_verified"] = args.direct_fallback
        report["independent_visual_restore_verified"] = args.display_backend == "drm"
        report["passed"] = True
    except Exception as error:
        report["error"] = type(error).__name__ + ": " + str(error)
    finally:
        if process:
            if process.poll() is None and qmp and time.monotonic() < deadline:
                try:
                    qmp.execute("quit")
                    process.wait(3)
                    report["cleanup_method"] = "qmp_quit"
                except (Error, OSError, subprocess.TimeoutExpired):
                    pass
            if process.poll() is None:
                report["cleanup_method"] = "terminate"
                process.terminate()
                try:
                    process.wait(3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(3)
            report["qemu_exit_code"] = process.returncode
            report["owned_guest_process_stopped"] = process.poll() is not None
        if connection:
            connection.close()
        if watchdog:
            watchdog.cancel()
        if serial:
            serial.reader.join(1)
            (evidence / "serial.log").write_text("\n".join(serial.lines) + "\n", encoding="utf-8")
            report["capture_events"] = capture_events(serial.lines)
            if direct_requested:
                report["direct_events"] = direct_events(serial.lines)
            init_line = next((index for index, line in enumerate(serial.lines)
                if line.startswith("CLEANFRAME_INIT_READY")), len(serial.lines))
            report["ui_pcm_events"] = pcm_events(serial.lines, init_line + 1)
            report["serial_truncated"] = serial.truncated
        if process and process.stdout:
            process.stdout.close()
        if process and process.stdin:
            process.stdin.close()
        report["hard_timeout"] = timed_out.is_set()
        report["elapsed_s"] = round(time.monotonic() - started, 3)
        if timed_out.is_set():
            report["passed"] = False
        (evidence / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"passed": report["passed"], "checks": len(report["checks"]),
                      "error": report["error"], "evidence_dir": str(evidence)}))
    return 0 if report["passed"] else 1


def self_test():
    import tempfile
    import unittest
    from unittest.mock import patch
    class MemoryPath:
        def __init__(self, value):
            self.value = value
        def read_bytes(self):
            return self.value
    class Tests(unittest.TestCase):
        def test_pixel_identity_is_actual_pixels_and_dimensions(self):
            a = pixel_identity(MemoryPath(b"P6\n2 1\n255\n" + bytes((255, 0, 0, 0, 255, 0))))
            b = pixel_identity(MemoryPath(b"P6 2 1 255\n" + bytes((255, 0, 0, 0, 255, 0))))
            self.assertEqual(a, b)
            self.assertEqual(a["width"], 2)
            self.assertNotEqual(a, pixel_identity(MemoryPath(b"P6\n1 2\n255\n" + bytes((255, 0, 0, 0, 255, 0)))))
            self.assertNotEqual(a, pixel_identity(MemoryPath(b"P6\n2 1\n255\n" + bytes((254, 0, 0, 0, 255, 0)))))

        def test_pixel_identity_rejects_truncation(self):
            for value in (b"P6\n2 1\n255\n123", b"P6\n0 0\n255\n", b"P3\n2 1\n255\n123456"):
                with self.assertRaises(Error):
                    pixel_identity(MemoryPath(value))

        def test_restore_capture_retries_stale_pixels_then_exact_match(self):
            wanted = b"P6\n2 1\n255\n" + bytes((255, 0, 0, 0, 255, 0))
            class Display:
                calls = 0
                def execute(self, command, arguments):
                    self.calls += 1
                    Path(arguments["filename"]).write_bytes(wanted if self.calls > 1 else b"P6\n2 1\n255\n123456")
            display = Display()
            with tempfile.TemporaryDirectory() as folder, patch.object(SMOKE, "check_ppm", return_value={}):
                details = capture_display(display, Path(folder), "restored", time.monotonic() + 1,
                                          expected=pixel_identity(MemoryPath(wanted)))
            self.assertEqual(details["capture_attempts"], 2)

        def test_restore_capture_never_accepts_changed_pixels(self):
            wrong = b"P6\n2 1\n255\n123456"
            class Display:
                def execute(self, command, arguments):
                    Path(arguments["filename"]).write_bytes(wrong)
            expected = pixel_identity(MemoryPath(b"P6\n2 1\n255\n654321"))
            with tempfile.TemporaryDirectory() as folder, patch.object(SMOKE, "check_ppm", return_value={}):
                with self.assertRaisesRegex(Error, "pixels or geometry differ"):
                    capture_display(Display(), Path(folder), "restored", time.monotonic() + 0.01, expected=expected)

        def test_previous_fixture_ready_cannot_satisfy_drm_ready(self):
            lines = ['CFUI READY {"display_backend":"fbdev","headless":false}',
                     'CFHW DRM_PREVIOUS_DISPLAY',
                     'CFUI READY {"display_backend":"drm","headless":false}']
            self.assertEqual(display_ready(lines[2:], "drm")["display_backend"], "drm")
            self.assertIsNone(display_ready(lines, "drm"))

        def test_drm_ready_requires_explicit_real_backend(self):
            line = 'CFUI READY {"display_backend":"drm","headless":false,"future":1}'
            self.assertEqual(display_ready([line], "drm")["display_backend"], "drm")
            self.assertIsNone(display_ready([], "drm"))
            for value in ('{"display_backend":"fbdev","headless":false}',
                          '{"headless":false}', '{"display_backend":"drm","headless":true}'):
                with self.assertRaises(Error):
                    display_ready(["CFUI READY " + value], "drm")

        def test_drm_restoration_and_process_exit_order(self):
            lines = ['prior log', 'CFUI DISPLAY_RESTORED {"backend":"drm","ok":true}',
                     'CFUI EXIT {"normal":true,"simulated_av":false,"video_backend":"v4l2"}',
                     'CLEANFRAME_UI_EXIT status=0']
            proof = restored_exit(lines, 1)
            self.assertEqual(proof["ordered_serial_lines"], [1, 2, 3])
            self.assertFalse(proof["independent_fb0_takeover_verified"])
            self.assertIsNone(restored_exit(lines[:3], 1))
            self.assertIsNone(restored_exit(lines, 2))
            with self.assertRaises(Error):
                restored_exit([lines[2], lines[1], lines[3]], 0)

        def test_drm_restore_failure_never_passes(self):
            for value in ('{"backend":"drm","ok":false}',
                          '{"backend":"fbdev","ok":true}', '{"backend":"drm","ok":1}'):
                with self.assertRaises(Error):
                    restored_exit(['CFUI DISPLAY_RESTORED ' + value], 0)
            with self.assertRaises(Error):
                restored_exit(['CLEANFRAME_UI_EXIT status=1'], 0)

        def test_drm_exit_rejects_simulation_and_duplicate_status(self):
            with self.assertRaises(Error):
                restored_exit(['CFUI EXIT {"normal":true,"simulated_av":true,"video_backend":"v4l2"}'], 0)
            with self.assertRaises(Error):
                restored_exit(['CLEANFRAME_UI_EXIT status=0', 'CLEANFRAME_UI_EXIT status=0'], 0)

        def test_exact_capture_marker(self):
            event = capture_events(['CFUI CAPTURE_FRAME {"slot":1,"width":640,"height":480,"real_pixels":true}'])[0]
            self.assertTrue(valid_capture(event, "CAPTURE_FRAME", 1))
            self.assertFalse(valid_capture(event, "CAPTURE_FRAME", 3))

        def test_direct_markers_require_strict_success_and_correct_slot(self):
            events = direct_events([
                'CFUI DIRECT_FRAME {"slot":true,"displayed":true}',
                'CFUI DIRECT_FRAME {"slot":1,"displayed":1}',
                'CFUI DIRECT_FRAME {"slot":3,"displayed":true}',
                'CFUI DIRECT_CLOSE {"slot":3,"restored_ui":false,"owned_fd_released":true}',
                'CFUI DIRECT_CLOSE {"slot":3,"restored_ui":true,"owned_fd_released":true}',
                'CFUI DIRECT_CLOSE {"slot":3,"slot":1,"restored_ui":true,"owned_fd_released":true}',
                'CFUI DIRECT_FALLBACK {"slot":1,"errno":22}',
                'CFUI DIRECT_FALLBACK {"slot":1,"errno":95}',
            ])
            self.assertEqual(len(events), 7)
            self.assertFalse(any(valid_direct(event, "DIRECT_FRAME", 1) for event in events))
            self.assertEqual([event["line"] for event in events if valid_direct(event, "DIRECT_FRAME", 3)], [2])
            self.assertEqual([event["line"] for event in events if valid_direct(event, "DIRECT_CLOSE", 3)], [4])
            self.assertEqual([event["line"] for event in events if valid_direct(event, "DIRECT_FALLBACK", 1)], [7])

        def test_non_json_direct_fallback_still_fails_once_ui_started(self):
            lines = ['CFUI DIRECT_FALLBACK broken marker', 'prior test', 'CFUI DIRECT_FALLBACK broken marker']
            require_no_direct_fallback(lines[:2], 1)
            with self.assertRaisesRegex(Error, "software fallback"):
                require_no_direct_fallback(lines, 1)

        def test_direct_pixels_reject_wrong_input_and_stale_overlay(self):
            width, height = DIRECT_GEOMETRY
            pixels = bytearray(b"\xbf" * (width * height * 3))
            header = b"P6\n1280 720\n255\n"
            captured = MemoryPath(header + pixels)
            self.assertEqual(direct_pixels(captured, 1, False, None)["vivid_slot"], 1)
            with self.assertRaisesRegex(Error, "intensity"):
                direct_pixels(captured, 3, False, None)
            with self.assertRaisesRegex(Error, "overlay"):
                direct_pixels(captured, 1, True, None)
            for x, y, color in ((300, 390, (122, 181, 255)), (226, 397, (16, 21, 28))):
                offset = (y * 4 // 3 * width + x * 4 // 3) * 3
                pixels[offset:offset + 3] = bytes(color)
            captured = MemoryPath(header + pixels)
            self.assertTrue(direct_pixels(captured, 1, True, None)["volume_overlay_visible"])
            with self.assertRaisesRegex(Error, "overlay"):
                direct_pixels(captured, 1, False, None)

        def test_direct_settings_screenshot_requires_visible_tab_selection(self):
            width, height = DIRECT_GEOMETRY
            pixels = bytearray(bytes((16, 21, 28)) * (width * height))
            for x, y, color in ((235, 29, (243, 246, 250)), (92, 146, (122, 181, 255)),
                                (312, 146, (32, 44, 59))):
                offset = (y * 4 // 3 * width + x * 4 // 3) * 3
                pixels[offset:offset + 3] = bytes(color)
            captured = MemoryPath(b"P6\n1280 720\n255\n" + pixels)
            self.assertEqual(direct_pixels(captured, None, False, "settings",
                                           settings_tab="Bild")["visible_settings_tab"], "Bild")
            with self.assertRaisesRegex(Error, "Ton selected"):
                direct_pixels(captured, None, False, "settings", settings_tab="Ton")

        def test_rejects_simulated_or_invalid_frame(self):
            for value in ('{"slot":1,"width":640,"height":480,"real_pixels":false}',
                          '{"slot":1,"width":0,"height":480,"real_pixels":true}'):
                event = capture_events(['CFUI CAPTURE_FRAME ' + value])[0]
                self.assertFalse(valid_capture(event, "CAPTURE_FRAME", 1))
        def test_duplicate_and_malformed_rejected(self):
            self.assertEqual(capture_events(['CFUI CAPTURE_FRAME {"slot":1,"slot":3}', 'CFUI CAPTURE_FRAME []']), [])
        def test_streamoff_must_be_confirmed(self):
            for result, expected in ((0, True), (-1, False), (1, False)):
                event = {"kind": "CAPTURE_CLOSE", "data": {"slot": 3, "streamoff_result": result}}
                self.assertEqual(valid_capture(event, "CAPTURE_CLOSE", 3), expected)
        def test_no_hdmi2(self):
            self.assertFalse(valid_capture({"kind": "CAPTURE_CLOSE", "data": {"slot": 2, "streamoff_result": 0}}, "CAPTURE_CLOSE", 2))
        def test_required_fixture_success(self):
            lines = ['CFHW CONTROLS_TEST passed=1 cec_transport=fixture backlight=fixture',
                     'CFHW PCM_TEST passed=1']
            self.assertEqual(fixture_test(lines, "CONTROLS_TEST")["passed"], "1")
            self.assertEqual(fixture_test(lines, "PCM_TEST")["passed"], "1")
        def test_missing_failed_or_ambiguous_fixture_rejected(self):
            for lines in ([], ['CFHW PCM_TEST passed=10'], ['CFHW PCM_TEST passed=0'],
                          ['CFHW PCM_TEST passed=1 passed=0'],
                          ['CFHW PCM_TEST passed=1', 'CFHW PCM_TEST passed=0']):
                self.assertIsNone(fixture_test(lines, "PCM_TEST"))
        def test_iec958_proof_requires_distinct_measured_checks(self):
            proof = {"checks": 7, "failed": 0, "passed": True, "production_copy_engine": True,
                     "physical_earc": False}
            line = "CFIEC958 RESULT " + json.dumps(proof)
            self.assertEqual(iec958_fixture([line]), proof)
            for key, wrong in (("checks", True), ("failed", 1), ("physical_earc", True)):
                self.assertIsNone(iec958_fixture(["CFIEC958 RESULT " + json.dumps(dict(proof, **{key: wrong}))]))
            self.assertIsNone(iec958_fixture([line, line]))
            self.assertIsNone(iec958_fixture(["CFIEC958 RESULT {}"]))
        def test_failed_guest_probe_reaches_report(self):
            with self.assertRaisesRegex(Error, "unsupported_format"):
                init_ready(["CFHW IEC958_KERNEL_REJECTION passed=0 reason=unsupported_format",
                            "CLEANFRAME_INIT_READY"])
        def test_actual_video_rectangle_pixels(self):
            palette = ((255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
                       (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0))
            row = b"".join(bytes(color) * 120 for color in palette)
            result = video_pixels(MemoryPath(b"P6\n960 540\n255\n" + row * 540))
            self.assertGreaterEqual(result["sampled_video_color_bins"], 6)
            self.assertGreater(result["bright_video_fraction"], 0.65)
        def test_ui_header_alone_cannot_prove_capture(self):
            colorful = bytes((255, 0, 0, 0, 255, 0, 0, 0, 255)) * 320
            dark = bytes((0x10, 0x15, 0x1c)) * 960
            pixels = colorful * 150 + dark * 390
            with self.assertRaises(Error):
                video_pixels(MemoryPath(b"P6\n960 540\n255\n" + pixels))
        def test_streamoff_boolean_is_not_success_code(self):
            self.assertFalse(valid_capture({"kind": "CAPTURE_CLOSE", "data":
                {"slot": 1, "streamoff_result": False}}, "CAPTURE_CLOSE", 1))
        def test_center_preview_cannot_prove_fullscreen(self):
            palette = ((255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
                       (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0))
            pixels = bytearray(bytes((0x20, 0x2c, 0x3b)) * 960 * 540)
            row = b"".join(bytes(color) * 65 for color in palette)
            for y in range(155, 443):
                offset = (y * 960 + 220) * 3
                pixels[offset:offset + len(row)] = row
            with self.assertRaises(Error):
                video_pixels(MemoryPath(b"P6\n960 540\n255\n" + pixels))
        def test_real_aspect_fit_with_letterboxing(self):
            palette = ((255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
                       (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0))
            row = b"".join(bytes(color) * 120 for color in palette)
            black = bytes(960 * 30 * 3)
            result = video_pixels(MemoryPath(b"P6\n960 600\n255\n" + black + row * 540 + black))
            self.assertEqual(result["fit_rectangle"], {"x": 0, "y": 30, "width": 960, "height": 540})
        def test_ui_pcm_lifecycle_and_extra_fields(self):
            events = pcm_events(['CFHW PCM_START port=1 pid=123 future_field=allowed',
                                 'CFHW PCM_STOP pid=123 reaped=1'])
            self.assertEqual([(event["kind"], event["pid"]) for event in events], [("START", 123), ("STOP", 123)])
            self.assertEqual(events[0]["port"], 1)
        def test_ui_pcm_rejects_bad_identity_and_ignores_prior_lines(self):
            self.assertEqual(pcm_events(['CFHW PCM_START port=2 pid=123',
                'CFHW PCM_START port=1 pid=0', 'CFHW PCM_STOP pid=-1',
                'CFHW PCM_STOP pid=1', 'CFHW PCM_START port=1 pid=2 pid=3']), [])
            self.assertEqual(pcm_events(['CFHW PCM_START port=1 pid=123'], since=1), [])
    result = unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(Tests))
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
