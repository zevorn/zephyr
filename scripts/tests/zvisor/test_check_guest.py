# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))

import check_guest  # noqa: E402 -- Exercise the shipped validator directly.
from devicetree import edtlib  # noqa: E402 -- Build real EDT nodes.


def test_guest_manifest_schema_version():
    assert check_guest.GUEST_MANIFEST_SCHEMA_VERSION == 2


def _chosen_edt(tmp_path, console=True):
    chosen = "zephyr,sram = &ram;"
    if console:
        chosen += " zephyr,console = &uart;"
    path = tmp_path / "chosen.dts"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "/dts-v1/;\n"
        "/ {\n"
        "    #address-cells = <1>;\n"
        "    #size-cells = <1>;\n"
        f"    chosen {{ {chosen} }};\n"
        "    cpus {\n"
        "        #address-cells = <1>;\n"
        "        #size-cells = <0>;\n"
        '        cpu@0 { compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <0>; };\n'
        "    };\n"
        "    ram: memory@40000000 { reg = <0x40000000 0x1000>; };\n"
        "    uart: serial@9000000 { };\n"
        "};\n",
        encoding="utf-8",
    )
    return edtlib.EDT(str(path), [str(REPO / "dts/bindings")], default_prop_types=True)


@pytest.mark.parametrize(("console", "error"), [(True, None), (False, "/chosen")])
def test_check_chosen_console(tmp_path, console, error):
    expected = _chosen_edt(tmp_path / "expected", console=True)
    actual = _chosen_edt(tmp_path / "actual", console=console)
    manifest = {
        "schema_version": 2,
        "memory": [{"path": "/memory@40000000", "gpa": 0x40000000, "size": 0x1000}],
        "devices": [],
        "passthrough": [],
        "vcpus": [0],
        "arch": "arm64",
    }
    if error is None:
        check_guest.check(actual, manifest, expected)
    else:
        with pytest.raises(ValueError, match=error):
            check_guest.check(actual, manifest, expected)


def test_check_guest_ignores_explicit_okay_status_and_rejects_extra_interrupt_node(tmp_path):
    base = (
        "/dts-v1/;\n"
        "/ {\n"
        "    #address-cells = <1>;\n"
        "    #size-cells = <1>;\n"
        '    compatible = "zephyr,zvisor-vm-guest";\n'
        "    chosen { zephyr,sram = &ram; };\n"
        "    cpus {\n"
        "        #address-cells = <1>;\n"
        "        #size-cells = <0>;\n"
        '        cpu@0 { compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <0>; };\n'
        "    };\n"
        "    gic: interrupt-controller@8000000 {\n"
        '        compatible = "arm,gic-v3", "arm,gic";\n'
        "        reg = <0x8000000 0x10000>, <0x80a0000 0x20000>;\n"
        "        interrupt-controller;\n"
        "        #interrupt-cells = <4>;\n"
        "    };\n"
        "    timer {\n"
        '        compatible = "arm,armv8-timer";\n'
        "        interrupt-parent = <&gic>;\n"
        "        interrupts = <1 13 2 160>, <1 14 2 160>, <1 11 2 160>, <1 10 2 160>;\n"
        "    };\n"
        '    ram: memory@40000000 { compatible = "mmio-sram"; reg = <0x40000000 0x1000>; };\n'
        "};\n"
    )
    expected_dts = tmp_path / "expected.dts"
    expected_dts.write_text(base, encoding="utf-8")
    okay_dts = tmp_path / "okay.dts"
    okay_dts.write_text(base.replace("/ {\n", '/ {\n    status = "okay";\n'), encoding="utf-8")
    extra_timer_dts = tmp_path / "extra_timer.dts"
    extra_timer_dts.write_text(
        base[:-3]
        + '    extra-timer { compatible = "arm,armv8-timer"; interrupt-parent = <&gic>; '
        + "interrupts = <1 12 2 160>, <1 14 2 160>, <1 11 2 160>, <1 10 2 160>; };\n};\n",
        encoding="utf-8",
    )
    extra_psci_dts = tmp_path / "extra_psci.dts"
    extra_psci_dts.write_text(
        base[:-3] + '    psci { compatible = "arm,psci-1.1"; method = "hvc"; };\n};\n',
        encoding="utf-8",
    )
    extra_chosen_dts = tmp_path / "extra_chosen.dts"
    extra_chosen_dts.write_text(
        base.replace(
            "chosen { zephyr,sram = &ram; };",
            "chosen { zephyr,sram = &ram; zephyr,flash = &ram; };",
        ),
        encoding="utf-8",
    )
    bindings = [str(REPO / "dts/bindings")]
    expected_edt = edtlib.EDT(str(expected_dts), bindings)
    okay_edt = edtlib.EDT(str(okay_dts), bindings)
    extra_edt = edtlib.EDT(str(extra_timer_dts), bindings)
    extra_psci_edt = edtlib.EDT(str(extra_psci_dts), bindings)
    extra_chosen_edt = edtlib.EDT(str(extra_chosen_dts), bindings)
    manifest = {
        "schema_version": 2,
        "memory": [{"path": "/memory@40000000", "gpa": 0x40000000, "size": 0x1000}],
        "devices": [
            {
                "path": "/interrupt-controller@8000000",
                "model": "arm,gic-v3",
                "registers": [[0x8000000, 0x10000], [0x80A0000, 0x20000]],
            },
            {"path": "/timer", "model": "arm,armv8-timer", "registers": []},
        ],
        "passthrough": [],
        "vcpus": [0],
        "arch": "arm64",
    }
    check_guest.check(okay_edt, manifest, expected_edt)
    with pytest.raises(ValueError, match="unassigned hardware node /extra-timer"):
        check_guest.check(extra_edt, manifest, expected_edt)
    with pytest.raises(ValueError, match="unassigned hardware node /psci"):
        check_guest.check(extra_psci_edt, manifest, expected_edt)
    with pytest.raises(ValueError, match="/chosen differs"):
        check_guest.check(extra_chosen_edt, manifest, expected_edt)
