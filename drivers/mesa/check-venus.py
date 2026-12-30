#!/usr/bin/env python3
"""Check the packaged Venus driver's dynamic ELF ABI without loading it."""

import argparse
import os
from pathlib import Path
import struct
import sys

from elftools.common.exceptions import ELFError
from elftools.elf.elffile import ELFFile


ICD_EXPORTS = {
    "vk_icdGetInstanceProcAddr",
    "vk_icdGetPhysicalDeviceProcAddr",
    "vk_icdNegotiateLoaderICDInterfaceVersion",
}
# Alpine links against its own SONAME. HarmonyOS's musl treats libc.* as
# aliases of the loader, so this is still a dependency on the guest's libc.
LIBC_NAMES = {"libc.so", "libc.musl-aarch64.so.1", "ld-musl-aarch64.so.1"}
HARMONY_MISSING = {"pthread_cancel", "pthread_setcanceltype"}
EXTERNAL_BINDS = {"STB_GLOBAL", "STB_WEAK", "STB_LOOS"}  # GNU_UNIQUE is 10 (LOOS).
EXTERNAL_TYPES = {"STT_NOTYPE", "STT_OBJECT", "STT_FUNC", "STT_COMMON", "STT_TLS"}


def read_abi(path, *, driver=False):
    with path.open("rb") as file:
        elf = ELFFile(file)
        if (elf.elfclass, elf.little_endian, elf["e_machine"], elf["e_type"]) != (
            64, True, "EM_AARCH64", "ET_DYN"
        ):
            raise ELFError(f"{path}: expected a little-endian AArch64 shared ELF")
        dynamic = list(elf.iter_segments(type="PT_DYNAMIC"))
        if len(dynamic) != 1:
            raise ELFError(f"{path}: expected one PT_DYNAMIC segment")
        if not list(elf.iter_segments(type="PT_LOAD")):
            raise ELFError(f"{path}: no PT_LOAD segments")
        dynamic = dynamic[0]
        tags = list(dynamic.iter_tags())
        values = {t.entry.d_tag: t.entry.d_val for t in tags}
        if "DT_NULL" not in values or len(tags) * elf.structs.Elf_Dyn.sizeof() > dynamic["p_filesz"]:
            raise ELFError(f"{path}: invalid dynamic table")
        if list(elf.iter_segments(type="PT_INTERP")) or (
            driver and values.get("DT_FLAGS_1", 0) & 0x08000000
        ):
            raise ELFError(f"{path}: expected a shared library, not a PIE executable")
        needed = [t.needed for t in tags if t.entry.d_tag == "DT_NEEDED"]
        if not (driver and len(needed) == 1 and needed[0] in LIBC_NAMES or not driver and not needed):
            expected = "one musl libc dependency" if driver else "no further libc dependencies"
            raise ELFError(f"{path}: expected {expected}; DT_NEEDED={needed}")
        if driver and values.keys() & {"DT_VERSYM", "DT_VERNEED", "DT_VERDEF"}:
            raise ELFError(f"{path}: expected an unversioned musl ICD ABI")

        # Use the loader's dynamic table, not a potentially stripped .dynsym section.
        count = dynamic.num_symbols()
        if values.get("DT_SYMENT") != 24 or not 1 <= count <= elf.stream_len // 24:
            raise ELFError(f"{path}: invalid dynamic symbol table")
        versions = [1] * count  # Unversioned symbols are global (index 1).
        if "DT_VERSYM" in values:
            offset = next(elf.address_offsets(values["DT_VERSYM"], count * 2), None)
            if offset is None:
                raise ELFError(f"{path}: invalid dynamic symbol versions")
            file.seek(offset)
            versions = struct.unpack(f"<{count}H", file.read(count * 2))

        exports, imports, undefined = {}, set(), set()
        for symbol, version in zip(dynamic.iter_symbols(), versions, strict=True):
            name, info = symbol.name, symbol["st_info"]
            if symbol["st_shndx"] == "SHN_UNDEF" and info["bind"] != "STB_LOCAL":
                if not name:
                    raise ELFError(f"{path}: malformed unnamed dynamic import")
                undefined.add(name)
                if info["bind"] != "STB_WEAK":
                    imports.add(name)
            elif (name and version != 0 and not version & 0x8000
                  and info["bind"] in EXTERNAL_BINDS and info["type"] in EXTERNAL_TYPES
                  and symbol["st_other"]["visibility"] in {"STV_DEFAULT", "STV_PROTECTED"}):
                exports[name] = info["type"]
        return needed, exports, imports, undefined


def check(path, sysroot_libc, harmony_libc):
    needed, exports, imports, undefined = read_abi(path, driver=True)
    missing_icd = ICD_EXPORTS - {name for name, kind in exports.items() if kind == "STT_FUNC"}
    if missing_icd:
        raise ELFError(f"{path}: missing ICD function exports: {', '.join(sorted(missing_icd))}")
    missing_harmony = HARMONY_MISSING & undefined
    if missing_harmony:
        raise ELFError(f"{path}: HarmonyOS cancellation imports: {', '.join(sorted(missing_harmony))}")

    providers = [("build sysroot only (normally Alpine, not HarmonyOS)", sysroot_libc)]
    if harmony_libc:
        providers.append(("target HarmonyOS", harmony_libc))
    for label, provider in providers:
        _, provides, _, _ = read_abi(provider)
        missing = imports - provides.keys()
        if missing:
            raise ELFError(f"{provider} ({label}): missing strong Venus imports: {', '.join(sorted(missing))}")
        print(f"Venus ABI: {needed[0]}, {len(imports)} strong imports resolved by {provider} ({label})")
    if not harmony_libc:
        print("Venus ABI: target libc has not been checked; use --harmony-libc with the guest's ld-musl-aarch64.so.1")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver", nargs="?", type=Path, default=Path("build/vulkan.venus.so"))
    parser.add_argument(
        "--sysroot-libc", type=Path,
        default=Path(os.getenv("SYSROOT") or "build/sysroot") / "lib/libc.so",
    )
    parser.add_argument("--harmony-libc", type=Path, default=os.getenv("VENUS_HARMONY_LIBC") or None,
                        help="guest system/lib/ld-musl-aarch64.so.1 (or set VENUS_HARMONY_LIBC)")
    args = parser.parse_args()
    try:
        check(args.driver, args.sysroot_libc, args.harmony_libc)
    except (ELFError, OSError, ValueError, struct.error) as error:
        print(f"Venus ABI check failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
