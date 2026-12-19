# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))

import check_guest  # noqa: E402
import test_zvisorlib  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import edtlib  # noqa: E402


def guest_dts():
    return (
        "/dts-v1/;\n"
        "/ {\n"
        "    #address-cells = <1>;\n"
        "    #size-cells = <1>;\n"
        '    compatible = "zephyr,zvisor-vm-guest";\n'
        "    chosen { zephyr,sram = &ram; };\n"
        "    cpus {\n"
        "        #address-cells = <1>;\n"
        "        #size-cells = <0>;\n"
        "        timebase-frequency = <62500000>;\n"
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
        '    ram: memory@40000000 { compatible = "mmio-sram"; reg = <0x40000000 0x200000>; };\n'
        "};\n"
    )


@pytest.mark.parametrize(
    ("before", "after", "config", "error"),
    [
        ("<1 13 2 160>", "<1 13 2 128>", {}, None),
        ("<1 13 2 160>", "<1 12 2 160>", {}, "interrupts differ"),
        ("reg = <0>;", "reg = <1>;", {}, "CPUs"),
        ("", "", {"CONFIG_SMP": "y"}, "CONFIG_SMP"),
        ("", "", {"CONFIG_MP_MAX_NUM_CPUS": "2"}, "CONFIG_MP_MAX_NUM_CPUS"),
        ("", "", {"CONFIG_XIP": "y"}, "Guest XIP is not supported"),
        ("", "", {"CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC": "1000000"}, "SYS_CLOCK_HW_CYCLES_PER_SEC"),
        ("", "", {"CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC": "62500000"}, None),
    ],
)
def test_guest_resources(tmp_path, before, after, config, error):
    resources = test_zvisorlib.resolve(tmp_path, test_zvisorlib.arm_timer_source())
    source = tmp_path / "zephyr.dts"
    source.write_text(guest_dts().replace(before, after), encoding="utf-8")
    edt = edtlib.EDT(str(source), [str(REPO / "dts/bindings")])
    settings = {"CONFIG_MP_MAX_NUM_CPUS": "1", **config}
    if error:
        with pytest.raises(ValueError, match=error):
            check_guest.check_guest(edt, resources.vms[0], settings)
    else:
        check_guest.check_guest(edt, resources.vms[0], settings)


def test_guest_passthrough_irq_type_mismatch(tmp_path):
    resources = test_zvisorlib.resolve(tmp_path, test_zvisorlib.passthrough_source(200, 200))
    vm = resources.vms[0]

    def make_edt(name: str, irq_spec: str) -> edtlib.EDT:
        dts = tmp_path / f"{name}.dts"
        dts.write_text(
            guest_dts().replace(
                "    ram: memory@40000000",
                "    uartclk: apb-pclk {\n"
                '        compatible = "fixed-clock";\n'
                "        #clock-cells = <0>;\n"
                "        clock-frequency = <24000000>;\n"
                "    };\n"
                "    serial@a000000 {\n"
                '        compatible = "arm,pl011";\n'
                "        reg = <0xa000000 0x1000>;\n"
                "        interrupt-parent = <&gic>;\n"
                f"        interrupts = {irq_spec};\n"
                "        clocks = <&uartclk>;\n"
                "    };\n"
                "    ram: memory@40000000",
            ),
            encoding="utf-8",
        )
        return edtlib.EDT(str(dts), [str(REPO / "dts/bindings")])

    check_guest.check_guest(make_edt("valid", "<0 200 2 160>"), vm, {"CONFIG_MP_MAX_NUM_CPUS": "1"})
    with pytest.raises(ValueError, match="interrupts differ"):
        check_guest.check_guest(
            make_edt("wrong_type", "<1 216 2 160>"), vm, {"CONFIG_MP_MAX_NUM_CPUS": "1"}
        )


def test_guest_local_sw_devices_and_unassigned_hardware(tmp_path):
    resources = test_zvisorlib.resolve(tmp_path, test_zvisorlib.arm_timer_source())
    vm = resources.vms[0]
    settings = {"CONFIG_MP_MAX_NUM_CPUS": "1"}

    def check(name: str, extra_nodes: str) -> None:
        dts = tmp_path / f"{name}.dts"
        dts.write_text(
            guest_dts().replace(
                "    ram: memory@40000000", extra_nodes + "    ram: memory@40000000"
            ),
            encoding="utf-8",
        )
        check_guest.check_guest(edtlib.EDT(str(dts), [str(REPO / "dts/bindings")]), vm, settings)

    # Software devices and local address spaces without CPU MMIO or IRQs are allowed.
    check(
        "sw_devices",
        '    uart-emul0 { compatible = "zephyr,uart-emul"; '
        'current-speed = <0>; status = "okay"; };\n'
        '    flash-controller { compatible = "zephyr,sim-flash"; #address-cells = <1>; '
        "#size-cells = <1>; erase-value = <0xff>; "
        'flash@0 { compatible = "soc-nv-flash"; reg = <0x0 0x40000>; '
        "erase-block-size = <4096>; write-block-size = <1>; }; };\n",
    )

    with pytest.raises(ValueError, match="Guest registers differ at /soc/serial@9000000"):
        check(
            "unassigned_mmio",
            '    uartclk: apb-pclk { compatible = "fixed-clock"; #clock-cells = <0>; '
            "clock-frequency = <24000000>; };\n"
            "    soc { ranges; #address-cells = <1>; #size-cells = <1>; "
            'serial@9000000 { compatible = "arm,pl011"; reg = <0x9000000 0x1000>; '
            "clocks = <&uartclk>; }; };\n",
        )

    with pytest.raises(ValueError, match="unassigned Guest device /fake-irq"):
        check(
            "unassigned_irq",
            '    fake-irq { compatible = "zephyr,uart-emul"; current-speed = <0>; '
            "interrupt-parent = <&gic>; interrupts = <0 1 4 160>; };\n",
        )


def test_validate_shared_vms(tmp_path):
    # Distinct Host backing with normalized status and inherited timebase is accepted.
    check_guest.validate_shared_vms(
        test_zvisorlib.resolve(tmp_path, test_zvisorlib.two_vm_source()), [0, 1]
    )

    for vm1_kw, message in (
        (
            {"virtual": "<&vm1_gic>", "nodes": [test_zvisorlib._gic("vm1_gic")]},
            "Guest hardware differs",
        ),
        (
            {
                "ram": [
                    test_zvisorlib._ram("guest_ram1", 0x41000000, 0x200000),
                    test_zvisorlib._ram("guest_shm1", 0x50000000, 0x1000),
                ]
            },
            "Guest hardware properties differ",
        ),
        (
            {"boot_cpu": 1, "cpus": [test_zvisorlib._cpu("guest1_cpu0", 1, freq=62500000)]},
            "boot vCPU",
        ),
    ):
        result = test_zvisorlib.resolve(tmp_path, test_zvisorlib.two_vm_source(vm1_kw=vm1_kw))
        with pytest.raises(zvisorlib.ZvisorError, match=message):
            check_guest.validate_shared_vms(result, [0, 1])
