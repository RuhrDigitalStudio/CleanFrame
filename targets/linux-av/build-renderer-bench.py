"""Build actual-source ARM renderer QA, or an explicitly isolated host hot-path.

ARM build includes the entire original UI translation unit (renamed main) and
links its capture source. Host mode extracts unmodified pure production function
bodies; device/runtime/UI-error branches are stubbed and never exercised.
No QEMU, device or network is started by this tool.
"""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent


def sha(data):
    return hashlib.sha256(data).hexdigest()


def function(source, name):
    match = re.search(r"(?m)^(?:static\s+)?[\w *]+\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", source)
    if not match:
        raise ValueError("Missing production function " + name)
    start, position, depth, state = match.start(), match.end() - 1, 0, "code"
    while position < len(source):
        char = source[position]
        following = source[position:position + 2]
        if state in ("string", "char"):
            if char == "\\":
                position += 2
                continue
            if char == ('"' if state == "string" else "'"):
                state = "code"
        elif state == "line":
            if char == "\n": state = "code"
        elif state == "comment":
            if following == "*/": state = "code"; position += 1
        elif following == "//": state = "line"; position += 1
        elif following == "/*": state = "comment"; position += 1
        elif char == '"': state = "string"
        elif char == "'": state = "char"
        elif char == "{": depth += 1
        elif char == "}":
            depth -= 1
            if not depth:
                return source[start:position + 1]
        position += 1
    raise ValueError("Unbalanced production function " + name)


def typedef(source, name):
    end = re.search(r"\}\s*" + re.escape(name) + r"\s*;", source)
    if not end: raise ValueError("Missing production type " + name)
    matches = list(re.finditer(r"typedef\s+struct\s*\{", source[:end.start()]))
    if not matches: raise ValueError("Missing struct start " + name)
    return source[matches[-1].start():end.end()]


def host_pure(source_dir, output, has_half_output):
    ui = (source_dir / "cleanframe-ui.c").read_text(encoding="utf-8-sig")
    capture = (source_dir / "capture-v4l2.c").read_text(encoding="utf-8-sig")
    # Keep historical source directories buildable, while including the current
    # converter's genuine helper instead of substituting host-only conversion.
    names = (["rgb32_offsets"] if re.search(r"\brgb32_offsets\s*\(", capture) else [])
    names += ["bytes_per_pixel", "cf_capture_layout_valid", "clip", "yuv_pixel"]
    if re.search(r"\bconvert_yuyv\s*\(", capture):
        names.append("convert_yuyv")
    if re.search(r"\bcapture_convert\s*\(", capture):
        names.append("capture_convert")
    names.append("cf_capture_convert")
    if has_half_output:
        names.append("cf_capture_convert_half")
    ui_names = ["draw_capture_pixels", "draw_video", "component", "present", "render"]
    if re.search(r"\bcapture_color_format_error\s*\(", ui):
        ui_names.insert(0, "capture_color_format_error")
    functions = [function(capture, name) for name in names]
    functions += [function(ui, name) for name in ui_names]
    prelude = """
#define CF_ENABLE_V4L2_CAPTURE 1
#define HOME 0
#define VIDEO 1
#define SETTINGS 2
#define BG 0x10151cU
#define CARD 0x202c3bU
#define WHITE 0xf3f6faU
#define DIM 0xa5b6caU
#define V4L2_PIX_FMT_YUYV 0x56595559u
#define V4L2_PIX_FMT_RGB24 0x33424752u
#define V4L2_PIX_FMT_BGR24 0x33524742u
#define CF_HOST_FOURCC(a,b,c,d) ((uint32_t)(a)|((uint32_t)(b)<<8)|((uint32_t)(c)<<16)|((uint32_t)(d)<<24))
#define V4L2_PIX_FMT_XBGR32 CF_HOST_FOURCC('X','R','2','4')
#define V4L2_PIX_FMT_ABGR32 CF_HOST_FOURCC('A','R','2','4')
#define V4L2_PIX_FMT_BGRX32 CF_HOST_FOURCC('R','X','2','4')
#define V4L2_PIX_FMT_BGRA32 CF_HOST_FOURCC('R','A','2','4')
#define V4L2_PIX_FMT_RGBX32 CF_HOST_FOURCC('X','B','2','4')
#define V4L2_PIX_FMT_RGBA32 CF_HOST_FOURCC('A','B','2','4')
#define V4L2_PIX_FMT_XRGB32 CF_HOST_FOURCC('B','X','2','4')
#define V4L2_PIX_FMT_ARGB32 CF_HOST_FOURCC('B','A','2','4')
struct fb_bitfield { uint32_t offset, length, msb_right; };
"""
    prelude += '#include ' + json.dumps(str(source_dir / "capture-v4l2.h").replace("\\", "/")) + "\n"
    prelude += typedef(ui, "State") + "\n" + typedef(ui, "Display") + "\n"
    prelude += """
static State state;
static Display display;
static CFCapture capture;
static uint32_t *capture_pixels;
static uint64_t capture_at;
static bool capture_has_frame, live_requested;
static const char *capture_error, *dump_path;
static const char *source_name[2] = {"Fixture1", "Fixture3"};
static uint64_t now_ms(void) { return bench_ns() / 1000000ULL; }
static bool live_mode(void) { return live_requested; }
static bool capture_current(void) { return capture_has_frame && capture.fd >= 0 && now_ms() - capture_at < 2000; }
static void draw_home(void) { abort(); }
static void draw_settings(void) { abort(); }
static void draw_volume(void) { if(state.overlay_until) abort(); }
static void rect(int x,int y,int w,int h,uint32_t color) { (void)x;(void)y;(void)w;(void)h;(void)color;abort(); }
static void text(int x,int y,int scale,uint32_t color,const char *s) { (void)x;(void)y;(void)scale;(void)color;(void)s;abort(); }
static void header(const char *s) { (void)s;abort(); }
"""
    text = prelude + "\n\n".join(functions) + "\n"
    output.write_text(text, encoding="utf-8")
    return {"extracted_function_sha256": [sha(value.encode()) for value in functions],
            "extracted_functions": names + ui_names}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-dir", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--zig", type=Path, required=True)
    parser.add_argument("--host", action="store_true", help="Extract pure hot-path only for local host")
    parser.add_argument("--run-host", action="store_true", help="Run host hot-path, never ARM/QEMU")
    args = parser.parse_args()
    source = args.source_dir.resolve()
    output = args.out_dir.resolve()
    if output.exists(): raise ValueError("New output directory required")
    output.mkdir(parents=True)
    host = args.host
    if args.run_host and not host: raise ValueError("--run-host requires --host")
    wrapper = output / "wrapper.c"
    binary = output / ("bench-renderer.exe" if host and sys.platform == "win32" else "bench-renderer")
    metadata = {"source_dir": str(source), "host_pure_hotpath": host,
                "full_original_ui_translation_unit": not host,
                "physically_shown": False, "v4l2_device_io": False,
                "host_platform": platform.platform(), "source_sha256": {name: sha((source / name).read_bytes())
                    for name in ["cleanframe-ui.c", "capture-v4l2.c", "capture-v4l2.h"]},
                "bench_source_sha256": sha((HERE / "bench-renderer.c").read_bytes())}
    capture_header = (source / "capture-v4l2.h").read_text(encoding="utf-8-sig")
    has_half_output = bool(re.search(r"\bcf_capture_convert_half\s*\(", capture_header))
    prefix = "#define CF_BENCH_HAS_HALF_OUTPUT 1\n" if has_half_output else ""
    metadata["half_output_supported"] = has_half_output
    command = [str(args.zig.resolve()), "cc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror"]
    if host:
        generated = output / "pure-production.h"
        metadata.update(host_pure(source, generated, has_half_output))
        prefix += "#define CF_BENCH_HOST_PURE 1\n#define CF_BENCH_GENERATED " + json.dumps(generated.as_posix()) + "\n"
    else:
        command += ["-target", "arm-linux-musleabihf", "-mcpu=cortex_a15", "-static", "-pthread", "-D_DEFAULT_SOURCE"]
        prefix += "#define CF_BENCH_UI_SOURCE " + json.dumps((source / "cleanframe-ui.c").as_posix()) + "\n"
    wrapper.write_text(prefix + "#include " + json.dumps((HERE / "bench-renderer.c").as_posix()) + "\n")
    command += [str(wrapper)]
    if not host: command += [str(source / "capture-v4l2.c")]
    command += ["-o", str(binary)]
    metadata["command"] = command
    result = subprocess.run(command, capture_output=True, timeout=120)
    (output / "build.log").write_bytes(result.stdout + result.stderr)
    if result.returncode: raise ValueError("Build failed, see " + str(output / "build.log"))
    metadata["binary_sha256"] = sha(binary.read_bytes())
    (output / "build.json").write_text(json.dumps(metadata, indent=2) + "\n")
    if args.run_host:
        completed = subprocess.run([str(binary), "--milliseconds", "2000"], capture_output=True, timeout=60)
        (output / "serial.log").write_bytes(completed.stdout + completed.stderr)
        rows = [json.loads(row[len("CFPERF RESULT "):]) for row in completed.stdout.decode().splitlines()
                if row.startswith("CFPERF RESULT ")]
        if completed.returncode or len(rows) != 3 or any(not row["passed"] for row in rows):
            raise ValueError("Host verification failed, see " + str(output / "serial.log"))
        (output / "result.json").write_text(json.dumps({"passed": True, "environment": "host-pure-hotpath",
            "results": rows, "build": metadata}, indent=2) + "\n")
    print(json.dumps(metadata))


if __name__ == "__main__":
    try: main()
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1)
