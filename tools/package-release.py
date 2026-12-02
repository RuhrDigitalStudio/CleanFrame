"""Package the verified local release; no build, signing, download or device I/O.

Run from any directory. --check-only verifies prerequisites and lists the count
without creating/replacing the release. All paths are relative to this project.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile
import zipfile
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"
ROOT_FILES = {".gitattributes", ".gitignore", "build.sh", "run.sh", "README.md",
              "Q60B-Einsatzstand.md", "Samsung-Quellcodeanfrage.txt",
              "Start-AV-Test.cmd", "Start-CleanFrame.cmd"}
EXCLUDED = {".local", "out", "build", "dist", "node_modules", "__pycache__", ".cache", ".git"}
SOURCE_SUFFIXES = {".c", ".h", ".py", ".md", ".json", ".sh", ".conf", ".config",
                   ".js", ".cjs", ".css", ".html", ".xml", ".png", ".txt"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def checked(path):
    """No symlink/junction or escape, including ancestors of an allowed asset."""
    path = Path(path)
    relative = path.relative_to(ROOT)
    current = ROOT
    for part in relative.parts:
        current = current / part
        require(not current.is_symlink() and not getattr(current, "is_junction", lambda: False)(),
                "Linked asset is not allowed: " + relative.as_posix())
    require(path.is_file() and path.resolve().is_relative_to(ROOT),
            "Required release asset missing or outside project: " + relative.as_posix())
    return path


def sha(path):
    digest = hashlib.sha256()
    with checked(path).open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def source_asset(relative):
    if len(relative.parts) == 1:
        return relative.name in ROOT_FILES
    if relative.parts[0] not in {"licenses", "configs", "tools", "ui", "targets"}:
        return False
    if any(part in EXCLUDED or part.startswith(".") for part in relative.parts):
        return False
    # Never carry credentials or signing material, even in otherwise allowed trees.
    lower = relative.name.lower()
    if relative.suffix.lower() in {".key", ".pem", ".p12", ".pfx", ".cer", ".crt", ".der", ".jks", ".keystore"}:
        return False
    if relative.suffix.lower() in {".tmp", ".bak", ".log", ".pyc", ".db", ".sqlite", ".sqlite3",
                                   ".o", ".a", ".so", ".dll", ".exe", ".zip", ".deb", ".gz", ".xz"}:
        return False
    if any(word in lower for word in ("secret", "credential", "private-key", "private_key", "token")):
        return False
    return (relative.parts[0] == "licenses" or relative.name in {"Makefile", "init"} or
            relative.name.endswith("_defconfig") or relative.suffix.lower() in SOURCE_SUFFIXES)


def sources():
    result = [checked(ROOT / name) for name in sorted(ROOT_FILES)]
    for name in ("licenses", "configs", "tools", "ui", "targets"):
        folder = ROOT / name
        require(folder.is_dir(), "Required source directory missing: " + name)
        for directory, folders, files in os.walk(folder, followlinks=False):
            folders[:] = [part for part in folders if part not in EXCLUDED and not part.startswith(".") and
                          not (Path(directory) / part).is_symlink() and
                          not getattr(Path(directory) / part, "is_junction", lambda: False)()]
            for file in files:
                path = Path(directory) / file
                if source_asset(path.relative_to(ROOT)):
                    result.append(checked(path))
    return result


def load(path):
    return json.loads(checked(path).read_bytes())


def collect():
    live = OUT / "linux-av"
    evidence = live / "verified"
    qa = load(evidence / "result.json")
    build = load(live / "qa-image/build-info.json")
    require(qa.get("passed") is True, "Linux AV verification did not pass")
    require(qa["kernel_sha256"] == build["kernel_sha256"] == sha(live / "qa-image/zImage"),
            "Linux AV kernel differs from verified image")
    require(qa["initramfs_sha256"] == build["qa_initramfs_sha256"] == sha(live / "qa-image/initramfs.cpio.gz"),
            "Linux AV initramfs differs from verified image")
    require(build["hardware_userspace_sha256"] == sha(live / "initramfs.cpio.gz"),
            "Hardware userspace differs from verified build")
    require(build["viewer_sha256"] == sha(live / "cleanframe-ui-v4l2"),
            "Viewer differs from verified build")
    a72 = OUT / "linux-av-a72-compat"
    a72_test = load(a72 / "verified/result.json")
    a72_build = load(a72 / "qa-image/build-info.json")
    require(a72_test.get("passed") is True and a72_test["cpu_profile"] == "a72", "A72 verification did not pass")
    require(a72_build["viewer_sha256"] == build["viewer_sha256"], "A72 uses a different viewer")
    require(a72_test["kernel_sha256"] == a72_build["kernel_sha256"] == sha(a72 / "qa-image/Image"),
            "A72 kernel differs from verified image")
    require(a72_test["initramfs_sha256"] == a72_build["qa_initramfs_sha256"] == sha(a72 / "qa-image/initramfs.cpio.gz"),
            "A72 initramfs differs from verified image")
    items = sources()
    for folder, names in [(OUT / "buildroot", ("build-info.json", "initramfs.cpio.gz", "kernel.config", "SHA256SUMS", "zImage")),
                          (live / "qa-image", ("build-info.json", "initramfs.cpio.gz", "zImage")),
                          (a72 / "qa-image", ("build-info.json", "initramfs.cpio.gz", "kernel.config", "Image"))]:
        items.extend(checked(folder / name) for name in names)
    items.extend(checked(live / name) for name in ("cleanframe-ui-v4l2", "initramfs.cpio.gz"))
    for folder in (OUT / "buildroot/qa", evidence, OUT / "samsung-tv/qa", a72 / "verified", evidence / "messungen"):
        require(folder.is_dir(), "Required evidence directory missing: " + str(folder.relative_to(ROOT)))
        for path in folder.iterdir():
            # Only promoted evidence. Raw serial logs/commands/build extracts stay local.
            allowed = path.suffix == ".png" or path.name in {"result.json", "boot-samples.json", "ac3-roundtrip.json"}
            if folder in (a72 / "verified", evidence / "messungen"):
                allowed = path.suffix in {".json", ".png"}
            if allowed:
                items.append(checked(path))
    for name in ("a72-dmabuf-export.json", "a72-dmabuf-reverse.json"):
        items.append(checked(evidence / "messungen" / name))
    for folder in (OUT / "buildroot/qa", OUT / "samsung-tv/qa", a72 / "verified"):
        items.append(checked(folder / "result.json"))
    config = checked(ROOT / "targets/samsung-tv/app/config.xml")
    version = ElementTree.parse(config).getroot().get("version")
    require(version and all(part.isdigit() for part in version.split(".")), "Invalid widget version")
    widget = checked(OUT / "samsung-tv" / ("CleanFrame-HDMI-" + version + "-signed.wgt"))
    # Preserve the normally signed widget; never sign here or load private keys.
    # Check its exact payload against the sources, not merely its filename.
    app = ROOT / "targets/samsung-tv/app"
    payload = {path.relative_to(app).as_posix(): path for path in items if path.is_relative_to(app)}
    with zipfile.ZipFile(widget) as archive:
        names = archive.namelist()
        require(len(names) == len(set(names)) and set(names) == set(payload) | {"author-signature.xml", "signature1.xml"},
                "Signed widget contains unexpected or missing members")
        for name, path in payload.items():
            require(archive.read(name) == path.read_bytes(), "Signed widget payload differs: " + name)
    items.extend((widget, checked(OUT / "av-testmedien/CleanFrame-5.1.mp4")))
    return sorted(set(items), key=lambda path: path.relative_to(ROOT).as_posix())


def collect_q60b_qa():
    build = OUT / "q60b-inventory-startup"
    previous = OUT / "q60b-color-recovery"
    image = build / "qa-5477-image"
    boot = build / "root-mode-paired/result.json"
    boot_report = load(boot)
    qa = build / "qa-5477-direct/result.json"
    qa_report = load(qa)
    kernel, initrd = image / "zImage", image / "initramfs.cpio.gz"
    normal = build / "cleanframe/initramfs.cpio.gz"
    root = build / "squashfs-verified/rootfs.squashfs"
    backup = previous / "squashfs-verified/rootfs.squashfs"
    require(boot_report.get("screens_equal") is True and boot_report.get("local_qemu_only") is True and
            qa_report.get("passed") is True, "Q60B QA boot or A/V verification missing")
    require(sha(kernel) == boot_report["kernel_sha256"] == qa_report["kernel_sha256"] and
            sha(initrd) == qa_report["initramfs_sha256"] and sha(normal) == boot_report["initramfs_sha256"],
            "Q60B QA kernel or initramfs mismatch")
    current_sha, backup_sha = sha(root), sha(backup)
    require(current_sha == boot_report["squashfs_sha256"] and current_sha != backup_sha,
            "Q60B QA root artifacts mismatch")
    items = [kernel, image / "kernel.config", image / "build-info.json", initrd, normal, root, backup, boot, qa,
             build / "inventory-abba/result.json", ROOT / "targets/q60b/QA-Paket.md"]
    for kind in ("bad-font", "viewer-start-stall"):
        evidence = build / ("rollback-" + kind) / "result.json"
        report = load(evidence)
        require(report.get("passed") is True and report.get("fallback_pixels_equal_to_baseline") is True and
                report.get("local_qemu_only") is True and report["fault"]["kind"] == kind and
                {current_sha, backup_sha} <= set(report["input_sha256"].values()),
                "Missing verified Q60B QA rollback: " + kind)
        items.append(evidence)
        for stage, record in (("current", "baseline_boot"), ("fallback", "fallback_boot")):
            items.extend(evidence.parent / stage / row["file"] for row in report[record]["screens"].values())
    return sorted(set(checked(path) for path in items))


def package(items, name="CleanFrame-HDMI-und-Sonos.zip"):
    target = OUT / name
    require(not target.is_symlink(), "Release output is linked")
    hashes = {path: sha(path) for path in items}
    with tempfile.NamedTemporaryFile(dir=OUT, prefix=target.stem + "-", suffix=".pending", delete=False) as scratch:
        temporary = Path(scratch.name)
    try:
        with zipfile.ZipFile(temporary, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            for path in items:
                relative = path.relative_to(ROOT).as_posix()
                info = zipfile.ZipInfo("CleanFrame-OS/" + relative, (1980, 1, 1, 0, 0, 0))
                info.create_system = 3
                executable = path.suffix == ".sh" or path.name in {"init", "cleanframe-ui-v4l2"}
                info.external_attr = (0o100755 if executable else 0o100644) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                with checked(path).open("rb") as source, archive.open(info, "w") as member:
                    shutil.copyfileobj(source, member, 1024 * 1024)
        with zipfile.ZipFile(temporary) as archive:
            require(archive.testzip() is None, "Release ZIP CRC verification failed")
            for path in items:
                digest = hashlib.sha256()
                with archive.open("CleanFrame-OS/" + path.relative_to(ROOT).as_posix()) as member:
                    for chunk in iter(lambda: member.read(1024 * 1024), b""):
                        digest.update(chunk)
                require(digest.hexdigest() == hashes[path] == sha(path), "Asset changed while packaging: " + str(path))
        temporary.replace(target)
    except BaseException:
        if temporary.exists(): temporary.unlink()
        raise
    print(target.name, len(items), target.stat().st_size, sha(target))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-only", action="store_true", help="Verify all mandatory assets without writing a ZIP")
    parser.add_argument("--q60b-qa", action="store_true", help="Package the current Q60B emulator build and verified fallback")
    args = parser.parse_args()
    items = collect_q60b_qa() if args.q60b_qa else collect()
    if args.check_only:
        print("Release inputs verified:", len(items), "files; no ZIP written")
    elif args.q60b_qa:
        package(items, "CleanFrame-Q60B-QEMU.zip")
    else:
        package(items)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, zipfile.BadZipFile) as error:
        raise SystemExit("Release packaging failed: " + str(error))
