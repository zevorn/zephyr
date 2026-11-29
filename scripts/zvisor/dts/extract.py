# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

from dataclasses import replace

from devicetree import dtlib, edtlib
from zvisorlib import (
    IVSHMEM_FLAT_COMPAT,
    UINT32_MAX,
    VM_BOOT_CPU_PROP,
    VM_COMPAT,
    VM_MEMORY_PROP,
    VM_PASSTHROUGH_PROP,
    VM_VCPUS_PROP,
    VM_VIRTUAL_PROP,
    ZVISOR_COMPAT,
    HostKconfig,
    HostSnapshot,
    Node,
    NodeRef,
    Property,
    ResourceMap,
    VmInput,
    ZvisorError,
    ZvisorInput,
    extract_node,
    extract_property,
    guest_accepts_clock_frequency,
    join_cells,
    owner_ref,
    property_references,
    require_uint,
)

# Host-side properties stripped when projecting a passthrough device into a Guest tree.
_PASSTHROUGH_HOST_BLOCKED = frozenset(
    {
        "compatible",
        "reg",
        "interrupts",
        "interrupts-extended",
        "interrupt-parent",
        "status",
        "phandle",
        "linux,phandle",
        "dmas",
        "dma-names",
        "dma-ranges",
        "iommus",
        "clocks",
        "clock-names",
        "resets",
        "reset-names",
        "power-domains",
        "wakeup-source",
        "label",
        "zephyr,deferred-init",
        "zephyr,pm-device-runtime-auto",
    }
)
# Zephyr's uart_pl011 driver requires a clocks phandle despite arm,pl011.yaml
# inheriting scalar clock-frequency from uart-controller.yaml.
_CLOCK_PROVIDER_COMPATIBLES = frozenset({"arm,pl011"})


def _ref_list(node: Node, name: str) -> tuple[NodeRef, ...]:
    prop = node.prop(name)
    if prop is None:
        return ()
    if (
        prop.kind != "cells"
        or not isinstance(prop.value, tuple)
        or not all(isinstance(item, NodeRef) for item in prop.value)
    ):
        raise node.source.error(f"{name} requires phandle references")
    return prop.value


def _virt_paths_from_root(root: Node, vm_id: int) -> frozenset[str]:
    return frozenset(ref.path for ref in _ref_list(root, VM_VIRTUAL_PROP) if ref.vm_id == vm_id)


def _guest_node(node: Node, virt_paths: frozenset[str], *, is_root: bool = False) -> Node:
    compatibles = node.strings("compatible")
    if is_root:
        return replace(
            node,
            children=tuple(_guest_node(child, virt_paths) for child in node.children),
        )
    virtualized = False
    properties = node.properties
    if compatibles:
        if any(value.startswith(ZVISOR_COMPAT) for value in compatibles):
            raise node.source.error("Guest hardware node cannot use a ZVisor compatible")
        status = node.strings("status", ("okay",))
        if status not in (("reserved",), ("disabled",)):
            raise node.source.error(
                'Guest hardware node must set status = "reserved" or "disabled"'
            )
        if status == ("reserved",):
            properties = tuple(prop for prop in properties if prop.name != "status")
        virtualized = node.path in virt_paths
    return replace(
        node,
        properties=properties,
        children=tuple(_guest_node(child, virt_paths) for child in node.children),
        virtualized=virtualized,
    )


def _parse_pairs(
    root: Node,
    prop_name: str,
    vm_id: int,
    all_nodes: dict[str, Node],
    host_edt: edtlib.EDT,
    seen_guests: set[str],
) -> list[tuple[Node, NodeRef]]:
    refs = _ref_list(root, prop_name)
    if len(refs) % 2 != 0:
        raise root.source.error(f"{prop_name} entries must be pairs of <&guest &host>")
    pairs: list[tuple[Node, NodeRef]] = []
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


def parse_resource_map(root: Node, vm_id: int, host_edt: edtlib.EDT) -> ResourceMap:
    """Validate and decode the VM node's zephyr,zvisor-* resource mapping properties."""
    all_nodes = {node.path: node for node in root.walk()}
    seen_guests: set[str] = set()

    vcpus: dict[str, NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, VM_VCPUS_PROP, vm_id, all_nodes, host_edt, seen_guests
    ):
        is_guest_cpu = guest_node.path.startswith("/cpus/") and (
            guest_node.strings("device_type") == ("cpu",)
            or guest_node.path.rsplit("/", 1)[1].startswith("cpu@")
        )
        if not is_guest_cpu or not host_ref.path.startswith("/cpus/"):
            raise guest_node.source.error("CPU mapping must pair a Guest CPU with a Host CPU")
        vcpus[guest_node.path] = host_ref

    memory: dict[str, NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, VM_MEMORY_PROP, vm_id, all_nodes, host_edt, seen_guests
    ):
        if not host_ref.path.startswith("/reserved-memory/"):
            raise guest_node.source.error("memory source must be Host reserved-memory")
        memory[guest_node.path] = host_ref

    host_devices: dict[str, NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, VM_PASSTHROUGH_PROP, vm_id, all_nodes, host_edt, seen_guests
    ):
        if host_ref.path.startswith(("/cpus/", "/reserved-memory/")):
            raise guest_node.source.error("passthrough target must be a Host peripheral device")
        host_devices[guest_node.path] = host_ref

    virt_devices: set[str] = set()
    for ref in _ref_list(root, VM_VIRTUAL_PROP):
        if ref.vm_id != vm_id or ref.path not in all_nodes or ref.path == "/":
            raise root.source.error(
                f"{VM_VIRTUAL_PROP} entry must reference a Guest node in this VM"
            )
        if ref.path in virt_devices:
            raise root.source.error(f"{ref.path}: duplicate {VM_VIRTUAL_PROP} entry")
        if ref.path in host_devices:
            raise all_nodes[ref.path].source.error(
                "device cannot be both virtualized and passthrough"
            )
        if ref.path in memory and IVSHMEM_FLAT_COMPAT not in all_nodes[ref.path].strings(
            "compatible"
        ):
            raise all_nodes[ref.path].source.error(
                "memory backing and virtualization cannot describe the same node"
            )
        if ref.path in vcpus:
            raise all_nodes[ref.path].source.error(f"vCPU cannot be listed in {VM_VIRTUAL_PROP}")
        virt_devices.add(ref.path)

    boot_cpu: int | None = None
    if root.prop(VM_BOOT_CPU_PROP) is not None:
        boot_cpu = require_uint(root.number(VM_BOOT_CPU_PROP), root.path, UINT32_MAX)

    return ResourceMap(
        vcpus=vcpus,
        memory=memory,
        host_devices=host_devices,
        virt_devices=frozenset(virt_devices),
        boot_cpu=boot_cpu,
    )


def _edt_vm_id(node: edtlib.Node) -> int:
    prop = node._node.props.get("reg")
    if prop is None:
        raise ZvisorError(f"{node.path}: missing reg")
    try:
        value = prop.to_num()
    except dtlib.DTError as error:
        raise ZvisorError(f"{node.path}: invalid reg") from error
    return require_uint(value, node.path, UINT32_MAX)


def input_from_edt(host_edt: edtlib.EDT) -> ZvisorInput:
    """Build the VM declaration model from a standard Host EDT."""
    roots = [
        node
        for node in host_edt.nodes
        if ZVISOR_COMPAT in node.compats and node.status in ("okay", "ok")
    ]
    if len(roots) > 1:
        raise ZvisorError(f"exactly one enabled {ZVISOR_COMPAT} node is required")
    if not roots:
        return ZvisorInput(())

    collection = roots[0]
    boundaries: dict[str, int] = {}
    for child in collection.children.values():
        if child.status not in ("okay", "ok"):
            continue
        if VM_COMPAT not in child.compats:
            raise ZvisorError(f"{child.path}: expected {VM_COMPAT}")
        vm_id = _edt_vm_id(child)
        if vm_id in boundaries.values():
            raise ZvisorError(f"{child.path}: duplicate VM identifier {vm_id}")
        boundaries[child.path] = vm_id

    for node in host_edt.nodes:
        if node.path == collection.path or node.path.startswith(collection.path + "/"):
            continue
        for prop in node._node.props.values():
            if any(
                owner_ref(target, boundaries).vm_id is not None
                for target in property_references(prop).values()
            ):
                raise ZvisorError(f"{node.path}: Host property references a Guest resource")

    vms = []
    for path, vm_id in sorted(boundaries.items(), key=lambda item: item[1]):
        raw_root = extract_node(host_edt.get_node(path)._node, boundaries)
        virt_paths = _virt_paths_from_root(raw_root, vm_id)
        root = _guest_node(raw_root, virt_paths, is_root=True)
        for node in root.walk():
            for prop in node.properties:
                if any(ref.vm_id not in (None, vm_id) for ref in prop.references):
                    raise node.source.error(f"{prop.name}: cross-VM reference is not allowed")
        vms.append(VmInput(vm_id, root))
    return ZvisorInput(tuple(vms), collection.path)


def _host_node_raw_regs(host_node: edtlib.Node) -> list[tuple[int, int]]:
    raw_prop = host_node._node.props.get("reg")
    if raw_prop is None or not raw_prop.value or host_node.parent is None:
        return []
    parent_props = host_node.parent._node.props
    addr_cells = parent_props["#address-cells"].to_num() if "#address-cells" in parent_props else 2
    size_cells = parent_props["#size-cells"].to_num() if "#size-cells" in parent_props else 1
    if addr_cells == 0 or size_cells == 0:
        return []
    stride = 4 * (addr_cells + size_cells)
    data = raw_prop.value
    if len(data) % stride != 0:
        return []
    return [
        (
            int.from_bytes(data[offset : offset + 4 * addr_cells], "big"),
            int.from_bytes(data[offset + 4 * addr_cells : offset + stride], "big"),
        )
        for offset in range(0, len(data), stride)
    ]


def _translate_host_reg_segments(
    addr: int, size: int, parent: edtlib.Node | None
) -> list[tuple[int, int, int]]:
    """Translate [addr, addr + size) into reachable (reg_offset, cpu_addr, size) pieces."""
    if size <= 0:
        return []
    segments = [(0, addr, size)]
    while parent is not None and parent.path != "/" and segments:
        if "ranges" not in parent._node.props:
            return []
        if parent.ranges:
            next_segments: list[tuple[int, int, int]] = []
            for reg_off, bus_addr, seg_size in segments:
                seg_end = bus_addr + seg_size
                for entry in parent.ranges:
                    if (
                        entry.child_bus_addr is None
                        or entry.parent_bus_addr is None
                        or entry.length is None
                        or entry.length <= 0
                    ):
                        continue
                    ov_start = max(bus_addr, entry.child_bus_addr)
                    ov_end = min(seg_end, entry.child_bus_addr + entry.length)
                    if ov_start < ov_end:
                        next_segments.append(
                            (
                                reg_off + (ov_start - bus_addr),
                                entry.parent_bus_addr + (ov_start - entry.child_bus_addr),
                                ov_end - ov_start,
                            )
                        )
            segments = next_segments
        parent = parent.parent
    return segments


def host_active_cpu_regs(host_node: edtlib.Node) -> list[tuple[int, int]]:
    """Return every Host CPU-reachable (address, size) fragment of a Host DT node."""
    return [
        (cpu_addr, seg_size)
        for raw_addr, raw_size in _host_node_raw_regs(host_node)
        for _, cpu_addr, seg_size in _translate_host_reg_segments(
            raw_addr, raw_size, host_node.parent
        )
    ]


def host_contiguous_cpu_regs(host_node: edtlib.Node) -> list[tuple[int, int]] | None:
    """Translate every reg window of a passthrough Host node into one contiguous CPU range."""
    raw_regs = _host_node_raw_regs(host_node)
    if len(raw_regs) != len(host_node.regs):
        return None
    result: list[tuple[int, int]] = []
    for raw_addr, raw_size in raw_regs:
        segments = _translate_host_reg_segments(raw_addr, raw_size, host_node.parent)
        if not segments:
            return None
        segments.sort(key=lambda item: item[0])
        if segments[0][0] != 0:
            return None
        base_cpu = segments[0][1]
        cursor = 0
        for reg_off, cpu_addr, seg_size in segments:
            if reg_off > cursor or cpu_addr != base_cpu + reg_off:
                return None
            cursor = max(cursor, reg_off + seg_size)
        if cursor != raw_size:
            return None
        result.append((base_cpu, raw_size))
    return result


def _host_node_is_memory(host_node: edtlib.Node) -> bool:
    raw_type = host_node._node.props.get("device_type")
    if raw_type is not None and "memory" in raw_type.to_strings():
        return True
    return "mmio-sram" in host_node.compats


def build_host_snapshot(
    host_edt: edtlib.EDT,
    host_kconfig: HostKconfig,
    collection_path: str | None,
    backend,
) -> HostSnapshot:
    primary_intc = backend.primary_intc(host_edt)
    ram_start, ram_size = host_kconfig.managed_sram()
    irq_users: dict[int, list[str]] = {}
    active_regs: list[tuple[int, int, str]] = []
    for host_node in host_edt.nodes:
        if host_node.status not in ("okay", "ok"):
            continue
        if collection_path is not None and (
            host_node.path == collection_path
            or host_node.path.startswith(collection_path.rstrip("/") + "/")
        ):
            continue
        for specifier in host_node.interrupts:
            intid = backend.host_intid(specifier, primary_intc)
            if intid is not None:
                irq_users.setdefault(intid, []).append(host_node.path)
        if (
            host_node.path in ("/", "/cpus", "/reserved-memory")
            or host_node.path.startswith(("/cpus/", "/reserved-memory/"))
            or _host_node_is_memory(host_node)
        ):
            continue
        for cpu_addr, seg_size in host_active_cpu_regs(host_node):
            active_regs.append((cpu_addr, seg_size, host_node.path))
    return HostSnapshot(
        primary_intc=primary_intc,
        ram_start=ram_start,
        ram_size=ram_size,
        irq_users={intid: tuple(paths) for intid, paths in irq_users.items()},
        active_regs=tuple(active_regs),
    )


def guest_timebase(cpu: Node, cpus: Node) -> int:
    prop = cpu.prop("timebase-frequency") or cpus.prop("timebase-frequency")
    if prop is None:
        raise cpu.source.error("missing timebase-frequency")
    return join_cells(prop.numbers())


def host_timebase(host_edt: edtlib.EDT, cpu: edtlib.Node) -> int | None:
    for node in (cpu, host_edt.get_node("/cpus")):
        if node is None:
            continue
        prop = node._node.props.get("timebase-frequency")
        if prop is not None:
            return join_cells(tuple(prop.to_nums()))
    return None


def _passthrough_prop(prop: dtlib.Property) -> bool:
    return (
        prop.name not in _PASSTHROUGH_HOST_BLOCKED
        and not prop.name.startswith("#")
        and not prop.name.startswith("pinctrl-")
        and prop.type != dtlib.Type.PATH
        and not property_references(prop)
    )


def _guest_requires_clock_provider(node: Node) -> bool:
    return any(compat in _CLOCK_PROVIDER_COMPATIBLES for compat in node.strings("compatible"))


def _passthrough_clock_frequency(host: edtlib.Node, host_edt: edtlib.EDT) -> int | None:
    """Read the frequency of a single fixed-clock input of a Host device."""
    clocks = host._node.props.get("clocks")
    if clocks is None:
        return None
    references = property_references(clocks)
    if len(references) != 1:
        return None
    provider = next(iter(references.values()))
    provider_node = host_edt.get_node(provider.path)
    if provider_node is None or provider_node.status not in ("okay", "ok"):
        return None
    frequency = provider.props.get("clock-frequency")
    if frequency is None or frequency.type not in (dtlib.Type.NUM, dtlib.Type.NUMS):
        return None
    values = frequency.to_nums()
    cells = provider.props.get("#clock-cells")
    compatibles = provider.props.get("compatible")
    fixed_clock = compatibles is not None and "fixed-clock" in compatibles.to_strings()
    if (
        len(values) != 1
        or values[0] <= 0
        or not fixed_clock
        or (cells is not None and (cells.type is not dtlib.Type.NUM or cells.to_num() != 0))
    ):
        return None
    return values[0]


def _guest_clock_frequency(prop: Property | None) -> int | None:
    if prop is None or prop.kind != "cells" or len(prop.value) != 1:
        return None
    value = prop.value[0]
    if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
        return None
    return value


def _passthrough_properties(
    node: Node, host: edtlib.Node, host_edt: edtlib.EDT
) -> tuple[Property, ...]:
    properties = list(node.properties)
    existing = {prop.name for prop in properties}
    requires_provider = _guest_requires_clock_provider(node)
    for name, prop in host._node.props.items():
        if name in existing or not _passthrough_prop(prop):
            continue
        if (
            name == "clock-frequency"
            and node.prop("clocks") is None
            and requires_provider
            and _passthrough_clock_frequency(host, host_edt) is not None
        ):
            continue
        properties.append(extract_property(prop, {}, allow_labels=True, host=True))
        existing.add(name)
    if (
        "clock-frequency" not in existing
        and "clocks" not in existing
        and not requires_provider
        and guest_accepts_clock_frequency(node, host, host_edt)
    ):
        frequency = _passthrough_clock_frequency(host, host_edt)
        if frequency is not None:
            properties.append(Property("clock-frequency", "cells", (frequency,)))
    return tuple(properties)


def rewrite_passthrough_tree(
    node: Node,
    host_edt: edtlib.EDT,
    host_devices: dict[str, NodeRef],
    parent_enabled: bool = True,
) -> Node:
    """Resolve Host hardware properties for every enabled passthrough node."""
    enabled = parent_enabled and node.enabled
    children = tuple(
        rewrite_passthrough_tree(child, host_edt, host_devices, enabled) for child in node.children
    )
    reference = host_devices.get(node.path)
    if not enabled or reference is None or reference.vm_id is not None:
        return replace(node, children=children)
    host = host_edt.get_node(reference.path)
    if host is None or host.status != "disabled":
        return replace(node, children=children)
    return replace(
        node,
        properties=_passthrough_properties(node, host, host_edt),
        children=children,
    )


def synthesize_passthrough_clocks(
    root: Node,
    host_edt: edtlib.EDT,
    vm_id: int,
    host_devices: dict[str, NodeRef],
) -> Node:
    """Materialize fixed-clock providers stripped from passthrough nodes."""
    used_paths = {child.path for child in root.children}
    used_labels = {label for node in root.walk() for label in node.labels}
    clocks: list[Node] = []
    by_frequency: dict[int, str] = {}

    def visit(node: Node, parent_enabled: bool) -> Node:
        enabled = parent_enabled and node.enabled
        children = tuple(visit(child, enabled) for child in node.children)
        reference = host_devices.get(node.path)
        if not enabled or reference is None or reference.vm_id is not None:
            return replace(node, children=children)
        if node.prop("clocks") is not None:
            return replace(node, children=children)
        host = host_edt.get_node(reference.path)
        if host is None:
            return replace(node, children=children)
        scalar = node.prop("clock-frequency")
        requires_provider = _guest_requires_clock_provider(node)
        accepts_frequency = guest_accepts_clock_frequency(node, host, host_edt)
        if scalar is not None and accepts_frequency and not requires_provider:
            return replace(node, children=children)
        frequency = _guest_clock_frequency(scalar)
        if frequency is None:
            frequency = _passthrough_clock_frequency(host, host_edt)
        if frequency is None:
            if scalar is not None or host._node.props.get("clocks") is not None:
                raise node.source.error(
                    "passthrough clock source cannot be represented in the Guest tree"
                )
            return replace(node, children=children)
        path = by_frequency.get(frequency)
        if path is None:
            index = len(clocks)
            while f"/zvisor-clock-{index}" in used_paths or f"zvisor_clock_{index}" in used_labels:
                index += 1
            path = f"/zvisor-clock-{index}"
            label = f"zvisor_clock_{index}"
            used_paths.add(path)
            used_labels.add(label)
            by_frequency[frequency] = path
            clocks.append(
                Node(
                    path,
                    (label,),
                    (
                        Property("compatible", "strings", ("fixed-clock",)),
                        Property("#clock-cells", "cells", (0,)),
                        Property("clock-frequency", "cells", (frequency,)),
                        Property("status", "strings", ("okay",)),
                    ),
                    (),
                    node.source,
                )
            )
        keep_frequency = accepts_frequency and _guest_clock_frequency(scalar) is not None
        properties = tuple(
            prop
            for prop in node.properties
            if prop.name != "clocks" and (prop.name != "clock-frequency" or keep_frequency)
        ) + (Property("clocks", "cells", (NodeRef(vm_id, path),)),)
        return replace(node, properties=properties, children=children)

    updated = visit(root, True)
    if clocks:
        updated = replace(updated, children=tuple(clocks) + updated.children)
    return updated
