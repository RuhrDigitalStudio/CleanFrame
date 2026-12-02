"""Assemble the local Nike-L compatibility build from the verified Q60B dump."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import pack_debian as linux


VERIFIED_DUMP = "9f797b0ceb8b907e9832b0bd4bf102dda3fcf2c4b24c29dc35e1aea2ffcff0e2"
AV_MODULES = ("videobuf2_common.ko", "videobuf2_memops.ko", "videobuf2_v4l2.ko", "videobuf2_vmalloc.ko")
SYMBOL_PROVIDERS = {
    "feature-config-driver.ko": "feature_config_driver",
    "kfactory_drv.ko": "kfactory_drv",
    "sdp_frc.ko": "sdp_frc_l",
    "system_drv.ko": "system_drv",
    "system_drv_api.ko": "system_drv_api",
}
AUDIO_DSP_FILES = ("TDSP0.bin", "TDSP1.bin")
PANEL_FILE_NAME = re.compile(
    r"(?:[AB]_NKL1_(?:BN[0-9]{7}[A-Z]|BNCOMMONAA)_(?:COMMON|[A-Z0-9]{9})\.bin|MAP\.txt|tcon_version\.txt)"
)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def kernel_metadata(blob):
    require(len(blob) >= 64, "Truncated uImage")
    magic, header_crc, _, size, load, entry, payload_crc, os, arch, kind, compression, name = struct.unpack_from(
        ">7I4B32s", blob)
    require(magic == 0x27051956 and (os, arch, kind, compression) == (5, 2, 2, 0), "Expected ARM Linux uImage")
    require(size == len(blob) - 64 and zlib.crc32(blob[64:]) == payload_crc, "Invalid uImage payload")
    require(zlib.crc32(blob[:4] + bytes(4) + blob[8:64]) == header_crc, "Invalid uImage header")
    return {"name": name.rstrip(b"\x00").decode("ascii"), "sha256": sha(blob), "bytes": len(blob),
            "payload_bytes": size, "header_load_address": hex(load), "header_entry_point": hex(entry),
            "crc_valid": True, "boot_address_confirmed_on_device": False}


def stock_kernel_exports(kernel):
    """Read the verified 1720.7 image's ordinary ARM module export tables."""
    data = kernel[64:]
    # These descriptors are consumed by the saved kernel's find_symbol.
    # The static link base converts absolute pointers to payload offsets.
    base = 0xc0008000
    descriptor = 0x6dc89c
    end_of_tables, end_of_strings = 0x80044c, 0x82bd04
    group_names = ("normal", "gpl", "gpl_future")
    bounds = ((0x7e604c, 0x7f55c8), (0x7f55c8, end_of_tables), (end_of_tables, end_of_tables))
    exports, counts = set(), {}
    for index, (group, (start, stop)) in enumerate(zip(group_names, bounds, strict=True)):
        require(struct.unpack_from("<5I", data, descriptor + index * 20) ==
                (base + start, base + stop, base + end_of_tables, index, 0),
                "Stock export descriptor does not match: " + group)
        previous = b""
        count = 0
        for value, name_addr, namespace in struct.iter_unpack("<3I", data[start:stop]):
            name_offset = name_addr - base
            require(value >= base and namespace == 0 and end_of_tables <= name_offset < end_of_strings,
                    "Invalid stock export record")
            end = data.find(b"\x00", name_offset, end_of_strings)
            name = data[name_offset:end] if end >= 0 else b""
            require((name_offset == end_of_tables or data[name_offset - 1] == 0) and
                    re.fullmatch(rb"[A-Za-z_][A-Za-z0-9_]*", name) and previous < name,
                    "Invalid or unsorted stock export name")
            previous = name
            symbol = name.decode("ascii")
            require(symbol not in exports, "Duplicate stock export")
            exports.add(symbol)
            count += 1
        counts[group] = count
    require(len(exports) == 8960 and
            {"printk", "register_chrdev_region", "get_sdp_board_type", "sdp_runtime_pm_getdev"} <= exports,
            "Stock export anchors do not match")
    return exports, counts


def module_metadata(path, data):
    require(struct.unpack_from("<HH", data, 16) == (1, 40), "Expected ARM ELF relocatable: " + path)
    fields = {}
    for item in linux.elf_sections(data).split(b"\x00"):
        key, sep, value = item.partition(b"=")
        if sep:
            fields.setdefault(key.decode("ascii"), []).append(value.decode("ascii", "replace"))
    require(len(fields.get("vermagic", [])) == 1, "Missing or ambiguous vermagic: " + path)
    names = fields.get("name", [linux.module_name(path)])
    require(len(names) == 1 and re.fullmatch(r"[A-Za-z0-9_]+", names[0]), "Invalid module name: " + path)
    return {"name": names[0], "file": path, "sha256": sha(data), "bytes": len(data),
            "vermagic": fields["vermagic"][0].strip(), "depends": linux.module_info(path, data)}


def module_symbols(data):
    sections = linux.elf_named_sections(data)
    by_name = dict(sections)
    table = by_name[b".symtab"]
    symbol_size = struct.calcsize("<IIIBBH")
    require(table[1] == 2 and table[9] == symbol_size and table[6] < len(sections),
            "Invalid ELF32 symbol table")
    strings = sections[table[6]][1]
    require(strings[1] == 3, "Invalid ELF32 symbol string table")
    names = linux.elf_section_data(data, strings)
    imports, exports = set(), set()
    export_prefix = b"__ksymtab_"
    for name_offset, _, _, info, _, section_index in struct.iter_unpack(
            "<IIIBBH", linux.elf_section_data(data, table)):
        name = linux.elf_string(names, name_offset)
        if section_index == 0 and info >> 4 == 1:  # SHN_UNDEF and STB_GLOBAL
            imports.add(name.decode("ascii"))
        if (name.startswith(export_prefix) and 0 < section_index < len(sections)
                and sections[section_index][0] in (b"__ksymtab", b"__ksymtab_gpl")):
            exports.add(name[len(export_prefix):].decode("ascii"))
    return imports, exports, b"__versions" in by_name


def audit_module_symbols(modules, modules_dir, kernel_exports):
    inventory = {module["name"]: module_symbols((modules_dir / module["file"]).read_bytes())
                 for module in modules}
    require(len(inventory) == len(modules), "Duplicate module names in the board reference")
    providers = {}
    for name, (_, exports, _) in inventory.items():
        for symbol in exports:
            providers.setdefault(symbol, set()).add(name)
    for module in modules:
        name = module["name"]
        imports, exports, versioned = inventory[name]
        siblings = {symbol: providers.get(symbol, set()) - {name} for symbol in imports}
        exported_by_modules = {symbol for symbol, owners in siblings.items() if owners}
        module["symbol_requirements"] = {
            "strong_import_count": len(imports),
            "export_count": len(exports),
            "has_import_version_section": versioned,
            "exports_found_in_other_dump_modules": len(exported_by_modules),
            "reference_module_providers": sorted(set().union(*siblings.values())),
            "imports_not_exported_by_other_dump_modules": sorted(imports - exported_by_modules),
            "exports_found_in_stock_kernel": len(imports & kernel_exports),
            "unmatched_strong_imports": sorted(imports - kernel_exports - exported_by_modules),
            "ambiguous_strong_imports": sorted(symbol for symbol, owners in siblings.items()
                                               if len(owners) + (symbol in kernel_exports) > 1),
        }


def add_av_reference(directory, modules_dir, modules):
    status = json.loads((directory / "status.json").read_bytes())
    require(status["model"] == "GQ50Q60BAUXZG" and status["kernel_release"] == "5.4.77" and
            status["mode"] == "av-inventory" and status["av_inventory_complete"],
            "Expected a completed AV inventory for this Q60B kernel")
    expected_vermagic = modules[0]["vermagic"]
    for name in AV_MODULES:
        rows = [row for row in status["files"] if row["name"] == name]
        require(len(rows) == 1, "Missing or ambiguous AV reference: " + name)
        row = rows[0]
        module = (directory / name).read_bytes()
        require(len(module) == row["bytes"] and sha(module) == row["sha256"],
                "AV reference checksum mismatch: " + name)
        metadata = module_metadata(name, module)
        require(metadata["vermagic"] == expected_vermagic, "AV reference build mismatch: " + name)
        require(not (modules_dir / name).exists(), "Overlapping AV reference: " + name)
        metadata["source"] = "live_av_inventory"
        modules.append(metadata)
        (modules_dir / name).write_bytes(module)
    return {"captured_utc": status["finished_utc"], "modules": list(AV_MODULES)}


def verified_live_file(directory, status, name, *, device_copy=False):
    rows = [row for row in status["files"] if row["name"] == name]
    require(len(rows) == 1, "Missing or ambiguous live reference: " + name)
    row, = rows
    data = (directory / name).read_bytes()
    require(len(data) == row["bytes"] and sha(data) == row["sha256"],
            "Live reference checksum mismatch: " + name)
    if device_copy:
        require(row["sha256"] == row["device_sha256"], "Live reference differs from device: " + name)
    return data


def add_binding_reference(directory, board, modules_dir, modules):
    status = json.loads((directory / "status.json").read_bytes())
    require(status["model"] == "GQ50Q60BAUXZG" and status["kernel_release"] == "5.4.77" and
            status["mode"] == "driver-bindings" and status["driver_bindings_complete"],
            "Expected a completed driver binding inventory for this Q60B kernel")
    raw = verified_live_file(directory, status, "TV-Driver-Bindings.txt")
    micom_endpoints = {line.split("\t")[1] for line in raw.decode().splitlines()
                       if line.startswith("BINDING\t") and "\ttztv_micom\t" in line}
    require({"platform/cec-wt61p807", "platform/panel-wt61p807"} <= micom_endpoints,
            "Expected live Micom bindings for CEC and panel")
    name = "tztv-micom.ko"
    module = verified_live_file(directory, status, name, device_copy=True)
    metadata = module_metadata(name, module)
    require(metadata["vermagic"] == modules[0]["vermagic"], "Micom build mismatch")
    require(not (modules_dir / name).exists(), "Overlapping Micom reference")
    metadata["source"] = "live_driver_bindings"
    modules.append(metadata)
    (modules_dir / name).write_bytes(module)
    (board / "TV-Driver-Bindings.txt").write_bytes(raw)
    return {"captured_utc": status["finished_utc"], "bindings_sha256": sha(raw),
            "module": name, "micom_endpoints": sorted(micom_endpoints)}


def add_symbol_providers(directory, board, modules_dir, modules):
    status = json.loads((directory / "status.json").read_bytes())
    require(status["model"] == "GQ50Q60BAUXZG" and status["kernel_release"] == "5.4.77" and
            status["mode"] == "symbol-providers" and status["symbol_providers_complete"],
            "Expected a completed symbol provider inventory for this Q60B kernel")
    index_name = "TV-Symbol-Providers.txt"
    raw = verified_live_file(directory, status, index_name)
    aliases = {}
    for line in raw.decode("ascii").splitlines():
        match = re.fullmatch(r"alias symbol:([A-Za-z0-9_]+) ([A-Za-z0-9_]+)", line)
        require(match is not None, "Invalid symbol provider index")
        symbol, alias = match.groups()
        aliases.setdefault(alias, set()).add(symbol)
    for name, actual_name in SYMBOL_PROVIDERS.items():
        data = verified_live_file(directory, status, name, device_copy=True)
        metadata = module_metadata(name, data)
        require(metadata["vermagic"] == modules[0]["vermagic"] and metadata["name"] == actual_name,
                "Symbol provider build or name mismatch: " + name)
        _, exports, _ = module_symbols(data)
        require(bool(exports) and exports == aliases.get(linux.module_name(name)),
                "Module exports differ from the live index: " + name)
        require(not (modules_dir / name).exists(), "Overlapping symbol provider: " + name)
        metadata["source"] = "live_symbol_providers"
        modules.append(metadata)
        (modules_dir / name).write_bytes(data)
    (board / index_name).write_bytes(raw)
    runtime_name = "TV-Symbol-Provider-Holders.txt"
    runtime = verified_live_file(directory, status, runtime_name)
    loaded, holders = set(), set()
    for line in runtime.decode("ascii").splitlines():
        match = re.fullmatch(r"(MODULE|HOLDER) ([A-Za-z0-9_]+) ([A-Za-z0-9_]+)", line)
        require(match is not None, "Invalid runtime module dependency row")
        kind, provider, detail = match.groups()
        if kind == "HOLDER":
            holders.add((provider, detail))
        elif detail == "Live":
            loaded.add(provider)
    (board / runtime_name).write_bytes(runtime)
    return {"captured_utc": status["finished_utc"], "index_sha256": sha(raw), "modules": SYMBOL_PROVIDERS,
            "runtime_sha256": sha(runtime), "live_modules": sorted(loaded), "observed_holders": sorted(holders)}


def add_audio_firmware(directory, board):
    status = json.loads((directory / "status.json").read_bytes())
    require(status["model"] == "GQ50Q60BAUXZG" and status["kernel_release"] == "5.4.77" and
            status["mode"] == "audio-firmware" and status["audio_firmware_complete"],
            "Expected a completed audio DSP reference for this Q60B kernel")
    destination = board / "firmware" / "audio"
    destination.mkdir(parents=True)
    entries = []
    for name in AUDIO_DSP_FILES:
        source = "/lib/modules/linux/kernel/soc/" + name
        data = verified_live_file(directory, status, name, device_copy=True)
        row, = [item for item in status["files"] if item["name"] == name]
        require(row["source"] == source and 0 < len(data) <= 8 * 1024 * 1024,
                "Unexpected audio DSP reference: " + name)
        (destination / name).write_bytes(data)
        entries.append({"file": "firmware/audio/" + name, "device_path": source,
                        "sha256": sha(data), "bytes": len(data)})
    return {"captured_utc": status["finished_utc"], "files": entries}


def add_platform_config(directory, board):
    status = json.loads((directory / "status.json").read_bytes())
    require(status["model"] == "GQ50Q60BAUXZG" and status["kernel_release"] == "5.4.77" and
            status["mode"] == "platform-config" and status["platform_config_complete"],
            "Expected complete platform configuration for this Q60B kernel")
    config_name = "TV-Platform-Config.txt"
    raw = verified_live_file(directory, status, config_name)
    rows = [row for row in status["files"] if row["name"] != config_name]
    names = {row["name"] for row in rows}
    require({"MAP.txt", "tcon_version.txt"} <= names and 2 < len(rows) <= 64 and
            len(names) == len(rows) == status["tcon_file_count"] and
            all(0 < row["bytes"] <= 65536 for row in rows) and
            sum(row["bytes"] for row in rows) == status["tcon_total_bytes"] <= 4 * 1024 * 1024,
            "Invalid TCON reference roster")
    reported = {line.removeprefix("PANEL_FILE ") for line in raw.decode("ascii").splitlines()
                if line.startswith("PANEL_FILE ")}
    require(reported == {f"{row['name']} {row['bytes']}" for row in rows}, "TCON roster differs from the device read")
    destination = board / "firmware" / "tcon"
    destination.mkdir(parents=True)
    entries = []
    for row in rows:
        name = row["name"]
        require(PANEL_FILE_NAME.fullmatch(name) and row["source"] == "/factory_peq/tcon_data/" + name,
                "Unexpected TCON file name or location")
        data = verified_live_file(directory, status, name, device_copy=True)
        (destination / name).write_bytes(data)
        entries.append({"file": "firmware/tcon/" + name, "device_path": row["source"],
                        "sha256": sha(data), "bytes": len(data)})
    (board / config_name).write_bytes(raw)
    return {
        "captured_utc": status["finished_utc"], "platform_config_sha256": sha(raw),
        "product_database_sha256": status["product_database_sha256"],
        "product_feature_values": status["product_feature_values"], "hdmi_extcon": status["hdmi_extcon"],
        "cached_panel_edid_bytes": status["cached_panel_edid_bytes"],
        "active_tcon_file": None, "tcon_files": entries,
    }


def export_board(dump, output, av_inventory=None, driver_bindings=None, symbol_providers=None,
                 audio_firmware=None, platform_config=None):
    with dump.open("rb") as stream:
        require(hashlib.file_digest(stream, "sha256").hexdigest() == VERIFIED_DUMP,
                "Input differs from this target's verified 1720.7 live dump")
    board = output / "samsung-originale"
    modules_dir = board / "treiber"
    modules_dir.mkdir(parents=True)
    with zipfile.ZipFile(dump) as archive:
        members = json.loads(archive.read("MANIFEST.json"))["archive_members"]

        def verified(name):
            data = archive.read(name)
            row = members[name]
            require(len(data) == row["size"] and sha(data) == row["sha256"], "Dump checksum mismatch: " + name)
            return data

        kernel = verified("Einzeldateien/Linux-5.4.77.uImage")
        metadata = kernel_metadata(kernel)
        kernel_exports, export_counts = stock_kernel_exports(kernel)
        (board / "Linux-5.4.77.uImage").write_bytes(kernel)
        dtbs = []
        for path in ["Live/board-live.redacted.dtb",
                     *(f"Einzeldateien/Board-Variante-{n}.dtb" for n in range(1, 6))]:
            fixture = verified(path)
            magic, size = struct.unpack_from(">II", fixture)
            require(magic == 0xd00dfeed and len(fixture) == size and b"samsung,sdp-nikel\x00" in fixture,
                    "Expected a complete Nike-L FDT: " + path)
            name = Path(path).name
            (board / name).write_bytes(fixture)
            dtbs.append({"name": name, "bytes": size, "sha256": sha(fixture),
                         "redacted": name == "board-live.redacted.dtb"})
        modules = []
        for path in sorted(members):
            if path.startswith("Live/module-") and path.endswith(".ko"):
                name = Path(path).name.removeprefix("module-")
                binary = verified(path)
                modules.append(module_metadata(name, binary))
                (modules_dir / name).write_bytes(binary)
        require(len(modules) == 18, "Unexpected module inventory size")
        (board / "slot-pruefung.json").write_bytes(verified("Pruefung/inspection.json"))
    supplementary = add_av_reference(av_inventory, modules_dir, modules) if av_inventory else None
    binding_reference = add_binding_reference(driver_bindings, board, modules_dir, modules) if driver_bindings else None
    provider_reference = add_symbol_providers(symbol_providers, board, modules_dir, modules) if symbol_providers else None
    audio_reference = add_audio_firmware(audio_firmware, board) if audio_firmware else None
    platform_reference = add_platform_config(platform_config, board) if platform_config else None
    available = {row["name"] for row in modules}
    for row in modules:
        row["missing_dependencies"] = sorted(set(row["depends"]) - available)
    audit_module_symbols(modules, modules_dir, kernel_exports)
    if provider_reference:
        expected_holders = {(provider, module["name"]) for module in modules
                            for provider in module["symbol_requirements"]["reference_module_providers"]
                            if provider in SYMBOL_PROVIDERS.values()}
        observed_holders = set(provider_reference["observed_holders"])
        provider_reference["confirmed_reference_holder_count"] = len(expected_holders & observed_holders)
        provider_reference["unobserved_reference_holders"] = sorted(expected_holders - observed_holders)
    requirements = [row["symbol_requirements"] for row in modules]
    export_audit = {
        "stock_exports_by_class": export_counts,
        "stock_exported_symbol_count": len(kernel_exports),
        "strong_import_references": sum(row["strong_import_count"] for row in requirements),
        "unmatched_strong_import_references": sum(len(row["unmatched_strong_imports"]) for row in requirements),
        "ambiguous_strong_import_references": sum(len(row["ambiguous_strong_imports"]) for row in requirements),
        "modules_with_import_version_section": sum(row["has_import_version_section"] for row in requirements),
    }
    return {"model": "GQ50Q60BAUXZG", "firmware": "T-NKLBDEUC 1720.7", "dump_sha256": VERIFIED_DUMP,
            "original_kernel": metadata, "device_trees": dtbs, "modules": modules,
            "av_inventory": supplementary, "driver_bindings": binding_reference,
            "symbol_providers": provider_reference, "audio_firmware": audio_reference,
            "platform_config": platform_reference,
            "stock_kernel_export_audit": export_audit,
            "missing_module_dependencies": sorted({name for row in modules for name in row["missing_dependencies"]}),
            "kernel_symbol_abi_verified": False,
            "dump_drivers_added_to_initramfs": False, "hardware_boot_verified": False}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dump", type=Path, required=True)
    parser.add_argument("--zig", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--av-inventory", type=Path, help="Add verified live Videobuf2 modules as board references")
    parser.add_argument("--driver-bindings", type=Path, help="Add verified live driver bindings and the Micom reference")
    parser.add_argument("--symbol-providers", type=Path, help="Add verified referenced symbol provider modules")
    parser.add_argument("--audio-firmware", type=Path, help="Add both verified stock audio DSP firmware references")
    parser.add_argument("--platform-config", type=Path, help="Add verified HDMI product rows and the stock TCON file set")
    parser.add_argument("--test-vivid", action="store_true", help="Also build an isolated QEMU AV test image")
    args = parser.parse_args(argv)
    out = args.out.resolve()
    require(not out.exists(), "Use a fresh output directory")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as temp:
        staged = Path(temp) / "build"
        report = export_board(args.dump, staged, args.av_inventory, args.driver_bindings,
                              args.symbol_providers, args.audio_firmware, args.platform_config)
        linux_av = ROOT / "targets/linux-av"
        target = staged / "cleanframe"
        target.mkdir()
        route = target / "cf-q60b-hdmi-route"
        drm_status = target / "cf-q60b-drm-status"
        compiler = [str(args.zig.resolve()), "cc", "-target", "arm-linux-musleabihf", "-mcpu=cortex_a15"]
        build_program = runpy.run_path(str(linux_av / "build.py"))["build_program"]
        build_program(compiler, [HERE / "hdmi-route.c"], route)
        build_program(compiler, [HERE / "drm-status.c"], drm_status)
        command = [sys.executable, "-B", str(linux_av / "build.py"),
                   "--zig", str(args.zig.resolve()), "--cache", str(args.cache.resolve()),
                   "--board-config", str(HERE / "hardware.conf"), "--board-probe", str(HERE / "probe.sh"),
                   "--board-tool", str(route), "--board-tool", str(drm_status), "--out", str(target)]
        if args.test_vivid:
            command.append("--test-vivid")
        subprocess.run(command, check=True)
        report["cleanframe_userspace"] = {
            f: sha((target / f).read_bytes())
            for f in ("initramfs.cpio.gz", "cleanframe-ui-v4l2", route.name, drm_status.name)}
        report["board_mapping"] = {"framebuffer_default": "/dev/fb0", "hdmi": None, "cec": None, "earc": None}
        (staged / "BUILD.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        shutil.copyfile(HERE / "README.md", staged / "README.md")
        staged.rename(out)
    print(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
