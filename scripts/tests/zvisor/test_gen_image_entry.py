# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import json
import struct
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
GEN_IMAGE_INFO = REPO / "scripts/build/gen_image_info.py"
GEN_ENTRY = REPO / "cmake/modules/zvisor_gen_entry.cmake"
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))

import split  # noqa: E402
import validate  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import dtlib, edtlib  # noqa: E402

GPA = 0x40000000
CODE = bytes.fromhex("1f 20 03 d5 c0 03 5f d6")  # AArch64 nop; ret
DATA = b"Guest data"
IMAGE = CODE.ljust(16, b"\0") + DATA
DIRECT = {"BOOT_GPA": hex(GPA), "BOOT_SIZE": "0x2000", "SYMBOL_PREFIX": "guest"}


def write_resources(directory, ids=(0, 7)):
    """Resolve isolated boot windows and a shared non executable data page for each VM ID."""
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
                }};
            }};
            boot{cpu}: memory@40000000 {{
                compatible = "mmio-sram"; device_type = "memory";
                reg = <0x40000000 0x2000>;
            }};
            data{cpu}: memory@50000000 {{
                compatible = "mmio-sram"; device_type = "memory";
                reg = <0x50000000 0x1000>;
            }};
        }}; }};
        '''
    path = directory / "host.dts"
    path.write_text(source, encoding="utf-8")
    bindings = [str(REPO / "dts/bindings")]
    dt = dtlib.DT(str(path))
    vm_input = split.split_dt(dt, bindings)
    edt = edtlib.EDT(str(path), bindings, dt=dt)
    resources = validate.resolve(vm_input, edt)
    out = directory / "zvisor.json"
    zvisorlib.write_zvisor(resources, out)
    return out


@pytest.fixture(scope="module")
def resources(tmp_path_factory):
    return write_resources(tmp_path_factory.mktemp("resources"))


def write_elf(
    path,
    *,
    machine=183,
    entry=GPA + 4,
    load=GPA,
    virtual=GPA,
    code_flags=5,
    data_addr=0x50000000,
    flags=4,
    data_load=GPA + 16,
    data_size=None,
    data_memsz=0x1000,
):
    data_size = len(DATA) if data_size is None else data_size
    ident = b"\x7fELF\x02\x01\x01".ljust(16, b"\0")
    header = struct.pack(
        "<16sHHIQQQIHHHHHH", ident, 2, machine, 1, entry, 64, 0, 0, 64, 56, 2, 64, 0, 0
    )
    code = struct.pack("<IIQQQQQQ", 1, code_flags, 0x100, virtual, load, len(CODE), len(CODE), 4)
    data = struct.pack("<IIQQQQQQ", 1, flags, 0x108, data_addr, data_load, data_size, data_memsz, 4)
    path.write_bytes((header + code + data).ljust(0x100, b"\0") + CODE + DATA)


def write_info_header(elf_path, header_path):
    header_path.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        [
            sys.executable,
            str(GEN_IMAGE_INFO),
            "--elf-file",
            str(elf_path),
            "--header-file",
            str(header_path),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    return header_path


def run_entry(output, **params):
    args = [f"-D{key}={value}" for key, value in params.items()]
    return subprocess.run(
        ["cmake", f"-DOUTPUT={output}", *args, "-P", str(GEN_ENTRY)],
        capture_output=True,
        text=True,
        check=False,
    )


def _run_elf(tmp_path, *, elf_kw=None, binary_bytes=IMAGE, contract=None, name="entry.S"):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / name
    write_elf(elf, **(elf_kw or {}))
    write_info_header(elf, info)
    binary.write_bytes(binary_bytes)
    params = DIRECT if contract is None else contract
    return out, run_entry(out, **params, INFO_HEADER=info, BIN=binary)


def messages(result):
    return " ".join(result.stderr.split())


def symbols(path):
    return {
        line.split()[1].rstrip(","): int(line.split()[2], 0)
        for line in path.read_text(encoding="utf-8").splitlines()
        if line.startswith(".set ")
    }


@pytest.mark.parametrize("direct", [True, False])
def test_entry_boot_args_and_timestamp(tmp_path, resources, direct):
    contract = DIRECT if direct else {"ZVISOR_JSON": resources, "VM_ID": 7}
    out, res = _run_elf(
        tmp_path,
        elf_kw={"data_addr": GPA + 0x1000 if direct else 0x50000000},
        contract={**contract, "BOOT_ARGS": "0,0xffffffffffffffff"},
    )
    assert res.returncode == 0, res.stderr
    prefix = "guest" if direct else "zvisor_vm7_payload"
    assert symbols(out) == {
        f"{prefix}_entry_gpa": GPA + 4,
        f"{prefix}_boot_arg0": 0,
        f"{prefix}_boot_arg1": 2**64 - 1,
        f"{prefix}_boot_arg2": 0,
        f"{prefix}_boot_arg3": 0,
    }
    stamp = out.stat().st_mtime_ns
    assert (
        run_entry(
            out,
            **contract,
            BOOT_ARGS="0,0xffffffffffffffff",
            INFO_HEADER=tmp_path / "zephyr_image_info.h",
            BIN=tmp_path / "guest.bin",
        ).returncode
        == 0
    )
    assert out.stat().st_mtime_ns == stamp


@pytest.mark.parametrize(
    ("options", "error"),
    [
        ({"entry": GPA + 8}, "executable PT_LOAD"),
        ({"entry": 0x50000000}, "executable PT_LOAD"),
        ({"code_flags": 4}, "executable PT_LOAD"),
        ({"virtual": GPA + 4}, "does not match load address"),
        ({"load": GPA - 4}, "outside boot RAM"),
        ({"load": GPA + 4, "virtual": GPA + 4}, "does not match boot GPA"),
        ({"data_load": GPA + 0x2000}, "outside boot RAM"),
        ({"data_addr": 0x50000000}, "exceeds boot RAM"),
        ({"data_memsz": 0x2000}, "exceeds boot RAM"),
        ({"data_size": 0x2000}, "invalid PT_LOAD"),
    ],
)
def test_invalid_image_info(tmp_path, options, error):
    out, result = _run_elf(tmp_path, elf_kw={"data_addr": GPA + 0x1000, **options})
    assert result.returncode != 0 and error in messages(result)
    assert not out.exists()


@pytest.mark.parametrize(
    ("vm_id", "options", "error"),
    [
        (0, {"flags": 5}, "assigned VM RAM"),
        (0, {"data_addr": 0x50001000}, "assigned VM RAM"),
        (1, {}, "VM 1 does not exist"),
    ],
)
def test_vm_contract_rejects_bad_vm_or_segment(tmp_path, resources, vm_id, options, error):
    _, result = _run_elf(
        tmp_path, elf_kw=options, contract={"ZVISOR_JSON": resources, "VM_ID": vm_id}
    )
    assert result.returncode != 0 and error in messages(result)


@pytest.mark.parametrize(
    ("content", "error"),
    [
        (b"", "BIN size"),
        (bytes(0x2001), "BIN size"),
        (CODE, "BIN length"),
        (IMAGE + b"\0", "BIN length"),
    ],
)
def test_bin_size_must_match_load_range(tmp_path, content, error):
    out, result = _run_elf(tmp_path, elf_kw={"data_addr": GPA + 0x1000}, binary_bytes=content)
    assert result.returncode != 0 and error in messages(result)
    assert not out.exists()


@pytest.mark.parametrize(
    ("params", "error"),
    [
        ({"ZVISOR_JSON": "host.json"}, "requires VM_ID"),
        ({"ZVISOR_JSON": "host.json", "VM_ID": 0, "BOOT_SIZE": 8}, "excludes BOOT_GPA"),
        ({"BOOT_GPA": 0, "BOOT_SIZE": 8}, "requires BOOT_GPA, BOOT_SIZE, and SYMBOL_PREFIX"),
        ({**DIRECT, "VM_ID": 0}, "excludes VM_ID"),
        ({**DIRECT, "SYMBOL_PREFIX": "a-b"}, "valid C identifier"),
        ({**DIRECT, "BOOT_SIZE": 0}, "empty or overflowing"),
        ({**DIRECT, "BOOT_GPA": hex(2**64 - 4)}, "empty or overflowing"),
        ({**DIRECT, "BOOT_ARGS": "1,2,3,4,5"}, "up to four"),
        ({**DIRECT, "BOOT_ARGS": str(2**64)}, "not a uint64"),
    ],
)
def test_contract_arguments(tmp_path, params, error):
    _, result = _run_elf(tmp_path, elf_kw={"data_addr": GPA + 0x1000}, contract=params)
    assert result.returncode != 0 and error in messages(result)


@pytest.mark.parametrize(
    ("base", "boot_size", "elf_kw", "binary_bytes", "expected_entry", "error"),
    [
        (
            (1 << 63) + 0x1000,
            "0x2000",
            {"data_size": 0, "data_memsz": 0},
            CODE,
            (1 << 63) + 0x1004,
            None,
        ),
        (
            (1 << 63) + 0x1000,
            "0x2000",
            {"virtual": (1 << 63) + 0x1001, "data_size": 0, "data_memsz": 0},
            CODE,
            None,
            "does not match load address",
        ),
        (
            (1 << 63) + 0x1000,
            "0x2000",
            {"entry": (1 << 63) + 0x1001, "data_size": 0, "data_memsz": 0},
            CODE,
            None,
            "not 4-byte aligned",
        ),
        (
            2**64 - 0x2000,
            "0x2000",
            {
                "data_addr": 2**64 - 0x2000 + 8,
                "data_load": 2**64 - 0x2000 + 16,
                "data_memsz": 0x1FF8,
            },
            IMAGE,
            2**64 - 0x2000 + 4,
            None,
        ),
        (
            1000000000104,
            str(0x200000),
            {"entry": 1000000000104, "data_size": 0, "data_memsz": 0},
            CODE,
            1000000000104,
            None,
        ),
    ],
)
def test_64bit_and_relocated_addresses(
    tmp_path, base, boot_size, elf_kw, binary_bytes, expected_entry, error
):
    defaults = {
        "entry": base + 4,
        "load": base,
        "virtual": base,
        "data_addr": base + 0x1000,
        "data_load": base,
    }
    out, res = _run_elf(
        tmp_path,
        elf_kw={**defaults, **elf_kw},
        binary_bytes=binary_bytes,
        contract={"BOOT_GPA": str(base), "BOOT_SIZE": boot_size, "SYMBOL_PREFIX": "guest"},
    )
    if error:
        assert res.returncode != 0 and error in messages(res)
    else:
        assert res.returncode == 0, res.stderr
        assert symbols(out)["guest_entry_gpa"] == expected_entry


def test_rejects_malformed_metadata(tmp_path, resources):
    binary = tmp_path / "guest.bin"
    binary.write_bytes(CODE)

    for name, text, error in (
        (
            "bad_expr.h",
            f"#define SEGMENT_NUM 1\n#define IMAGE_ENTRY {hex(GPA)} + 4\n",
            "malformed macro definition",
        ),
        (
            "dup.h",
            f"#define SEGMENT_NUM 1\n#define IMAGE_ENTRY {hex(GPA)}\n"
            f"#define IMAGE_ENTRY {hex(GPA + 4)}\n",
            "duplicate definition",
        ),
        (
            "huge.h",
            f"#define SEGMENT_NUM 1000000000\n#define IMAGE_ENTRY {hex(GPA)}\n",
            "SEGMENT_NUM exceeds",
        ),
    ):
        hdr = tmp_path / name
        hdr.write_text(text, encoding="utf-8")
        res = run_entry(tmp_path / "entry.S", **DIRECT, INFO_HEADER=hdr, BIN=binary)
        assert res.returncode != 0 and error in messages(res)

    elf, info = tmp_path / "guest.elf", tmp_path / "info.h"
    write_elf(elf)
    write_info_header(elf, info)
    for mutate, error in (
        (lambda d: d.__setitem__("schema_version", 999), "unsupported ZVisor resource format"),
        (lambda d: d["vms"][0]["memory"][0].__setitem__("boot", "false"), "invalid field types"),
        (lambda d: d["vms"][0].__setitem__("id", "0"), "must be a number"),
    ):
        data = json.loads(resources.read_text(encoding="utf-8"))
        mutate(data)
        bad_json = tmp_path / "bad.json"
        bad_json.write_text(json.dumps(data), encoding="utf-8")
        res = run_entry(
            tmp_path / "entry.S", ZVISOR_JSON=bad_json, VM_ID=0, INFO_HEADER=info, BIN=binary
        )
        assert res.returncode != 0 and error in messages(res)


def test_non_loadable_and_bin_range_segments(tmp_path):
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    binary.write_bytes(CODE)

    # Segments with SEGMENT_LOADABLE 0 are ignored even when outside boot RAM.
    segments = [
        (0x200000, 0x200000, 0xB0, 0xB0, 4, 0),
        (GPA + 0x1000, GPA + 0x1000, 0, 0x100, 6, 1),
        (GPA, GPA, len(CODE), len(CODE), 5, 1),
    ]
    lines = [f"#define SEGMENT_NUM {len(segments)}", f"#define IMAGE_ENTRY {hex(GPA + 4)}"]
    for idx, (lma, vma, size, mem_size, flags, loadable) in enumerate(segments):
        lines += [
            f"#define SEGMENT_LMA_ADDRESS_{idx} {hex(lma)}",
            f"#define SEGMENT_VMA_ADDRESS_{idx} {hex(vma)}",
            f"#define SEGMENT_SIZE_{idx} {hex(size)}",
            f"#define SEGMENT_MEM_SIZE_{idx} {hex(mem_size)}",
            f"#define SEGMENT_FLAGS_{idx} {hex(flags)}",
            f"#define SEGMENT_LOADABLE_{idx} {loadable}",
        ]
    info.write_text("\n".join(lines) + "\n", encoding="utf-8")
    assert run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary).returncode == 0

    # SEGMENT_BIN_* overrides a header prefixed PT_LOAD and must lie inside its file range.
    base_bin = (
        "\n".join(
            [
                "#define SEGMENT_NUM 1",
                f"#define IMAGE_ENTRY {hex(GPA + 0x100)}",
                f"#define SEGMENT_LMA_ADDRESS_0 {hex(GPA)}",
                f"#define SEGMENT_VMA_ADDRESS_0 {hex(GPA)}",
                f"#define SEGMENT_SIZE_0 {hex(0x100 + len(CODE))}",
                f"#define SEGMENT_MEM_SIZE_0 {hex(0x100 + len(CODE))}",
                "#define SEGMENT_FLAGS_0 0x5",
                "#define SEGMENT_LOADABLE_0 1",
                f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA + 0x100)}",
                f"#define SEGMENT_BIN_SIZE_0 {hex(len(CODE))}",
            ]
        )
        + "\n"
    )
    info.write_text(base_bin, encoding="utf-8")
    res = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert res.returncode != 0 and "does not match boot GPA" in messages(res)

    shifted = base_bin.replace(
        f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA + 0x100)}",
        f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA)}",
    )
    info.write_text(
        shifted.replace(
            f"#define IMAGE_ENTRY {hex(GPA + 0x100)}", f"#define IMAGE_ENTRY {hex(GPA)}"
        ),
        encoding="utf-8",
    )
    assert run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary).returncode == 0
