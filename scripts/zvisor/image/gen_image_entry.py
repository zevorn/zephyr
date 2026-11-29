# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import argparse
import re
import sys
from contextlib import nullcontext
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO

from elftools.common.exceptions import ELFError
from elftools.elf.constants import P_FLAGS, SH_FLAGS
from elftools.elf.elffile import ELFFile
from elftools.elf.segments import Segment

SCRIPTS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS / "dts/python-devicetree/src"))
sys.path.insert(0, str(SCRIPTS / "zvisor/dts"))

import validate  # noqa: E402
from zvisorlib import (  # noqa: E402
    UINT64_MAX,
    MemoryWindow,
    ZvisorError,
    check_range,
    write_if_changed,
)

import arch  # noqa: E402 -- Use the in-tree ZVisor resource reader.


@dataclass(frozen=True)
class BootMemory:
    """Guest boot RAM and, for a VM, every memory window the Guest may use."""

    gpa: int
    size: int
    arch: str
    windows: tuple[MemoryWindow, ...] = ()

    @classmethod
    def for_vm(cls, resources: Path, vm_id: int) -> "BootMemory":
        resolved = validate.read_zvisor(resources)
        for vm in resolved.vms:
            if vm.id == vm_id:
                return cls(vm.boot_memory.gpa, vm.boot_memory.size, resolved.arch, vm.memory)
        raise ValueError(f"VM {vm_id} does not exist in {resources}")

    def check_runtime(self, segment: Segment) -> None:
        start, size = segment["p_vaddr"], segment["p_memsz"]
        if size == 0:
            return
        check_range(start, size, "PT_LOAD runtime range")
        flags = segment["p_flags"]
        required = (
            "r" + ("w" if flags & P_FLAGS.PF_W else "") + ("x" if flags & P_FLAGS.PF_X else "")
        )
        if self.windows:
            if not any(
                window.gpa <= start
                and start + size <= window.gpa + window.size
                and set(required) <= set(window.permissions)
                for window in self.windows
            ):
                raise ValueError("PT_LOAD runtime range or permissions exceed assigned VM RAM")
        elif not (self.gpa <= start and start + size <= self.gpa + self.size):
            raise ValueError("PT_LOAD runtime range exceeds boot RAM")


def _compare_bytes(
    elf: BinaryIO, binary: BinaryIO, offset: int, size: int, *, padding: bool = False
) -> None:
    # objcopy fills the gaps between allocated sections with one byte value.
    fill = None
    while size:
        count = min(size, 65536)
        expected, actual = elf.read(count), binary.read(count)
        if len(actual) != count or len(expected) != count:
            raise ValueError(f"truncated file at BIN offset {offset:#x}")
        if expected != actual:
            if fill is None:
                fill = actual[:1]
            if not padding or actual != fill * count:
                raise ValueError(f"BIN differs from PT_LOAD bytes at BIN offset {offset:#x}")
        size -= count
        offset += count


def _check_segment_bytes(
    elf: ELFFile,
    segment: Segment,
    binary: BinaryIO,
    boot_gpa: int,
    entry: int,
    entry_instruction_size: int,
) -> None:
    start = segment["p_offset"]
    end = start + segment["p_filesz"]
    base = segment["p_paddr"] - boot_gpa
    sections = sorted(
        (section["sh_offset"], section["sh_offset"] + section["sh_size"])
        for section in elf.iter_sections()
        if section["sh_flags"] & SH_FLAGS.SHF_ALLOC
        and section["sh_type"] != "SHT_NOBITS"
        and section["sh_size"]
        and segment.section_in_segment(section)
    )
    elf.stream.seek(start)
    binary.seek(base)
    position = start
    for first, last in sections:
        if first > position:
            _compare_bytes(
                elf.stream,
                binary,
                base + position - start,
                first - position,
                padding=position != start,
            )
            position = first
        if last > position:
            _compare_bytes(elf.stream, binary, base + position - start, last - position)
            position = last
    _compare_bytes(elf.stream, binary, base + position - start, end - position)

    if segment["p_flags"] & P_FLAGS.PF_X and segment["p_vaddr"] <= entry < (
        segment["p_vaddr"] + segment["p_filesz"]
    ):
        entry_offset = entry - segment["p_vaddr"]
        elf.stream.seek(start + entry_offset)
        binary.seek(base + entry_offset)
        _compare_bytes(elf.stream, binary, base + entry_offset, entry_instruction_size)


def _is_unallocated_header_segment(elf: ELFFile, segment: Segment, entry: int) -> bool:
    """Identify read-only ELF header PT_LOAD segments that objcopy never copies."""
    if elf.num_sections() == 0 or segment["p_flags"] != P_FLAGS.PF_R:
        return False
    if segment["p_vaddr"] <= entry < segment["p_vaddr"] + segment["p_memsz"]:
        return False
    return not any(
        (section["sh_flags"] & SH_FLAGS.SHF_ALLOC)
        and section["sh_size"]
        and segment.section_in_segment(section)
        for section in elf.iter_sections()
    )


def _elf_entry(
    path: Path,
    boot: BootMemory,
    backend: arch.ArchBackend,
    bin_path: Path | None,
    bin_size: int,
) -> int:
    with path.open("rb") as stream, bin_path.open("rb") if bin_path else nullcontext() as binary:
        elf = ELFFile(stream)
        if elf["e_machine"] != backend.elf_machine:
            raise ValueError(f"expected an {backend.elf_machine_label} ELF")
        entry = elf["e_entry"]
        if entry % backend.entry_alignment:
            raise ValueError(f"ELF entry {entry:#x} is not {backend.entry_alignment}-byte aligned")
        file_length = path.stat().st_size
        boot_end = boot.gpa + boot.size
        image_start, image_end = boot_end, boot.gpa
        executable = False
        for segment in elf.iter_segments(type="PT_LOAD"):
            if _is_unallocated_header_segment(elf, segment, entry):
                continue
            physical, virtual = segment["p_paddr"], segment["p_vaddr"]
            file_size, memory_size = segment["p_filesz"], segment["p_memsz"]
            if file_size > memory_size or physical + memory_size > UINT64_MAX + 1:
                raise ValueError("invalid PT_LOAD segment size")
            boot.check_runtime(segment)
            if not file_size:
                continue
            if segment["p_offset"] + file_size > file_length:
                raise ValueError("PT_LOAD segment exceeds ELF file size")
            if not boot.gpa <= physical < physical + file_size <= boot_end:
                raise ValueError(f"PT_LOAD load range at {physical:#x} is outside boot RAM")
            image_start = min(image_start, physical)
            image_end = max(image_end, physical + file_size)
            if segment["p_flags"] & P_FLAGS.PF_X and virtual <= entry < virtual + file_size:
                # The Guest starts from the loaded bytes before it can relocate anything.
                if virtual != physical:
                    raise ValueError("entry segment virtual address does not match load address")
                if entry + backend.entry_instruction_size > virtual + file_size:
                    raise ValueError(
                        f"ELF entry {entry:#x} has fewer than {backend.entry_instruction_size} "
                        "file-backed bytes"
                    )
                executable = True
            if binary is not None:
                if physical + file_size > boot.gpa + bin_size:
                    raise ValueError("BIN length does not cover the ELF load range")
                _check_segment_bytes(
                    elf, segment, binary, boot.gpa, entry, backend.entry_instruction_size
                )

    if not executable:
        raise ValueError(f"ELF entry {entry:#x} is outside every executable PT_LOAD segment")
    if image_start != boot.gpa:
        raise ValueError(f"ELF load address {image_start:#x} does not match boot GPA {boot.gpa:#x}")
    if bin_path is not None and bin_size != image_end - image_start:
        raise ValueError("BIN length differs from the ELF load range")
    return entry


def _bin_entry(boot: BootMemory, backend: arch.ArchBackend, offset: int, bin_size: int) -> int:
    entry = boot.gpa + offset
    if entry > UINT64_MAX:
        raise ValueError(f"entry offset {offset:#x} overflows boot GPA {boot.gpa:#x}")
    if entry % backend.entry_alignment:
        raise ValueError(f"entry GPA {entry:#x} is not {backend.entry_alignment}-byte aligned")
    if offset + backend.entry_instruction_size > bin_size:
        raise ValueError(f"entry offset {offset:#x} leaves no complete instruction in the BIN")
    return entry


def uint64(value: str) -> int:
    number = int(value, 0)
    if not 0 <= number <= UINT64_MAX:
        raise argparse.ArgumentTypeError(f"{value} is outside the uint64 range")
    return number


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Check a Guest image against its boot RAM and export its entry GPA and "
        "boot arguments as absolute symbols.",
        allow_abbrev=False,
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--zvisor", type=Path, help="Resolved Host VM resources (zvisor.json)")
    mode.add_argument("--boot-gpa", type=uint64, help="Boot RAM address of a direct contract")
    parser.add_argument("--vm-id", type=uint64, help="VM whose boot RAM loads the image")
    parser.add_argument("--boot-size", type=uint64, help="Boot RAM size of a direct contract")
    parser.add_argument("--symbol-prefix", help="Symbol prefix of a direct contract")
    parser.add_argument(
        "--arch",
        choices=sorted(arch.ARCH_BACKENDS),
        help="Target architecture of a direct contract",
    )
    parser.add_argument("--elf", type=Path, help="Guest ELF")
    parser.add_argument("--bin", type=Path, help="Embedded Guest binary")
    parser.add_argument("--entry-offset", type=uint64, help="Entry offset of a BIN-only image")
    parser.add_argument("--boot-args", nargs="+", type=uint64, default=[], metavar="ARG")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args(argv)

    if args.zvisor is not None:
        if (
            args.vm_id is None
            or args.boot_size is not None
            or args.symbol_prefix is not None
            or args.arch is not None
        ):
            parser.error(
                "--zvisor requires --vm-id and derives the boot size, arch, and symbol prefix"
            )
        prefix = f"zvisor_vm{args.vm_id}_payload"
    else:
        if args.boot_size is None or args.elf is None or args.vm_id is not None:
            parser.error("--boot-gpa requires --boot-size and --elf and excludes --vm-id")
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", args.symbol_prefix or ""):
            parser.error("--symbol-prefix must be a valid C identifier")
        prefix = args.symbol_prefix
    if args.elf is None and args.bin is None:
        parser.error("provide --elf or --bin")
    if args.entry_offset is not None and args.elf is not None:
        parser.error("--entry-offset requires a BIN-only image")
    if len(args.boot_args) > 4:
        parser.error("--boot-args accepts up to four uint64 values")

    try:
        if args.zvisor is not None:
            boot = BootMemory.for_vm(args.zvisor, args.vm_id)
        else:
            check_range(args.boot_gpa, args.boot_size, "boot RAM")
            arch_name = args.arch or arch.default_arch().name
            boot = BootMemory(args.boot_gpa, args.boot_size, arch_name)
        backend = arch.get_arch(boot.arch)
        bin_size = 0
        if args.bin is not None:
            bin_size = args.bin.stat().st_size
            if not 0 < bin_size <= boot.size:
                raise ValueError(f"BIN size {bin_size:#x} is empty or exceeds boot RAM")
        if args.elf is not None:
            entry = _elf_entry(args.elf, boot, backend, args.bin, bin_size)
        else:
            entry = _bin_entry(boot, backend, args.entry_offset or 0, bin_size)

        boot_args = [*args.boot_args, *[0] * (4 - len(args.boot_args))]
        symbols = {"entry_gpa": entry} | {
            f"boot_arg{index}": value for index, value in enumerate(boot_args)
        }
        source = "/* Generated by gen_image_entry.py; do not edit. */\n" + "".join(
            f".global {prefix}_{name}\n.set {prefix}_{name}, {value:#x}\n"
            for name, value in symbols.items()
        )
        write_if_changed(args.output, source)
    except (ELFError, OSError, ValueError, ZvisorError) as error:
        print(f"error: {prefix} ({args.elf or args.bin}): {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
