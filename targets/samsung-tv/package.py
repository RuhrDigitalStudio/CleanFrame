"""Package the stand-alone Tizen viewer under its separate application ID."""
import argparse
from pathlib import Path
import tempfile
import zipfile
from xml.etree import ElementTree


PROJECT = Path(__file__).resolve().parents[2]
APP = Path(__file__).resolve().parent / "app"
SIGNATURES = ("author-signature.xml", "signature1.xml")


def build(language):
    dest = PROJECT / "out/samsung-tv"
    dest.mkdir(parents=True, exist_ok=True)
    config = ElementTree.parse(APP / "config.xml").getroot()
    app = config.find("{http://tizen.org/ns/widgets}application")
    if app.get("id") != "CFHdmiLab1.Viewer" or app.get("package") != "CFHdmiLab1":
        raise ValueError("Unexpected package identity")
    files = sorted(p for p in APP.rglob("*") if p.is_file())
    allowed = {".png", ".js", ".css", ".html", ".xml", ".txt"}
    for path in files:
        if path.suffix not in allowed or path.is_symlink() or path.name in SIGNATURES:
            raise ValueError(f"Unexpected package input: {path.name}")
    elements = ("index.html", "config.xml", "tv-backend.js", "icon.png")
    if any(not (APP / name).is_file() for name in elements):
        raise FileNotFoundError("Incomplete TV application")
    name = f"CleanFrame-HDMI-{config.get('version')}-{language}-unsigned.wgt"
    with tempfile.TemporaryDirectory(dir=dest) as scratch:
        target = Path(scratch) / name
        with zipfile.ZipFile(target, "w") as archive:
            for path in files:
                info = zipfile.ZipInfo(path.relative_to(APP).as_posix(), (2026, 1, 1, 0, 0, 0))
                data = path.read_bytes()
                if path.suffix != ".png":
                    data = data.replace(b"\r\n", b"\n")
                if path.name == "index.html":
                    if data.count(b'<html lang="en">') != 1:
                        raise ValueError("Expected a single default locale in index.html")
                    data = data.replace(b'<html lang="en">', f'<html lang="{language}">'.encode("ascii"))
                archive.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
        target.replace(dest / name)
    return dest / name


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--language", choices=("en", "de"), default="en")
    args = parser.parse_args()
    print(build(args.language))
