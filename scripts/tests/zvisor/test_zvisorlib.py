# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import json
import logging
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

import check_guest  # noqa: E402 -- Exercise the shipped Guest validator directly.
import gen_defines  # noqa: E402 -- Exercise the source-tree scripts directly.
import gen_dts  # noqa: E402
import validate  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import dtlib, edtlib  # noqa: E402
from extract import input_from_edt  # noqa: E402

import arch  # noqa: E402 -- Exercise the shipped architecture backends directly.
from arch import arm64 as arm64_arch  # noqa: E402

_PSCI = 'guest_psci: psci { compatible = "arm,psci-0.2"; method = "hvc"; status = "reserved"; };'
_CFG_PT = {"CONFIG_GIC_V3_VIRT": "y", "CONFIG_ARM64_VTIMER": "y"}


def _cpu(label, reg, *, unit=None, freq=None, psci=False, reserved=False, extra=""):
    u = reg if unit is None else unit
    parts = ['compatible = "arm,cortex-a53";', 'device_type = "cpu";', f"reg = <{reg:#x}>;"]
    if freq is not None:
        parts.insert(1, f"timebase-frequency = <{freq}>;")
    if psci:
        parts.append('enable-method = "psci";')
    if extra:
        parts.append(extra)
    if reserved:
        parts.append('status = "reserved";')
    return f"{label}: cpu@{u:x} {{ {' '.join(parts)} }};"


def _ram(label, addr, size):
    return (
        f'{label}: memory@{addr:x} {{ compatible = "mmio-sram"; device_type = "memory"; '
        f'reg = <{addr:#x} {size:#x}>; status = "reserved"; }};'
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
        cpus = [_cpu("guest_cpu0", 0, freq=62500000, reserved=True)]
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
    def __init__(self, host, source):
        self.host = host
        self.host_dts = source
        assert all(len(scc) == 1 for scc in host.scc_order)
        self.input = input_from_edt(host)


def extract(tmp_path, source=NATIVE_VM, bindings=None):
    path = tmp_path / "input.dts"
    path.write_text(source, encoding="utf-8")
    dirs = [str(REPO / "dts/bindings"), *([str(bindings)] if bindings is not None else [])]
    return Extraction(edtlib.EDT(str(path), dirs, default_prop_types=True), source)


def resolve(tmp_path, source=NATIVE_VM, bindings=None, **config):
    ext = extract(tmp_path, source, bindings)
    return validate.resolve(ext.input, ext.host, {"CONFIG_ARM64": "y", **config})


def resolve_pt(tmp_path, source, bindings=None, **config):
    return resolve(tmp_path, source, bindings=bindings, **_CFG_PT, **config)


def render(result):
    return gen_defines.render_vms(result)


def _export_and_check_guest(tmp_path, resources, *, board=None):
    output = tmp_path / "guest"
    gen_dts.generate(resources, 0, output, board=board, zephyr_base=REPO)
    guest = edtlib.EDT(str(output / "guest.dts"), [str(REPO / "dts/bindings")])
    check_guest.check(guest, json.loads((output / "guest.json").read_text()))
    return output, guest


def smp_source(
    vcpus="<&guest_cpu0 &phys_cpu>, <&guest_cpu1 &phys_cpu1>",
    *,
    psci=True,
    enable_psci=True,
    cpu1_reg=1,
    extra_nodes=(),
):
    return _host_dts(
        cpus=[_cpu("phys_cpu", 0), _cpu("phys_cpu1", 1)],
        vms=[
            _vm(
                vcpus=vcpus,
                virtual="<&guest_psci>" if psci else None,
                cpus=[
                    _cpu("guest_cpu0", 0, freq=62500000, psci=enable_psci, reserved=True),
                    _cpu(
                        "guest_cpu1",
                        cpu1_reg,
                        unit=1,
                        freq=62500000,
                        psci=enable_psci,
                        reserved=True,
                    ),
                ],
                nodes=(*([_PSCI] if psci else ()), *extra_nodes),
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
        "cpus": [_cpu("guest1_cpu0", 0, freq=62500000, reserved=True)],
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
            kw.get("guest_gic") or _gic("guest_gic", status="reserved"),
            _timer("guest_timer", "guest_gic", "reserved"),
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
        kw.get("guest_status", "reserved"),
    )
    return arm_timer_source(
        host_nodes=[*kw.get("extra_host_nodes", ()), host_u],
        passthrough="<&passthrough_uart &host_uart>",
        guest_nodes=[guest_u, *kw.get("extra_guest_nodes", ())],
        chosen=kw.get("chosen"),
        zvisor_name=kw.get("zvisor_name"),
    )


def ns16550_pt(host_props="", guest_extra="", extra_host=()):
    return passthrough_source(
        native="ns16550",
        host_extra=f"reg-shift = <0>; {host_props}".strip(),
        guest_extra=f"reg-shift = <0>; {guest_extra}".strip(),
        extra_host_nodes=extra_host,
    )


def passthrough_console_source(
    native="arm,pl011", console="&passthrough_uart", guest_status="reserved"
):
    chosen = (
        f"config {{ zephyr,sram = <&guest_ram>; zephyr,console = <{console}>; "
        "zephyr,shell-uart = <&passthrough_uart>; };"
    )
    extra = (
        {
            "native": "ns16550",
            "host_extra": "reg-shift = <0>; clock-frequency = <1843200>;",
            "guest_extra": "reg-shift = <0>;",
        }
        if native == "ns16550"
        else {}
    )
    return passthrough_source(guest_status=guest_status, chosen=chosen, **extra)


def cmsdk_timer_pt(clock_node=None, extra_guest=()):
    clock = clock_node or (
        'host_clock: clock { compatible = "fixed-clock"; #clock-cells = <0>; '
        "clock-frequency = <32768>; };"
    )
    return arm_timer_source(
        host_nodes=[
            clock,
            _dev(
                "host_timer",
                "timer",
                0xA000000,
                "arm,cmsdk-timer",
                0x1000,
                "gic",
                48,
                "clocks = <&host_clock>;",
                "disabled",
            ),
        ],
        passthrough="<&passthrough_timer &host_timer>",
        guest_nodes=[
            _dev(
                "passthrough_timer",
                "timer",
                0xB000000,
                "arm,cmsdk-timer",
                0x1000,
                "guest_gic",
                48,
                status="reserved",
            ),
            *extra_guest,
        ],
    )


def _bridge_pt(ranges, host_addr, size=0x1000):
    host_u = _dev("host_uart", "serial", host_addr, "arm,pl011", size, "gic", 32, status="disabled")
    guest_u = _dev(
        "passthrough_uart",
        "serial",
        0xA000000,
        "arm,pl011",
        size,
        "guest_gic",
        32,
        status="reserved",
    )
    return arm_timer_source(
        host_nodes=[
            f"bridge {{ #address-cells = <1>; #size-cells = <1>; ranges = {ranges}; {host_u} }};"
        ],
        passthrough="<&passthrough_uart &host_uart>",
        guest_nodes=[guest_u],
    )


def _assert_fixed_clock_export(
    tmp_path, resources, dev_path, freq, *, keep_prop=False, expect_binding=None
):
    nodes = {n.path: n for n in resources.vms[0].tree.walk()}
    node = nodes[dev_path]
    if keep_prop:
        assert node.number("clock-frequency") == freq
    else:
        assert node.prop("clock-frequency") is None
    clocks = node.prop("clocks")
    assert clocks is not None and len(clocks.references) == 1 and clocks.references[0].vm_id == 0
    clk = nodes[clocks.references[0].path]
    assert clk.path.startswith("/zvisor-clock-")
    assert clk.strings("compatible") == ("fixed-clock",)
    assert (clk.number("#clock-cells"), clk.number("clock-frequency")) == (0, freq)

    output, guest = _export_and_check_guest(tmp_path, resources)
    dev = guest.get_node(dev_path)
    if keep_prop:
        assert dev.props["clock-frequency"].val == freq
    else:
        assert "clock-frequency" not in dev.props
    if expect_binding:
        assert dev.binding_path.endswith(expect_binding)
    ctrl = dev.props["clocks"].val[0].controller
    assert ctrl.compats == ["fixed-clock"] and ctrl.props["clock-frequency"].val == freq
    return output, dev, clk


def test_extract_preserves_resource_scope(tmp_path):
    result = extract(tmp_path)
    path = tmp_path / "host.dts"
    path.write_text(result.host_dts)
    host = dtlib.DT(str(path))
    assert host.has_node("/zvisor")
    assert host.get_node("/zvisor/vm@0/cpus/cpu@0").props["compatible"].to_strings() == [
        "arm,cortex-a53"
    ]
    assert host.get_node("/zvisor/vm@0/cpus/cpu@0").props["status"].to_string() == "reserved"
    assert host.get_node("/zvisor/vm@0").props["compatible"].to_strings() == ["zephyr,zvisor-vm"]
    assert host.get_node("/reserved-memory/memory@48000000").props["reg"].to_nums() == [
        0x48000000,
        0x200000,
    ]
    nodes = {node.path: node for node in result.input.vms[0].root.walk()}
    memory = nodes["/memory@40000000"]
    assert memory.prop("reg").numbers() == (0x40000000, 0x200000)
    assert memory.prop("status") is None
    assert nodes["/"].prop("zephyr,zvisor-vcpus").references == (
        zvisorlib.NodeRef(0, "/cpus/cpu@0"),
        zvisorlib.NodeRef(None, "/cpus/cpu@0"),
    )
    assert nodes["/"].prop("zephyr,zvisor-memory").references == (
        zvisorlib.NodeRef(0, "/memory@40000000"),
        zvisorlib.NodeRef(None, "/reserved-memory/memory@48000000"),
    )
    assert nodes["/chosen"].prop("zephyr,sram").references == (
        zvisorlib.NodeRef(0, "/memory@40000000"),
    )


def test_host_mixed_properties_use_native_serializer(tmp_path):
    source = _host_dts(
        memories=[
            _rsvd("backing", 0x48000000, 0x200000, 'mixed = <7 &phys_cpu 9>, "literal", &phys_cpu;')
        ],
        host_nodes=['consumer { mixed = <7 &phys_cpu 9>, "literal &phys_cpu", &phys_cpu; };'],
    )
    result = extract(tmp_path, source)
    path = tmp_path / "host.dts"
    path.write_text(result.host_dts)
    host = dtlib.DT(str(path))
    prop = host.get_node("/consumer").props["mixed"]
    assert (
        tuple(zvisorlib.property_references(prop).values()) == (host.get_node("/cpus/cpu@0"),) * 2
    )
    assert b"literal &phys_cpu\0" in prop.value

    backing = result.host.get_node("/reserved-memory/memory@48000000")
    refs = zvisorlib.property_references(backing._node.props["mixed"])
    assert {node.path for node in refs.values()} == {"/cpus/cpu@0"} and len(refs) == 2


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
    ],
)
def test_rejects_invalid_cross_boundary_references(tmp_path, source, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        extract(tmp_path, source)


def test_host_string_and_guest_escape_serialization(tmp_path):
    source = _host_dts(host_nodes=['consumer { text = "A\\x1cB\u0085C\u2028D"; };'])
    host_path = tmp_path / "host.dts"
    host_path.write_text(extract(tmp_path, source).host_dts)
    assert (
        dtlib.DT(str(host_path)).get_node("/consumer").props["text"].to_string()
        == "A\x1cB\u0085C\u2028D"
    )

    guest = tmp_path / "guest.dts"
    guest.write_text('/dts-v1/;\n/ { text = "A\\aB\\vC\\x1bD"; };\n')
    tree = zvisorlib.extract_node(dtlib.DT(str(guest)).root, {"/": 0})
    assert tree.prop("text").strings() == ("A\aB\vC\x1bD",)
    round_path = tmp_path / "round.dts"
    round_path.write_text("/dts-v1/;\n" + zvisorlib.node_dts(tree, lambda ref: ref.path) + "\n")
    assert dtlib.DT(str(round_path)).get_node("/").props["text"].to_strings() == ["A\aB\vC\x1bD"]


def test_host_empty_cells_and_property_labels(tmp_path):
    source = _host_dts(
        memories=[
            "backing: memory@48000000 { reg = backing_start: <0x48000000 0x200000>; no-map; };"
        ],
        host_nodes=["consumer { pinctrl-0 = <>; bytes = []; flag; };"],
    )
    result = extract(tmp_path, source)
    path = tmp_path / "host.dts"
    path.write_text(result.host_dts)
    consumer = dtlib.DT(str(path)).get_node("/consumer")
    assert (
        consumer.props["pinctrl-0"].type is dtlib.Type.NUMS
        and consumer.props["pinctrl-0"].to_nodes() == []
    )
    assert (
        consumer.props["bytes"].type is dtlib.Type.BYTES
        and consumer.props["bytes"].to_bytes() == b""
    )
    assert consumer.props["flag"].type is dtlib.Type.EMPTY
    edtlib.EDT(str(path), [str(REPO / "dts/bindings")], default_prop_types=True)
    assert result.host.get_node("/reserved-memory/memory@48000000")._node.props[
        "reg"
    ].to_nums() == [
        0x48000000,
        0x200000,
    ]


def test_resolves_memory_against_host_edt(tmp_path):
    result = resolve(tmp_path)
    memory, window = result.memories[0], result.vms[0].boot_memory
    assert (memory.hpa, memory.size) == (0x48000000, 0x200000)
    assert (window.gpa, window.source, window.size) == (0x40000000, memory.path, 0x200000)
    assert result.vms[0].vcpus == (zvisorlib.VCPU(0, 0, True),)


def test_only_boot_cpu_is_marked_for_the_payload_entry(tmp_path):
    vms = render(resolve(tmp_path, smp_source(), CONFIG_MP_MAX_NUM_CPUS="2"))
    assert "ZVISOR_DT_VCPUS_DEFINE(zvisor_vm_0, 2," in vms
    assert "ZVISOR_DT_VM_DEFINE(zvisor_vm_0, 0U, 0U," in vms
    assert "ZVISOR_DT_VM_DEFINE(zvisor_vm_0, 0U, 1U," not in vms


def test_sparse_vm_id_names_its_payload_symbol(tmp_path):
    vms = render(resolve(tmp_path, _host_dts(vms=[_vm(7)])))
    assert "ZVISOR_DT_VM_PREPARE(zvisor_vm_0, zvisor_vm7_payload);" in vms
    assert ", zvisor_vm7_payload, 0x40000000);" in vms
    assert "zvisor_vm0_payload" not in vms


def _timebase_source(*, host_cpu_prop="", drop_host_cpus=False, vcpu_freq=62500000, inherit=False):
    return _host_dts(
        host_tb=None if drop_host_cpus else 62500000,
        cpus=[_cpu("phys_cpu", 0, extra=host_cpu_prop)],
        vms=[
            _vm(
                cpus_tb=vcpu_freq if inherit else None,
                cpus=[_cpu("guest_cpu0", 0, freq=None if inherit else vcpu_freq, reserved=True)],
            )
        ],
    )


@pytest.mark.parametrize(
    "kwargs",
    [
        {"host_cpu_prop": "timebase-frequency = <24000000>;", "vcpu_freq": 24000000},
        {"host_cpu_prop": "clock-frequency = <100000000>;", "drop_host_cpus": True},
        {"inherit": True, "vcpu_freq": 62500000},
    ],
)
def test_timebase_resolution_accepts_valid_sources(tmp_path, kwargs):
    assert resolve(tmp_path, _timebase_source(**kwargs)).vms[0].vcpus == (
        zvisorlib.VCPU(0, 0, True),
    )


@pytest.mark.parametrize(
    ("kwargs", "message"),
    [
        ({"vcpu_freq": 24000000}, "timebase-frequency 24000000 differs"),
        (
            {"host_cpu_prop": "timebase-frequency = <24000000>;"},
            "timebase-frequency 62500000 differs from Host counter 24000000",
        ),
        ({"inherit": True, "vcpu_freq": 24000000}, "timebase-frequency 24000000 differs"),
    ],
)
def test_timebase_resolution_rejects_mismatches(tmp_path, kwargs, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        resolve(tmp_path, _timebase_source(**kwargs))


@pytest.mark.parametrize(
    ("kwargs", "message"),
    [
        ({"psci": False}, "one virtual PSCI conduit"),
        ({"enable_psci": False}, "enable-method = psci"),
    ],
)
def test_arm_smp_psci_requirements(tmp_path, kwargs, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        resolve(tmp_path, smp_source(**kwargs), CONFIG_MP_MAX_NUM_CPUS="2")


def test_ignores_psci_below_disabled_ancestor(tmp_path):
    disabled = (
        'firmware { status = "disabled"; '
        'psci { compatible = "arm,psci-0.2"; method = "hvc"; status = "reserved"; }; };'
    )
    res = resolve(tmp_path, smp_source(extra_nodes=[disabled]), CONFIG_MP_MAX_NUM_CPUS="2")
    assert len(res.vms[0].vcpus) == 2


def test_resolves_guest_bus_ranges(tmp_path):
    soc = (
        "soc { #address-cells = <1>; #size-cells = <1>; ranges = <0 0x40000000 0x10000000>; "
        f"{_ram('guest_ram', 0, 0x200000)} }};"
    )
    res = resolve(tmp_path, _host_dts(vms=[_vm(ram=[], nodes=[soc])]))
    assert (res.vms[0].boot_memory.gpa, res.vms[0].boot_memory.path) == (
        0x40000000,
        "/soc/memory@0",
    )


@pytest.mark.parametrize(
    ("snippet", "message"),
    [
        (
            'serial@9000000 { compatible = "ns16550"; reg = <0x9000000 0x1000>; '
            "reg-shift = <0>; };",
            'status = "reserved" or "disabled"',
        ),
        (
            'missing { compatible = "test,missing-guest-binding"; };',
            'status = "reserved" or "disabled"',
        ),
        (
            'guest_clk: clock { compatible = "fixed-clock"; #clock-cells = <0>; '
            "clock-frequency = <1843200>; };",
            'status = "reserved" or "disabled"',
        ),
        (
            'serial@9000000 { compatible = "ns16550"; reg = <0x9000000 0x1000>; reg-shift = <0>; '
            'status = "reserved"; };',
            "explicit resource assignment",
        ),
    ],
)
def test_unassigned_or_native_device_rejected_in_vm_view(tmp_path, snippet, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        resolve(tmp_path, _host_dts(vms=[_vm(nodes=[snippet])]))


def test_zvisor_json_roundtrip_checks_schema_and_record_types(tmp_path):
    # Path, phandle-cell, bytes and raw property encodings survive the round trip.
    source = _host_dts(vms=[_vm(nodes=['data { blob = [de ad]; mixed = <1>, "text"; };'])])
    result = resolve(tmp_path, source)
    data = next(node for node in result.vms[0].tree.walk() if node.path == "/data")
    assert [(p.name, p.kind) for p in data.properties] == [("blob", "bytes"), ("mixed", "raw")]
    assert data.prop("blob").value == "dead"
    path = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(result, path)
    assert validate.read_zvisor(path) == result

    base = json.loads(path.read_text(encoding="utf-8"))
    for mutation, match in (
        (
            lambda d: d.__setitem__("schema_version", zvisorlib.RESOURCE_SCHEMA_VERSION + 1),
            "unsupported ZVisor resource format",
        ),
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
        (lambda d: d["vms"][0]["vcpus"][0].pop("pcpu"), r"vcpus\[0\]: expected VCPU"),
        (
            lambda d: d["vms"][0]["tree"]["children"][0]["properties"][0].__setitem__("value", {}),
            r"tree\.children\[0\]\.properties\[0\]\.value: expected",
        ),
        (
            lambda d: d["vms"][0]["tree"]["properties"][0].update(kind="path", value=[]),
            r"tree\.properties\[0\]: value does not match property kind 'path'",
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
            validate.read_zvisor(path)


def test_reference_export_drops_vm_root_label_and_host_metadata(tmp_path):
    result = resolve(tmp_path, _host_dts(vms=[_vm(label="vm0")]))
    output = tmp_path / "guest"
    gen_dts.generate(result, 0, output)
    tree = dtlib.DT(str(output / "guest.dts"))
    assert not tree.root.labels and tree.root.props["model"].to_string() == "vm0"
    for prop in ("zephyr,zvisor-vcpus", "zephyr,zvisor-memory", "zephyr,zvisor-boot-cpu"):
        assert prop not in tree.root.props
    assert tree.get_node("/memory@40000000").props["reg"].to_nums() == [0x40000000, 0x200000]
    assert "status" not in tree.get_node("/memory@40000000").props
    assert "status" not in tree.get_node("/cpus/cpu@0").props
    stamp = (output / "guest.dts").stat().st_mtime_ns
    gen_dts.generate(result, 0, output)
    assert (output / "guest.dts").stat().st_mtime_ns == stamp


def test_host_subwindow_uses_one_storage_source(tmp_path):
    sub = (
        "#address-cells = <1>; #size-cells = <1>; ranges = <0 0x48000000 0x200000>; "
        "tail: window@100000 { reg = <0x100000 0x100000>; };"
    )
    source = _host_dts(
        memories=[_rsvd("backing", 0x48000000, 0x200000, sub)],
        vms=[_vm(memory="<&guest_ram &tail>", ram=[_ram("guest_ram", 0x40000000, 0x100000)])],
    )
    result = resolve(tmp_path, source)
    window = result.vms[0].boot_memory
    assert (result.memories[0].path, result.memories[0].hpa) == (
        "/reserved-memory/memory@48000000",
        0x48000000,
    )
    assert (window.source_offset, window.size) == (0x100000, 0x100000)
    assert 'ZVISOR_DT_REGION_RAM("/memory@40000000", 0x40000000, 0x48100000, 0x100000,' in render(
        result
    )
    path = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(result, path)
    assert validate.read_zvisor(path) == result


def test_shared_regions_resolve_the_same_host_range(tmp_path):
    result = resolve(tmp_path, two_vm_source(), CONFIG_MP_MAX_NUM_CPUS="2")
    shared = [w for vm in result.vms for w in vm.memory if not w.boot]
    assert shared[0].source == shared[1].source == "/reserved-memory/memory@4a000000"
    assert len(result.memories) == 3
    output = render(result)
    assert output.count(", true)") == 2
    assert 'ZVISOR_DT_REGION_RAM("/memory@50000000", 0x50000000, 0x4a000000, 0x1000,' in output
    path = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(result, path)
    assert validate.read_zvisor(path) == result
    with pytest.raises(zvisorlib.ZvisorError, match="same Host reservation"):
        resolve(tmp_path, two_vm_source(vm0_shm="backing"), CONFIG_MP_MAX_NUM_CPUS="2")


def test_validate_shared_vms_accepts_distinct_host_backing(tmp_path):
    gen_dts.validate_shared_vms(
        resolve(tmp_path, two_vm_source(), CONFIG_MP_MAX_NUM_CPUS="2"), [0, 1]
    )


@pytest.mark.parametrize(
    ("vm1_kw", "message"),
    [
        pytest.param(
            {"virtual": "<&vm1_gic>", "nodes": [_gic("vm1_gic", status="reserved")]},
            "Guest hardware differs",
            id="device",
        ),
        pytest.param(
            {
                "ram": [
                    _ram("guest_ram1", 0x41000000, 0x200000),
                    _ram("guest_shm1", 0x50000000, 0x1000),
                ]
            },
            "Guest hardware properties differ",
            id="memory",
        ),
        pytest.param(
            {"boot_cpu": 1, "cpus": [_cpu("guest1_cpu0", 1, freq=62500000, reserved=True)]},
            "boot vCPU",
            id="boot-vcpu",
        ),
    ],
)
def test_validate_shared_vms_rejects_mismatches(tmp_path, vm1_kw, message):
    result = resolve(tmp_path, two_vm_source(vm1_kw=vm1_kw), CONFIG_MP_MAX_NUM_CPUS="2")
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        gen_dts.validate_shared_vms(result, [0, 1])


def _multi_mem_vm(mems, mem_map, rams):
    return _host_dts(memories=mems, vms=[_vm(memory=mem_map, ram=rams)])


@pytest.mark.parametrize(
    ("source", "cfg", "message"),
    [
        pytest.param(
            _host_dts(vms=[_vm(ram=[_ram("guest_ram", 0x40000001, 0x200000)])]),
            {},
            "not aligned",
            id="unaligned-gpa",
        ),
        pytest.param(
            _host_dts(vms=[_vm(ram=[_ram("guest_ram", 0x40000000, 0x300000)])]),
            {},
            "exceeds its Host source",
            id="ram-exceeds-backing",
        ),
        pytest.param(
            _host_dts(vms=[_vm(boot_cpu=9)]), {}, "one boot vCPU is required", id="missing-boot-cpu"
        ),
        pytest.param(
            _host_dts(vms=[_vm(memory="<&guest_ram &phys_cpu>")]),
            {},
            "reserved-memory",
            id="non-rsvd-backing",
        ),
        pytest.param(_host_dts(vms=[_vm(reg="<0 1>")]), {}, "max-len", id="vm-reg-len"),
        pytest.param(
            smp_source("<&guest_cpu0 &phys_cpu>, <&guest_cpu1 &phys_cpu>"),
            {"CONFIG_MP_MAX_NUM_CPUS": "2"},
            "two vCPUs share one physical CPU",
            id="same-pcpu-in-vm",
        ),
        pytest.param(
            two_vm_source(vm1_kw={"reg": 0}),
            {"CONFIG_MP_MAX_NUM_CPUS": "2"},
            "duplicate VM identifier",
            id="dup-vm-id",
        ),
        pytest.param(
            smp_source(cpu1_reg=0),
            {"CONFIG_MP_MAX_NUM_CPUS": "2"},
            "duplicate vCPUs",
            id="dup-vcpu-id",
        ),
        pytest.param(
            _host_dts(vms=[_vm(cpus=[_cpu("guest_cpu0", 16, freq=62500000, reserved=True)])]),
            {},
            "invalid vCPU affinity",
            id="aff0-oob",
        ),
        pytest.param(
            two_vm_source(vm1_pcpu="phys_cpu"),
            {"CONFIG_MP_MAX_NUM_CPUS": "2"},
            "physical CPU",
            id="cross-vm-pcpu",
        ),
        pytest.param(
            two_vm_source(vm1_ram="backing"),
            {"CONFIG_MP_MAX_NUM_CPUS": "2"},
            "boot memory cannot be shared",
            id="shared-boot-ram",
        ),
        pytest.param(
            _multi_mem_vm(
                [_rsvd("backing", 0x48000000, 0x200000), _rsvd("shared", 0x4A000000, 0x200000)],
                "<&guest_ram &backing>, <&shared_ram &shared>, <&shared_tail &shared>",
                [
                    _ram("guest_ram", 0x40000000, 0x200000),
                    _ram("shared_ram", 0x50000000, 0x100000),
                    _ram("shared_tail", 0x60000000, 0x100000),
                ],
            ),
            {},
            "same Host reservation",
            id="same-vm-dup-rsvd",
        ),
        pytest.param(
            _multi_mem_vm(
                [_rsvd("backing", 0x48000000, 0x200000), _rsvd("backing2", 0x4A000000, 0x100000)],
                "<&guest_ram &backing>, <&extra &backing2>",
                [_ram("guest_ram", 0x40000000, 0x200000), _ram("extra", 0x40100000, 0x100000)],
            ),
            {},
            "overlaps",
            id="gpa-overlap",
        ),
        pytest.param(
            NATIVE_VM,
            {"CONFIG_SRAM_BASE_ADDRESS": "0x48000000", "CONFIG_SRAM_SIZE": "4096"},
            "managed Host RAM",
            id="host-sram-overlap",
        ),
    ],
)
def test_invalid_assignments_fail_before_codegen(tmp_path, source, cfg, message):
    with pytest.raises((zvisorlib.ZvisorError, edtlib.EDTError), match=message):
        resolve(tmp_path, source, **cfg)


def test_unicode_c_string_is_portable():
    encoded = gen_defines.c_string("虚拟机9")
    assert encoded == '"\\350\\231\\232\\346\\213\\237\\346\\234\\2729"' and encoded.isascii()


def test_failed_export_preserves_previous_package(tmp_path):
    output = tmp_path / "guest"
    gen_dts.generate(
        resolve_pt(tmp_path, passthrough_console_source()),
        0,
        output,
        board="zvisor_vm",
        zephyr_base=REPO,
    )

    def snapshot():
        return {
            str(p.relative_to(output)): p.read_bytes() for p in output.rglob("*") if p.is_file()
        }

    before = snapshot()
    broken = resolve_pt(tmp_path, passthrough_console_source(console="&guest_gic"))
    with pytest.raises(zvisorlib.ZvisorError, match="zephyr,console must reference"):
        gen_dts.generate(broken, 0, output, board="zvisor_vm", zephyr_base=REPO)
    assert before == snapshot()


def test_generator_reads_the_native_edt(tmp_path):
    extracted = extract(tmp_path)
    zephyr = tmp_path / "build/zephyr"
    zephyr.mkdir(parents=True)
    with (zephyr / "edt.pickle").open("wb") as stream:
        pickle.dump(extracted.host, stream)
    (zephyr / ".config").write_text("CONFIG_ARM64=y\n", encoding="utf-8")
    header = zephyr / "include/generated/zephyr/zvisor_generated.h"
    vms_inc = zephyr / "include/generated/zephyr/zvisor_vms.inc"
    header.parent.mkdir(parents=True)
    cmd = [
        sys.executable, str(REPO / "scripts/zvisor/dts/gen_defines.py"),
        "--edt-pickle", str(zephyr / "edt.pickle"), "--host-config", str(zephyr / ".config"),
        "--header-out", str(header), "--vms-out", str(vms_inc),
        "--zvisor-out", str(zephyr / "zvisor/zvisor.json"),
    ]  # fmt: skip
    subprocess.run(cmd, check=True, capture_output=True, text=True)
    generated_header = header.read_text()
    for line in (
        "#ifndef ZEPHYR_ZVISOR_GENERATED_H_\n",
        "#define ZVISOR_GENERATED_VM_COUNT 1\n",
        "#define ZVISOR_GENERATED_VCPU_COUNT 1\n",
        "#define ZVISOR_GENERATED_STAGE2_TABLES_TOTAL 2\n",
        "#define ZVISOR_GENERATED_STAGE2_TABLES_MAX 2\n",
        "#define ZVISOR_GENERATED_VM_VCPU_COUNTS { 1 }\n",
        "#define ZVISOR_GENERATED_VM_STAGE2_TABLES { 2 }\n",
    ):
        assert line in generated_header
    assert "struct " not in generated_header and "#include" not in generated_header
    generated_vms = vms_inc.read_text()
    for line in (
        'ZVISOR_DT_REGION_RAM("/memory@40000000", 0x40000000, 0x48000000, 0x200000, '
        "ZVISOR_REGION_PERM_READ | ZVISOR_REGION_PERM_WRITE | ZVISOR_REGION_PERM_EXEC, false)",
        "ZVISOR_DT_VM_PREPARE(zvisor_vm_0, zvisor_vm0_payload);",
        "ZVISOR_DT_VCPU_CONFIGS_DEFINE(zvisor_vm_0,",
        "ZVISOR_DT_VCPUS_DEFINE(zvisor_vm_0, 1,",
        "ZVISOR_DT_VADDR_DEFINE(zvisor_vm_0,",
        "ZVISOR_DT_VM_DEFINE(zvisor_vm_0, 0U, 0U, NULL, 0U, NULL, 0U, "
        "zvisor_vm0_payload, 0x40000000);",
    ):
        assert line in generated_vms
    for forbidden in (
        "struct zvisor_",
        "static ",
        "extern ",
        "BUILD_ASSERT",
        "ZVISOR_N",
        ".mappings",
        "zvisor_vaddr_mapping",
        ".pcpus",
        ".pcpu_count",
    ):
        assert forbidden not in generated_vms
    assert validate.read_zvisor(zephyr / "zvisor/zvisor.json").vms[0].id == 0


def test_render_header_sizes_stage2_and_omits_for_non_arm64(tmp_path):
    result = resolve(tmp_path, smp_source(), CONFIG_MP_MAX_NUM_CPUS="2")
    cfg = {"CONFIG_ARM64": "y", "CONFIG_ARM64_PA_BITS": "40", "CONFIG_MMU_PAGE_SIZE": "4096"}
    arm64_header = gen_defines.render_header(result, cfg)
    for line in (
        "#define ZVISOR_GENERATED_VM_COUNT 1\n",
        "#define ZVISOR_GENERATED_VCPU_COUNT 2\n",
        "#define ZVISOR_GENERATED_MAX_VCPUS_PER_VM 2\n",
        "#define ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM 0\n",
        "#define ZVISOR_GENERATED_MAX_VIRQ_PER_VM 0\n",
        "#define ZVISOR_GENERATED_STAGE2_TABLES_TOTAL 3\n",
        "#define ZVISOR_GENERATED_STAGE2_TABLES_MAX 3\n",
        "#define ZVISOR_GENERATED_VM_VCPU_COUNTS { 2 }\n",
        "#define ZVISOR_GENERATED_VM_STAGE2_TABLES { 3 }\n",
    ):
        assert line in arm64_header
    assert (
        arm64_arch.stage2_table_count(
            [(0x40000000, 0x48000000, 0x200000), (0x09000000, 0x09000000, 0x1000)], cfg
        )
        == 5
    )

    non_arm64 = gen_defines.render_header(result, {})
    for line in (
        "#define ZVISOR_GENERATED_VM_COUNT 1\n",
        "#define ZVISOR_GENERATED_VCPU_COUNT 2\n",
        "#define ZVISOR_GENERATED_VM_VCPU_COUNTS { 2 }\n",
    ):
        assert line in non_arm64
    for sym in (
        "ZVISOR_GENERATED_STAGE2_TABLES_TOTAL",
        "ZVISOR_GENERATED_STAGE2_TABLES_MAX",
        "ZVISOR_GENERATED_VM_STAGE2_TABLES",
    ):
        assert sym not in non_arm64


def test_stage2_uses_concatenated_l1_root_tables():
    for bits, expected in ((32, 1), (40, 1), (42, 1), (43, 1), (44, 0), (30, 2), (21, 3)):
        assert arm64_arch.stage2_base_level(bits, 12) == expected
    for pa_bits, regions, expected in (
        ("40", [(0x40000000, 0x40000000, 0x1000)], 4),
        ("40", [(0x8040000000, 0x8040000000, 0x1000)], 4),
        ("40", [(0x40000000, 0x40000000, 0x1000), (0x8040000000, 0x8040000000, 0x1000)], 6),
        ("42", [(0x40000000, 0x40000000, 0x1000)], 10),
        ("42", [(0x40000000, 0x40000000, 0x1000), (0x38040000000, 0x38040000000, 0x1000)], 12),
    ):
        assert (
            arm64_arch.stage2_table_count(
                regions, {"CONFIG_ARM64_PA_BITS": pa_bits, "CONFIG_MMU_PAGE_SIZE": "4096"}
            )
            == expected
        )


@pytest.mark.parametrize(
    ("region", "expected"),
    [
        ((0x100000000, 0x40000000, 0x1000), None),
        ((0x40000000, 0x100000000, 0x1000), None),
        ((0xFFFFFFF0, 0x40000000, 0x20), None),
        ((0xFFFFF000, 0xFFFFF000, 0x1000), 3),
    ],
)
def test_stage2_physical_address_bit_limits(region, expected):
    cfg = {"CONFIG_ARM64_PA_BITS": "32", "CONFIG_MMU_PAGE_SIZE": "4096"}
    if expected is None:
        with pytest.raises(zvisorlib.ZvisorError, match="CONFIG_ARM64_PA_BITS"):
            arm64_arch.stage2_table_count([region], cfg)
    else:
        assert arm64_arch.stage2_table_count([region], cfg) == expected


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
                cpus=[_cpu(f"guest{i}_cpu0", 0, freq=62500000, reserved=True)],
                ram=[_ram(f"guest_ram{i}", 0x40000000, sz)],
                chosen=f"chosen {{ zephyr,sram = &guest_ram{i}; }};",
            )
        )
    result = resolve(
        tmp_path, _host_dts(cpus=cpus, memories=mems, vms=vms), CONFIG_MP_MAX_NUM_CPUS="11"
    )
    names = re.findall(r"ZVISOR_DT_VM_DEFINE\((\w+),", render(result))
    assert len(names) == 11 and names == sorted(names, key=lambda name: f"{name}_")
    assert (
        "ZVISOR_GENERATED_VM_STAGE2_TABLES { 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2 }"
        in gen_defines.render_header(result, {"CONFIG_ARM64": "y"})
    )


def test_resolves_passthrough_interrupt_ownership(tmp_path):
    resources = resolve_pt(tmp_path, passthrough_source())
    item = resources.vms[0].passthrough[0]
    assert (item.host_irq, item.guest_irq, item.priority) == (64, 64, 160)
    assert "ZVISOR_DT_PASSTHROUGH(64, 64, 160)" in render(resources)
    path = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(resources, path)
    assert validate.read_zvisor(path) == resources


def test_defines_passthrough_console_vm(tmp_path):
    vms = render(resolve_pt(tmp_path, passthrough_console_source()))
    assert (
        "ZVISOR_DT_VM_DEFINE(zvisor_vm_0, 0U, 0U, ZVISOR_DT_VDEVS_PTR(zvisor_vm_0), "
        "ZVISOR_DT_VDEVS_COUNT(zvisor_vm_0), ZVISOR_DT_PASSTHROUGHS_PTR(zvisor_vm_0), "
        "ZVISOR_DT_PASSTHROUGHS_COUNT(zvisor_vm_0), zvisor_vm0_payload, 0x40000000);" in vms
    )


def test_renamed_collection_skips_host_irq_ownership(tmp_path):
    def make_source(other_irq):
        other = (
            'vm-collection-other { compatible = "arm,pl011"; reg = <0x9100000 0x1000>; '
            f"interrupt-parent = <&gic>; interrupts = <0 {other_irq} 2 160>; }};"
        )
        return passthrough_source(extra_host_nodes=[other], zvisor_name="vm-collection")

    assert resolve_pt(tmp_path, make_source(33)).vms[0].passthrough[0].host_irq == 64
    with pytest.raises(zvisorlib.ZvisorError, match="used by an enabled Host device"):
        resolve_pt(tmp_path, make_source(32))


SECONDARY_INTC_BINDING = """\
description: Secondary interrupt controller used by the export tests
compatible: "zvisor,secondary-intc"
interrupt-cells: [type, irq, flags]
"""

SECONDARY_INTC_NODES = (
    'secondary: interrupt-controller@9800000 { compatible = "zvisor,secondary-intc"; '
    "interrupt-controller; #interrupt-cells = <3>; };",
    'secondary_serial: serial@9801000 { compatible = "arm,pl011"; reg = <0x9801000 0x1000>; '
    "interrupt-parent = <&secondary>; interrupts = <0 5 2>; };",
)


def test_secondary_interrupt_controller_irq_rules(tmp_path):
    bindings = tmp_path / "secondary-bindings"
    bindings.mkdir(exist_ok=True)
    (bindings / "zvisor,secondary-intc.yaml").write_text(SECONDARY_INTC_BINDING, encoding="utf-8")
    source = passthrough_source(5, 5, extra_host_nodes=SECONDARY_INTC_NODES)
    pt = resolve_pt(tmp_path, source, bindings=bindings).vms[0].passthrough[0]
    assert (pt.host_irq, pt.guest_irq) == (37, 37)

    bad = source.replace(
        "interrupt-parent = <&gic>; interrupts = <0 5 2 160>;",
        "interrupt-parent = <&secondary>; interrupts = <0 5 2>;",
        1,
    )
    with pytest.raises(zvisorlib.ZvisorError, match="primary arm,gic-v3"):
        resolve_pt(tmp_path, bad, bindings=bindings)


def test_disabled_chosen_gic_does_not_shadow_enabled_gic(tmp_path):
    disabled = (
        _gic("disabled_gic", 0x8100000, 0x81A0000, status="disabled"),
        "chosen { zephyr,intc = &disabled_gic; };",
    )
    extracted = extract(tmp_path, passthrough_source(extra_host_nodes=disabled))
    chosen = extracted.host.chosen_node("zephyr,intc")
    assert chosen is not None and chosen.status == "disabled"
    item = (
        validate.resolve(extracted.input, extracted.host, {"CONFIG_ARM64": "y", **_CFG_PT})
        .vms[0]
        .passthrough[0]
    )
    assert (item.host_irq, item.guest_irq) == (64, 64)


@pytest.mark.parametrize("native", ["arm,pl011", "arm,pl031"])
def test_passthrough_native_compatible_is_not_a_host_driver_binding(tmp_path, native):
    result = extract(tmp_path, passthrough_source(native=native))
    guest_path = "/zvisor/vm@0/serial@a000000"
    assert result.host.get_node(guest_path).status == "reserved"
    for compat in ("arm,pl011", "arm,pl031"):
        assert guest_path not in [node.path for node in result.host.compat2okay.get(compat, [])]


def test_rejects_zvisor_compatible_as_passthrough_guest_hardware(tmp_path):
    source = passthrough_source().replace(
        'compatible = "arm,pl011"; reg = <0xa000000 0x1000>;',
        'compatible = "arm,pl011", "zephyr,zvisor-vm"; reg = <0xa000000 0x1000>;',
    )
    with pytest.raises(zvisorlib.ZvisorError, match="cannot use a ZVisor compatible"):
        extract(tmp_path, source)


@pytest.mark.parametrize("mode", ["ns16550_host_clock", "ns16550_guest_clock", "arm_pl011"])
def test_passthrough_export_preserves_native_edt_properties(tmp_path, caplog, mode):
    sources = {
        "ns16550_host_clock": (ns16550_pt("clock-frequency = <1843200>;"), "ns16550"),
        "ns16550_guest_clock": (ns16550_pt(guest_extra="clock-frequency = <1843200>;"), "ns16550"),
        "arm_pl011": (passthrough_source(), "arm,pl011"),
    }
    source, native = sources[mode]
    with caplog.at_level(logging.WARNING, logger="devicetree.edtlib"):
        extracted = extract(tmp_path, source)
    host_path = "/zvisor/vm@0/serial@a000000"
    host_node = extracted.host.get_node(host_path)
    assert host_node.status == "reserved" and host_node.binding_path is not None
    assert [r.getMessage() for r in caplog.records if host_path in r.getMessage()] == []
    if mode == "ns16550_guest_clock":
        assert host_node.props["clock-frequency"].val == 1843200

    resources = validate.resolve(extracted.input, extracted.host, {"CONFIG_ARM64": "y", **_CFG_PT})
    vm = resources.vms[0]
    assert len(vm.passthrough) == 1 and vm.passthrough[0].host_irq == 64
    output, guest = _export_and_check_guest(tmp_path, resources)
    dts = (output / "guest.dts").read_text(encoding="utf-8")
    assert "zephyr,zvisor-passthrough" not in dts and "zephyr,zvisor-virtual" not in dts
    node = guest.get_node("/serial@a000000")
    assert node.compats == [native] and node.binding_path is not None and node.status == "okay"
    if native == "ns16550":
        assert all(d.model != "ns16550" for d in vm.devices)
        assert (node.props["reg-shift"].val, node.props["clock-frequency"].val) == (0, 1843200)
        assert node.binding_path.endswith("serial/ns16550.yaml")


def test_disabled_passthrough_exports_cleanly(tmp_path):
    resources = resolve_pt(tmp_path, passthrough_source(guest_status="disabled"))
    assert not resources.vms[0].passthrough
    _, guest = _export_and_check_guest(tmp_path, resources)
    assert guest.get_node("/serial@a000000").status == "disabled"


@pytest.mark.parametrize("native", ["ns16550", "arm,pl011"])
def test_passthrough_console_keeps_serial_config(tmp_path, native):
    output, guest = _export_and_check_guest(
        tmp_path, resolve_pt(tmp_path, passthrough_console_source(native)), board="zvisor_vm"
    )
    conf = (output / "guest.conf").read_text(encoding="utf-8").splitlines()
    for option in ("SERIAL", "CONSOLE", "UART_CONSOLE", "PRINTK"):
        assert f"CONFIG_{option}=n" not in conf
    uart = guest.get_node("/serial@a000000")
    assert uart.compats == [native] and "uart0" in uart.labels
    assert (
        guest.chosen_node("zephyr,console") is uart
        and guest.chosen_node("zephyr,shell-uart") is uart
    )


@pytest.mark.parametrize(
    ("extra_prop", "frequency"),
    [("", 1843200), ("clock-frequency = <24000000>; ", 24000000)],
)
def test_passthrough_pl011_resolves_fixed_clock_reference(tmp_path, extra_prop, frequency):
    clock = (
        'host_clock: clock { compatible = "fixed-clock"; #clock-cells = <0>; '
        f"clock-frequency = <{frequency}>; }};"
    )
    source = passthrough_source(
        extra_host_nodes=[clock],
        host_extra=f"{extra_prop}clocks = <&host_clock>; current-speed = <115200>;",
    )
    _, uart, clk = _assert_fixed_clock_export(
        tmp_path, resolve_pt(tmp_path, source), "/serial@a000000", frequency
    )
    assert (clk.path, clk.labels) == ("/zvisor-clock-0", ("zvisor_clock_0",))
    assert uart.props["current-speed"].val == 115200


def _checked_header(guest_dts, header):
    pickle_path = header.with_suffix(".edt.pickle")
    commands = [
        [
            sys.executable, str(REPO / "scripts/dts/gen_edt.py"),
            "--dts", str(guest_dts), "--bindings-dirs", str(REPO / "dts/bindings"),
            "--dtc-flags", "", "--dts-out", str(header.with_suffix(".dts")),
            "--edt-pickle-out", str(pickle_path),
        ],
        [
            sys.executable, str(REPO / "scripts/dts/gen_defines.py"),
            "--edt-pickle", str(pickle_path), "--header-out", str(header),
        ],
    ]  # fmt: skip
    for command in commands:
        result = subprocess.run(command, capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
    return header.read_text(encoding="utf-8")


def test_passthrough_pl011_explicit_clock_frequency_gets_a_provider(tmp_path):
    resources = resolve_pt(
        tmp_path, passthrough_source(guest_extra="clock-frequency = <24000000>;")
    )
    output, uart, _ = _assert_fixed_clock_export(
        tmp_path, resources, "/serial@a000000", 24000000, keep_prop=True
    )
    assert uart.compats == ["arm,pl011"]
    header = _checked_header(output / "guest.dts", tmp_path / "checked.h")
    assert "#define DT_N_S_serial_a000000_P_clocks_IDX_0_PH DT_N_S_zvisor_clock_0" in header


@pytest.mark.parametrize("host_compat", ["ns16550", "snps,dw-apb-uart"])
def test_passthrough_ns16550_propagates_fixed_clock_frequency(tmp_path, host_compat):
    clock = (
        'host_clock: clock { compatible = "fixed-clock"; #clock-cells = <0>; '
        "clock-frequency = <1843200>; };"
    )
    source = ns16550_pt("clocks = <&host_clock>;", extra_host=[clock])
    if host_compat != "ns16550":
        source = source.replace('compatible = "ns16550";', f'compatible = "{host_compat}";', 1)
    node = next(
        n for n in resolve_pt(tmp_path, source).vms[0].tree.walk() if n.path == "/serial@a000000"
    )
    assert node.number("clock-frequency") == 1843200 and node.prop("clocks") is None


def test_passthrough_timer_synthesizes_fixed_clock(tmp_path):
    _assert_fixed_clock_export(
        tmp_path,
        resolve_pt(tmp_path, cmsdk_timer_pt()),
        "/timer@b000000",
        32768,
        expect_binding="counter/arm,cmsdk-timer.yaml",
    )


_CLKGEN = (
    'host_clock: clock@0 { compatible = "adi,axi-clkgen"; reg = <0x0 0x1000>; '
    "#clock-cells = <0>; clock-frequency = <32768>; };"
)


@pytest.mark.parametrize(
    "source",
    [
        pytest.param(cmsdk_timer_pt(_CLKGEN), id="timer-clkgen"),
        pytest.param(ns16550_pt("clocks = <&host_clock>;", extra_host=[_CLKGEN]), id="uart-clkgen"),
        pytest.param(
            ns16550_pt(
                "clocks = <&host_clock 0>;",
                extra_host=[
                    'host_clock: clock { compatible = "aspeed,ast10x0-clock"; '
                    "#clock-cells = <1>; };"
                ],
            ),
            id="uart-no-fixed-rate",
        ),
    ],
)
def test_rejects_non_fixed_clock_passthrough_rate(tmp_path, source):
    with pytest.raises(zvisorlib.ZvisorError, match="cannot be represented"):
        resolve_pt(tmp_path, source)


def test_synthesized_passthrough_clock_avoids_path_and_label_collisions(tmp_path):
    source = cmsdk_timer_pt(
        extra_guest=(
            "zvisor-clock-0 { };",
            "zvisor_clock_1: custom-clock { };",
            "zvisor-clock-1 { };",
        )
    )
    nodes = {n.path: n for n in resolve_pt(tmp_path, source).vms[0].tree.walk()}
    clock_path = nodes["/timer@b000000"].prop("clocks").references[0].path
    assert clock_path == "/zvisor-clock-2" and nodes[clock_path].labels == ("zvisor_clock_2",)


def test_zephyr_export_replaces_inherited_board_devices(tmp_path):
    output, edt = _export_and_check_guest(
        tmp_path, resolve_pt(tmp_path, arm_timer_source()), board="zvisor_vm"
    )
    tree = dtlib.DT(str(output / "guest.dts"))
    assert not tree.has_node("/soc")
    assert not any(
        "arm,pl011" in node.props["compatible"].to_strings()
        for node in tree.node_iter()
        if "compatible" in node.props
    )
    # Verify the independently shipped checker detects a changed interrupt,
    # even though all CPU and MMIO register windows still match.
    edt.get_node("/timer").interrupts[2].data["irq"] = 12
    changed = tmp_path / "changed.pickle"
    with changed.open("wb") as stream:
        pickle.dump(edt, stream)
    cmd = [
        sys.executable, str(REPO / "scripts/zvisor/dts/check_guest.py"),
        "--zephyr-base", str(REPO), "--edt-pickle", str(changed),
        "--manifest", str(output / "guest.json"),
    ]  # fmt: skip
    checked = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert checked.returncode != 0 and "hardware properties changed at /timer" in checked.stderr


def test_zephyr_export_adds_canonical_guest_labels(tmp_path):
    output = tmp_path / "guest"
    gen_dts.generate(
        resolve_pt(tmp_path, passthrough_console_source()),
        0,
        output,
        board="zvisor_vm",
        zephyr_base=REPO,
    )
    tree = dtlib.DT(str(output / "guest.dts"))
    assert "sram0" in tree.get_node("/memory@40000000").labels
    assert "uart0" in tree.get_node("/serial@a000000").labels
    assert "gic" in tree.get_node("/interrupt-controller@8000000").labels


def test_defines_emulated_device_windows(tmp_path):
    vms = render(resolve_pt(tmp_path, arm_timer_source()))
    # The timer has no register window, so the GIC is the only vdev.
    assert "ZVISOR_DT_VDEVS_DEFINE(zvisor_vm_0, 1," in vms
    assert "ZVISOR_DT_VDEV_CONFIG(0, 160, false, 0U)" in vms
    assert (
        'ZVISOR_DT_VDEV_ENTRY(zvisor_vm_0, "/interrupt-controller@8000000", "arm,gic-v3", 0)' in vms
    )
    for index, (address, size) in enumerate(((0x8000000, 0x10000), (0x80A0000, 0x20000))):
        assert f"ZVISOR_DT_VDEV_WINDOW(zvisor_vm_0, 0, {index})" in vms
        assert (
            'ZVISOR_DT_REGION_MMIO_EMULATED(zvisor_vm_0, "/interrupt-controller@8000000", '
            f"{address:#x}, {size:#x}, ZVISOR_REGION_PERM_READ | ZVISOR_REGION_PERM_WRITE, "
            f"{index})" in vms
        )


def test_payload_token_and_physical_cpu_identity_preserved(tmp_path):
    source = _host_dts(
        cpus=[_cpu("phys_cpu1", 1), _cpu("phys_cpu", 0)],
        vms=[_vm(vcpus="<&guest_cpu0 &phys_cpu1>")],
    )
    result = resolve(tmp_path, source, CONFIG_MP_MAX_NUM_CPUS="2")
    assert result.vms[0].vcpus[0].pcpu == 1 and result.vms[0].physical_cpus == (1,)
    output = render(result)
    assert "ZVISOR_DT_VM_PREPARE(zvisor_vm_0, zvisor_vm0_payload);" in output
    assert ", zvisor_vm0_payload, 0x40000000);" in output


def test_non_overlapping_windows_stay_private(tmp_path):
    windows = (
        "#address-cells = <1>; #size-cells = <1>; "
        "win0: window@0 { reg = <0x48000000 0x200000>; }; "
        "win1: window@200000 { reg = <0x48200000 0x200000>; };"
    )
    source = _multi_mem_vm(
        [_rsvd("backing", 0x48000000, 0x400000, windows)],
        "<&guest_ram &win0>, <&guest_ram2 &win1>",
        [_ram("guest_ram", 0x40000000, 0x200000), _ram("guest_ram2", 0x50000000, 0x200000)],
    )
    assert render(resolve(tmp_path, source)).count(", false)") == 2


@pytest.mark.parametrize(
    ("console_mode", "disabled"),
    [
        ("no_uart", {"SERIAL", "CONSOLE", "UART_CONSOLE", "PRINTK"}),
        ("uart", {"CONSOLE", "UART_CONSOLE", "PRINTK"}),
        ("string", set()),
    ],
)
def test_zephyr_export_configures_console(tmp_path, console_mode, disabled):
    source = (
        arm_timer_source()
        if console_mode == "no_uart"
        else passthrough_source(
            chosen='chosen { zephyr,sram = &guest_ram; zephyr,console = "/serial@a000000"; };'
            if console_mode == "string"
            else None
        )
    )
    output, _ = _export_and_check_guest(tmp_path, resolve_pt(tmp_path, source), board="zvisor_vm")
    conf = (output / "guest.conf").read_text(encoding="utf-8").splitlines()
    assert conf[0] == "# Generated by ZVisor"
    for option in ("SERIAL", "CONSOLE", "UART_CONSOLE", "PRINTK"):
        assert (f"CONFIG_{option}=n" in conf) == (option in disabled)


@pytest.mark.parametrize(
    "kwargs", [{"console": "&guest_gic"}, {"console": "123"}, {"guest_status": "disabled"}]
)
def test_zephyr_export_rejects_invalid_console(tmp_path, kwargs):
    resources = resolve_pt(tmp_path, passthrough_console_source(**kwargs))
    with pytest.raises(zvisorlib.ZvisorError, match="zephyr,console must reference"):
        gen_dts.generate(resources, 0, tmp_path / "guest", board="zvisor_vm", zephyr_base=REPO)


def test_cli_exports_and_verifies_guest_with_board(tmp_path):
    zvisor = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(resolve_pt(tmp_path, arm_timer_source()), zvisor)
    output = tmp_path / "guest"
    cmd = [
        sys.executable, str(REPO / "scripts/zvisor/dts/gen_dts.py"),
        "--zvisor", str(zvisor), "--vm-id", "0", "--board", "zvisor_vm",
        "--output-dir", str(output), "--zephyr-base", str(REPO), "--verify",
    ]  # fmt: skip
    result = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr
    assert sorted(p.name for p in output.iterdir()) == ["guest.conf", "guest.dts", "guest.json"]


@pytest.mark.parametrize(
    ("source", "cfg", "message"),
    [
        pytest.param(
            arm_timer_source(
                guest_gic=(
                    'disabled_bus { status = "disabled"; #address-cells = <1>; #size-cells = <1>; '
                    f"{_gic('guest_gic', status='reserved')} }};"
                )
            ),
            {},
            "interrupt-parent is not an enabled node",
            id="disabled-intc-ancestor",
        ),
        pytest.param(
            arm_timer_source(
                virtual="<&guest_gic &guest_gic2 &guest_timer>",
                guest_nodes=[_gic("guest_gic2", 0x8100000, 0x81A0000, status="reserved")],
            ),
            {},
            "one instance of each emulated model",
            id="dup-emulated-model",
        ),
        pytest.param(
            arm_timer_source(guest_gic=_gic("guest_gic", rdist_size=0x10000, status="reserved")),
            {},
            "one GICD and one GICR per vCPU",
            id="gicr-size-mismatch",
        ),
        pytest.param(
            passthrough_source(guest_irq=33), {}, "vINTID must equal pINTID", id="intid-mismatch"
        ),
        pytest.param(
            passthrough_source(host_addr=0x48100000), {}, "overlaps", id="pt-hpa-guest-ram"
        ),
        pytest.param(
            passthrough_source(),
            {"CONFIG_SRAM_BASE_ADDRESS": "0x9000000", "CONFIG_SRAM_SIZE": "4096"},
            "passthrough Host register overlaps",
            id="pt-hpa-host-sram",
        ),
        pytest.param(
            passthrough_source(host_addr=0x8000000),
            {},
            "overlaps active Host device",
            id="pt-hpa-active-dev",
        ),
        pytest.param(
            _bridge_pt("<0x0 0x60000000 0x1000>", 0x9000000),
            {},
            "contiguous CPU physical range",
            id="pt-outside-ranges",
        ),
        pytest.param(
            passthrough_source() + "/ { bridge { #address-cells = <1>; #size-cells = <1>; "
            "ranges = <0x0 0x09000000 0x1000>; window@0 { reg = <0x0 0x2000>; }; }; };\n",
            {},
            "overlaps active Host device",
            id="pt-partial-mapped-overlap",
        ),
    ],
)
def test_rejects_invalid_virtual_and_passthrough_layouts(tmp_path, source, cfg, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        resolve_pt(tmp_path, source, **cfg)


def test_rejects_emulated_passthrough_guest_irq_collision(tmp_path):
    root, backend = _vm_root(tmp_path), arch.get_arch("arm64")
    devices = [zvisorlib.Device("/vdev", "test,vdev", (), irq=64)]
    validate._validate_vm_irqs(
        root,
        devices,
        [zvisorlib.Passthrough("/pt", "/host", (), (), host_irq=65, guest_irq=65)],
        backend,
    )
    with pytest.raises(zvisorlib.ZvisorError, match="Guest INTID is assigned twice"):
        validate._validate_vm_irqs(
            root,
            devices,
            [zvisorlib.Passthrough("/pt", "/host", (), (), host_irq=64, guest_irq=64)],
            backend,
        )


def test_render_header_reports_per_vm_irq_maxima(tmp_path):
    header = gen_defines.render_header(resolve_pt(tmp_path, passthrough_source()), {})
    for line in (
        "#define ZVISOR_GENERATED_MAX_VCPUS_PER_VM 1\n",
        "#define ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM 1\n",
        "#define ZVISOR_GENERATED_MAX_VIRQ_PER_VM 0\n",
    ):
        assert line in header


def test_passthrough_hpa_overlap_uses_mapped_ram_windows(tmp_path):
    sub = (
        "#address-cells = <1>; #size-cells = <1>; ranges = <0 0x48000000 0x200000>; "
        "tail: window@100000 { reg = <0x100000 0x100000>; };"
    )
    base = arm_timer_source(
        memories=[_rsvd("backing", 0x48000000, 0x200000, sub)],
        memory="<&guest_ram &tail>",
        ram=[_ram("guest_ram", 0x40000000, 0x100000)],
        host_nodes=[
            _dev(
                "host_uart", "serial", 0x9000000, "arm,pl011", 0x1000, "gic", 32, status="disabled"
            )
        ],
        passthrough="<&passthrough_uart &host_uart>",
        guest_nodes=[
            _dev(
                "passthrough_uart",
                "serial",
                0xA000000,
                "arm,pl011",
                0x1000,
                "guest_gic",
                32,
                status="reserved",
            )
        ],
    )
    allowed = base.replace("reg = <0x9000000 0x1000>;", "reg = <0x48000000 0x1000>;")
    assert (
        resolve_pt(tmp_path, allowed).vms[0].passthrough[0].host_registers[0].address == 0x48000000
    )
    with pytest.raises(zvisorlib.ZvisorError, match="overlaps"):
        resolve_pt(
            tmp_path, base.replace("reg = <0x9000000 0x1000>;", "reg = <0x48100000 0x1000>;")
        )


def test_rejects_cross_vm_passthrough_hpa_overlap(tmp_path):
    def _pt_vm(sfx, addr, sz, irq):
        return {
            "passthrough": f"<&pt_uart{sfx} &host_uart{sfx}>",
            "virtual": f"<&guest_gic{sfx}>",
            "nodes": [
                _gic(f"guest_gic{sfx}", status="reserved"),
                _dev(
                    f"pt_uart{sfx}",
                    "serial",
                    addr,
                    "arm,pl011",
                    sz,
                    f"guest_gic{sfx}",
                    irq,
                    status="reserved",
                ),
            ],
        }

    source = two_vm_source(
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
    with pytest.raises(zvisorlib.ZvisorError, match="overlaps"):
        resolve(tmp_path, source, CONFIG_GIC_V3_VIRT="y", CONFIG_MP_MAX_NUM_CPUS="2")


def test_emulated_mmio_pa_bits_boundary(tmp_path):
    cfg = {"CONFIG_ARM64": "y", "CONFIG_ARM64_PA_BITS": "32", "CONFIG_MMU_PAGE_SIZE": "4096"}
    # The redistributor window ends exactly at, or crosses, the 4 GiB limit.
    gen_defines.render_header(
        resolve_pt(
            tmp_path,
            arm_timer_source(
                guest_gic=_gic("guest_gic", 0xFFFD0000, 0xFFFE0000, status="reserved")
            ),
        ),
        cfg,
    )
    with pytest.raises(zvisorlib.ZvisorError, match="CONFIG_ARM64_PA_BITS"):
        gen_defines.render_header(
            resolve_pt(
                tmp_path,
                arm_timer_source(
                    guest_gic=_gic("guest_gic", 0xFFFD0000, 0xFFFF0000, status="reserved")
                ),
            ),
            cfg,
        )


def _vm_root(tmp_path):
    return extract(tmp_path, arm_timer_source()).input.vms[0].root


def test_rejects_emulated_irq_count_exceeding_virtual_irq_limit(tmp_path):
    backend, root = arch.get_arch("arm64"), _vm_root(tmp_path)
    devices = [
        zvisorlib.Device(f"/vdev{i}", "test,vdev", (), irq=i)
        for i in range(arm64_arch.VIRTUAL_SPI_MAX + 1)
    ]
    validate._validate_vm_irqs(root, devices[:-1], [], backend)
    with pytest.raises(zvisorlib.ZvisorError, match="emulated device IRQs exceed"):
        validate._validate_vm_irqs(root, devices, [], backend)


def test_rejects_passthrough_count_exceeding_owned_spi_limit(tmp_path):
    backend, root = arch.get_arch("arm64"), _vm_root(tmp_path)
    pts = [
        zvisorlib.Passthrough(f"/pt{i}", f"/host{i}", (), (), host_irq=i, guest_irq=i)
        for i in range(32, 32 + arm64_arch.PASSTHROUGH_MAX + 1)
    ]
    validate._validate_vm_irqs(root, [], pts[:-1], backend)
    with pytest.raises(zvisorlib.ZvisorError, match="passthrough IRQs exceed"):
        validate._validate_vm_irqs(root, [], pts, backend)

    def _pt_dts(count):
        return arm_timer_source(
            host_nodes=[
                _dev(
                    f"host_pt{i}",
                    "serial",
                    0x9000000 + i * 0x1000,
                    "arm,pl011",
                    0x1000,
                    "gic",
                    i,
                    status="disabled",
                )
                for i in range(count)
            ],
            passthrough=", ".join(f"<&pt{i} &host_pt{i}>" for i in range(count)),
            guest_nodes=[
                _dev(
                    f"pt{i}",
                    "serial",
                    0xA000000 + i * 0x1000,
                    "arm,pl011",
                    0x1000,
                    "guest_gic",
                    i,
                    status="reserved",
                )
                for i in range(count)
            ],
        )

    limit = arm64_arch.PASSTHROUGH_MAX
    resolved = resolve_pt(tmp_path, _pt_dts(limit))
    assert len(resolved.vms[0].passthrough) == limit
    assert (
        f"#define ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM {limit}\n"
        in gen_defines.render_header(resolved, {})
    )
    with pytest.raises(zvisorlib.ZvisorError, match="passthrough IRQs exceed"):
        resolve_pt(tmp_path, _pt_dts(limit + 1))


def test_rejects_vcpu_count_exceeding_per_vm_limit(tmp_path):
    backend, root = arch.get_arch("arm64"), _vm_root(tmp_path)
    validate._validate_vm_vcpu_count(arm64_arch.VCPUS_PER_VM_MAX, root, backend)
    with pytest.raises(zvisorlib.ZvisorError, match="vCPUs exceed"):
        validate._validate_vm_vcpu_count(arm64_arch.VCPUS_PER_VM_MAX + 1, root, backend)

    def _mpidr(i):
        return ((i // 16) << 8) | (i % 16)

    def _src(count):
        return _host_dts(
            cpus=[_cpu(f"phys_cpu{i}", _mpidr(i)) for i in range(count)],
            vms=[
                _vm(
                    vcpus=", ".join(f"<&guest_cpu{i} &phys_cpu{i}>" for i in range(count)),
                    virtual="<&guest_psci>",
                    cpus=[
                        _cpu(f"guest_cpu{i}", _mpidr(i), freq=62500000, psci=True, reserved=True)
                        for i in range(count)
                    ],
                    nodes=[_PSCI],
                )
            ],
        )

    # Host EDT validates vCPU count against the active CONFIG_MP_MAX_NUM_CPUS (max 32 in Zephyr).
    for mp_max in (2, 32):
        assert (
            len(resolve(tmp_path, _src(mp_max), CONFIG_MP_MAX_NUM_CPUS=str(mp_max)).vms[0].vcpus)
            == mp_max
        )
        with pytest.raises(zvisorlib.ZvisorError, match=f"exceed CONFIG_MP_MAX_NUM_CPUS={mp_max}"):
            resolve(tmp_path, _src(mp_max + 1), CONFIG_MP_MAX_NUM_CPUS=str(mp_max))

    # The GICv3 per-VM limit applies even when CONFIG_MP_MAX_NUM_CPUS would admit more vCPUs.
    limit = arm64_arch.VCPUS_PER_VM_MAX
    assert (
        len(resolve(tmp_path, _src(limit), CONFIG_MP_MAX_NUM_CPUS=str(limit)).vms[0].vcpus) == limit
    )
    with pytest.raises(zvisorlib.ZvisorError, match=f"per-VM vCPU limit of {limit}"):
        resolve(tmp_path, _src(limit + 1), CONFIG_MP_MAX_NUM_CPUS=str(limit + 1))


def test_empty_vm_set_roundtrips(tmp_path):
    resources = zvisorlib.Zvisor("arm64", (), ())
    path = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(resources, path)
    assert validate.read_zvisor(path) == resources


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


@pytest.mark.parametrize(
    ("source", "expected_reg"),
    [
        pytest.param(
            passthrough_source()
            + '/ { flash@60000000 { compatible = "soc-nv-flash"; reg = <0x60000000 0x10000000>; '
            'partitions { compatible = "fixed-partitions"; #address-cells = <1>; '
            "#size-cells = <1>; "
            'partition@9000000 { label = "storage"; reg = <0x09000000 0x1000>; }; }; }; };\n',
            zvisorlib.Register(0x09000000, 0x1000),
            id="flash-partition",
        ),
        pytest.param(
            passthrough_source() + "&backing { #address-cells = <1>; #size-cells = <1>; "
            "ranges = <0 0x48000000 0x200000>; "
            "tail: window@100000 { reg = <0x100000 0x100000>; }; };\n"
            "&{/zvisor/vm@0} { zephyr,zvisor-memory = <&guest_ram &tail>; };\n"
            "&guest_ram { reg = <0x40000000 0x100000>; };\n"
            "&host_uart { reg = <0x48000000 0x1000>; };\n"
            '/ { memory@48000000 { device_type = "memory"; reg = <0x48000000 0x200000>; }; };\n',
            zvisorlib.Register(0x48000000, 0x1000),
            id="bindingless-memory",
        ),
        pytest.param(
            passthrough_source() + "/ { bridge { #address-cells = <1>; #size-cells = <1>; "
            "ranges = <0x0 0x60000000 0x1000>; "
            "window@9000000 { reg = <0x09000000 0x1000>; }; }; };\n",
            zvisorlib.Register(0x09000000, 0x1000),
            id="unmapped-sibling",
        ),
        pytest.param(
            _bridge_pt("<0x0 0x60000000 0x1000>, <0x1000 0x60001000 0x1000>", 0, 0x2000),
            zvisorlib.Register(0x60000000, 0x2000),
            id="adjacent-ranges",
        ),
        pytest.param(
            _bridge_pt("<0x0 0x60000000 0x2000>, <0x0 0x60000000 0x1000>", 0, 0x2000),
            zvisorlib.Register(0x60000000, 0x2000),
            id="overlapping-ranges",
        ),
    ],
)
def test_passthrough_host_ranges_handling(tmp_path, source, expected_reg):
    assert resolve_pt(tmp_path, source).vms[0].passthrough[0].host_registers == (expected_reg,)


def test_uart_compatible_detection():
    assert zvisorlib.is_uart_compatible(("arm,pl011",))
    assert zvisorlib.is_uart_compatible(("ns16550",))
    assert zvisorlib.is_uart_compatible(("arm,sbsa-uart",))
    assert not zvisorlib.is_uart_compatible(("arm,gic-v3",))


def test_arch_registry_detects_and_rejects_unknown_arch():
    assert arch.detect_arch(zvisorlib.HostKconfig({})) is None
    assert arch.detect_arch(zvisorlib.HostKconfig({"CONFIG_ARM64": "y"})).name == "arm64"
    with pytest.raises(zvisorlib.ZvisorError, match="supported architecture"):
        arch.require_arch(zvisorlib.HostKconfig({}))
    with pytest.raises(zvisorlib.ZvisorError, match="unsupported architecture: riscv"):
        arch.get_arch("riscv")


@pytest.mark.parametrize(
    ("node_decl", "emulated_extra", "message"),
    [
        (
            'bad_uart: serial@9000000 { compatible = "zephyr,zvisor-ns16550"; '
            'reg = <0x9000000 0x1000>; clock-frequency = <1843200>; status = "reserved"; };',
            " &bad_uart",
            "cannot use a ZVisor compatible",
        ),
        (
            'bad_uart: serial@9000000 { compatible = "ns16550"; reg = <0x9000000 0x1000>; '
            'reg-shift = <0>; clock-frequency = <1843200>; status = "reserved"; };',
            " &bad_uart",
            "unsupported virtual device model",
        ),
        (
            'bad_uart: serial@9000000 { compatible = "ns16550"; reg = <0x9000000 0x1000>; '
            'reg-shift = <0>; clock-frequency = <1843200>; status = "reserved"; };',
            "",
            "explicit resource assignment",
        ),
    ],
)
def test_rejects_unsupported_virt_device(tmp_path, node_decl, emulated_extra, message):
    source = arm_timer_source(
        virtual=f"<&guest_gic &guest_timer{emulated_extra}>", guest_nodes=[node_decl]
    )
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        resolve_pt(tmp_path, source)


def test_validate_shared_vms_normalizes_status_and_propagates_timebase(tmp_path):
    def _shared_vm(vm_id, pcpu, ram_back, data_back, status=None):
        p = f"vm{vm_id}"
        return _vm(
            vm_id,
            status=status,
            vcpus=f"<&{p}_cpu0 &{pcpu}>",
            boot_cpu=None,
            memory=f"<&{p}_ram &{ram_back}>, <&{p}_data &{data_back}>",
            cpus_tb=62500000,
            cpus=[_cpu(f"{p}_cpu0", 0, reserved=True)],
            ram=[_ram(f"{p}_ram", 0x40000000, 0x200000), _ram(f"{p}_data", 0x50000000, 0x1000)],
            chosen=f"config {{ zephyr,sram = <&{p}_ram>; }};",
        )

    base = _host_dts(
        cpus=[_cpu("cpu0", 0), _cpu("cpu1", 1), _cpu("cpu2", 2)],
        memories=[
            _rsvd("ram0", 0x48000000, 0x200000),
            _rsvd("ram1", 0x48200000, 0x200000),
            _rsvd("data0", 0x49000000, 0x1000),
            _rsvd("data1", 0x49001000, 0x1000),
        ],
        vms=[
            _shared_vm(0, "cpu1", "ram0", "data0"),
            _shared_vm(7, "cpu2", "ram1", "data1", "okay"),
        ],
    )
    # Omitted status on vm@0 matches explicit status = "okay" on vm@7.
    same = resolve_pt(tmp_path, base)
    gen_dts.validate_shared_vms(same, [0, 7])
    # /cpus-only timebase-frequency is propagated to /cpus/cpu@0 for Zephyr Kconfig.
    rendered = gen_dts.render_tree(same.vms[0], zephyr=True)
    cpu0 = next(node for node in rendered.walk() if node.path == "/cpus/cpu@0")
    assert cpu0.prop("timebase-frequency") is not None and cpu0.prop(
        "timebase-frequency"
    ).numbers() == (62500000,)


def test_gen_dts_expands_num_irqs_for_high_spi(tmp_path):
    resolved = resolve_pt(tmp_path, passthrough_source(200, 200), CONFIG_NUM_IRQS="300")
    conf = gen_dts._render_zephyr_conf(
        resolved.vms[0],
        gen_dts.render_tree(resolved.vms[0], zephyr=True),
        "arm64",
        "zvisor_vm",
        REPO,
    )
    assert "CONFIG_NUM_IRQS=233" in conf.splitlines()


_IVSHMEM_FLAT_BINDING = """# SPDX-License-Identifier: Apache-2.0
description: QEMU ivshmem-flat virtual shared memory device
compatible: "qemu,ivshmem-flat"
include: base.yaml
properties:
  reg: { required: true }
  reg-names: { required: true }
  interrupts: { type: array }
  num-vectors:
    type: int
    default: 1
    enum:
      - 1
"""


def _write_ivshmem_binding(tmp_path, text=_IVSHMEM_FLAT_BINDING):
    bindings = tmp_path / "bindings"
    bindings.mkdir(exist_ok=True)
    (bindings / "qemu,ivshmem-flat.yaml").write_text(text, encoding="utf-8")
    return bindings


def _ivshmem_node(
    label, addr, mmr_sz, shmem_addr, shmem_sz, reg_names='"mmr", "shmem"', irq="", extra=""
):
    parts = [
        'compatible = "qemu,ivshmem-flat";',
        f"reg = <{addr:#x} {mmr_sz}>, <{shmem_addr:#x} {shmem_sz}>;",
        f"reg-names = {reg_names};",
        *(x for x in (irq, extra) if x),
        'status = "reserved";',
    ]
    return f"{label}: ivshmem@{addr:x} {{ {' '.join(parts)} }};"


def _ivshmem_dual_vm_source(**kw):
    def _iv_vm(vm_id, p, pcpu, mem_map, virt_map, iv_nodes):
        return _vm(
            vm_id,
            vcpus=f"<&{p}_cpu0 &{pcpu}>",
            boot_cpu=None,
            memory=mem_map,
            virtual=virt_map,
            cpus_tb=62500000,
            cpus=[_cpu(f"{p}_cpu0", 0, reserved=True)],
            ram=[_ram(f"{p}_ram", 0x40000000, 0x200000)],
            nodes=[
                _gic(f"{p}_gic", status="reserved"),
                _timer(f"{p}_timer", f"{p}_gic", "reserved"),
                *iv_nodes,
            ],
            chosen=f"config {{ zephyr,sram = &{p}_ram; }};",
        )

    vm0_iv = _ivshmem_node(
        "vm0_ivshmem",
        0x0A000000,
        kw.get("vm0_mmr_size", "0x1000"),
        0x50000000,
        kw.get("vm0_shmem_size", "0x10000"),
        kw.get("vm0_reg_names", '"mmr", "shmem"'),
        kw.get("vm0_irq", "interrupt-parent = <&vm0_gic>; interrupts = <0 16 4 160>;"),
        kw.get("vm0_extra", ""),
    )
    vm1_iv = _ivshmem_node(
        "vm1_ivshmem",
        0x0A000000,
        "0x1000",
        0x50000000,
        kw.get("vm1_shmem_size", "0x10000"),
        irq=kw.get("vm1_irq", "interrupt-parent = <&vm1_gic>; interrupts = <0 16 4 160>;"),
        extra=kw.get("vm1_extra", ""),
    )
    return _host_dts(
        cpus=[_cpu("cpu0", 0), _cpu("cpu1", 1), _cpu("cpu2", 2)],
        memories=[
            _rsvd("host_ram0", 0x48000000, 0x200000),
            _rsvd("host_ram1", 0x49000000, 0x200000),
            _rsvd("host_shm0", 0x64000000, 0x10000),
            _rsvd("host_shm1", 0x64010000, 0x10000),
        ],
        host_nodes=[_gic(rdist_size=0x60000), _timer()],
        vms=[
            _iv_vm(
                kw.get("vm0_id", 0),
                "vm0",
                "cpu1",
                kw.get("vm0_mem_map", "<&vm0_ram &host_ram0>, <&vm0_ivshmem &host_shm0>"),
                kw.get("vm0_virt_map", "<&vm0_gic &vm0_timer &vm0_ivshmem>"),
                [*kw.get("vm0_extra_nodes", ()), vm0_iv],
            ),
            _iv_vm(
                kw.get("vm1_id", 1),
                "vm1",
                "cpu2",
                "<&vm1_ram &host_ram1>, <&vm1_ivshmem &host_shm0>",
                "<&vm1_gic &vm1_timer &vm1_ivshmem>",
                [vm1_iv],
            ),
        ],
    )


def _resolve_ivshmem(tmp_path, source, *, binding_text=_IVSHMEM_FLAT_BINDING, **extra_config):
    bindings = _write_ivshmem_binding(tmp_path, binding_text)
    cfg = {
        "CONFIG_ZVISOR_IVSHMEM_FLAT": "y",
        "CONFIG_MP_MAX_NUM_CPUS": "4",
        "CONFIG_ARM64_PA_BITS": "40",
        **extra_config,
    }
    return resolve_pt(tmp_path, source, bindings=bindings, **cfg), bindings


def test_ivshmem_flat_dual_vm_resolve_render_and_guest_check(tmp_path):
    resolved, bindings = _resolve_ivshmem(tmp_path, _ivshmem_dual_vm_source())
    assert len(resolved.vms) == 2

    for vm in resolved.vms:
        ivdev = next(dev for dev in vm.devices if dev.model == "qemu,ivshmem-flat")
        assert (ivdev.path, ivdev.registers) == (
            "/ivshmem@a000000",
            (zvisorlib.Register(0x0A000000, 0x1000),),
        )
        assert (ivdev.irq, ivdev.priority, ivdev.irq_edge, ivdev.group_id) == (48, 160, True, 0)
        shm = next(win for win in vm.memory if win.path == "/ivshmem@a000000")
        assert (shm.gpa, shm.size, shm.boot, shm.permissions) == (0x50000000, 0x10000, False, "rw")

    header = gen_defines.render_header(
        resolved,
        {"CONFIG_ARM64": "y", "CONFIG_ARM64_PA_BITS": "40", "CONFIG_ZVISOR_IVSHMEM_FLAT": "y"},
    )
    assert "#define ZVISOR_GENERATED_IVSHMEM_FLAT_COUNT 2" in header
    assert "#define ZVISOR_GENERATED_MAX_VIRQ_PER_VM 1" in header

    vms_inc = render(resolved)
    assert "ZVISOR_DT_VDEV_CONFIG(48, 160, true, 0U)" in vms_inc
    assert (
        'ZVISOR_DT_REGION_RAM("/ivshmem@a000000", 0x50000000, 0x64000000, 0x10000, '
        "ZVISOR_REGION_PERM_READ | ZVISOR_REGION_PERM_WRITE, true)" in vms_inc
    )
    assert (
        'ZVISOR_DT_REGION_MMIO_EMULATED(zvisor_vm_0, "/ivshmem@a000000", 0xa000000, 0x1000,'
        in vms_inc
    )

    gen_dts.validate_shared_vms(resolved, [0, 1])
    output = tmp_path / "guest"
    gen_dts.generate(resolved, 0, output, board="zvisor_vm", zephyr_base=REPO, shared_vm_ids=[1])
    guest_edt = edtlib.EDT(str(output / "guest.dts"), [str(REPO / "dts/bindings"), str(bindings)])
    check_guest.check(guest_edt, json.loads((output / "guest.json").read_text()), guest_edt)


def test_ivshmem_flat_without_irq_and_multiple_groups(tmp_path):
    source = _ivshmem_dual_vm_source(
        vm0_irq="",
        vm1_irq="",
        vm0_mem_map="<&vm0_ram &host_ram0>, <&vm0_ivshmem &host_shm0>, <&vm0_ivshmem1 &host_shm1>",
        vm0_virt_map="<&vm0_gic &vm0_timer &vm0_ivshmem &vm0_ivshmem1>",
        vm0_extra_nodes=[_ivshmem_node("vm0_ivshmem1", 0x0A001000, "0x10", 0x50010000, "0x10000")],
    )
    resolved, _ = _resolve_ivshmem(tmp_path, source)
    devs = {d.path: d for d in resolved.vms[0].devices if d.model == "qemu,ivshmem-flat"}
    assert len(devs) == 2
    assert (
        devs["/ivshmem@a000000"].irq,
        devs["/ivshmem@a000000"].irq_edge,
        devs["/ivshmem@a000000"].group_id,
    ) == (None, False, 0)
    assert (devs["/ivshmem@a001000"].group_id, devs["/ivshmem@a001000"].registers) == (
        1,
        (zvisorlib.Register(0x0A001000, 0x10),),
    )


@pytest.mark.parametrize(
    ("kwargs", "extra_cfg", "message"),
    [
        ({"vm0_irq": "interrupt-parent = <&vm0_gic>; interrupts = <0 16 2 160>;"}, {}, "edge SPI"),
        ({"vm0_irq": "interrupt-parent = <&vm0_gic>; interrupts = <0 32 4 160>;"}, {}, "edge SPI"),
        ({"vm0_reg_names": '"shmem", "mmr"'}, {}, 'reg-names = "mmr", "shmem"'),
        ({"vm0_mmr_size": "0x8"}, {}, "at least 16 bytes"),
        (
            {"vm0_mem_map": "<&vm0_ram &host_ram0>"},
            {},
            "both zephyr,zvisor-virtual and zephyr,zvisor-memory",
        ),
        (
            {"vm0_virt_map": "<&vm0_gic &vm0_timer>"},
            {},
            "both zephyr,zvisor-virtual and zephyr,zvisor-memory",
        ),
        ({"vm1_shmem_size": "0x8000"}, {}, "must match exactly"),
        ({"vm0_id": 0x10000}, {}, "VM ID <= 0xffff"),
        ({}, {"CONFIG_ZVISOR_IVSHMEM_FLAT": "n"}, "CONFIG_ZVISOR_IVSHMEM_FLAT"),
    ],
)
def test_ivshmem_flat_validation_errors(tmp_path, kwargs, extra_cfg, message):
    with pytest.raises(zvisorlib.ZvisorError, match=message):
        _resolve_ivshmem(tmp_path, _ivshmem_dual_vm_source(**kwargs), **extra_cfg)


def test_ivshmem_flat_rejects_multi_vector_without_binding_enum(tmp_path):
    no_enum = _IVSHMEM_FLAT_BINDING.replace("    enum:\n      - 1\n", "")
    with pytest.raises(zvisorlib.ZvisorError, match="num-vectors"):
        _resolve_ivshmem(
            tmp_path, _ivshmem_dual_vm_source(vm0_extra="num-vectors = <2>;"), binding_text=no_enum
        )
