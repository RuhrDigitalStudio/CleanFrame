#!/usr/bin/env python3
"""Verify HDMI audio reporting against synthetic sysfs trees."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


PROBE = Path(__file__).with_name("probe.sh").resolve()
PREFIX = "CFBOARD hdmi_audio "


def create_fixture(root, controllers):
    for controller_index, (name, cables) in enumerate(controllers):
        controller = root / "sys/class/extcon" / f"extcon{controller_index + 4}"
        controller.mkdir(parents=True)
        (controller / "name").write_bytes(f"{name}\n".encode())
        for cable_index, (label, state) in enumerate(cables):
            cable = controller / f"cable.{cable_index + 2}"
            cable.mkdir()
            (cable / "name").write_bytes(f"{label}\n".encode())
            if state == "unreadable":
                (cable / "state").mkdir()
            elif state is not None:
                (cable / "state").write_bytes(state.encode())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sh", default="sh", help="POSIX shell executable")
    args = parser.parse_args()
    shell = shutil.which(args.sh)
    if not shell:
        parser.error(f"shell not found: {args.sh}")
    env = os.environ.copy()
    env["PATH"] = os.pathsep.join((str(Path(shell).resolve().parent), env.get("PATH", "")))
    hdmi = "tztv_hdmi_sw"
    cases = (
        ("no-extcon", [], "absent", "absent"),
        ("other-controller", [("other", [("EARC", "1\n")])], "absent", "absent"),
        ("cable-names", [(hdmi, [("EARC", "1\n"), ("HDMI1", "1\n"), ("ARC", "0\n")])], "0", "1"),
        ("arc-only", [(hdmi, [("ARC", "1\n")])], "1", "absent"),
        ("malformed", [(hdmi, [("ARC", "0\n1\n"), ("EARC", "2\n")])], "malformed", "malformed"),
        ("missing-and-unreadable", [(hdmi, [("EARC", "unreadable"), ("ARC", None)])], "absent", "unreadable"),
        ("duplicate-cable", [(hdmi, [("EARC", "0\n"), ("EARC", "1\n"), ("ARC", "0\n")])], "0", "ambiguous"),
        ("duplicate-controller", [(hdmi, [("ARC", "1\n")]), (hdmi, [("EARC", "1\n")])], "ambiguous", "ambiguous"),
    )
    with tempfile.TemporaryDirectory(prefix="cleanframe-extcon-") as directory:
        for name, controllers, arc, earc in cases:
            fixture = Path(directory) / name
            create_fixture(fixture, controllers)
            expected_backlights = ["CFBOARD backlight_unavailable"]
            if name == "cable-names":
                panel = fixture / "sys/class/backlight/sample_panel"
                panel.mkdir(parents=True)
                for attribute, value in (("brightness", "64"), ("max_brightness", "255"),
                                         ("actual_brightness", "61"), ("bl_power", "0")):
                    (panel / attribute).write_bytes(f"{value}\n".encode())
                unknown = panel.with_name("bad_panel")
                unknown.mkdir()
                (unknown / "actual_brightness").write_bytes(b"malformed\n")
                expected_backlights = [
                    "CFBOARD backlight id=bad_panel requested=unknown actual=unknown max=unknown power=unknown",
                    "CFBOARD backlight id=sample_panel requested=64 actual=61 max=255 power=0",
                ]
            roots = [(fixture / part).as_posix() for part in ("sys", "dev", "proc")]
            result = subprocess.run(
                [shell, PROBE.as_posix(), *roots], env=env, capture_output=True, text=True, timeout=5
            )
            lines = result.stdout.splitlines()
            states = [line for line in lines if line.startswith(PREFIX)]
            expected = [f"{PREFIX}cable=ARC state={arc}", f"{PREFIX}cable=EARC state={earc}"]
            backlights = [line for line in lines if line.startswith("CFBOARD backlight")]
            if (result.returncode or states != expected or backlights != expected_backlights or
                lines[-1:] != ["CFBOARD inventory_complete"] or result.stderr):
                raise ValueError(f"{name}: exit {result.returncode} {result.stdout!r} {result.stderr!r}")
    print(f"{len(cases)} synthetic extcon cases and sysfs-only backlight passed")


if __name__ == "__main__":
    main()
