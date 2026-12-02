"""Optional offline AC-3/IEC61937 -> real byte-pump -> decode round-trip.

No device/socket/ALSA output. FFmpeg and the separately built file adapter are
explicit optional tools, not dependencies of the ordinary QEMU image.

Layout reference (independently implemented, no copied ALSA implementation):
https://github.com/alsa-project/alsa-lib/blob/v1.2.8/src/pcm/pcm_iec958.c
https://github.com/alsa-project/alsa-lib/blob/v1.2.8/include/asoundef.h
https://ffmpeg.org/ffmpeg-formats.html#spdif

Build adapter, e.g. zig cc -std=c99 -O2 -Wall -Wextra -Werror
 -DCF_IEC958_NO_MAIN -DCF_IEC958_COPY_ONLY check-iec958-file.c iec958-relay.c
 -o check-iec958-file[.exe]
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import sys


STATUS = bytes([0x02, 0, 0, 0x02, 0x02] + [0] * 19)  # consumer/non-audio/48k/16bit
MAX_BYTES = 8 * 1024 * 1024


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pack_subframes(payload):
    """Place each signed16 payload word in bits12..27; status repeats192frames."""
    require(0 < len(payload) <= MAX_BYTES // 2 and len(payload) % 4 == 0,
            "Payload must be bounded interleaved stereo16 words")
    output = bytearray()
    for subframe, (sample,) in enumerate(struct.iter_unpack("<H", payload)):
        channel = subframe % 2
        frame = subframe // 2
        counter = frame % 192
        word = sample << 12
        if STATUS[counter // 8] & (1 << (counter % 8)):
            word |= 1 << 30
        # Even parity over bits4..31; preamble itself is excluded.
        word |= ((word >> 4).bit_count() & 1) << 31
        word |= 4 if channel else (8 if counter == 0 else 2)
        output.extend(struct.pack("<I", word))
    return bytes(output)


def unpack_subframes(raw):
    require(0 < len(raw) <= MAX_BYTES and len(raw) % 8 == 0,
            "Subframe stream must be bounded complete8byte frames")
    output = bytearray()
    for subframe, (word,) in enumerate(struct.iter_unpack("<I", raw)):
        channel = subframe % 2
        counter = (subframe // 2) % 192
        expected = 4 if channel else (8 if counter == 0 else 2)
        require(word & 15 == expected, "Preamble/block/channel order changed")
        require((word >> 4).bit_count() % 2 == 0, "Subframe parity changed")
        require(word & 0x30000FF0 == 0, "Auxiliary/unused/validity/user bits changed")
        status = (STATUS[counter // 8] >> (counter % 8)) & 1
        require((word >> 30) & 1 == status, "Non-audio/channel status changed")
        output.extend(struct.pack("<H", (word >> 12) & 0xFFFF))
    return bytes(output)


def inspect_bursts(payload):
    # AC-3 IEC61937 uses one1536-stereo-frame repetition period (6144bytes).
    require(len(payload) % 6144 == 0, "Unexpected AC3 burst repetition length")
    for offset in range(0, len(payload), 6144):
        pa, pb, pc, pd = struct.unpack_from("<HHHH", payload, offset)
        require((pa, pb) == (0xF872, 0x4E1F), "Missing IEC61937 sync words")
        require(pc & 31 == 1, "Burst type is not AC3")
        require(0 < pd <= (6144 - 8) * 8 and pd % 8 == 0, "Invalid AC3 bit length")
    return len(payload) // 6144


def fixture_selftests():
    checks = 0
    require(pack_subframes(b"\x01\x00\x00\x00") == bytes.fromhex("0810008004000000"),
            "Known16bit sample/preamble/parity vector failed")
    checks += 1
    require(pack_subframes(bytes(8))[8:] == bytes.fromhex("020000c0040000c0"),
            "Known non-audio status-bit/parity vector failed")
    checks += 1
    raw = pack_subframes(bytes(range(256)) * 4)
    require(unpack_subframes(raw) == bytes(range(256)) * 4, "Block-crossing roundtrip failed")
    checks += 1

    def reject(corrupted):
        nonlocal checks
        try:
            unpack_subframes(corrupted)
        except ValueError:
            checks += 1
            return
        raise ValueError("Corrupt subframe fixture was accepted")

    # One-bit data corruption and parity corruption; then two-bit changes which
    # preserve parity but break independently checked flags/status/layout.
    for mask in [1 << 12, 1 << 31, 1, (1 << 30) | (1 << 31),
                 (1 << 28) | (1 << 31), (1 << 4) | (1 << 31)]:
        changed = bytearray(raw)
        word = struct.unpack_from("<I", changed)[0] ^ mask
        struct.pack_into("<I", changed, 0, word)
        reject(changed)
    reject(raw[4:8] + raw[:4] + raw[8:])
    reject(raw[:-1])
    changed = bytearray(raw)
    offset = 192 * 8
    word = struct.unpack_from("<I", changed, offset)[0]
    struct.pack_into("<I", changed, offset, (word & ~15) | 2)
    reject(changed)  # Lost Z preamble at the next192-frame block boundary.
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default=shutil.which("ffmpeg"))
    parser.add_argument("--copy-helper", type=Path)
    parser.add_argument("--evidence-dir", type=Path)
    parser.add_argument("--self-test", action="store_true", help="Only portable layout/negative checks")
    args = parser.parse_args()
    layout_checks = fixture_selftests()
    if args.self_test:
        print("CFIEC958 LAYOUT_RESULT " + json.dumps({"passed": True, "checks": layout_checks,
                                                    "device_io": False}))
        return
    require(args.ffmpeg and Path(args.ffmpeg).is_file(), "Explicit FFmpeg executable required")
    require(args.copy_helper and args.copy_helper.is_file(), "Built production-pump file adapter required")
    require(args.evidence_dir, "Fresh evidence directory required")
    root = args.evidence_dir.resolve()
    require(not root.exists(), "Evidence directory must be new")
    root.mkdir(parents=True)
    commands = []

    def run(command):
        commands.append(list(map(str, command)))
        result = subprocess.run(command, capture_output=True, timeout=30, check=False)
        (root / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
        log = root / ("command-%02d.log" % len(commands))
        log.write_bytes(result.stdout + b"\nSTDERR\n" + result.stderr)
        require(result.returncode == 0, "Command%d failed, see%s" % (len(commands), log))
        return result.stdout.decode("utf-8", errors="strict")

    base = [str(Path(args.ffmpeg).resolve()), "-nostdin", "-hide_banner", "-loglevel", "error"]
    original = root / "tone.ac3"
    payload = root / "tone.spdif"
    run(base + ["-f", "lavfi", "-i", "sine=frequency=997:sample_rate=48000:duration=0.25",
                "-ac", "2", "-c:a", "ac3", "-b:a", "192k", "-fflags", "+bitexact",
                "-flags:a", "+bitexact", "-f", "ac3", str(original)])
    run(base + ["-f", "ac3", "-i", str(original), "-c:a", "copy", "-f", "spdif", str(payload)])
    spdif = payload.read_bytes()
    bursts = inspect_bursts(spdif)
    framed = pack_subframes(spdif)
    require(unpack_subframes(framed) == spdif, "Subframe packer self-check failed")
    input_path, output_path = root / "input.iec958", root / "output.iec958"
    input_path.write_bytes(framed)
    output = run([str(args.copy_helper.resolve()), str(input_path), str(output_path)])
    marker = "CFIEC958 FILE_RESULT "
    rows = [json.loads(row[len(marker):]) for row in output.splitlines() if row.startswith(marker)]
    require(len(rows) == 1 and rows[0].get("passed") is True and
            rows[0].get("production_copy_engine") is True and rows[0].get("device_io") is False,
            "Missing real production-pump fixture proof")
    recovered_raw = output_path.read_bytes()
    require(framed == recovered_raw and sha(framed) == sha(recovered_raw),
            "Encoded payload/subframe bits changed in production pump")
    recovered_spdif = unpack_subframes(recovered_raw)
    require(recovered_spdif == spdif, "IEC61937 payload changed")
    restored_payload = root / "recovered.spdif"
    restored_payload.write_bytes(recovered_spdif)
    restored_ac3 = root / "recovered.ac3"
    run(base + ["-f", "spdif", "-i", str(restored_payload), "-c:a", "copy", "-f", "ac3", str(restored_ac3)])
    require(original.read_bytes() == restored_ac3.read_bytes(), "AC3 bitstream changed")
    decoded = []
    for source, name in [(original, "original.pcm"), (restored_ac3, "recovered.pcm")]:
        destination = root / name
        run(base + ["-f", "ac3", "-i", str(source), "-c:a", "pcm_s16le", "-ar", "48000",
                    "-ac", "2", "-f", "s16le", str(destination)])
        decoded.append(destination.read_bytes())
    require(decoded[0] == decoded[1] and len(decoded[0]) > 4096, "Decoded audio differs/empty")
    samples = [v for (v,) in struct.iter_unpack("<h", decoded[0])]
    rms = math.sqrt(sum(v * v for v in samples) / len(samples))
    require(rms > 100, "Decoded encoded-tone fixture is silent")
    result = {"passed": True, "codec": "AC3", "sample_rate": 48000, "channels": 2,
              "fixture_layout_checks": layout_checks,
              "iec61937_bursts": bursts, "subframe_frames": len(framed) // 8,
              "subframe_bytes": len(framed), "input_sha256": sha(framed),
              "output_sha256": sha(recovered_raw), "spdif_sha256": sha(spdif),
              "ac3_sha256": sha(original.read_bytes()), "decoded_pcm_sha256": sha(decoded[0]),
              "decoded_rms": rms, "production_copy_engine": True,
              "payload_unchanged": True, "subframe_bits_unchanged": True,
              "decoder_roundtrip": True, "fixture_generation_only": True,
              "device_io": False, "physical_hdmi": False, "physical_earc": False,
              "atmos_tested": False,
              "sources": ["https://github.com/alsa-project/alsa-lib/blob/v1.2.8/src/pcm/pcm_iec958.c",
                          "https://github.com/alsa-project/alsa-lib/blob/v1.2.8/include/asoundef.h",
                          "https://ffmpeg.org/ffmpeg-formats.html#spdif"],
              "artifact_sha256": {p.name: sha(p.read_bytes()) for p in
                                  [args.copy_helper, Path(__file__), Path(__file__).with_name("check-iec958-file.c"),
                                   Path(__file__).with_name("iec958-relay.c")]}}
    (root / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("CFIEC958 ENCODED_RESULT " + json.dumps(result))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print("CFIEC958 ENCODED_RESULT " + json.dumps({"passed": False, "error": str(error),
                                                     "device_io": False}), file=sys.stderr)
        raise SystemExit(1)
