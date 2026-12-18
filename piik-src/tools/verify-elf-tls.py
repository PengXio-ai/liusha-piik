#!/usr/bin/env python3
"""Verify that a shared object is loadable by musl-based HarmonyOS.

A Go c-shared object built with the stock toolchain uses the initial-exec TLS
model (R_AARCH64_TLS_TPREL64) and sets DF_STATIC_TLS, which musl's dlopen rejects
with "initial-exec TLS resolves to dynamic definition". A build that carries the
TLSDESC fix instead emits R_AARCH64_TLSDESC relocations and no static-TLS flag.

Usage:
    python tools/verify-elf-tls.py path/to/libpiikcore.so

Exit codes: 0 verified, 1 verification failed, 2 the file could not be parsed.
"""

from __future__ import annotations

import struct
import sys

EM_AARCH64 = 183
SHT_RELA = 4
DT_NULL = 0
DT_FLAGS = 30
DF_STATIC_TLS = 0x10

# AArch64 TLS relocation types.
AARCH64_TLS_DTPMOD64 = 1028
AARCH64_TLS_DTPREL64 = 1029
AARCH64_TLS_TPREL64 = 1030
AARCH64_TLSDESC = 1031

TLS_RELOC_NAMES = {
    AARCH64_TLS_DTPMOD64: "R_AARCH64_TLS_DTPMOD64",
    AARCH64_TLS_DTPREL64: "R_AARCH64_TLS_DTPREL64",
    AARCH64_TLS_TPREL64: "R_AARCH64_TLS_TPREL64",
    AARCH64_TLSDESC: "R_AARCH64_TLSDESC",
}


class ElfError(Exception):
    pass


def read_elf(path: str) -> bytes:
    with open(path, "rb") as handle:
        return handle.read()


def parse(data: bytes) -> dict:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ElfError("not an ELF file")
    elf_class = data[4]
    if elf_class != 2:
        raise ElfError("not a 64-bit ELF file")
    endian = "<" if data[5] == 1 else ">"
    machine = struct.unpack_from(endian + "H", data, 18)[0]
    (shoff,) = struct.unpack_from(endian + "Q", data, 40)
    (shentsize, shnum) = struct.unpack_from(endian + "HH", data, 58)

    sections = []
    for index in range(shnum):
        base = shoff + index * shentsize
        if base + 64 > len(data):
            raise ElfError("truncated section header table")
        (name, sh_type, _flags, _addr, offset, size, link, _info, _align, entsize) = struct.unpack_from(
            endian + "IIQQQQIIQQ", data, base
        )
        sections.append(
            {
                "name_offset": name,
                "type": sh_type,
                "offset": offset,
                "size": size,
                "link": link,
                "entsize": entsize,
            }
        )

    # Section name table.
    names = b""
    if sections:
        shstr = sections[struct.unpack_from(endian + "H", data, 62)[0]]
        names = data[shstr["offset"] : shstr["offset"] + shstr["size"]]

    def section_name(entry: dict) -> str:
        start = entry["name_offset"]
        if start >= len(names):
            return ""
        end = names.find(b"\x00", start)
        return names[start : end if end >= 0 else len(names)].decode("ascii", "replace")

    return {"endian": endian, "machine": machine, "sections": sections, "name": section_name}


def dynamic_flags(data: bytes, endian: str, sections: list, section_name) -> tuple[int, bool]:
    for section in sections:
        if section_name(section) != ".dynamic":
            continue
        entry_size = section["entsize"] or 16
        flags = 0
        static_tls = False
        offset = section["offset"]
        end = offset + section["size"]
        while offset + entry_size <= end:
            tag, _value = struct.unpack_from(endian + "qQ", data, offset)
            if tag == DT_NULL:
                break
            if tag == DT_FLAGS:
                flags = _value
                static_tls = bool(_value & DF_STATIC_TLS)
            offset += entry_size
        return flags, static_tls
    return 0, False


def tls_relocations(data: bytes, endian: str, sections: list) -> dict[int, int]:
    counts: dict[int, int] = {}
    for section in sections:
        if section["type"] != SHT_RELA:
            continue
        entry_size = section["entsize"] or 24
        offset = section["offset"]
        end = offset + section["size"]
        while offset + entry_size <= end:
            _r_offset, r_info, _r_addend = struct.unpack_from(endian + "QQq", data, offset)
            reloc_type = r_info & 0xFFFFFFFF
            if reloc_type in TLS_RELOC_NAMES:
                counts[reloc_type] = counts.get(reloc_type, 0) + 1
            offset += entry_size
    return counts


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__)
        return 2
    path = argv[1]
    try:
        data = read_elf(path)
        parsed = parse(data)
    except (OSError, ElfError) as error:
        print(f"[elf] cannot read {path}: {error}")
        return 2

    endian = parsed["endian"]
    sections = parsed["sections"]
    counts = tls_relocations(data, endian, sections)
    flags, static_tls = dynamic_flags(data, endian, sections, parsed["name"])

    print(f"[elf] {path}")
    print(f"[elf] machine        : {parsed['machine']} ({'AArch64' if parsed['machine'] == EM_AARCH64 else 'other'})")
    print(f"[elf] DT_FLAGS       : 0x{flags:x}{'  (DF_STATIC_TLS set)' if static_tls else ''}")
    if counts:
        for reloc_type, count in sorted(counts.items()):
            print(f"[elf] {TLS_RELOC_NAMES[reloc_type]:<22}: {count}")
    else:
        print("[elf] TLS relocations: none")

    problems = []
    if parsed["machine"] != EM_AARCH64:
        problems.append("not an AArch64 object; HarmonyOS PC ships arm64 only")
    if static_tls:
        problems.append("DF_STATIC_TLS is set: musl dlopen will fail with 'initial-exec TLS resolves to dynamic definition'")
    if counts.get(AARCH64_TLS_TPREL64):
        problems.append(f"{counts[AARCH64_TLS_TPREL64]} R_AARCH64_TLS_TPREL64 relocations: the object uses the initial-exec model")
    if not counts.get(AARCH64_TLSDESC):
        problems.append("no R_AARCH64_TLSDESC relocation: the TLSDESC fix did not reach the linker")

    if problems:
        for problem in problems:
            print(f"[elf] FAIL {problem}")
        print("[elf] verdict: NOT loadable by musl as built")
        return 1
    print("[elf] verdict: TLSDESC model present, no static TLS flag; loadable by musl dlopen")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
