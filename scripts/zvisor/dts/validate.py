# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import host_dt
import zvisorlib
from devicetree import edtlib

_REGION_ALIGNMENT = 4096


def _ref_list(node: zvisorlib.Node, name: str) -> tuple[zvisorlib.NodeRef, ...]:
    prop = node.prop(name)
    if prop is None:
        return ()
    if (
        prop.kind != "cells"
        or not isinstance(prop.value, tuple)
        or not all(isinstance(item, zvisorlib.NodeRef) for item in prop.value)
    ):
        raise node.source.error(f"{name} requires phandle references")
    return prop.value


def _parse_pairs(
    root: zvisorlib.Node,
    prop_name: str,
    vm_id: int,
    all_nodes: dict[str, zvisorlib.Node],
    host_edt: edtlib.EDT,
    seen_guests: set[str],
) -> list[tuple[zvisorlib.Node, zvisorlib.NodeRef]]:
    refs = _ref_list(root, prop_name)
    if len(refs) % 2 != 0:
        raise root.source.error(f"{prop_name} entries must be pairs of <&guest &host>")
    pairs: list[tuple[zvisorlib.Node, zvisorlib.NodeRef]] = []
    for idx in range(0, len(refs), 2):
        guest_ref = refs[idx]
        host_ref = refs[idx + 1]
        if guest_ref.vm_id != vm_id or guest_ref.path not in all_nodes or guest_ref.path == "/":
            raise root.source.error(f"{prop_name} entry must reference a Guest node in this VM")
        if guest_ref.path in seen_guests:
            raise root.source.error(f"{guest_ref.path}: duplicate VM resource mapping")
        seen_guests.add(guest_ref.path)
        if host_ref.vm_id is not None:
            raise root.source.error(f"{prop_name} target must reference a Host node")
        if host_edt.get_node(host_ref.path) is None:
            raise root.source.error(f"Host target {host_ref.path} does not exist")
        pairs.append((all_nodes[guest_ref.path], host_ref))
    return pairs


def parse_resource_map(
    root: zvisorlib.Node, vm_id: int, host_edt: edtlib.EDT
) -> zvisorlib.ResourceMap:
    all_nodes = {node.path: node for node in root.walk()}
    seen_guests: set[str] = set()

    vcpus: dict[str, zvisorlib.NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, "zephyr,zvisor-vcpus", vm_id, all_nodes, host_edt, seen_guests
    ):
        is_guest_cpu = guest_node.path.startswith("/cpus/") and (
            guest_node.strings("device_type") == ("cpu",)
            or guest_node.path.rsplit("/", 1)[1].startswith("cpu@")
        )
        if not is_guest_cpu or not host_ref.path.startswith("/cpus/"):
            raise guest_node.source.error("CPU mapping must pair a Guest CPU with a Host CPU")
        vcpus[guest_node.path] = host_ref

    memory: dict[str, zvisorlib.NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, "zephyr,zvisor-memory", vm_id, all_nodes, host_edt, seen_guests
    ):
        if not host_ref.path.startswith("/reserved-memory/"):
            raise guest_node.source.error("memory source must be Host reserved-memory")
        memory[guest_node.path] = host_ref

    host_devices: dict[str, zvisorlib.NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, "zephyr,zvisor-passthrough", vm_id, all_nodes, host_edt, seen_guests
    ):
        if host_ref.path.startswith(("/cpus/", "/reserved-memory/")):
            raise guest_node.source.error("passthrough target must be a Host peripheral device")
        host_devices[guest_node.path] = host_ref

    virt_devices: set[str] = set()
    for ref in _ref_list(root, "zephyr,zvisor-virtual"):
        if ref.vm_id != vm_id or ref.path not in all_nodes or ref.path == "/":
            raise root.source.error(
                "zephyr,zvisor-virtual entry must reference a Guest node in this VM"
            )
        if ref.path in virt_devices:
            raise root.source.error(f"{ref.path}: duplicate zephyr,zvisor-virtual entry")
        if ref.path in host_devices:
            raise all_nodes[ref.path].source.error(
                "device cannot be both virtualized and passthrough"
            )
        if ref.path in memory:
            raise all_nodes[ref.path].source.error(
                "memory backing and virtualization cannot describe the same node"
            )
        if ref.path in vcpus:
            raise all_nodes[ref.path].source.error("vCPU cannot be listed in zephyr,zvisor-virtual")
        virt_devices.add(ref.path)

    boot_cpu: int | None = None
    if root.prop("zephyr,zvisor-boot-cpu") is not None:
        boot_cpu = zvisorlib.require_uint(
            root.number("zephyr,zvisor-boot-cpu"), root.path, zvisorlib.UINT32_MAX
        )

    return zvisorlib.ResourceMap(
        vcpus=vcpus,
        memory=memory,
        host_devices=host_devices,
        virt_devices=frozenset(virt_devices),
        boot_cpu=boot_cpu,
    )


def validate_overlaps(ranges: list[tuple[int, int, str]]) -> None:
    ordered = sorted(ranges)
    for previous, current in zip(ordered, ordered[1:], strict=False):
        if current[0] < previous[0] + previous[1]:
            raise zvisorlib.ZvisorError(f"{current[2]} overlaps {previous[2]}")


def validate_vm_windows(vm: zvisorlib.VM) -> None:
    by_source: dict[str, list[tuple[int, int, str]]] = {}
    for window in vm.memory:
        by_source.setdefault(window.source, []).append(
            (window.source_offset, window.size, window.path)
        )
    for ranges in by_source.values():
        ordered = sorted(ranges)
        for previous, current in zip(ordered, ordered[1:], strict=False):
            if current[0] < previous[0] + previous[1]:
                raise zvisorlib.ZvisorError(
                    f"{current[2]} overlaps {previous[2]} in the same Host reservation"
                )


def validate_sharing(
    vms: list[zvisorlib.VM] | tuple[zvisorlib.VM, ...], sources: dict[str, zvisorlib.MemorySource]
) -> None:
    by_source: dict[str, list[tuple[int, int, bool]]] = {}
    for vm in vms:
        for window in vm.memory:
            hpa_base = sources[window.source].hpa + window.source_offset
            by_source.setdefault(window.source, []).append((hpa_base, window.size, window.boot))
    for source, entries in by_source.items():
        ordered = sorted(entries)
        for index, (first_base, first_size, first_boot) in enumerate(ordered):
            for second_base, _second_size, second_boot in ordered[index + 1 :]:
                if second_base >= first_base + first_size:
                    break
                if first_boot or second_boot:
                    raise zvisorlib.ZvisorError(f"{source}: boot memory cannot be shared")


def validate_passthrough_host_ranges(
    vms: list[zvisorlib.VM] | tuple[zvisorlib.VM, ...], sources: dict[str, zvisorlib.MemorySource]
) -> None:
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
                raise zvisorlib.ZvisorError(f"{path} overlaps {other_path}")


def _validate_vm_irqs(
    root: zvisorlib.Node, devices: list[zvisorlib.Device], passthrough: list[zvisorlib.Passthrough]
) -> None:
    intid_owner: dict[tuple[int, int], str] = {}
    for device in devices:
        if device.irq is None:
            continue
        key = (device.irq_type, device.irq)
        if key in intid_owner:
            raise root.source.error("Guest INTID is assigned twice")
        intid_owner[key] = device.path
    for item in passthrough:
        key = (item.guest_irq_type, item.guest_irq)
        if key in intid_owner:
            raise root.source.error("Guest INTID is assigned twice")
        intid_owner[key] = item.path


def _validate_cross_vm(
    vms: list[zvisorlib.VM] | tuple[zvisorlib.VM, ...],
    sources: dict[str, zvisorlib.MemorySource],
) -> None:
    cpu_owner: dict[int, int] = {}
    for vm in vms:
        for pcpu in vm.physical_cpus:
            previous = cpu_owner.get(pcpu)
            if previous is not None:
                raise zvisorlib.ZvisorError(
                    f"physical CPU {pcpu} is assigned to VM {previous} and VM {vm.id}"
                )
            cpu_owner[pcpu] = vm.id

    host_irq_owner: dict[tuple[int, int], tuple[int, str]] = {}
    for vm in vms:
        for item in vm.passthrough:
            key = (item.host_irq_type, item.host_irq)
            previous = host_irq_owner.get(key)
            if previous is not None:
                raise zvisorlib.ZvisorError(
                    f"physical interrupt ({item.host_irq_type}, {item.host_irq}) is assigned to "
                    f"VM {previous[0]} ({previous[1]}) and VM {vm.id} ({item.path})"
                )
            host_irq_owner[key] = (vm.id, item.path)

    for vm in vms:
        validate_vm_windows(vm)
    validate_sharing(vms, sources)
    validate_overlaps([(memory.hpa, memory.size, memory.path) for memory in sources.values()])
    validate_passthrough_host_ranges(vms, sources)


def _guest_irq_specifier(
    node: zvisorlib.Node, nodes: dict[str, zvisorlib.Node]
) -> tuple[zvisorlib.Node, int, int, int, int] | None:
    specifiers = zvisorlib.interrupts(node, nodes)
    if not specifiers:
        return None
    if len(specifiers) != 1:
        raise node.source.error("device IRQ routing requires one interrupt specifier")
    ref, cells = specifiers[0]
    controller = nodes[ref.path]
    if (
        not controller.virtualized
        or not controller.enabled
        or not controller.boolean("interrupt-controller")
    ):
        raise node.source.error("device IRQ requires an enabled virtual interrupt controller")
    irq_type, irq, flags, priority = zvisorlib.decode_irq_specifier(
        controller.strings("compatible"), cells, node.path
    )
    return controller, irq_type, irq, flags, priority


def _resolve_vcpus(
    root: zvisorlib.Node,
    guest_cpus: zvisorlib.Node,
    host_edt: edtlib.EDT,
    vcpu_map: dict[str, zvisorlib.NodeRef],
    boot_cpu: int | None,
) -> tuple[tuple[zvisorlib.VCPU, ...], tuple[int, ...]]:
    if guest_cpus.number("#size-cells") != 0:
        raise guest_cpus.source.error("cpus requires #size-cells = <0>")
    host_cpus = {node.path for node in host_edt.cpus if node.status == "okay"}
    vcpus: list[zvisorlib.VCPU] = []
    for cpu in guest_cpus.children:
        if not cpu.enabled:
            continue
        if cpu.strings("device_type") != ("cpu",):
            if cpu.path.rsplit("/", 1)[1].startswith("cpu@"):
                raise cpu.source.error("expected device_type = cpu")
            continue
        cpu_reg = cpu.prop("reg")
        if cpu_reg is None or len(cpu_reg.numbers()) != guest_cpus.number("#address-cells", 2):
            raise cpu.source.error("invalid CPU reg")
        cpu_id = zvisorlib.require_uint(
            zvisorlib.join_cells(cpu_reg.numbers()), cpu.path, zvisorlib.UINT64_MAX
        )
        reference = vcpu_map.get(cpu.path)
        if reference is None:
            raise cpu.source.error("vCPU requires a Host CPU mapping in zephyr,zvisor-vcpus")
        phys_cpu = host_edt.get_node(reference.path)
        if (
            phys_cpu is None
            or reference.path not in host_cpus
            or phys_cpu.status not in ("okay", "ok")
            or phys_cpu.parent is None
            or phys_cpu.parent.path != "/cpus"
            or "device_type" not in phys_cpu._node.props
            or tuple(phys_cpu._node.props["device_type"].to_strings()) != ("cpu",)
            or len(phys_cpu.regs) != 1
            or phys_cpu.regs[0].addr is None
        ):
            raise cpu.source.error("physical CPU is not enabled in the Host")
        pcpu = zvisorlib.require_uint(phys_cpu.regs[0].addr, reference.path, zvisorlib.UINT64_MAX)
        timebase = host_dt.guest_timebase(cpu, guest_cpus)
        host_tb = host_dt.edt_timebase(phys_cpu)
        if host_tb is not None and timebase != host_tb:
            raise cpu.source.error(
                f"timebase-frequency {timebase} differs from Host counter {host_tb}"
            )
        vcpus.append(
            zvisorlib.VCPU(
                cpu_id,
                pcpu,
                cpu_id == (0 if boot_cpu is None else boot_cpu),
            )
        )
    if not vcpus or len({cpu.id for cpu in vcpus}) != len(vcpus):
        raise root.source.error("missing or duplicate vCPUs")
    if sum(cpu.boot for cpu in vcpus) != 1:
        raise root.source.error("one boot vCPU is required")
    if len({cpu.pcpu for cpu in vcpus}) != len(vcpus):
        raise root.source.error("two vCPUs share one physical CPU")
    return tuple(vcpus), tuple(cpu.pcpu for cpu in vcpus)


def _decode_interrupt_specs(
    node: zvisorlib.Node, nodes: dict[str, zvisorlib.Node]
) -> tuple[tuple[int, int], ...]:
    return tuple(
        zvisorlib.decode_irq_specifier(nodes[ref.path].strings("compatible"), cells, node.path)[:2]
        for ref, cells in zvisorlib.interrupts(node, nodes)
    )


def _resolve_emulated_device(
    node: zvisorlib.Node, nodes: dict[str, zvisorlib.Node]
) -> zvisorlib.Device:
    compatibles = node.strings("compatible")
    if not compatibles:
        raise node.source.error("virtual device requires a compatible string")
    model = compatibles[0]
    regs = zvisorlib.registers(node, nodes)
    irq_type, irq, priority, irq_flags = 0, None, 0xA0, 0
    irqs: tuple[tuple[int, int], ...] = ()
    if regs:
        specifier = _guest_irq_specifier(node, nodes)
        if specifier is not None:
            _, irq_type, irq, irq_flags, priority = specifier
    else:
        irqs = _decode_interrupt_specs(node, nodes)
    return zvisorlib.Device(
        node.path,
        model,
        regs,
        irq_type=irq_type,
        irq=irq,
        priority=priority,
        irq_flags=irq_flags,
        irqs=irqs,
    )


def _resolve_passthrough_irq(
    node: zvisorlib.Node,
    host: edtlib.Node,
    host_edt: edtlib.EDT,
    nodes: dict[str, zvisorlib.Node],
    host_snapshot: zvisorlib.HostSnapshot,
    devices: list[zvisorlib.Device],
    passthrough: list[zvisorlib.Passthrough],
    host_path: str,
) -> tuple[int, int, int, int, int, int, str]:
    guest_specifier = _guest_irq_specifier(node, nodes)
    if guest_specifier is None:
        raise node.source.error("passthrough device requires one Guest interrupt")
    guest_controller, guest_irq_type, guest_irq, guest_flags, priority = guest_specifier
    if len(host.interrupts) != 1:
        raise node.source.error("passthrough device requires one Host interrupt")
    host_specifier = host.interrupts[0]
    host_controller = host_specifier.controller
    guest_compats = set(guest_controller.strings("compatible"))
    if host_controller is None or guest_compats.isdisjoint(host_controller.compats):
        raise node.source.error(
            "passthrough Host interrupt controller does not match Guest interrupt controller"
        )
    if host_controller.status not in ("okay", "ok"):
        raise node.source.error("passthrough Host interrupt controller is not enabled")
    chosen_intc = host_edt.chosen_node("zephyr,intc")
    if (
        chosen_intc is not None
        and chosen_intc.status in ("okay", "ok")
        and (set(chosen_intc.compats) & guest_compats)
    ):
        if host_controller.path != chosen_intc.path:
            raise node.source.error(
                "passthrough Host interrupt must target the chosen Host interrupt controller"
            )
    else:
        enabled_intcs = [
            ctrl
            for ctrl in host_edt.nodes
            if ctrl.status in ("okay", "ok")
            and "interrupt-controller" in ctrl._node.props
            and not guest_compats.isdisjoint(ctrl.compats)
        ]
        if len(enabled_intcs) != 1 or enabled_intcs[0].path != host_controller.path:
            raise node.source.error(
                "passthrough Host interrupt controller cannot be uniquely identified"
            )
    mapped = zvisorlib.edt_specifier_irq(host_specifier)
    if mapped is None:
        raise node.source.error("passthrough Host interrupt has invalid specifier")
    ctrl_path, host_irq_type, host_irq, host_flags = mapped
    if host_flags != guest_flags:
        raise node.source.error("passthrough Host and Guest interrupt flags differ")
    other_users = [
        user
        for user in host_snapshot.irq_users.get((ctrl_path, host_irq_type, host_irq), ())
        if user != host_path
    ]
    if other_users:
        raise node.source.error("passthrough Host INTID is used by an enabled Host device")
    for other in passthrough:
        if (other.host_irq_type, other.host_irq) == (host_irq_type, host_irq):
            raise node.source.error("passthrough Host INTID is assigned twice")
    for device in devices:
        if device.irq is not None and (device.irq_type, device.irq) == (
            guest_irq_type,
            guest_irq,
        ):
            raise node.source.error("passthrough Guest INTID collides with an emulated device")
    return host_irq_type, host_irq, guest_irq_type, guest_irq, priority, host_flags, ctrl_path


def _resolve_passthrough_device(
    node: zvisorlib.Node,
    nodes: dict[str, zvisorlib.Node],
    host_edt: edtlib.EDT,
    host_snapshot: zvisorlib.HostSnapshot,
    devices: list[zvisorlib.Device],
    passthrough: list[zvisorlib.Passthrough],
    passthrough_ctrls: set[str],
    reference: zvisorlib.NodeRef,
) -> zvisorlib.Passthrough:
    if node.virtualized:
        raise node.source.error("device cannot be both virtualized and passthrough")
    host = host_edt.get_node(reference.path)
    if host is None or host.status != "disabled":
        raise node.source.error("passthrough Host device must be disabled")
    if any(name in host._node.props for name in ("dmas", "dma-ranges", "iommus")):
        raise node.source.error("passthrough Host device has DMA resources")
    guest_regs = zvisorlib.registers(node, nodes)
    translated_host_regs = host_dt.host_contiguous_cpu_regs(host)
    if translated_host_regs is None:
        raise node.source.error(
            "passthrough Host register is not mapped to a contiguous CPU physical range"
        )
    host_regs = tuple(zvisorlib.Register(addr, size) for addr, size in translated_host_regs)
    if not guest_regs or len(guest_regs) != len(host_regs):
        raise node.source.error("passthrough register windows do not match")
    for guest_reg, host_reg in zip(guest_regs, host_regs, strict=True):
        zvisorlib.check_range(guest_reg.address, guest_reg.size, node.path)
        zvisorlib.check_range(host_reg.address, host_reg.size, reference.path)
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
            guest_reg.address % _REGION_ALIGNMENT
            or guest_reg.size % _REGION_ALIGNMENT
            or host_reg.address % _REGION_ALIGNMENT
        ):
            raise node.source.error("passthrough window is not page aligned")

    host_irq_type, host_irq, guest_irq_type, guest_irq, priority, host_flags, ctrl_path = (
        _resolve_passthrough_irq(
            node, host, host_edt, nodes, host_snapshot, devices, passthrough, reference.path
        )
    )
    passthrough_ctrls.add(ctrl_path)
    return zvisorlib.Passthrough(
        node.path,
        reference.path,
        guest_regs,
        host_regs,
        host_irq_type,
        host_irq,
        guest_irq_type,
        guest_irq,
        priority,
        host_flags,
    )


def _resolve_memory_window(
    node: zvisorlib.Node,
    nodes: dict[str, zvisorlib.Node],
    boot_path: str,
    host_edt: edtlib.EDT,
    host_snapshot: zvisorlib.HostSnapshot,
    reference: zvisorlib.NodeRef,
) -> tuple[zvisorlib.MemoryWindow, zvisorlib.MemorySource]:
    if (
        node.strings("device_type") != ("memory",)
        and "mmio-sram" not in node.strings("compatible")
        and zvisorlib.parent_node(node, nodes).path != "/reserved-memory"
    ):
        raise node.source.error("Host memory references require a memory window")
    if not reference.path.startswith("/reserved-memory/"):
        raise node.source.error("memory source must be Host reserved-memory")
    host = host_edt.get_node(reference.path)
    host_regs = host_dt.host_contiguous_cpu_regs(host) if host is not None else None
    if host is None or host_regs is None or len(host_regs) != 1:
        raise node.source.error("Host memory source has no single physical range")
    if host.status not in ("okay", "ok", "reserved"):
        raise node.source.error("Host memory source is disabled")
    source_path = "/reserved-memory/" + reference.path.split("/")[2]
    storage = host_edt.get_node(source_path)
    storage_regs = host_dt.host_contiguous_cpu_regs(storage) if storage is not None else None
    if storage is None or storage_regs is None or len(storage_regs) != 1:
        raise node.source.error("Host memory storage has no single physical range")
    hpa, capacity = storage_regs[0]
    zvisorlib.check_range(hpa, capacity, reference.path)
    selected_hpa, selected_size = host_regs[0]
    zvisorlib.check_range(selected_hpa, selected_size, reference.path)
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
    for active_addr, active_size, active_path in host_snapshot.active_regs:
        if hpa < active_addr + active_size and active_addr < hpa + capacity:
            raise node.source.error(
                f"Guest memory reservation overlaps active Host device {active_path}"
            )
    regs = zvisorlib.registers(node, nodes)
    if len(regs) != 1 or regs[0].size > selected_size:
        raise node.source.error("Guest memory window exceeds its Host source")
    reg = regs[0]
    boot = node.path == boot_path
    permissions = "rwx" if boot else "rw"
    if any(value % _REGION_ALIGNMENT for value in (selected_hpa, reg.address, reg.size)):
        raise node.source.error("memory window is not aligned to the Host region size")
    window = zvisorlib.MemoryWindow(
        node.path, reg.address, reg.size, source_path, permissions, boot, source_offset
    )
    return window, zvisorlib.MemorySource(source_path, hpa, capacity)


def _resolve_vm(
    raw: zvisorlib.VmInput,
    host_edt: edtlib.EDT,
    host_snapshot: zvisorlib.HostSnapshot,
    sources: dict[str, zvisorlib.MemorySource],
    passthrough_ctrls: set[str],
) -> zvisorlib.VM:
    root = raw.root
    if (
        not root.enabled
        or zvisorlib.VM_COMPAT not in root.strings("compatible")
        or any(
            root.prop(name) is None or root.number(name) not in (1, 2)
            for name in ("#address-cells", "#size-cells")
        )
    ):
        raise root.source.error("VM requires an enabled root with 1 or 2 address/size cells")

    rmap = parse_resource_map(root, raw.id, host_edt)
    map_props = zvisorlib.vm_map_props()
    nodes = {node.path: node for node in zvisorlib.enabled_nodes(root)}
    for node in nodes.values():
        for prop in node.properties:
            if node.path == "/" and prop.name in map_props:
                continue
            if any(ref.vm_id is None for ref in prop.references):
                raise node.source.error(f"{prop.name}: unsupported Host reference in Guest tree")

    guest_cpus = nodes.get("/cpus")
    if guest_cpus is None or not guest_cpus.enabled:
        raise root.source.error("VM requires a native cpus node")
    vcpus, physical_cpus = _resolve_vcpus(root, guest_cpus, host_edt, rmap.vcpus, rmap.boot_cpu)

    config = nodes.get("/config")
    chosen = nodes.get("/chosen")
    boot_source = (
        config if config is not None and config.prop("zephyr,sram") is not None else chosen
    )
    if boot_source is None:
        raise root.source.error("VM requires config/zephyr,sram for its boot memory")
    boot_path = zvisorlib.one_ref(boot_source, "zephyr,sram", raw.id).path

    windows: list[zvisorlib.MemoryWindow] = []
    devices: list[zvisorlib.Device] = []
    passthrough: list[zvisorlib.Passthrough] = []
    occupied: list[tuple[int, int, str]] = []

    for node in zvisorlib.enabled_nodes(root):
        if node.path in rmap.host_devices:
            item = _resolve_passthrough_device(
                node,
                nodes,
                host_edt,
                host_snapshot,
                devices,
                passthrough,
                passthrough_ctrls,
                rmap.host_devices[node.path],
            )
            passthrough.append(item)
            occupied.extend((reg.address, reg.size, node.path) for reg in item.registers)
            continue

        mapped_memory = False
        if node.path in rmap.memory:
            window, source = _resolve_memory_window(
                node,
                nodes,
                boot_path,
                host_edt,
                host_snapshot,
                rmap.memory[node.path],
            )
            windows.append(window)
            sources[source.path] = source
            occupied.append((window.gpa, window.size, node.path))
            mapped_memory = True

        if node.path in rmap.virt_devices:
            device = _resolve_emulated_device(node, nodes)
            devices.append(device)
            occupied.extend((reg.address, reg.size, node.path) for reg in device.registers)
        elif (
            node.prop("reg") is not None
            and not mapped_memory
            and node.path != "/"
            and not node.path.startswith("/cpus/")
        ):
            raise node.source.error("addressable device requires an explicit resource assignment")

    if sum(window.boot for window in windows) != 1:
        raise root.source.error("config boot memory must reference a Host memory source")
    single_models = [device.model for device in devices]
    if len(set(single_models)) != len(single_models):
        raise root.source.error("current backends support one instance of each emulated model")
    _validate_vm_irqs(root, devices, passthrough)
    validate_overlaps(occupied)
    return zvisorlib.VM(
        raw.id,
        vcpus,
        physical_cpus,
        tuple(windows),
        tuple(devices),
        root,
        tuple(passthrough),
    )


def resolve(vm_input: zvisorlib.ZvisorInput, host_edt: edtlib.EDT) -> zvisorlib.Zvisor:
    if not vm_input.vms:
        return zvisorlib.Zvisor((), ())
    snapshot = host_dt.build_host_snapshot(host_edt)
    sources: dict[str, zvisorlib.MemorySource] = {}
    passthrough_ctrls: set[str] = set()
    vms = [_resolve_vm(raw, host_edt, snapshot, sources, passthrough_ctrls) for raw in vm_input.vms]
    _validate_cross_vm(vms, sources)
    host_irqs = tuple(
        sorted(
            {
                (irq_type, irq_num)
                for ctrl_path, irq_type, irq_num in snapshot.irq_users
                if ctrl_path in passthrough_ctrls
            }
        )
    )
    return zvisorlib.Zvisor(tuple(sources[path] for path in sorted(sources)), tuple(vms), host_irqs)
