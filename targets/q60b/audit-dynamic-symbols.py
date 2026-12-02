#!/usr/bin/env python3
"""Verify ordinary ARM module lookups from the hashed Q60B reference offline."""
import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct

import capstone
from capstone import arm


SYMBOL = struct.Struct("<IIIBBH")
RELOCATION = struct.Struct("<II")
R_ARM_CALL = 28
R_ARM_MOVW_ABS_NC = 43
R_ARM_MOVT_ABS = 44
CONTROL_FLOW = (capstone.CS_GRP_JUMP, capstone.CS_GRP_CALL, capstone.CS_GRP_RET)
LOOKUP_NAMES = {b"__symbol_get", b"__symbol_get_gpl"}
AV_NAMES = {
    "fms_get_bool", "kfactory_drv_get_data", "tztv_kf_get_panel_type", "tztv_kf_get_vmd_option",
    "tztv_kf_get_ovd_support", "tztv_kf_get_lcm_auto_mode",
    "tztv_sys_get_board_type", "tztv_sys_get_platform_info", "tztv_sys_is_8k_resolution",
    "tztv_sys_get_product_info", "tztv_sys_get_pcb_info", "tztv_sys_get_resoultion_type",
    "tztv_sys_get_resolution_type", "tztv_sys_use_hdmi_cell_sw",
    "tztv_sys_is_oc_support", "tztv_sys_is_wall_support", "sdp_read_clkrst_mux", "sdp_set_clkrst_mux",
    "ocm_hdmi_init", "ocm_hdmi_suspend", "ocm_hdmi_resume", "ocm_hdmi_get_earc_state",
    "ocm_hdmi_get_earcrx_audio_capabilities", "ocm_hdmi_enable_earc_out", "ocm_hdmi_set_earc_mode",
    "tztv_hdmi_switch_earc_audio_mute", "tztv_hdmi_soc_alsa_set_earc_audio_info",
}


def verified_file(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Unexpected digest for {path.name}")
    return data


def a32_argument(disassembler, code, call):
    """Find a contiguous local R0 construction with two unconditional moves."""
    for offset in range(call - 4, max(-1, call - 49), -4):
        instruction = next(disassembler.disasm(code[offset:offset + 4], offset, count=1), None)
        if (instruction is None or any(instruction.group(group) for group in CONTROL_FLOW) or
                arm.ARM_REG_PC in instruction.regs_access()[1]):
            return
        if arm.ARM_REG_R0 in instruction.regs_access()[1]:
            yield instruction


def string_argument(disassembler, elf, data, sections, symbols, relocs, code, call):
    instructions = a32_argument(disassembler, code, call)
    high, low = next(instructions, None), next(instructions, None)
    if (high is None or low is None or high.mnemonic != "movt" or low.mnemonic != "movw" or
            high.cc != arm.ARM_CC_AL or low.cc != arm.ARM_CC_AL):
        return None
    hi_rel, hi_symbol = relocs.get(high.address, (-1, -1))
    lo_rel, lo_symbol = relocs.get(low.address, (-1, -1))
    if (hi_rel, lo_rel) != (R_ARM_MOVT_ABS, R_ARM_MOVW_ABS_NC) or hi_symbol != lo_symbol:
        return None
    operand_high, operand_low = high.operands[1], low.operands[1]
    if operand_high.type != arm.ARM_OP_IMM or operand_low.type != arm.ARM_OP_IMM or operand_high.imm != operand_low.imm:
        return None
    _, value, _, _, _, section_id = symbols[lo_symbol]
    if not 0 < section_id < len(sections):
        return None
    name, section = sections[section_id]
    if not name.startswith(b".rodata"):
        return None
    # ARM REL MOVW and MOVT both carry the same signed 16-bit addend.
    offset = value + ((operand_low.imm ^ 0x8000) - 0x8000)
    if not 0 <= offset < section[5]:
        return None
    rodata = elf.elf_section_data(data, section)
    key = re.match(rb"[A-Za-z_][A-Za-z0-9_]{1,120}\0", rodata[offset:offset + 122])
    if not key:
        return None
    return key[0][:-1].decode("ascii"), (low.address, high.address), (name.decode("ascii"), offset)


def local_lookups(disassembler, elf, data):
    sections = elf.elf_named_sections(data)
    symtab = dict(sections)[b".symtab"]
    symbols = list(SYMBOL.iter_unpack(elf.elf_section_data(data, symtab)))
    strings = elf.elf_section_data(data, sections[symtab[6]][1])
    names = [elf.elf_string(strings, symbol[0]) for symbol in symbols]
    for _, section in sections:
        if section[1] != 9 or not sections[section[7]][1][2] & 4:  # SHT_REL and SHF_EXECINSTR
            continue
        code_name, code_section = sections[section[7]]
        code = elf.elf_section_data(data, code_section)
        relocs = {offset: (info & 0xff, info >> 8)
                  for offset, info in RELOCATION.iter_unpack(elf.elf_section_data(data, section))}
        functions = [(start, size, name.decode("ascii")) for name, (_, start, size, flags, _, index)
                     in zip(names, symbols, strict=True) if flags & 0xf == 2 and index == section[7] and size]
        for offset, (kind, target) in sorted(relocs.items()):
            if names[target] not in LOOKUP_NAMES:
                continue
            record = {"section": code_name.decode("ascii"), "call_offset": offset}
            match = next((name for start, size, name in functions if start <= offset < start + size), None)
            if match:
                record["function"] = match
            call = next(disassembler.disasm(code[offset:offset + 4], offset, count=1), None)
            argument = (string_argument(disassembler, elf, data, sections, symbols, relocs, code, offset)
                        if kind == R_ARM_CALL and call is not None and call.id == arm.ARM_INS_BL and
                        call.cc == arm.ARM_CC_AL else None)
            yield record, argument


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args(argv)
    if args.out.exists():
        parser.error("Use a fresh output path")
    manifest_path = args.build_dir / "BUILD.json"
    manifest_raw = manifest_path.read_bytes()
    manifest = json.loads(manifest_raw)
    if manifest["model"] != "GQ50Q60BAUXZG" or manifest["firmware"] != "T-NKLBDEUC 1720.7":
        parser.error("Expected the verified Q60B 1720.7 reference")

    tools = runpy.run_path(str(Path(__file__).with_name("build.py")))
    elf = tools["linux"]
    originals = args.build_dir / "samsung-originale"
    kernel = verified_file(originals / "Linux-5.4.77.uImage", manifest["original_kernel"]["sha256"])
    exports, _ = tools["stock_kernel_exports"](kernel)
    providers = defaultdict(set)
    modules = {}
    for module in manifest["modules"]:
        filename = module["file"]
        if not re.fullmatch(r"[A-Za-z0-9_-]+\.ko", filename) or module["name"] in modules:
            raise ValueError("Invalid module name in reference")
        data = verified_file(originals / "treiber" / filename, module["sha256"])
        modules[module["name"]] = data
        _, exported, _ = tools["module_symbols"](data)
        for name in exported:
            providers[name].add(module["name"])

    disassembler = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM | capstone.CS_MODE_LITTLE_ENDIAN)
    disassembler.detail = True
    unresolved, selected = [], []
    decoded_count = 0
    for module, data in modules.items():
        for record, argument in local_lookups(disassembler, elf, data):
            record["module"] = module
            if argument is None:
                unresolved.append(record)
                continue
            decoded_count += 1
            key, argument_offsets, string_location = argument
            if key in AV_NAMES:
                record.update(lookup=key, argument_offsets=argument_offsets, string_location=string_location,
                              in_stock_kernel=key in exports, modules_exporting_name=sorted(providers[key]))
                selected.append(record)
    result = {
        "module_count": len(modules),
        "build_sha256": hashlib.sha256(manifest_raw).hexdigest(),
        "kernel_sha256": manifest["original_kernel"]["sha256"],
        "capstone_version": capstone.__version__,
        "all_lookup_call_count": decoded_count + len(unresolved),
        "locally_decoded_call_count": decoded_count,
        "unresolved_literal_arguments": unresolved,
        "selected_av_lookups": selected,
        "scope": "Static AArch32 relocation and local argument checks. Record only selected AV names.",
    }
    if not decoded_count or not selected:
        raise ValueError("No verifiable local AV lookup arguments in this reference")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("x", encoding="utf-8") as file:
        json.dump(result, file, indent=2)
        file.write("\n")
    print(f"Checked {result['all_lookup_call_count']} calls, decoded {decoded_count} local arguments, "
          f"recorded {len(selected)} selected AV calls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
