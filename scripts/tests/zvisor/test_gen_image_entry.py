# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import struct
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
GENERATOR = REPO / "scripts/zvisor/image/gen_image_entry.py"
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))

import validate  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import edtlib  # noqa: E402
from extract import input_from_edt  # noqa: E402

GPA = 0x40000000
CODE = bytes.fromhex("1f 20 03 d5 c0 03 5f d6")  # AArch64 nop; ret
DATA = b"Guest data"
# CODE and DATA at their load offsets, as objcopy -O binary lays them out.
IMAGE = CODE.ljust(16, b"\0") + DATA


def write_resources(directory, ids=(0, 7)):
    """Resolve isolated boot windows and a shared non-executable data page for each VM ID."""
    source = """/dts-v1/;
    / {
        #address-cells = <1>; #size-cells = <1>;
        cpus { #address-cells = <1>; #size-cells = <0>; timebase-frequency = <62500000>; };
        reserved-memory {
            #address-cells = <1>; #size-cells = <1>; ranges;
            data: memory@49000000 { reg = <0x49000000 0x1000>; no-map; };
        };
        zvisor { compatible = "zephyr,zvisor"; #address-cells = <1>; #size-cells = <0>; };
    };
    """
    for cpu, vm_id in enumerate(ids):
        hpa = 0x48000000 + 0x2000 * cpu
        source += f'''
        &{{/cpus}} {{ cpu{cpu}: cpu@{cpu:x} {{
            compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <{cpu}>;
        }}; }};
        &{{/reserved-memory}} {{ ram{cpu}: memory@{hpa:x} {{
            reg = <{hpa:#x} 0x2000>; no-map;
        }}; }};
        &{{/zvisor}} {{ vm@{vm_id:x} {{
            compatible = "zephyr,zvisor-vm"; reg = <{vm_id}>;
            #address-cells = <1>; #size-cells = <1>;
            zephyr,zvisor-vcpus = <&vcpu{cpu} &cpu{cpu}>;
            zephyr,zvisor-boot-cpu = <0>;
            zephyr,zvisor-memory = <&boot{cpu} &ram{cpu}>, <&data{cpu} &data>;
            config {{ zephyr,sram = <&boot{cpu}>; }};
            cpus {{
                #address-cells = <1>; #size-cells = <0>; timebase-frequency = <62500000>;
                vcpu{cpu}: cpu@0 {{
                    compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <0>;
                    status = "reserved";
                }};
            }};
            boot{cpu}: memory@40000000 {{
                compatible = "mmio-sram"; device_type = "memory";
                reg = <0x40000000 0x2000>; status = "reserved";
            }};
            data{cpu}: memory@50000000 {{
                compatible = "mmio-sram"; device_type = "memory";
                reg = <0x50000000 0x1000>; status = "reserved";
            }};
        }}; }};
        '''
    path = directory / "host.dts"
    path.write_text(source, encoding="utf-8")
    edt = edtlib.EDT(str(path), [str(REPO / "dts/bindings")])
    resources = validate.resolve(input_from_edt(edt), edt, {"CONFIG_ARM64": "y"})
    path = directory / "zvisor.json"
    zvisorlib.write_zvisor(resources, path)
    return path


@pytest.fixture(scope="module")
def resources(tmp_path_factory):
    return write_resources(tmp_path_factory.mktemp("resources"))


def _elf_header(machine, entry, phnum, shoff=0, shnum=0):
    ident = b"\x7fELF\x02\x01\x01".ljust(16, b"\0")
    return struct.pack(
        "<16sHHIQQQIHHHHHH",
        ident,
        2,
        machine,
        1,
        entry,
        64,
        shoff,
        0,
        64,
        56,
        phnum,
        64,
        shnum,
        shnum - 1 if shnum else 0,
    )


def _segment(flags, offset, virtual, load, file_size, memory_size):
    return struct.pack("<IIQQQQQQ", 1, flags, offset, virtual, load, file_size, memory_size, 4)


def write_elf(
    path,
    *,
    machine=183,
    entry=GPA + 4,
    load=GPA,
    virtual=GPA,
    data_addr=0x50000000,
    flags=4,
    data_load=GPA + 16,
    data_size=None,
):
    """Write a sectionless executable: code at the boot GPA, data relocated elsewhere."""
    data_size = len(DATA) if data_size is None else data_size
    header = _elf_header(machine, entry, 2)
    code = _segment(5, 0x100, virtual, load, len(CODE), len(CODE))
    data = _segment(flags, 0x108, data_addr, data_load, data_size, 0x1000)
    path.write_bytes((header + code + data).ljust(0x100, b"\0") + CODE + DATA)


def write_sectioned_elf(path, gap=bytes(8)):
    """Write one PT_LOAD holding .text and .rodata with <gap> between the two sections."""
    names = b"\0.text\0.rodata\0.shstrtab\0"
    body = CODE + gap + DATA
    names_offset = 0x100 + len(body)
    shoff = (names_offset + len(names) + 7) & ~7
    sections = [
        bytes(64),
        struct.pack("<IIQQQQIIQQ", 1, 1, 6, GPA, 0x100, len(CODE), 0, 0, 4, 0),
        struct.pack("<IIQQQQIIQQ", 7, 1, 2, GPA + 16, 0x110, len(DATA), 0, 0, 1, 0),
        struct.pack("<IIQQQQIIQQ", 15, 3, 0, 0, names_offset, len(names), 0, 0, 1, 0),
    ]
    header = _elf_header(183, GPA + 4, 1, shoff, len(sections))
    segment = _segment(5, 0x100, GPA, GPA, len(body), len(body))
    content = (header + segment).ljust(0x100, b"\0") + body + names
    path.write_bytes(content.ljust(shoff, b"\0") + b"".join(sections))


def run_entry(output, *args):
    return subprocess.run(
        [sys.executable, GENERATOR, "--output", output, *map(str, args)],
        capture_output=True,
        text=True,
        check=False,
    )


def symbols(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    return {
        line.split()[1].rstrip(","): int(line.split()[2], 0)
        for line in lines
        if line.startswith(".set ")
    }


DIRECT = ("--boot-gpa", hex(GPA), "--boot-size", "0x2000", "--symbol-prefix", "guest")


@pytest.mark.parametrize("direct", [True, False])
@pytest.mark.parametrize("use_bin", [True, False])
def test_elf_entry_and_boot_args(tmp_path, resources, direct, use_bin):
    elf, binary, out = (tmp_path / name for name in ("image.elf", "image.bin", "entry.S"))
    write_elf(elf, data_addr=GPA + 0x1000 if direct else 0x50000000)
    binary.write_bytes(CODE.ljust(16, b"\xff") + DATA)
    contract = DIRECT if direct else ("--zvisor", resources, "--vm-id", 7)
    pair = ("--bin", binary) if use_bin else ()
    result = run_entry(out, *contract, "--elf", elf, *pair, "--boot-args", 0, "0xffffffffffffffff")
    assert result.returncode == 0, result.stderr
    prefix = "guest" if direct else "zvisor_vm7_payload"
    source = out.read_text(encoding="utf-8")
    for name, value in (
        ("entry_gpa", GPA + 4),
        ("boot_arg0", 0),
        ("boot_arg1", 2**64 - 1),
        ("boot_arg2", 0),
        ("boot_arg3", 0),
    ):
        assert f".global {prefix}_{name}\n.set {prefix}_{name}, {value:#x}\n" in source


@pytest.mark.parametrize(
    ("options", "error"),
    [
        ({"machine": 40}, "AArch64"),
        ({"entry": GPA + 2}, "4-byte aligned"),
        ({"entry": GPA + 8}, "executable PT_LOAD"),
        ({"entry": 0x50000000}, "executable PT_LOAD"),
        ({"virtual": GPA + 4}, "does not match load address"),
        ({"load": GPA - 4}, "outside boot RAM"),
        ({"data_load": GPA + 0x2000}, "outside boot RAM"),
        ({"data_addr": 0x50000000}, "exceeds boot RAM"),
        ({"data_size": 128}, "exceeds ELF file size"),
        ({"data_size": 0x2000}, "invalid PT_LOAD"),
    ],
)
def test_invalid_elf(tmp_path, options, error):
    elf, out = tmp_path / "guest.elf", tmp_path / "entry.S"
    write_elf(elf, **{"data_addr": GPA + 0x1000, **options})
    result = run_entry(out, *DIRECT, "--elf", elf)
    assert result.returncode != 0 and error in result.stderr
    assert not out.exists()


@pytest.mark.parametrize("options", [{"flags": 5}, {"data_addr": 0x50001000}])
def test_vm_checks_runtime_address_and_permissions(tmp_path, resources, options):
    elf = tmp_path / "guest.elf"
    write_elf(elf, **options)
    result = run_entry(tmp_path / "entry.S", "--zvisor", resources, "--vm-id", 0, "--elf", elf)
    assert result.returncode != 0 and "assigned VM RAM" in result.stderr


def test_unknown_vm_is_rejected(tmp_path, resources):
    elf = tmp_path / "guest.elf"
    write_elf(elf)
    result = run_entry(tmp_path / "entry.S", "--zvisor", resources, "--vm-id", 1, "--elf", elf)
    assert result.returncode != 0 and "VM 1 does not exist" in result.stderr


@pytest.mark.parametrize(
    ("content", "error"),
    [
        (b"", "BIN size"),
        (bytes(0x2001), "BIN size"),
        (CODE, "BIN length"),
        (IMAGE + b"\0", "BIN length"),
        (CODE[::-1].ljust(16, b"\0") + DATA, "PT_LOAD bytes"),
        (CODE.ljust(16, b"\0") + DATA[::-1], "PT_LOAD bytes"),
        # A converter packed the data at its file offset instead of its load address.
        ((CODE + DATA).ljust(16 + len(DATA), b"\0"), "PT_LOAD bytes"),
    ],
)
def test_elf_bin_must_be_a_matching_pair(tmp_path, content, error):
    elf, binary, out = (tmp_path / name for name in ("guest.elf", "guest.bin", "entry.S"))
    write_elf(elf, data_addr=GPA + 0x1000)
    binary.write_bytes(content)
    result = run_entry(out, *DIRECT, "--elf", elf, "--bin", binary)
    assert result.returncode != 0 and error in result.stderr
    assert not out.exists()


@pytest.mark.parametrize(
    ("gap", "error"),
    [
        (bytes(8), None),
        # objcopy --gap-fill writes one byte value between allocated sections.
        (b"\xff" * 8, None),
        (bytes(range(1, 9)), "PT_LOAD bytes"),
    ],
)
def test_bin_may_fill_gaps_between_sections(tmp_path, gap, error):
    elf, binary, out = (tmp_path / name for name in ("guest.elf", "guest.bin", "entry.S"))
    write_sectioned_elf(elf)
    binary.write_bytes(CODE + gap + DATA)
    result = run_entry(out, *DIRECT, "--elf", elf, "--bin", binary)
    if error is None:
        assert result.returncode == 0, result.stderr
        assert symbols(out)["guest_entry_gpa"] == GPA + 4
    else:
        assert result.returncode != 0 and error in result.stderr


def test_sections_are_compared_exactly(tmp_path):
    elf, binary, out = (tmp_path / name for name in ("guest.elf", "guest.bin", "entry.S"))
    write_sectioned_elf(elf)
    binary.write_bytes(CODE + bytes(8) + DATA[:-1] + b"\xff")
    result = run_entry(out, *DIRECT, "--elf", elf, "--bin", binary)
    assert result.returncode != 0 and "PT_LOAD bytes" in result.stderr


@pytest.mark.parametrize("offset", [None, 4])
def test_raw_binary_entry(tmp_path, resources, offset):
    binary, out = tmp_path / "guest.bin", tmp_path / "entry.S"
    binary.write_bytes(CODE)
    options = ("--entry-offset", offset, "--boot-args", 1, 2, 3, 4) if offset else ()
    result = run_entry(out, "--zvisor", resources, "--vm-id", 0, "--bin", binary, *options)
    assert result.returncode == 0, result.stderr
    values = symbols(out)
    assert values["zvisor_vm0_payload_entry_gpa"] == GPA + (offset or 0)
    for i in range(4):
        assert values[f"zvisor_vm0_payload_boot_arg{i}"] == (i + 1 if offset else 0)


@pytest.mark.parametrize(
    ("size", "args", "error"),
    [
        (0, (), "BIN size"),
        (0x2001, (), "BIN size"),
        (7, ("--entry-offset", 4), "no complete instruction"),
        (8, ("--entry-offset", 2), "not 4-byte aligned"),
        (8, ("--entry-offset", -4), "uint64"),
        (8, ("--entry-offset", hex(2**64 - 4)), "overflows boot GPA"),
        (8, ("--boot-args", 1, 2, 3, 4, 5), "four"),
        (8, ("--boot-args", 2**64), "uint64"),
    ],
)
def test_rejects_invalid_raw_binary(tmp_path, resources, size, args, error):
    binary, out = tmp_path / "guest.bin", tmp_path / "entry.S"
    binary.write_bytes(bytes(size))
    result = run_entry(out, "--zvisor", resources, "--vm-id", 7, "--bin", binary, *args)
    assert result.returncode != 0 and error in result.stderr
    assert not out.exists()


@pytest.mark.parametrize(
    ("args", "error"),
    [
        (("--zvisor", "host.json", "--bin", "guest.bin"), "--vm-id"),
        (("--zvisor", "host.json", "--vm-id", 0, "--boot-size", 8), "derives the boot size"),
        (("--boot-gpa", 0, "--boot-size", 8, "--bin", "guest.bin"), "--elf"),
        ((*DIRECT, "--elf", "guest.elf", "--vm-id", 0), "excludes --vm-id"),
        ((*DIRECT, "--elf", "guest.elf", "--entry-offset", 0), "BIN-only"),
        ((*DIRECT, "--elf", "guest.elf", "--symbol-prefix", "a-b"), "C identifier"),
        ((*DIRECT, "--elf", "guest.elf", "--boot-size", 0), "empty or overflowing"),
        ((*DIRECT, "--elf", "guest.elf", "--boot-gpa", hex(2**64 - 4)), "overflowing"),
    ],
)
def test_contract_arguments(tmp_path, args, error):
    result = run_entry(tmp_path / "entry.S", *args)
    assert result.returncode != 0 and error in result.stderr


def test_unchanged_output_keeps_its_timestamp(tmp_path):
    elf, out = tmp_path / "guest.elf", tmp_path / "entry.S"
    write_elf(elf, data_addr=GPA + 0x1000)
    assert run_entry(out, *DIRECT, "--elf", elf).returncode == 0
    stamp = out.stat().st_mtime_ns
    assert run_entry(out, *DIRECT, "--elf", elf).returncode == 0
    assert out.stat().st_mtime_ns == stamp


def test_ignores_lld_unallocated_header_segment(tmp_path):
    """Skip read-only ELF header PT_LOAD segments that carry no SHF_ALLOC sections."""
    elf, binary, out = (tmp_path / name for name in ("lld.elf", "lld.bin", "entry.S"))
    names = b"\0.text\0.shstrtab\0"
    names_offset = 0x100 + len(CODE)
    shoff = (names_offset + len(names) + 7) & ~7
    sections = [
        bytes(64),
        struct.pack("<IIQQQQIIQQ", 1, 1, 6, GPA, 0x100, len(CODE), 0, 0, 4, 0),
        struct.pack("<IIQQQQIIQQ", 7, 3, 0, 0, names_offset, len(names), 0, 0, 1, 0),
    ]
    header = _elf_header(183, GPA + 4, 2, shoff, len(sections))
    # LLD emits an RO PT_LOAD at 0x200000 covering only the ELF/program headers.
    elf_hdr_seg = _segment(4, 0, 0x200000, 0x200000, 0xB0, 0xB0)
    code_seg = _segment(5, 0x100, GPA, GPA, len(CODE), len(CODE))
    content = (header + elf_hdr_seg + code_seg).ljust(0x100, b"\0") + CODE + names
    elf.write_bytes(content.ljust(shoff, b"\0") + b"".join(sections))
    binary.write_bytes(CODE)

    result = run_entry(out, *DIRECT, "--elf", elf, "--bin", binary)
    assert result.returncode == 0, result.stderr
    assert symbols(out)["guest_entry_gpa"] == GPA + 4
