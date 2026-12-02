"""Build and verify a quiet six-channel HDMI test clip. Requires FFmpeg with libass."""
import argparse
from array import array
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile


RATE = 48000
SECONDS = 2
# FFmpeg's 5.1 layout uses back left/right for channels five and six.
CHANNELS = (("Vorne links", 440), ("Vorne rechts", 520), ("Mitte", 620),
            ("Tiefton", 55), ("Hinten links", 720), ("Hinten rechts", 820))


def build(ffmpeg, ffprobe, output):
    output = output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        work = Path(temp)
        # Use a raw explicitly labelled layout. All generated signals are below -30 dBFS.
        with (work / "channels.s16").open("wb") as samples:
            for channel, (_, frequency) in enumerate(CHANNELS):
                data = array("h", [0]) * (RATE * SECONDS * len(CHANNELS))
                for frame in range(RATE // 4, RATE * SECONDS - RATE // 4):
                    fade = min(1.0, (frame - RATE // 4) / 2400,
                               (RATE * SECONDS - RATE // 4 - frame) / 2400)
                    data[frame * len(CHANNELS) + channel] = round(
                        960 * fade * math.sin(2 * math.pi * frequency * frame / RATE))
                if sys.byteorder != "little":
                    data.byteswap()
                samples.write(data.tobytes())
        captions = []
        for channel, (name, _) in enumerate(CHANNELS):
            start = channel * SECONDS
            captions.append(f"{channel + 1}\n00:00:{start:02},000 --> 00:00:{start + SECONDS:02},000\n"
                            f"CleanFrame   |   5.1\n{name}\n")
        (work / "labels.srt").write_text("\n".join(captions), encoding="utf-8")
        video = work / "test.mp4"
        subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i",
                        "color=c=0x141b25:s=640x360:r=24", "-f", "s16le", "-ar", str(RATE),
                        "-ch_layout", "5.1", "-i", "channels.s16", "-vf",
                        "subtitles=labels.srt:force_style='Alignment=5,Fontsize=20'",
                        "-t", str(SECONDS * len(CHANNELS)), "-c:v", "libx264", "-pix_fmt", "yuv420p",
                        "-c:a", "aac", "-b:a", "384k", "-movflags", "+faststart", str(video)],
                       cwd=work, check=True)
        probe = json.loads(subprocess.check_output([ffprobe, "-v", "error", "-show_streams",
                                                    "-of", "json", str(video)]))
        audio = next(s for s in probe["streams"] if s["codec_type"] == "audio")
        if (audio["codec_name"], audio["sample_rate"], audio["channels"], audio["channel_layout"]) != (
                "aac", str(RATE), 6, "5.1"):
            raise ValueError("Encoded audio stream does not declare 48 kHz 5.1 AAC")
        decoded = array("h")
        decoded.frombytes(subprocess.check_output([ffmpeg, "-nostdin", "-v", "error", "-i", str(video),
                                                   "-vn", "-f", "s16le", "pipe:1"]))
        if sys.byteorder != "little":
            decoded.byteswap()
        observed_peaks = []
        for active in range(len(CHANNELS)):
            start = RATE * (SECONDS * active + 1) * 6
            block = decoded[start:start + RATE // 4 * 6]
            powers = [sum(x * x for x in block[i::6]) / (RATE // 4) for i in range(6)]
            if not (powers[active] > 400 ** 2 and max(p for i, p in enumerate(powers) if i != active) < 10 ** 2):
                raise ValueError(f"Incorrect channel signal in decoded interval {active + 1}")
            observed_peaks.append(max(abs(value) for value in block))
        if max(map(abs, decoded)) > 1300:
            raise ValueError("Encoded test signal exceeds the intended quiet level")
        video.replace(output)
    print(json.dumps({"file": str(output), "seconds": SECONDS * len(CHANNELS), "codec": "AAC 5.1",
                      "decoded_channel_windows": len(observed_peaks), "peak_s16_by_window": observed_peaks}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--out", type=Path, default=Path(__file__).resolve().parents[1] /
                        "out/av-testmedien/CleanFrame-5.1.mp4")
    args = parser.parse_args()
    build(args.ffmpeg, args.ffprobe, args.out)
