# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import json
import os
import pickle
import re
import stat
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))

import gen_defines  # noqa: E402
import split  # noqa: E402
import validate  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import dtlib, edtlib  # noqa: E402

_PSCI = 'guest_psci: psci { compatible = "arm,psci-0.2"; method = "hvc"; };'


def _cpu(label, reg, *, unit=None, freq=None, psci=False, status="", extra=""):
    u = reg if unit is None else unit
    parts = ['compatible = "arm,cortex-a53";', 'device_type = "cpu";', f"reg = <{reg:#x}>;"]
    if freq is not None:
        parts.insert(1, f"timebase-frequency = <{freq}>;")
    if psci:
        parts.append('enable-method = "psci";')
    if extra:
        parts.append(extra)
    if status:
        parts.append(f'status = "{status}";')
    return f"{label}: cpu@{u:x} {{ {' '.join(parts)} }};"


def _ram(label, addr, size, status=""):
    st = f' status = "{status}";' if status else ""
    return (
        f'{label}: memory@{addr:x} {{ compatible = "mmio-sram"; device_type = "memory"; '
        f"reg = <{addr:#x} {size:#x}>;{st} }};"
    )


def _rsvd(label, addr, size, extra=""):
    tail = f" {extra}" if extra else ""
    return f"{label}: memory@{addr:x} {{ reg = <{addr:#x} {size:#x}>; no-map;{tail} }};"


def _gic(label="gic", addr=0x8000000, rdist=0x80A0000, rdist_size=0x20000, status=""):
    st = f' status = "{status}";' if status else ""
    return (
        f'{label}: interrupt-controller@{addr:x} {{ compatible = "arm,gic-v3", "arm,gic"; '
        f"reg = <{addr:#x} 0x10000>, <{rdist:#x} {rdist_size:#x}>; "
        f"interrupt-controller; #interrupt-cells = <4>;{st} }};"
    )


def _timer(label="", intc="gic", status=""):
    prefix = f"{label}: " if label else ""
    st = f' status = "{status}";' if status else ""
    return (
        f'{prefix}timer {{ compatible = "arm,armv8-timer"; interrupt-parent = <&{intc}>; '
        f"interrupts = <1 13 2 160>, <1 14 2 160>, <1 11 2 160>, <1 10 2 160>;{st} }};"
    )


def _dev(label, kind, addr, compat, size=0x1000, intc=None, irq=None, extra="", status=""):
    parts = [f'compatible = "{compat}";', f"reg = <{addr:#x} {size:#x}>;"]
    if intc is not None and irq is not None:
        parts.append(f"interrupt-parent = <&{intc}>; interrupts = <0 {irq} 2 160>;")
    if extra:
        parts.append(extra)
    if status:
        parts.append(f'status = "{status}";')
    return f"{label}: {kind}@{addr:x} {{ {' '.join(parts)} }};"


def _vm(vm_id=0, **kw):
    reg = kw.get("reg", vm_id)
    prefix = f"{kw['label']}: " if kw.get("label") else ""
    props = [
        'compatible = "zephyr,zvisor-vm";',
        f"reg = <{reg}>;" if isinstance(reg, int) else f"reg = {reg};",
        "#address-cells = <1>; #size-cells = <1>;",
        f"zephyr,zvisor-vcpus = {kw.get('vcpus', '<&guest_cpu0 &phys_cpu>')};",
    ]
    if kw.get("status"):
        props.insert(2, f'status = "{kw["status"]}";')
    if kw.get("boot_cpu", 0) is not None:
        props.append(f"zephyr,zvisor-boot-cpu = <{kw.get('boot_cpu', 0)}>;")
    for prop, key in (
        ("zephyr,zvisor-memory", "memory"),
        ("zephyr,zvisor-passthrough", "passthrough"),
        ("zephyr,zvisor-virtual", "virtual"),
    ):
        val = kw.get(key, "<&guest_ram &backing>" if key == "memory" else None)
        if val:
            props.append(f"{prop} = {val};")
    cpus = kw.get("cpus")
    if cpus is None:
        cpus = [_cpu("guest_cpu0", 0, freq=62500000)]
    tb = f" timebase-frequency = <{kw['cpus_tb']}>;" if kw.get("cpus_tb") is not None else ""
    cpus_block = f"cpus {{ #address-cells = <1>; #size-cells = <0>;{tb} {' '.join(cpus)} }};"
    rams = [_ram("guest_ram", 0x40000000, 0x200000)] if "ram" not in kw else list(kw["ram"])
    chosen = kw.get("chosen", "chosen { zephyr,sram = &guest_ram; };")
    items = [*props, cpus_block, *rams, *kw.get("nodes", ()), *([chosen] if chosen else [])]
    return (
        f"        {prefix}vm@{vm_id:x} {{\n            "
        + "\n            ".join(items)
        + "\n        };"
    )


def _host_dts(**kw):
    cpus = [_cpu("phys_cpu", 0)] if "cpus" not in kw else list(kw["cpus"])
    tb = (
        f" timebase-frequency = <{kw.get('host_tb', 62500000)}>;"
        if kw.get("host_tb", 62500000) is not None
        else ""
    )
    mems = (
        [_rsvd("backing", 0x48000000, 0x200000)] if "memories" not in kw else list(kw["memories"])
    )
    vms = [_vm()] if "vms" not in kw else list(kw["vms"])
    zv = kw.get("zvisor_name", "zvisor")
    sections = [
        f"    cpus {{ #address-cells = <1>; #size-cells = <0>;{tb} {' '.join(cpus)} }};",
        "    reserved-memory { #address-cells = <1>; #size-cells = <1>; ranges; "
        f"{' '.join(mems)} }};",
        *(f"    {n}" for n in kw.get("host_nodes", ())),
        f'    {zv} {{ compatible = "zephyr,zvisor"; #address-cells = <1>; #size-cells = <0>;\n'
        + "\n".join(vms)
        + "\n    };",
    ]
    return (
        "/dts-v1/;\n/ {\n    #address-cells = <1>; #size-cells = <1>;\n"
        + "\n".join(sections)
        + "\n};\n"
    )


NATIVE_VM = _host_dts()


class Extraction:
    def __init__(self, host, source, vm_input):
        self.host = host
        self.host_dts = source
        assert all(len(scc) == 1 for scc in host.scc_order)
        self.input = vm_input


def extract(tmp_path, source=NATIVE_VM, bindings=None):
    path = tmp_path / "input.dts"
    path.write_text(source, encoding="utf-8")
    dirs = [str(REPO / "dts/bindings"), *([str(bindings)] if bindings is not None else [])]
    dt = dtlib.DT(str(path))
    vm_input = split.split_dt(dt, dirs)
    return Extraction(edtlib.EDT(str(path), dirs, default_prop_types=True, dt=dt), source, vm_input)


def resolve(tmp_path, source=NATIVE_VM, bindings=None):
    ext = extract(tmp_path, source, bindings)
    return validate.resolve(ext.input, ext.host)


def render(result):
    return gen_defines.render_vms(result)


def smp_source(
    vcpus="<&guest_cpu0 &phys_cpu>, <&guest_cpu1 &phys_cpu1>",
    *,
    cpu1_reg=1,
):
    return _host_dts(
        cpus=[_cpu("phys_cpu", 0), _cpu("phys_cpu1", 1)],
        vms=[
            _vm(
                vcpus=vcpus,
                virtual="<&guest_psci>",
                cpus=[
                    _cpu("guest_cpu0", 0, freq=62500000, psci=True),
                    _cpu("guest_cpu1", cpu1_reg, unit=1, freq=62500000, psci=True),
                ],
                nodes=[_PSCI],
            )
        ],
    )


def two_vm_source(
    *,
    host_nodes=(),
    vm0_kw=None,
    vm1_kw=None,
    vm0_shm="shared",
    vm1_ram="backing1",
    vm1_pcpu="phys_cpu1",
):
    vm0 = {
        "vcpus": "<&guest_cpu0 &phys_cpu>",
        "memory": f"<&guest_ram &backing>, <&guest_shm &{vm0_shm}>",
        "ram": [_ram("guest_ram", 0x40000000, 0x200000), _ram("guest_shm", 0x50000000, 0x1000)],
        **(vm0_kw or {}),
    }
    vm1 = {
        "vcpus": f"<&guest1_cpu0 &{vm1_pcpu}>",
        "memory": f"<&guest_ram1 &{vm1_ram}>, <&guest_shm1 &shared>",
        "cpus": [_cpu("guest1_cpu0", 0, freq=62500000)],
        "ram": [_ram("guest_ram1", 0x40000000, 0x200000), _ram("guest_shm1", 0x50000000, 0x1000)],
        "chosen": "chosen { zephyr,sram = &guest_ram1; };",
        **(vm1_kw or {}),
    }
    return _host_dts(
        cpus=[_cpu("phys_cpu", 0), _cpu("phys_cpu1", 1)],
        memories=[
            _rsvd("backing1", 0x49000000, 0x200000),
            _rsvd("shared", 0x4A000000, 0x1000),
            _rsvd("backing", 0x48000000, 0x200000),
        ],
        host_nodes=host_nodes,
        vms=[_vm(0, **vm0), _vm(1, **vm1)],
    )


def arm_timer_source(**kw):
    vm_kw = {
        "memory": kw.get("memory", "<&guest_ram &backing>"),
        "virtual": kw.get("virtual", "<&guest_gic &guest_timer>"),
        "passthrough": kw.get("passthrough"),
        "nodes": [
            kw.get("guest_gic") or _gic("guest_gic"),
            _timer("guest_timer", "guest_gic"),
            *kw.get("guest_nodes", ()),
        ],
    }
    for k in ("chosen", "ram"):
        if k in kw and kw[k] is not None:
            vm_kw[k] = kw[k]
    host_kw = {"host_nodes": [_gic(), _timer(), *kw.get("host_nodes", ())], "vms": [_vm(**vm_kw)]}
    for k in ("memories", "zvisor_name"):
        if k in kw and kw[k] is not None:
            host_kw[k] = kw[k]
    return _host_dts(**host_kw)


def passthrough_source(guest_irq=32, host_irq=32, native="arm,pl011", **kw):
    sz = kw.get("size", 0x1000)
    host_u = _dev(
        "host_uart",
        "serial",
        kw.get("host_addr", 0x9000000),
        native,
        sz,
        kw.get("host_intc", "gic"),
        host_irq,
        kw.get("host_extra", ""),
        "disabled",
    )
    guest_u = _dev(
        "passthrough_uart",
        "serial",
        kw.get("guest_addr", 0xA000000),
        native,
        sz,
        "guest_gic",
        guest_irq,
        kw.get("guest_extra", ""),
        kw.get("guest_status", ""),
    )
    return arm_timer_source(
        host_nodes=[*kw.get("extra_host_nodes", ()), host_u],
        passthrough="<&passthrough_uart &host_uart>",
        guest_nodes=[guest_u, *kw.get("extra_guest_nodes", ())],
        chosen=kw.get("chosen"),
        zvisor_name=kw.get("zvisor_name"),
    )


def test_split_preserves_scope_properties_and_omit_if_no_ref(tmp_path):
    source = _host_dts(
        memories=[
            "/omit-if-no-ref/ " + _rsvd("backing", 0x48000000, 0x200000),
            "/omit-if-no-ref/ unused: extra@49000000 { "
            "reg = <0x49000000 0x1000>; phandle = <99>; };",
        ],
        host_nodes=[
            'consumer { mixed = <7 &phys_cpu 9>, "literal &phys_cpu", &phys_cpu; '
            'pinctrl-0 = <>; bytes = []; flag; text = "A\\x1cB\u0085C"; };',
        ],
        vms=[
            _vm(
                nodes=[
                    'aliases { ser = "/serial"; upper = "/serial@1AB"; };',
                    'serial@1ab { compatible = "ns16550"; status = "disabled"; };',
                ]
            )
        ],
    )
    result = extract(tmp_path, source)
    with pytest.raises(edtlib.EDTError):
        result.host.get_node("/zvisor")
    with pytest.raises(edtlib.EDTError):
        result.host.get_node("/reserved-memory/extra@49000000")
    assert "zephyr,zvisor" not in result.host.dts_source
    assert result.host.get_node("/reserved-memory/memory@48000000") is not None

    nodes = {node.path: node for node in result.input.vms[0].root.walk()}
    assert nodes["/"].prop("zephyr,zvisor-vcpus").references == (
        zvisorlib.NodeRef(0, "/cpus/cpu@0"),
        zvisorlib.NodeRef(None, "/cpus/cpu@0"),
    )
    assert nodes["/chosen"].prop("zephyr,sram").references == (
        zvisorlib.NodeRef(0, "/memory@40000000"),
    )

    disabled_src = (
        '/dts-v1/; / { #address-cells = <1>; #size-cells = <1>; zvisor { '
        'compatible = "zephyr,zvisor"; status = "disabled"; #address-cells = <1>; '
        '#size-cells = <0>; vm@0 { compatible = "zephyr,zvisor-vm"; reg = <0>; '
        'fake { compatible = "vendor,guest-only-device"; }; }; }; };\n'
    )
    assert (
        extract(
            tmp_path / "disabled" if (tmp_path / "disabled").mkdir() is None else tmp_path,
            disabled_src,
        ).input.vms
        == ()
    )


@pytest.mark.parametrize(
    ("source", "message"),
    [
        pytest.param(
            _host_dts(host_nodes=["chosen { bad = &guest_ram; };"]),
            "Host property",
            id="host-chosen",
        ),
        pytest.param(
            _host_dts(host_nodes=['consumer { mixed = <7 &guest_ram 9>, "literal"; };']),
            "Host property references a Guest",
            id="host-mixed",
        ),
        pytest.param(
            _host_dts(vms=[_vm(nodes=['data { mixed = <&guest_ram>, "trailing"; };'])]),
            "unsupported mixed reference encoding",
            id="guest-mixed",
        ),
        pytest.param(
            passthrough_source().replace(
                'compatible = "arm,pl011"; reg = <0xa000000 0x1000>;',
                'compatible = "arm,pl011", "zephyr,zvisor-vm"; reg = <0xa000000 0x1000>;',
            ),
            "cannot use a ZVisor compatible",
            id="guest-zvisor-compat",
        ),
        pytest.param(
            '/dts-v1/; / { zvisor { compatible = "gpio-leds", "zephyr,zvisor"; '
            "#address-cells = <2>; #size-cells = <0>; }; };",
            "must match binding for zephyr,zvisor",
            id="container-binding",
        ),
        pytest.param(
            '/dts-v1/; / { zvisor { compatible = "zephyr,zvisor"; typo; '
            "#address-cells = <1>; #size-cells = <0>; }; };",
            "typo",
            id="container-undeclared-prop",
        ),
        pytest.param(
            '/dts-v1/; / { aliases { sys = "/"; }; '
            'chosen { stdout-path = "sys/zvisor/serial:115200"; }; '
            'zvisor { compatible = "zephyr,zvisor"; #address-cells = <1>; '
            "#size-cells = <0>; }; };",
            "Host property references a Guest resource",
            id="host-stdout-alias",
        ),
    ],
)
def test_split_rejects_invalid_dts(tmp_path, source, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        extract(tmp_path, source)


def test_resolves_memory_bus_ranges_subwindows_and_sharing(tmp_path):
    # Basic Guest bus ranges translation.
    soc = (
        "soc { #address-cells = <1>; #size-cells = <1>; ranges = <0 0x40000000 0x10000000>; "
        f"{_ram('guest_ram', 0, 0x200000)} }};"
    )
    res_bus = resolve(tmp_path, _host_dts(vms=[_vm(ram=[], nodes=[soc])]))
    assert (res_bus.vms[0].boot_memory.gpa, res_bus.vms[0].boot_memory.path) == (
        0x40000000,
        "/soc/memory@0",
    )

    # Host reserved memory subwindow maps one storage source with non zero offset.
    sub = (
        "#address-cells = <1>; #size-cells = <1>; ranges = <0 0x48000000 0x400000>; "
        "win0: window@0 { reg = <0x0 0x200000>; }; "
        "win1: window@200000 { reg = <0x200000 0x200000>; };"
    )
    sub_src = _host_dts(
        memories=[_rsvd("backing", 0x48000000, 0x400000, sub)],
        vms=[
            _vm(
                memory="<&guest_ram &win0>, <&guest_ram2 &win1>",
                ram=[
                    _ram("guest_ram", 0x40000000, 0x200000),
                    _ram("guest_ram2", 0x50000000, 0x200000),
                ],
            )
        ],
    )
    res_sub = resolve(tmp_path, sub_src)
    assert res_sub.vms[0].memory[1].source_offset == 0x200000
    assert render(res_sub).count(", false)") == 2

    # Shared non boot memory across two VMs marks both regions shared.
    res_shared = resolve(tmp_path, two_vm_source())
    assert render(res_shared).count(", true)") == 2
    assert 'ZVISOR_DT_REGION_RAM("/memory@50000000", 0x50000000, 0x4a000000, 0x1000,' in render(
        res_shared
    )


def test_timebase_resolution(tmp_path):
    def _tb_src(*, host_cpu_prop="", drop_host_cpus=False, vcpu_freq=62500000, inherit=False):
        return _host_dts(
            host_tb=None if drop_host_cpus else 62500000,
            cpus=[_cpu("phys_cpu", 0, extra=host_cpu_prop)],
            vms=[
                _vm(
                    cpus_tb=vcpu_freq if inherit else None,
                    cpus=[_cpu("guest_cpu0", 0, freq=None if inherit else vcpu_freq)],
                )
            ],
        )

    for kwargs in (
        {"host_cpu_prop": "timebase-frequency = <24000000>;", "vcpu_freq": 24000000},
        {"host_cpu_prop": "clock-frequency = <100000000>;", "drop_host_cpus": True},
        {"inherit": True, "vcpu_freq": 62500000},
    ):
        assert resolve(tmp_path, _tb_src(**kwargs)).vms[0].vcpus == (zvisorlib.VCPU(0, 0, True),)

    with pytest.raises(zvisorlib.ZvisorError, match="timebase-frequency 24000000 differs"):
        resolve(tmp_path, _tb_src(vcpu_freq=24000000))


def test_passthrough_interrupt_controllers_and_host_ranges(tmp_path):
    # Basic passthrough IRQ ownership and host_irqs capture.
    resources = resolve(tmp_path, passthrough_source())
    item = resources.vms[0].passthrough[0]
    assert (
        item.host_irq_type,
        item.host_irq,
        item.guest_irq_type,
        item.guest_irq,
        item.priority,
    ) == (
        0,
        32,
        0,
        32,
        160,
    )
    assert (1, 11) in resources.host_irqs
    assert "ZVISOR_DT_PASSTHROUGH(0U, 32U, 0U, 32U, 160)" in render(resources)
    assert "ZVISOR_DT_ARCH_ASSERT_HOST_IRQ(1U, 11U)" in gen_defines.render_header(resources)

    # Disabled chosen GIC does not shadow enabled GIC; targeting disabled GIC fails.
    disabled = (
        _gic("disabled_gic", 0x8100000, 0x81A0000, status="disabled"),
        "chosen { zephyr,intc = &disabled_gic; };",
    )
    assert (
        resolve(tmp_path, passthrough_source(extra_host_nodes=disabled))
        .vms[0]
        .passthrough[0]
        .host_irq
        == 32
    )
    with pytest.raises(zvisorlib.ZvisorError, match="Host interrupt controller is not enabled"):
        resolve(
            tmp_path,
            passthrough_source(extra_host_nodes=disabled).replace(
                "interrupt-parent = <&gic>; interrupts = <0 32 2 160>;",
                "interrupt-parent = <&disabled_gic>; interrupts = <0 32 2 160>;",
                1,
            ),
        )

    # Secondary interrupt controller is isolated from GIC IRQ ownership.
    bindings = tmp_path / "secondary-bindings"
    bindings.mkdir()
    (bindings / "zvisor,secondary-intc.yaml").write_text(
        'description: Secondary intc\ncompatible: "zvisor,secondary-intc"\n'
        "interrupt-cells: [type, irq, flags]\n",
        encoding="utf-8",
    )
    secondary = (
        'secondary: interrupt-controller@9800000 { compatible = "zvisor,secondary-intc"; '
        "interrupt-controller; #interrupt-cells = <3>; };",
        'secondary_serial: serial@9801000 { compatible = "arm,pl011"; reg = <0x9801000 0x1000>; '
        "interrupt-parent = <&secondary>; interrupts = <0 5 2>; };",
    )
    src_sec = passthrough_source(5, 5, extra_host_nodes=secondary)
    assert resolve(tmp_path, src_sec, bindings=bindings).vms[0].passthrough[0].host_irq == 5
    with pytest.raises(zvisorlib.ZvisorError, match="Host interrupt controller does not match"):
        resolve(
            tmp_path,
            src_sec.replace(
                "interrupt-parent = <&gic>; interrupts = <0 5 2 160>;",
                "interrupt-parent = <&secondary>; interrupts = <0 5 2>;",
                1,
            ),
            bindings=bindings,
        )

    # Adjacent Host ranges translate into one contiguous CPU range.
    host_u = _dev("host_uart", "serial", 0, "arm,pl011", 0x2000, "gic", 32, status="disabled")
    guest_u = _dev("passthrough_uart", "serial", 0xA000000, "arm,pl011", 0x2000, "guest_gic", 32)
    bridge_src = arm_timer_source(
        host_nodes=[
            "bridge { #address-cells = <1>; #size-cells = <1>; "
            f"ranges = <0x0 0x60000000 0x1000>, <0x1000 0x60001000 0x1000>; {host_u} }};"
        ],
        passthrough="<&passthrough_uart &host_uart>",
        guest_nodes=[guest_u],
    )
    assert resolve(tmp_path, bridge_src).vms[0].passthrough[0].host_registers == (
        zvisorlib.Register(0x60000000, 0x2000),
    )


def _cross_vm_pt_overlap_source():
    def _pt_vm(sfx, addr, sz, irq):
        return {
            "passthrough": f"<&pt_uart{sfx} &host_uart{sfx}>",
            "virtual": f"<&guest_gic{sfx}>",
            "nodes": [
                _gic(f"guest_gic{sfx}"),
                _dev(f"pt_uart{sfx}", "serial", addr, "arm,pl011", sz, f"guest_gic{sfx}", irq),
            ],
        }

    return two_vm_source(
        host_nodes=[
            _gic(),
            _dev(
                "host_uart", "serial", 0x9000000, "arm,pl011", 0x2000, "gic", 32, status="disabled"
            ),
            _dev(
                "host_uart1", "serial", 0x9001000, "arm,pl011", 0x1000, "gic", 33, status="disabled"
            ),
        ],
        vm0_kw=_pt_vm("", 0xA000000, 0x2000, 32),
        vm1_kw=_pt_vm("1", 0xA001000, 0x1000, 33),
    )


@pytest.mark.parametrize(
    ("source", "message"),
    [
        pytest.param(
            _host_dts(vms=[_vm(ram=[_ram("guest_ram", 0x40000001, 0x200000)])]),
            "not aligned",
            id="unaligned-gpa",
        ),
        pytest.param(
            _host_dts(vms=[_vm(ram=[_ram("guest_ram", 0x40000000, 0x300000)])]),
            "exceeds its Host source",
            id="ram-exceeds-backing",
        ),
        pytest.param(
            _host_dts(vms=[_vm(boot_cpu=9)]), "one boot vCPU is required", id="missing-boot-cpu"
        ),
        pytest.param(
            _host_dts(vms=[_vm(memory="<&guest_ram &phys_cpu>")]),
            "reserved-memory",
            id="non-rsvd-backing",
        ),
        pytest.param(_host_dts(vms=[_vm(reg="<0 1>")]), "max-len", id="vm-reg-len"),
        pytest.param(
            smp_source("<&guest_cpu0 &phys_cpu>, <&guest_cpu1 &phys_cpu>"),
            "two vCPUs share one physical CPU",
            id="same-pcpu-in-vm",
        ),
        pytest.param(two_vm_source(vm1_kw={"reg": 0}), "duplicate VM identifier", id="dup-vm-id"),
        pytest.param(smp_source(cpu1_reg=0), "duplicate vCPUs", id="dup-vcpu-id"),
        pytest.param(two_vm_source(vm1_pcpu="phys_cpu"), "physical CPU", id="cross-vm-pcpu"),
        pytest.param(
            two_vm_source(vm1_ram="backing"), "boot memory cannot be shared", id="shared-boot-ram"
        ),
        pytest.param(
            two_vm_source(vm0_shm="backing"), "same Host reservation", id="same-vm-dup-rsvd"
        ),
        pytest.param(
            _host_dts(
                host_nodes=[_ram("sram", 0x48000000, 0x400000), "chosen { zephyr,sram = &sram; };"]
            ),
            "managed Host RAM",
            id="host-sram-overlap",
        ),
        pytest.param(
            _host_dts(
                vms=[
                    _vm(
                        nodes=[
                            'serial@9000000 { compatible = "ns16550"; reg = <0x9000000 0x1000>; };'
                        ]
                    )
                ]
            ),
            "explicit resource assignment",
            id="unassigned-mmio",
        ),
        pytest.param(
            arm_timer_source(
                guest_gic=(
                    'disabled_bus { status = "disabled"; #address-cells = <1>; #size-cells = <1>; '
                    f"{_gic('guest_gic')} }};"
                )
            ),
            "interrupt-parent is not an enabled node",
            id="disabled-intc-ancestor",
        ),
        pytest.param(
            arm_timer_source(
                virtual="<&guest_gic &guest_gic2 &guest_timer>",
                guest_nodes=[_gic("guest_gic2", 0x8100000, 0x81A0000)],
            ),
            "one instance of each emulated model",
            id="dup-emulated-model",
        ),
        pytest.param(passthrough_source(host_addr=0x48100000), "overlaps", id="pt-hpa-guest-ram"),
        pytest.param(
            passthrough_source(host_addr=0x8000000),
            "overlaps active Host device",
            id="pt-hpa-active-dev",
        ),
        pytest.param(
            passthrough_source(
                extra_host_nodes=[
                    'other { compatible = "arm,pl011"; reg = <0x9100000 0x1000>; '
                    "interrupt-parent = <&gic>; interrupts = <0 32 2 160>; };"
                ]
            ),
            "used by an enabled Host device",
            id="pt-host-irq-in-use",
        ),
        pytest.param(
            passthrough_source().replace(
                "interrupts = <0 32 2 160>;", "interrupts = <0 32 4 160>;", 1
            ),
            "interrupt flags differ",
            id="pt-flags-mismatch",
        ),
        pytest.param(
            passthrough_source().replace(
                "interrupts = <0 32 2 160>;", "interrupts = <0 32 2 256>;"
            ),
            "unsigned integer up to 0xff",
            id="pt-priority-overflow",
        ),
        pytest.param(
            passthrough_source(
                extra_guest_nodes=[
                    'vdev: device@b000000 { compatible = "test,vdev"; reg = <0xb000000 0x1000>; '
                    "interrupt-parent = <&guest_gic>; interrupts = <0 32 4 160>; };"
                ]
            ).replace(
                "zephyr,zvisor-virtual = <&guest_gic &guest_timer>;",
                "zephyr,zvisor-virtual = <&guest_gic &guest_timer &vdev>;",
            ),
            "Guest INTID",
            id="emulated-pt-irq-collision",
        ),
        pytest.param(_cross_vm_pt_overlap_source(), "overlaps", id="cross-vm-pt-hpa-overlap"),
        pytest.param(
            arm_timer_source().replace(
                "reg = <0x48000000 0x200000>;", "reg = <0x8000000 0x200000>;"
            ),
            "overlaps active Host device",
            id="rsvd-mem-overlaps-active-dev",
        ),
    ],
)
def test_resolve_rejects_invalid_dts(tmp_path, source, message):
    with pytest.raises((zvisorlib.ZvisorError, edtlib.EDTError), match=message):
        resolve(tmp_path, source)


def test_zvisor_json_roundtrip_and_schema_validation(tmp_path):
    path = tmp_path / "zvisor.json"
    empty = zvisorlib.Zvisor((), ())
    zvisorlib.write_zvisor(empty, path)
    assert zvisorlib.read_zvisor(path) == empty

    source = _host_dts(vms=[_vm(nodes=['data { blob = [de ad]; mixed = <1>, "text"; };'])])
    result = resolve(tmp_path, source)
    zvisorlib.write_zvisor(result, path)
    assert zvisorlib.read_zvisor(path) == result

    base = json.loads(path.read_text(encoding="utf-8"))
    for mutation, match in (
        (
            lambda d: d.__setitem__("schema_version", zvisorlib.RESOURCE_SCHEMA_VERSION + 1),
            "unsupported ZVisor resource format",
        ),
        (lambda d: d.__setitem__("schema_version", True), "unsupported ZVisor resource format"),
        (lambda d: d.__setitem__("kind", "guest"), "unsupported ZVisor resource format"),
        (lambda d: d.__setitem__("vms", {}), r"zvisor\.vms: expected tuple"),
        (
            lambda d: d["vms"][0]["memory"][0].__setitem__("gpa", "0"),
            r"memory\[0\]\.gpa: expected int",
        ),
        (
            lambda d: d["vms"][0]["vcpus"][0].__setitem__("boot", 1),
            r"vcpus\[0\]\.boot: expected bool",
        ),
        (
            lambda d: d["vms"][0]["tree"]["properties"][0].update(kind="flag", value=False),
            r"tree\.properties\[0\]: value does not match property kind 'flag'",
        ),
    ):
        broken = json.loads(json.dumps(base))
        mutation(broken)
        path.write_text(json.dumps(broken), encoding="utf-8")
        with pytest.raises(zvisorlib.ZvisorError, match=match):
            zvisorlib.read_zvisor(path)

    path.write_text("{not json", encoding="utf-8")
    with pytest.raises(zvisorlib.ZvisorError, match="invalid JSON"):
        zvisorlib.read_zvisor(path)


@pytest.mark.skipif(os.name != "posix", reason="POSIX file modes")
def test_write_if_changed_keeps_umask_and_existing_mode(tmp_path):
    previous = os.umask(0o022)
    try:
        path = tmp_path / "out/zvisor_generated.h"
        zvisorlib.write_if_changed(path, "first\n")
        assert stat.S_IMODE(path.stat().st_mode) == 0o644
        path.chmod(0o640)
        zvisorlib.write_if_changed(path, "second\n")
        assert (
            path.read_text(encoding="utf-8") == "second\n"
            and stat.S_IMODE(path.stat().st_mode) == 0o640
        )
    finally:
        os.umask(previous)


def test_gen_defines_vm_descriptors_and_arch_asserts(tmp_path):
    # Sparse VM ID, multi vCPU boot index, non zero pCPU mapping, emulated vdev, passthrough.
    vdev = (
        'test_vdev: device@9000000 { compatible = "test,vdev"; reg = <0x9000000 0x1000>; '
        "interrupt-parent = <&guest_gic>; interrupts = <0 16 0x14 160>; };"
    )
    gic = _gic("guest_gic").replace(
        "#interrupt-cells = <4>;",
        "#interrupt-cells = <4>; redistributor-stride = <0 0x40000>; redistributor-regions = <2>;",
    )
    host_u = _dev(
        "host_uart", "serial", 0x9100000, "arm,pl011", 0x1000, "gic", 32, status="disabled"
    )
    guest_u = _dev("passthrough_uart", "serial", 0xA000000, "arm,pl011", 0x1000, "guest_gic", 33)
    src = _host_dts(
        cpus=[_cpu("phys_cpu1", 1), _cpu("phys_cpu0", 0)],
        host_nodes=[_gic(), _timer(), host_u],
        vms=[
            _vm(
                7,
                vcpus="<&guest_cpu0 &phys_cpu1>, <&guest_cpu1 &phys_cpu0>",
                boot_cpu=1,
                virtual="<&guest_gic &guest_timer &test_vdev>",
                passthrough="<&passthrough_uart &host_uart>",
                cpus=[
                    _cpu("guest_cpu0", 0, freq=62500000, psci=True),
                    _cpu("guest_cpu1", 1, freq=62500000, psci=True),
                ],
                nodes=[gic, _timer("guest_timer", "guest_gic"), vdev, guest_u],
            )
        ],
    )
    resolved = resolve(tmp_path, src)
    vms = render(resolved)
    header = gen_defines.render_header(resolved)

    assert "ZVISOR_DT_VM_PREPARE(zvisor_vm_0, zvisor_vm7_payload);" in vms
    assert "ZVISOR_DT_VCPU_CONFIG(0, 1)" in vms
    assert "ZVISOR_DT_VCPUS_DEFINE(zvisor_vm_0, 2," in vms
    assert "ZVISOR_DT_VM_DEFINE(zvisor_vm_0, 7U, 1U," in vms
    assert "ZVISOR_DT_VDEV_CONFIG(false, 0U, 0U, 160, 0x0)" in vms
    assert "ZVISOR_DT_VDEV_CONFIG(true, 0U, 16U, 160, 0x14)" in vms
    assert "ZVISOR_DT_PASSTHROUGH(0U, 32U, 0U, 33U, 160)" in vms
    assert "#define ZVISOR_GENERATED_MAX_VCPUS_PER_VM 2\n" in header
    assert "#define ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM 1\n" in header
    assert "#define ZVISOR_GENERATED_MAX_VIRQ_PER_VM 1\n" in header
    assert "ZVISOR_DT_ARCH_ASSERT_VDEV(arm_gic_v3, 2U, 2U, 0x10000, 0x20000, 0U)" in header
    assert (
        "ZVISOR_DT_ARCH_ASSERT_VDEV_PROP(arm_gic_v3, redistributor_stride, 2U, 0x40000)" in header
    )
    assert "ZVISOR_DT_ARCH_ASSERT_VDEV_PROP(arm_gic_v3, redistributor_regions, 1U, 0x2)" in header
    assert "ZVISOR_DT_ARCH_ASSERT_VDEV_IRQ_AT(arm_armv8_timer, 2, 1U, 11U)" in header
    assert "ZVISOR_DT_ARCH_ASSERT_VDEV_IRQ(0U, 16U, 0x14)" in header
    assert "ZVISOR_DT_ARCH_ASSERT_PASSTHROUGH(0U, 32U, 0U, 33U, 0x2)" in header
    assert gen_defines.c_string("虚拟机9") == '"\\350\\231\\232\\346\\213\\237\\346\\234\\2729"'


def test_resource_order_matches_linker_with_eleven_vms(tmp_path):
    cpus, mems, vms = [], [], []
    for i in range(11):
        sz, hpa = 0x200000 + (i % 2) * 0x1000, 0x48000000 + i * 0x400000
        cpus.append(_cpu(f"phys_cpu{i}", i))
        mems.append(_rsvd(f"backing{i}", hpa, sz))
        vms.append(
            _vm(
                i,
                vcpus=f"<&guest{i}_cpu0 &phys_cpu{i}>",
                memory=f"<&guest_ram{i} &backing{i}>",
                cpus=[_cpu(f"guest{i}_cpu0", 0, freq=62500000)],
                ram=[_ram(f"guest_ram{i}", 0x40000000, sz)],
                chosen=f"chosen {{ zephyr,sram = &guest_ram{i}; }};",
            )
        )
    result = resolve(tmp_path, _host_dts(cpus=cpus, memories=mems, vms=vms))
    names = re.findall(r"ZVISOR_DT_VM_DEFINE\((\w+),", render(result))
    assert len(names) == 11 and names == sorted(names, key=lambda name: f"{name}_")


def test_generators_resolve_dts_without_host_config(tmp_path):
    source = tmp_path / "host.dts"
    source.write_text(NATIVE_VM, encoding="utf-8")
    zephyr = tmp_path / "build/zephyr"
    zephyr.mkdir(parents=True)
    resources = zephyr / "zvisor/zvisor.json"
    edt_cmd = [
        sys.executable, str(REPO / "scripts/dts/gen_edt.py"),
        "--dts", str(source), "--dtc-flags", "",
        "--bindings-dirs", str(REPO / "dts/bindings"),
        "--edt-pickle-out", str(zephyr / "edt.pickle"), "--dts-out", str(zephyr / "zephyr.dts"),
        "--zvisor-out", str(resources),
    ]  # fmt: skip
    subprocess.run(edt_cmd, check=True)
    assert "zephyr,zvisor" in resources.with_name("zephyr.zvisor.dts").read_text()
    assert "zephyr,zvisor" not in pickle.loads((zephyr / "edt.pickle").read_bytes()).compat2nodes
    header = zephyr / "include/generated/zephyr/zvisor_generated.h"
    vms_inc = zephyr / "include/generated/zephyr/zvisor_vms.inc"
    header.parent.mkdir(parents=True)
    cmd = [
        sys.executable, str(REPO / "scripts/zvisor/dts/gen_defines.py"),
        "--zvisor", str(resources),
        "--header-out", str(header), "--vms-out", str(vms_inc),
    ]  # fmt: skip
    subprocess.run(cmd, check=True, capture_output=True, text=True)
    assert "#define ZVISOR_GENERATED_VM_COUNT 1\n" in header.read_text()
    assert "ZVISOR_DT_VM_DEFINE(zvisor_vm_0, 0U, 0U, NULL, 0U, NULL, 0U," in vms_inc.read_text()

    source.write_text("/dts-v1/; / {};", encoding="utf-8")
    subprocess.run(edt_cmd, check=True)
    assert not resources.exists()
    assert not resources.with_name("zephyr.zvisor.dts").exists()
    assert subprocess.run(cmd, capture_output=True, text=True).returncode != 0
    omit_cmd = [arg for arg in cmd if arg not in ("--zvisor", str(resources))]
    subprocess.run(omit_cmd, check=True)
    assert "#define ZVISOR_GENERATED_VM_COUNT 0\n" in header.read_text()
    assert "ZVISOR_DT_VM_DEFINE" not in vms_inc.read_text()
