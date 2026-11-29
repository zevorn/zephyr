# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import dataclasses
import functools
import json
import types
import typing
from pathlib import Path

from devicetree import edtlib
from extract import (
    build_host_snapshot,
    host_contiguous_cpu_regs,
    parse_resource_map,
    rewrite_passthrough_tree,
    synthesize_passthrough_clocks,
)
from zvisorlib import (
    IVSHMEM_FLAT_COMPAT,
    RESOURCE_SCHEMA_VERSION,
    UINT16_MAX,
    VM,
    VM_COMPAT,
    VM_MAP_PROPS,
    Device,
    HostKconfig,
    HostSnapshot,
    MemorySource,
    MemoryWindow,
    Node,
    NodeRef,
    Passthrough,
    Property,
    Register,
    VmInput,
    Zvisor,
    ZvisorError,
    ZvisorInput,
    check_range,
    enabled_nodes,
    one_ref,
    parent_node,
    registers,
)

from arch import ArchBackend, require_arch


# Core VM, memory and IRQ validation.
def validate_overlaps(ranges: list[tuple[int, int, str]]) -> None:
    ordered = sorted(ranges)
    for previous, current in zip(ordered, ordered[1:], strict=False):
        if current[0] < previous[0] + previous[1]:
            raise ZvisorError(f"{current[2]} overlaps {previous[2]}")


def validate_vm_windows(vm: VM) -> None:
    by_source: dict[str, list[tuple[int, int, str]]] = {}
    for window in vm.memory:
        by_source.setdefault(window.source, []).append(
            (window.source_offset, window.size, window.path)
        )
    for ranges in by_source.values():
        ordered = sorted(ranges)
        for previous, current in zip(ordered, ordered[1:], strict=False):
            if current[0] < previous[0] + previous[1]:
                raise ZvisorError(
                    f"{current[2]} overlaps {previous[2]} in the same Host reservation"
                )


def validate_sharing(users: dict[str, list[MemoryWindow]]) -> None:
    for source, windows in users.items():
        for index, first in enumerate(windows):
            for second in windows[index + 1 :]:
                if (
                    first.source_offset < second.source_offset + second.size
                    and second.source_offset < first.source_offset + first.size
                    and (first.boot or second.boot)
                ):
                    raise ZvisorError(f"{source}: boot memory cannot be shared")


def validate_passthrough_host_ranges(
    vms: list[VM] | tuple[VM, ...], sources: dict[str, MemorySource]
) -> None:
    """Reject passthrough Host windows overlapping mapped RAM or each other."""
    reserved = [
        (sources[window.source].hpa + window.source_offset, window.size, window.path)
        for vm in vms
        for window in vm.memory
    ]
    passthrough = [
        (reg.address, reg.size, item.path)
        for vm in vms
        for item in vm.passthrough
        for reg in item.host_registers
    ]
    validate_overlaps(passthrough)
    for address, size, path in passthrough:
        for other_address, other_size, other_path in reserved:
            if address < other_address + other_size and other_address < address + size:
                raise ZvisorError(f"{path} overlaps {other_path}")


def _validate_vm_vcpu_count(count: int, root: Node, backend: ArchBackend) -> None:
    if count > backend.max_vcpus_per_vm:
        raise root.source.error(
            f"{count} vCPUs exceed the per-VM vCPU limit of {backend.max_vcpus_per_vm}"
        )


def _validate_vm_irqs(
    root: Node, devices: list[Device], passthrough: list[Passthrough], backend: ArchBackend
) -> None:
    intid_owner: dict[int, str] = {}
    for device in devices:
        if device.irq is None:
            continue
        if device.irq in intid_owner:
            raise root.source.error("Guest INTID is assigned twice")
        intid_owner[device.irq] = device.path
    for item in passthrough:
        if item.guest_irq in intid_owner:
            raise root.source.error("Guest INTID is assigned twice")
        if item.guest_irq is not None:
            intid_owner[item.guest_irq] = item.path
    emulated_irqs = sum(1 for device in devices if device.irq is not None)
    if emulated_irqs > backend.max_virtual_irqs:
        raise root.source.error(
            f"{emulated_irqs} emulated device IRQs exceed the per-VM virtual SPI "
            f"limit of {backend.max_virtual_irqs}"
        )
    if len(passthrough) > backend.max_passthrough_irqs:
        raise root.source.error(
            f"{len(passthrough)} passthrough IRQs exceed the per-VM passthrough "
            f"limit of {backend.max_passthrough_irqs}"
        )


def _validate_cross_vm(
    vms: list[VM] | tuple[VM, ...],
    sources: dict[str, MemorySource],
    users: dict[str, list[MemoryWindow]],
) -> None:
    cpu_owner: dict[int, int] = {}
    for vm in vms:
        for pcpu in vm.physical_cpus:
            previous = cpu_owner.get(pcpu)
            if previous is not None:
                raise ZvisorError(
                    f"physical CPU {pcpu} is assigned to VM {previous} and VM {vm.id}"
                )
            cpu_owner[pcpu] = vm.id

    host_irq_owner: dict[int, tuple[int, str]] = {}
    for vm in vms:
        for item in vm.passthrough:
            if item.host_irq is None:
                continue
            previous = host_irq_owner.get(item.host_irq)
            if previous is not None:
                raise ZvisorError(
                    f"physical INTID {item.host_irq} is assigned to VM {previous[0]} "
                    f"({previous[1]}) and VM {vm.id} ({item.path})"
                )
            host_irq_owner[item.host_irq] = (vm.id, item.path)

    for vm in vms:
        validate_vm_windows(vm)
    validate_sharing(users)
    validate_overlaps([(memory.hpa, memory.size, memory.path) for memory in sources.values()])
    validate_passthrough_host_ranges(vms, sources)


# VDev, passthrough and memory window validation.
def _resolve_emulated_device(
    node: Node,
    nodes: dict[str, Node],
    host_edt: edtlib.EDT,
    host_kconfig: HostKconfig,
    vcpu_count: int,
    backend: ArchBackend,
) -> Device:
    model = next(
        (
            compat
            for compat in node.strings("compatible")
            if compat in backend.supported_virt_models
        ),
        None,
    )
    if model is None:
        raise node.source.error("unsupported virtual device model")
    regs = registers(node, nodes)
    irq, priority, irq_edge = backend.validate_emulated_device(
        node, model, regs, nodes, host_edt, host_kconfig, vcpu_count
    )
    return Device(node.path, model, regs, irq=irq, priority=priority, irq_edge=irq_edge)


def _resolve_ivshmem_flat(
    vm_id: int,
    node: Node,
    nodes: dict[str, Node],
    boot_path: str,
    host_edt: edtlib.EDT,
    host_kconfig: HostKconfig,
    host_snapshot: HostSnapshot,
    vcpu_count: int,
    backend: ArchBackend,
    mem_ref: NodeRef,
) -> tuple[Device, MemoryWindow, MemorySource]:
    if not host_kconfig.enabled("CONFIG_ZVISOR_IVSHMEM_FLAT"):
        raise node.source.error("Host requires CONFIG_ZVISOR_IVSHMEM_FLAT")
    if vm_id > UINT16_MAX:
        raise node.source.error("qemu,ivshmem-flat requires VM ID <= 0xffff")
    if node.path == boot_path:
        raise node.source.error("qemu,ivshmem-flat cannot be boot memory")
    regs = registers(node, nodes)
    if len(regs) != 2 or node.strings("reg-names") != ("mmr", "shmem"):
        raise node.source.error(
            'qemu,ivshmem-flat requires reg-names = "mmr", "shmem" with two register windows'
        )
    if node.number("num-vectors", 1) != 1:
        raise node.source.error("qemu,ivshmem-flat only supports num-vectors = <1>")
    mmr, shmem = regs
    alignment = host_kconfig.number("CONFIG_ZVISOR_REGION_ALIGNMENT", 4096)
    if alignment <= 0 or alignment & (alignment - 1) or mmr.address % alignment or mmr.size < 0x10:
        raise node.source.error(
            "qemu,ivshmem-flat mmr window must be page aligned and at least 16 bytes"
        )
    window, source = _resolve_memory_window(
        node,
        nodes,
        boot_path,
        host_edt,
        host_kconfig,
        host_snapshot,
        mem_ref,
        reg=shmem,
    )
    irq, priority, irq_edge = backend.validate_emulated_device(
        node, IVSHMEM_FLAT_COMPAT, (mmr,), nodes, host_edt, host_kconfig, vcpu_count
    )
    device = Device(
        node.path,
        IVSHMEM_FLAT_COMPAT,
        (mmr,),
        irq=irq,
        priority=priority,
        irq_edge=irq_edge,
    )
    return device, window, source


def _assign_ivshmem_groups(vms: list[VM], sources: dict[str, MemorySource]) -> list[VM]:
    backing_by_dev: dict[tuple[int, str], tuple[int, int]] = {}
    for vm in vms:
        mem_by_path = {window.path: window for window in vm.memory}
        for device in vm.devices:
            if device.model != IVSHMEM_FLAT_COMPAT:
                continue
            window = mem_by_path[device.path]
            hpa_base = sources[window.source].hpa + window.source_offset
            backing_by_dev[(vm.id, device.path)] = (hpa_base, window.size)
    if not backing_by_dev:
        return vms
    ordered = sorted(backing_by_dev.values())
    for index, first in enumerate(ordered):
        for second in ordered[index + 1 :]:
            if second[0] >= first[0] + first[1]:
                break
            if first != second:
                raise ZvisorError("ivshmem-flat shared memory windows must match exactly")
    group_ids = {key: idx for idx, key in enumerate(sorted(set(ordered)))}
    updated: list[VM] = []
    for vm in vms:
        devices = tuple(
            dataclasses.replace(device, group_id=group_ids[backing_by_dev[(vm.id, device.path)]])
            if device.model == IVSHMEM_FLAT_COMPAT
            else device
            for device in vm.devices
        )
        updated.append(dataclasses.replace(vm, devices=devices))
    return updated


def _resolve_passthrough_device(
    node: Node,
    nodes: dict[str, Node],
    host_edt: edtlib.EDT,
    host_kconfig: HostKconfig,
    host_snapshot: HostSnapshot,
    devices: list[Device],
    passthrough: list[Passthrough],
    backend: ArchBackend,
    reference: NodeRef,
) -> Passthrough:
    if node.virtualized:
        raise node.source.error("device cannot be both virtualized and passthrough")
    host = host_edt.get_node(reference.path)
    if host is None or host.status != "disabled":
        raise node.source.error("passthrough Host device must be disabled")
    if any(name in host._node.props for name in ("dmas", "dma-ranges", "iommus")):
        raise node.source.error("passthrough Host device has DMA resources")
    guest_regs = registers(node, nodes)
    translated_host_regs = host_contiguous_cpu_regs(host)
    if translated_host_regs is None:
        raise node.source.error(
            "passthrough Host register is not mapped to a contiguous CPU physical range"
        )
    host_regs = tuple(Register(addr, size) for addr, size in translated_host_regs)
    if not guest_regs or len(guest_regs) != len(host_regs):
        raise node.source.error("passthrough register windows do not match")
    alignment = host_kconfig.number("CONFIG_ZVISOR_REGION_ALIGNMENT", 4096)
    for guest_reg, host_reg in zip(guest_regs, host_regs, strict=True):
        check_range(guest_reg.address, guest_reg.size, node.path)
        check_range(host_reg.address, host_reg.size, reference.path)
        if (
            host_snapshot.ram_size
            and host_reg.address < host_snapshot.ram_start + host_snapshot.ram_size
            and host_snapshot.ram_start < host_reg.address + host_reg.size
        ):
            raise node.source.error("passthrough Host register overlaps managed Host RAM")
        for active_addr, active_size, active_path in host_snapshot.active_regs:
            if (
                host_reg.address < active_addr + active_size
                and active_addr < host_reg.address + host_reg.size
            ):
                raise node.source.error(
                    f"passthrough Host register overlaps active Host device {active_path}"
                )
        if guest_reg.size != host_reg.size:
            raise node.source.error("passthrough window sizes differ")
        if (
            guest_reg.address % alignment
            or guest_reg.size % alignment
            or host_reg.address % alignment
        ):
            raise node.source.error("passthrough window is not page aligned")

    host_irq, guest_intid, priority = backend.resolve_passthrough_irq(
        node, host, nodes, host_kconfig, host_snapshot, devices, passthrough, reference.path
    )
    return Passthrough(
        node.path,
        reference.path,
        guest_regs,
        host_regs,
        host_irq,
        guest_intid,
        priority,
    )


def _resolve_memory_window(
    node: Node,
    nodes: dict[str, Node],
    boot_path: str,
    host_edt: edtlib.EDT,
    host_kconfig: HostKconfig,
    host_snapshot: HostSnapshot,
    reference: NodeRef,
    *,
    reg: Register | None = None,
) -> tuple[MemoryWindow, MemorySource]:
    if (
        reg is None
        and node.strings("device_type") != ("memory",)
        and "mmio-sram" not in node.strings("compatible")
        and parent_node(node, nodes).path != "/reserved-memory"
    ):
        raise node.source.error("Host memory references require a memory window")
    if not reference.path.startswith("/reserved-memory/"):
        raise node.source.error("memory source must be Host reserved-memory")
    host = host_edt.get_node(reference.path)
    if host is None or len(host.regs) != 1 or host.regs[0].addr is None:
        raise node.source.error("Host memory source has no single physical range")
    if host.status not in ("okay", "ok", "reserved"):
        raise node.source.error("Host memory source is disabled")
    source_path = "/reserved-memory/" + reference.path.split("/")[2]
    storage = host_edt.get_node(source_path)
    if storage is None or len(storage.regs) != 1 or storage.regs[0].addr is None:
        raise node.source.error("Host memory storage has no single physical range")
    hpa, capacity = storage.regs[0].addr, storage.regs[0].size
    check_range(hpa, capacity, reference.path)
    selected_hpa, selected_size = host.regs[0].addr, host.regs[0].size
    check_range(selected_hpa, selected_size, reference.path)
    source_offset = selected_hpa - hpa
    if source_offset < 0 or source_offset + selected_size > capacity:
        raise node.source.error("selected Host window lies outside its memory storage")
    if (
        host_snapshot.ram_size
        and hpa < host_snapshot.ram_start + host_snapshot.ram_size
        and host_snapshot.ram_start < hpa + capacity
    ):
        raise node.source.error(
            "Guest reservation overlaps the managed Host RAM; "
            "carve it out of the Host SRAM configuration"
        )
    if reg is None:
        regs = registers(node, nodes)
        if len(regs) != 1 or regs[0].size > selected_size:
            raise node.source.error("Guest memory window exceeds its Host source")
        reg = regs[0]
    elif reg.size > selected_size:
        raise node.source.error("Guest memory window exceeds its Host source")
    boot = node.path == boot_path
    permissions = "rwx" if boot else "rw"
    alignment = host_kconfig.number("CONFIG_ZVISOR_REGION_ALIGNMENT", 4096)
    if (
        alignment <= 0
        or alignment & (alignment - 1)
        or any(value % alignment for value in (selected_hpa, reg.address, reg.size))
    ):
        raise node.source.error("memory window is not aligned to the Host region size")
    window = MemoryWindow(
        node.path, reg.address, reg.size, source_path, permissions, boot, source_offset
    )
    return window, MemorySource(source_path, hpa, capacity)


# Full EDT + Kconfig resolution pipeline.
def _resolve_vm(
    raw: VmInput,
    host_edt: edtlib.EDT,
    host_kconfig: HostKconfig,
    host_snapshot: HostSnapshot,
    backend: ArchBackend,
    sources: dict[str, MemorySource],
    users: dict[str, list[MemoryWindow]],
) -> VM:
    root = raw.root
    if (
        not root.enabled
        or VM_COMPAT not in root.strings("compatible")
        or any(root.number(name) not in (1, 2) for name in ("#address-cells", "#size-cells"))
    ):
        raise root.source.error("VM requires an enabled root with 1 or 2 address/size cells")

    rmap = parse_resource_map(root, raw.id, host_edt)
    root = rewrite_passthrough_tree(root, host_edt, rmap.host_devices)
    root = synthesize_passthrough_clocks(root, host_edt, raw.id, rmap.host_devices)
    nodes = {node.path: node for node in enabled_nodes(root)}
    for node in nodes.values():
        for prop in node.properties:
            if node.path == "/" and prop.name in VM_MAP_PROPS:
                continue
            if any(ref.vm_id is None for ref in prop.references):
                raise node.source.error(f"{prop.name}: unsupported Host reference in Guest tree")

    guest_cpus = nodes.get("/cpus")
    if guest_cpus is None or not guest_cpus.enabled:
        raise root.source.error("VM requires a native cpus node")
    vcpus, physical_cpus = backend.resolve_vcpus(
        root, guest_cpus, host_edt, host_kconfig, rmap.vcpus, rmap.boot_cpu
    )
    backend.validate_smp(root, guest_cpus, vcpus)

    config = nodes.get("/config")
    chosen = nodes.get("/chosen")
    boot_source = (
        config if config is not None and config.prop("zephyr,sram") is not None else chosen
    )
    if boot_source is None:
        raise root.source.error("VM requires config/zephyr,sram for its boot memory")
    boot_path = one_ref(boot_source, "zephyr,sram", raw.id).path

    windows: list[MemoryWindow] = []
    devices: list[Device] = []
    passthrough: list[Passthrough] = []
    occupied: list[tuple[int, int, str]] = []

    for node in enabled_nodes(root):
        if node.path in rmap.host_devices:
            item = _resolve_passthrough_device(
                node,
                nodes,
                host_edt,
                host_kconfig,
                host_snapshot,
                devices,
                passthrough,
                backend,
                rmap.host_devices[node.path],
            )
            passthrough.append(item)
            occupied.extend((reg.address, reg.size, node.path) for reg in item.registers)
            continue

        is_ivshmem = IVSHMEM_FLAT_COMPAT in node.strings("compatible")
        if is_ivshmem and (node.path in rmap.memory or node.path in rmap.virt_devices):
            if node.path not in rmap.memory or node.path not in rmap.virt_devices:
                raise node.source.error(
                    "qemu,ivshmem-flat requires both zephyr,zvisor-virtual and zephyr,zvisor-memory"
                )
            device, window, source = _resolve_ivshmem_flat(
                raw.id,
                node,
                nodes,
                boot_path,
                host_edt,
                host_kconfig,
                host_snapshot,
                len(vcpus),
                backend,
                rmap.memory[node.path],
            )
            windows.append(window)
            sources[source.path] = source
            users.setdefault(source.path, []).append(window)
            devices.append(device)
            occupied.append((window.gpa, window.size, node.path))
            occupied.extend((reg.address, reg.size, node.path) for reg in device.registers)
            continue

        mapped_memory = False
        if node.path in rmap.memory:
            window, source = _resolve_memory_window(
                node,
                nodes,
                boot_path,
                host_edt,
                host_kconfig,
                host_snapshot,
                rmap.memory[node.path],
            )
            windows.append(window)
            sources[source.path] = source
            users.setdefault(source.path, []).append(window)
            occupied.append((window.gpa, window.size, node.path))
            mapped_memory = True

        if node.path in rmap.virt_devices:
            if mapped_memory:
                raise node.source.error(
                    "memory backing and virtualization cannot describe the same node"
                )
            device = _resolve_emulated_device(
                node, nodes, host_edt, host_kconfig, len(vcpus), backend
            )
            devices.append(device)
            occupied.extend((reg.address, reg.size, node.path) for reg in device.registers)
        elif (
            (
                node.prop("reg") is not None
                or set(node.strings("compatible")) & backend.supported_virt_models
            )
            and not mapped_memory
            and node.path != "/"
            and not node.path.startswith("/cpus/")
        ):
            raise node.source.error("addressable device requires an explicit resource assignment")

    if sum(window.boot for window in windows) != 1:
        raise root.source.error("config boot memory must reference a Host memory source")
    single_models = [device.model for device in devices if device.model != IVSHMEM_FLAT_COMPAT]
    if len(set(single_models)) != len(single_models):
        raise root.source.error("current backends support one instance of each emulated model")
    _validate_vm_irqs(root, devices, passthrough, backend)
    validate_overlaps(occupied)
    return VM(
        raw.id,
        vcpus,
        physical_cpus,
        tuple(windows),
        tuple(devices),
        root,
        tuple(passthrough),
    )


def resolve(
    vm_input: ZvisorInput,
    host_edt: edtlib.EDT,
    host_config: dict[str, str],
) -> Zvisor:
    """Resolve and validate VM resources against the Host EDT and Kconfig."""
    kconfig = HostKconfig(host_config)
    backend = require_arch(kconfig)
    if host_edt.get_node("/cpus") is None:
        raise ZvisorError("Host has no /cpus node")
    snapshot = build_host_snapshot(host_edt, kconfig, vm_input.collection_path, backend)
    sources: dict[str, MemorySource] = {}
    users: dict[str, list[MemoryWindow]] = {}
    vms = [
        _resolve_vm(raw, host_edt, kconfig, snapshot, backend, sources, users)
        for raw in vm_input.vms
    ]
    _validate_cross_vm(vms, sources, users)
    vms = _assign_ivshmem_groups(vms, sources)
    return Zvisor(backend.name, tuple(sources[path] for path in sorted(sources)), tuple(vms))


# Deserialization of the zvisor.json records written by gen_defines.py.
@functools.cache
def _record_fields(record: type) -> tuple[tuple[str, typing.Any], ...]:
    hints = typing.get_type_hints(record)
    return tuple((field.name, hints[field.name]) for field in dataclasses.fields(record))


def _property_value_matches_kind(kind: str, value: typing.Any) -> bool:
    """Match the value encoding that zvisorlib.extract_property() uses for each kind."""
    if kind == "flag":
        return value is True
    if kind == "bytes":
        return isinstance(value, str)
    if kind == "raw":
        return isinstance(value, str) or (
            isinstance(value, tuple)
            and len(value) > 1
            and isinstance(value[0], str)
            and all(isinstance(item, NodeRef) for item in value[1:])
        )
    if not isinstance(value, tuple):
        return False
    if kind == "strings":
        return len(value) > 0 and all(isinstance(item, str) for item in value)
    if kind == "path":
        return len(value) == 1 and isinstance(value[0], NodeRef)
    if kind == "cells":
        return all(
            (isinstance(item, int) and not isinstance(item, bool)) or isinstance(item, NodeRef)
            for item in value
        )
    return False


def _validate_property_record(prop: Property, context: str) -> Property:
    if not _property_value_matches_kind(prop.kind, prop.value):
        raise ZvisorError(f"{context}: value does not match property kind {prop.kind!r}")
    return prop


def _decode(kind: typing.Any, value: typing.Any, context: str) -> typing.Any:
    """Rebuild a resource record from JSON, requiring each value to match its annotation."""
    origin = typing.get_origin(kind)
    if origin in (typing.Union, types.UnionType):
        for option in typing.get_args(kind):
            try:
                return _decode(option, value, context)
            except ZvisorError:
                pass
    elif origin is tuple:
        if isinstance(value, list):
            item = typing.get_args(kind)[0]
            return tuple(
                _decode(item, entry, f"{context}[{index}]") for index, entry in enumerate(value)
            )
    elif dataclasses.is_dataclass(kind):
        fields = _record_fields(kind)
        if isinstance(value, dict) and value.keys() == {name for name, _ in fields}:
            record = kind(
                **{name: _decode(hint, value[name], f"{context}.{name}") for name, hint in fields}
            )
            if kind is Property:
                return _validate_property_record(record, context)
            return record
    elif (
        isinstance(kind, type)
        and isinstance(value, kind)
        and not (kind is int and isinstance(value, bool))
    ):
        return value
    raise ZvisorError(f"{context}: expected {kind.__name__ if isinstance(kind, type) else kind}")


def read_zvisor(path: Path) -> Zvisor:
    """Read the resolved resources that gen_defines.py writes to zvisor.json."""
    data = json.loads(path.read_text(encoding="utf-8"))
    if (
        not isinstance(data, dict)
        or data.pop("schema_version", None) != RESOURCE_SCHEMA_VERSION
        or data.pop("kind", None) != "zvisor"
    ):
        raise ZvisorError(f"{path}: unsupported ZVisor resource format")
    return _decode(Zvisor, data, f"{path}: zvisor")
