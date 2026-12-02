#!/usr/bin/env python3
"""Rehearse p5–p8 restoration on a private PC test file."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import zipfile


WORKSPACE = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(WORKSPACE))
from q60b_read_boot_backup import verified_boot_members


BLOCK = 512
CHUNK = 1024 * 1024
TEST_PATTERN = b"\xa5" * CHUNK


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verified_layout(archive, status_path):
    members = verified_boot_members(archive)
    status = json.loads(status_path.read_bytes())
    require(status["mode"] == "verify-boot-backup" and status["model"] == "GQ50Q60BAUXZG" and
            status["kernel_release"] == "5.4.77" and status["boot_backup_comparison_complete"] and
            status["boot_backups_match_device"], "Expected the completed Q60B boot-backup comparison")
    raw_path = status_path.with_name("boot-comparison.txt")
    capture, = [item for item in status["files"] if item["name"] == raw_path.name]
    require(raw_path.stat().st_size == capture["bytes"] and digest(raw_path) == capture["sha256"],
            "Saved comparison output differs from its manifest")
    lines = raw_path.read_text(encoding="utf-8").splitlines()
    require("FIRMWARE T-NKLBDEUC-1720.7" in lines, "Unexpected reference firmware")
    reported = [line.split() for line in lines if line.startswith("PARTITION ")]
    previous_end = 0
    for member, observation, row in zip(members, status["partitions"], reported, strict=True):
        require(all(observation.get(key) == value for key, value in member.items()) and
                observation["identical"] and observation["live_sha256"] == member["archive_sha256"],
                f"Archive or device record differs for p{member['slot']}")
        sector = observation["start_sector_512_bytes"]
        require(type(sector) is int and sector > 0 and
                row == ["PARTITION", str(member["slot"]), str(sector), member["archive_sha256"]],
                "Partition start or digest differs from the original read")
        start = sector * BLOCK
        end = start + member["bytes"]
        require(previous_end <= start < end <= 128 * CHUNK and end % BLOCK == 0,
                "Unaligned, overlapping or oversized test extent")
        member.update(start_sector=sector, offset=start, end=end)
        previous_end = end
    return members


def region_hash(stream, offset, length):
    stream.seek(offset)
    sha = hashlib.sha256()
    while length:
        data = stream.read(min(CHUNK, length))
        require(bool(data), "Unexpected end of test image")
        sha.update(data)
        length -= len(data)
    return sha.hexdigest()


def apply_region(stream, archive, region):
    stream.seek(region["offset"])
    with archive.open(region["archive_member"]) as source:
        remaining = region["bytes"]
        while remaining:
            data = source.read(min(remaining, CHUNK))
            require(bool(data), "Truncated partition in archive")
            stream.write(data)
            remaining -= len(data)
        require(not source.read(1), "Oversized partition in archive")


def compare_region(stream, archive, region):
    stream.seek(region["offset"])
    with archive.open(region["archive_member"]) as source:
        while chunk := source.read(CHUNK):
            require(stream.read(len(chunk)) == chunk, f"Byte comparison failed for p{region['slot']}")


def checkpoint(image, regions, guards):
    with image.open("rb") as stream:
        region_digests = {str(r["slot"]): region_hash(stream, r["offset"], r["bytes"]) for r in regions}
        guard_digests = [region_hash(stream, start, stop - start) for start, stop in guards]
    return {"partition_sha256": region_digests, "guard_sha256": guard_digests, "image_sha256": digest(image)}


def sync(stream):
    stream.flush()
    os.fsync(stream.fileno())


def rehearse(archive_path, regions, scratch):
    image = scratch / "disposable.bin"
    size = regions[-1]["end"] + 4 * BLOCK
    guards = [(0, regions[0]["offset"])]
    guards.extend((a["end"], b["offset"]) for a, b in zip(regions, regions[1:]) if a["end"] < b["offset"])
    guards.append((regions[-1]["end"], size))
    expected = {str(r["slot"]): r["archive_sha256"] for r in regions}
    with zipfile.ZipFile(archive_path) as archive:
        with image.open("xb") as stream:
            remaining = size
            while remaining:
                count = min(remaining, CHUNK)
                stream.write(TEST_PATTERN[:count])
                remaining -= count
            for region in regions:
                apply_region(stream, archive, region)
            sync(stream)
        baseline = checkpoint(image, regions, guards)
        require(baseline["partition_sha256"] == expected, "Initial test image differs from the archive")

        with image.open("r+b") as stream:
            for region in regions:
                # Damage a sector in each extent on the disposable file only.
                stream.seek(region["offset"])
                original = stream.read(BLOCK)
                require(len(original) == BLOCK, "Unexpected end of test image")
                stream.seek(region["offset"])
                stream.write(bytes(value ^ 0xff for value in original))
            sync(stream)
        damaged = checkpoint(image, regions, guards)
        require(all(damaged["partition_sha256"][slot] != sha for slot, sha in expected.items()),
                "Test did not detect damage in all four extents")

        with image.open("r+b") as stream:
            apply_region(stream, archive, regions[0])
            sync(stream)
        interrupted = checkpoint(image, regions, guards)
        require(interrupted["partition_sha256"][str(regions[0]["slot"])] == regions[0]["archive_sha256"] and
                all(interrupted["partition_sha256"][str(r["slot"])] != r["archive_sha256"] for r in regions[1:]),
                "Test did not detect the incomplete restore")

        def replay():
            with image.open("r+b") as stream:
                for region in regions:
                    apply_region(stream, archive, region)
                sync(stream)
                for region in regions:
                    compare_region(stream, archive, region)
            return checkpoint(image, regions, guards)

        restored, repeated = replay(), replay()
        require(restored == repeated == baseline, "Restored test image differs from the baseline")
        require(damaged["guard_sha256"] == interrupted["guard_sha256"] == baseline["guard_sha256"],
                "A test stage changed bytes outside the selected extents")
    return {
        "test_image_bytes": size,
        "guard_ranges": guards,
        "before_fault": baseline,
        "after_fault": damaged,
        "after_one_restored_partition": interrupted,
        "after_full_restore": restored,
        "after_repeat_restore": repeated,
        "restored_partitions_match_archive_byte_for_byte": True,
        "untouched_bytes_intact": True,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--layout-report", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args(argv)
    if args.out.exists():
        parser.error("Use a fresh output directory")
    raw_capture = args.layout_report.with_name("boot-comparison.txt")
    paths = (args.archive, args.layout_report, raw_capture)
    if not all(path.is_file() for path in paths):
        parser.error("The archive and both comparison records must be regular files")
    if any(path.stat().st_size > 64 * 1024 for path in (args.layout_report, raw_capture)):
        parser.error("Unexpectedly large comparison record")
    inputs = {path: digest(path) for path in paths}
    regions = verified_layout(args.archive, args.layout_report)
    with tempfile.TemporaryDirectory(prefix="q60b-restore-") as directory:
        result = rehearse(args.archive, regions, Path(directory))
    require(all(digest(path) == sha for path, sha in inputs.items()), "An input changed during the test")
    result.update(passed=True, model="GQ50Q60BAUXZG", firmware="T-NKLBDEUC-1720.7",
                  sector_bytes=BLOCK, restored_bytes=sum(region["bytes"] for region in regions),
                  partitions=regions, input_sha256={str(path): sha for path, sha in inputs.items()},
                  local_regular_file_only=True, physical_tv_restore_verified=False, tv_contact=False)
    args.out.mkdir(parents=True, exist_ok=False)
    with (args.out / "result.json").open("x", encoding="utf-8") as file:
        json.dump(result, file, indent=2)
        file.write("\n")
    print(f"Restored p5-p8 ({result['restored_bytes']} bytes) and verified the interrupted and repeated restore")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
