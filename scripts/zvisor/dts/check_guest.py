# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import argparse
import pickle
import sys
from pathlib import Path

_DEVICETREE_SRC = str(Path(__file__).resolve().parents[2] / "dts/python-devicetree/src")
if _DEVICETREE_SRC not in sys.path:
    sys.path.insert(0, _DEVICETREE_SRC)

import host_dt  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import edtlib  # noqa: E402


def _guest_properties(vm: zvisorlib.VM) -> dict[str, dict]:
    properties = {}
    map_props = zvisorlib.vm_map_props()
    cpus = next(node for node in vm.tree.children if node.path == "/cpus")
    timebase = cpus.prop("timebase-frequency")
    for node in zvisorlib.enabled_nodes(vm.tree):
        values = {}
        for prop in node.properties:
            if (
                prop.name == "status"
                or (node.path == "/" and prop.name in map_props | {"reg", "model"})
                or (node.path == "/cpus" and prop.name == "timebase-frequency")
            ):
                continue
            value = prop.value
            if prop.references:
                value = tuple(
                    item.path if isinstance(item, zvisorlib.NodeRef) else item for item in value
                )
            kind = "path" if node.path == "/config" and len(prop.references) == 1 else prop.kind
            values[prop.name] = (kind, value)
        if timebase is not None and node.strings("device_type") == ("cpu",):
            values.setdefault("timebase-frequency", (timebase.kind, timebase.value))
        properties["/chosen" if node.path == "/config" else node.path] = values
    return properties


def _canonical_resource_contract(vm: zvisorlib.VM) -> tuple:
    memory = tuple(sorted((w.path, w.gpa, w.size, w.permissions, w.boot) for w in vm.memory))
    devices = tuple(
        sorted((d.path, d.model, d.registers, d.irq_type, d.irq, d.priority) for d in vm.devices)
    )
    passthrough = tuple(
        sorted(
            (p.path, p.registers, p.guest_irq_type, p.guest_irq, p.priority) for p in vm.passthrough
        )
    )
    return memory, devices, passthrough


def validate_shared_vms(zvisor: zvisorlib.Zvisor, vm_ids: list[int] | tuple[int, ...]) -> None:
    by_id = {vm.id: vm for vm in zvisor.vms}
    missing = [vm_id for vm_id in vm_ids if vm_id not in by_id]
    if missing:
        raise zvisorlib.ZvisorError(f"VM {missing[0]} does not exist")
    if len(vm_ids) < 2:
        return
    primary = by_id[vm_ids[0]]
    primary_sig = _guest_properties(primary)
    primary_contract = _canonical_resource_contract(primary)
    primary_boot = next(cpu.id for cpu in primary.vcpus if cpu.boot)
    for vm_id in vm_ids[1:]:
        peer = by_id[vm_id]
        peer_boot = next(cpu.id for cpu in peer.vcpus if cpu.boot)
        if peer_boot != primary_boot:
            raise zvisorlib.ZvisorError(
                f"VM {peer.id} boot vCPU {peer_boot} differs from shared primary "
                f"VM {primary.id} boot vCPU {primary_boot}"
            )
        peer_sig = _guest_properties(peer)
        all_paths = sorted(set(primary_sig) | set(peer_sig))
        for path in all_paths:
            if path not in primary_sig or path not in peer_sig:
                raise zvisorlib.ZvisorError(
                    f"VM {peer.id} Guest hardware differs from VM {primary.id} at {path}"
                )
            if primary_sig[path] != peer_sig[path]:
                raise zvisorlib.ZvisorError(
                    f"VM {peer.id} Guest hardware properties differ from VM {primary.id} at {path}"
                )
        if _canonical_resource_contract(peer) != primary_contract:
            raise zvisorlib.ZvisorError(
                f"VM {peer.id} Guest resource permissions or devices differ from VM {primary.id}"
            )


def _check_guest_cpus(
    edt: edtlib.EDT, vm: zvisorlib.VM, cpus: zvisorlib.Node, config: dict[str, str]
) -> None:
    ids = []
    timebases = {
        zvisorlib.join_cells(cpu.prop("reg").numbers()): host_dt.guest_timebase(cpu, cpus)
        for cpu in cpus.children
        if cpu.enabled and cpu.strings("device_type") == ("cpu",)
    }
    for node in edt.get_node("/cpus").children.values():
        if node.status not in ("okay", "ok") or not host_dt.edt_node_is_cpu(node):
            continue
        if len(node.regs) != 1 or node.regs[0].addr is None or node.regs[0].size is not None:
            raise ValueError(f"Guest {node.path} must have one CPU ID")
        cpu_id = node.regs[0].addr
        ids.append(cpu_id)
        if cpu_id in timebases and host_dt.edt_timebase(node) != timebases[cpu_id]:
            raise ValueError(f"Guest {node.path} timebase-frequency must equal {timebases[cpu_id]}")
    expected = sorted(cpu.id for cpu in vm.vcpus)
    if sorted(ids) != expected:
        raise ValueError(f"Guest CPUs {ids} differ from VM {vm.id} CPUs {expected}")
    if "CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC" in config and timebases:
        expected_tbs = set(timebases.values())
        if len(expected_tbs) == 1:
            expected_tb = next(iter(expected_tbs))
            actual_hz = int(config["CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC"], 0)
            runtime_freq = config.get("CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME") == "y"
            if actual_hz != expected_tb and not (runtime_freq and actual_hz == 0):
                raise ValueError(
                    f"CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC ({actual_hz}) must equal "
                    f"timebase-frequency ({expected_tb})"
                )


def _check_guest_device(
    node: edtlib.Node, assigned: zvisorlib.Node, nodes: dict[str, zvisorlib.Node]
) -> None:
    expected = []
    for ref, cells in zvisorlib.interrupts(assigned, nodes):
        ctrl_compats = nodes[ref.path].strings("compatible")
        data = zvisorlib.decode_irq_cells(ctrl_compats, cells, assigned.path)
        expected.append((ref.path, {k: v for k, v in data.items() if k != "priority"}))
    actual = [
        (irq.controller.path, {k: v for k, v in irq.data.items() if k != "priority"})
        for irq in node.interrupts
    ]
    if actual != expected:
        raise ValueError(f"Guest interrupts differ at {node.path}: {actual}; expected {expected}")


def check_guest(edt: edtlib.EDT, vm: zvisorlib.VM, config: dict[str, str]) -> None:
    nodes = {node.path: node for node in zvisorlib.enabled_nodes(vm.tree)}
    _check_guest_cpus(edt, vm, nodes["/cpus"], config)
    count = len(vm.vcpus)
    smp = config.get("CONFIG_SMP") == "y"
    if smp and count < 2:
        raise ValueError("CONFIG_SMP requires at least two assigned vCPUs")
    if int(config["CONFIG_MP_MAX_NUM_CPUS"], 0) != count:
        raise ValueError(f"CONFIG_MP_MAX_NUM_CPUS must equal {count}")

    if config.get("CONFIG_XIP") == "y":
        raise ValueError("Guest XIP is not supported; Guests must execute from boot RAM")
    sram = edt.chosen_node("zephyr,sram")
    if sram is None or sram.path != vm.boot_memory.path:
        raise ValueError(f"Guest zephyr,sram must select {vm.boot_memory.path}")
    if "CONFIG_SRAM_BASE_ADDRESS" in config:
        sram_base = int(config["CONFIG_SRAM_BASE_ADDRESS"], 0)
        if sram_base != vm.boot_memory.gpa:
            raise ValueError(
                f"CONFIG_SRAM_BASE_ADDRESS ({sram_base:#x}) must equal "
                f"boot GPA ({vm.boot_memory.gpa:#x})"
            )
    if "CONFIG_SRAM_SIZE" in config:
        sram_bytes = int(config["CONFIG_SRAM_SIZE"], 0) * 1024
        if sram_bytes <= 0 or sram_bytes > vm.boot_memory.size:
            raise ValueError(
                f"CONFIG_SRAM_SIZE ({sram_bytes:#x} bytes) exceeds "
                f"boot RAM ({vm.boot_memory.size:#x} bytes)"
            )

    devices = {item.path for item in (*vm.devices, *vm.passthrough)}
    expected_regs = {
        item.path: [(reg.address, reg.size) for reg in item.registers]
        for item in (*vm.devices, *vm.passthrough)
        if item.registers
    }
    for window in vm.memory:
        expected_regs.setdefault(window.path, []).append((window.gpa, window.size))

    for node in edt.nodes:
        if node.status not in ("okay", "ok") or node.path == "/":
            continue
        if node.compats and node.binding is None:
            raise ValueError(f"target Zephyr has no binding for {node.path}: {node.compats}")
        if node.parent.path == "/cpus" and host_dt.edt_node_is_cpu(node):
            continue
        expected = expected_regs.pop(node.path, None)
        if expected is not None:
            actual = host_dt.host_contiguous_cpu_regs(node)
            if actual is None or actual != expected:
                raise ValueError(
                    f"Guest registers differ at {node.path}: {actual}; expected {expected}"
                )
        else:
            actual = host_dt.host_active_cpu_regs(node)
            if actual:
                raise ValueError(f"Guest registers differ at {node.path}: {actual}; expected []")
        if node.path in devices:
            devices.remove(node.path)
            assigned = nodes[node.path]
            if tuple(node.compats) != assigned.strings("compatible"):
                raise ValueError(f"Guest compatible differs at {node.path}")
            names = assigned.strings("reg-names") or (None,) * len(node.regs)
            if tuple(reg.name for reg in node.regs) != names:
                raise ValueError(f"Guest reg-names differ at {node.path}: expected {names}")
            _check_guest_device(node, assigned, nodes)
        elif node.interrupts:
            raise ValueError(f"unassigned Guest device {node.path}")

    missing = devices.union(expected_regs)
    if missing:
        raise ValueError(f"Guest node {min(missing)} is missing")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Check a built Guest against its VM resources.", allow_abbrev=False
    )
    parser.add_argument("--zvisor", type=Path, required=True)
    parser.add_argument("--vm-id", type=int, required=True)
    parser.add_argument("--shared-vm-id", type=int, action="append", default=[])
    parser.add_argument("--edt-pickle", type=Path, required=True)
    parser.add_argument("--config", type=Path, required=True)
    args = parser.parse_args()
    try:
        resources = zvisorlib.read_zvisor(args.zvisor)
        validate_shared_vms(resources, [args.vm_id, *args.shared_vm_id])
        vm = next(vm for vm in resources.vms if vm.id == args.vm_id)
        with args.edt_pickle.open("rb") as stream:
            edt = pickle.load(stream)
        check_guest(edt, vm, zvisorlib.read_config(args.config))
    except (
        OSError,
        ValueError,
        KeyError,
        pickle.PickleError,
        edtlib.EDTError,
        zvisorlib.ZvisorError,
    ) as error:
        sys.exit(f"Guest resource check failed: {error}")
    print("Guest EDT and configuration match the assigned VM resources")


if __name__ == "__main__":
    main()
