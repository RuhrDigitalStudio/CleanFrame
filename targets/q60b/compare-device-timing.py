"""Compare annotated recordings of the same operations on the physical Q60B."""

import argparse
from collections import defaultdict
from fractions import Fraction
import json
from pathlib import Path
from statistics import median


ENDPOINTS = {
    "cold-boot": ("usable_home",),
    "standby-wake": ("usable_home",),
    "select-hdmi1": ("first_source_picture", "first_sonos_sound"),
    "select-hdmi3": ("first_source_picture", "first_sonos_sound"),
    "home-from-hdmi1": ("visible_home",),
    "home-from-hdmi3": ("visible_home",),
}


def collect(recordings):
    results = defaultdict(dict)
    if not isinstance(recordings, list):
        raise ValueError("Expected a JSON array of recordings")
    for row in recordings:
        system, operation, condition, pair, recording = (
            row[key] for key in ("system", "operation", "condition", "pair", "recording")
        )
        if system not in ("tizen", "cleanframe") or operation not in ENDPOINTS:
            raise ValueError(f"Unknown system or operation in {recording}")
        if any(not isinstance(value, str) or not value.strip()
               for value in (condition, pair, recording)):
            raise ValueError("Condition, pair and recording must be nonempty strings")
        fps = Fraction(str(row["fps"]))
        if fps <= 0:
            raise ValueError(f"Invalid frame rate in {recording}")
        start = row["start_frame"]
        if type(start) is not int or start < 0:
            raise ValueError(f"Invalid start frame in {recording}")
        marks = row["end_frames"]
        if not isinstance(marks, dict) or set(marks) != set(ENDPOINTS[operation]):
            raise ValueError(f"Mark all applicable endpoints in {recording}, using null if unavailable")
        key = operation, condition, pair
        if system in results[key]:
            raise ValueError(f"Duplicate {system} recording for {key}")
        times = {}
        for endpoint, frame in marks.items():
            if frame is None:
                times[endpoint] = None
                continue
            if type(frame) is not int or frame < start:
                raise ValueError(f"Invalid {endpoint} frame in {recording}")
            times[endpoint] = 1000 * (frame - start) / fps
        results[key][system] = (recording, fps, times)
    return results


def summarize(results):
    groups = defaultdict(list)
    for (operation, condition, pair), systems in sorted(results.items()):
        for endpoint in ENDPOINTS[operation]:
            sample = {"pair": pair}
            values = {}
            for system, (recording, fps, times) in systems.items():
                value = times[endpoint]
                sample[system] = {"recording": recording, "ms": rounded(value)}
                if value is not None:
                    values[system] = (value, 1000 / fps)
            delta = error = None
            if len(values) == 2:
                original, first_error = values["tizen"]
                candidate, second_error = values["cleanframe"]
                delta, error = original - candidate, first_error + second_error
            sample.update(tizen_minus_cleanframe_ms=rounded(delta),
                          frame_uncertainty_ms=rounded(error))
            groups[(operation, condition, endpoint)].append((sample, delta, error))

    report = []
    for (operation, condition, endpoint), trials in groups.items():
        pairs = [(delta, error) for _, delta, error in trials if delta is not None]
        report.append({
            "operation": operation, "condition": condition, "endpoint": endpoint,
            "paired_measurements": len(pairs),
            "median_tizen_minus_cleanframe_ms": rounded(median(d for d, _ in pairs)) if pairs else None,
            "pairs_above_frame_uncertainty": sum(d > e for d, e in pairs),
            "pairs_below_frame_uncertainty": sum(d < -e for d, e in pairs),
            "trials": [sample for sample, _, _ in trials],
        })
    return report


def rounded(value):
    return None if value is None else round(float(value), 3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recordings", type=Path)
    args = parser.parse_args()
    try:
        results = collect(json.loads(args.recordings.read_text(encoding="utf-8-sig")))
        if not results:
            raise ValueError("No recording annotations")
        print(json.dumps(summarize(results), indent=2))
    except (OSError, KeyError, TypeError, ValueError, ZeroDivisionError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
