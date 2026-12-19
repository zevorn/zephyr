# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import zvisorlib
from devicetree import dtlib, edtlib


def _host_node_raw_regs(host_node: edtlib.Node) -> list[tuple[int, int]]:
    regs = host_node.regs
    if host_node.parent is None or not regs or regs[0].addr is None or regs[0].size is None:
        return []
    if host_node.parent.path == "/":
        return [(reg.addr, reg.size) for reg in regs]
    data = host_node._node.props["reg"].value
    width = len(data) // len(regs)
    parent_addr_cells = host_node.parent._node.props.get("#address-cells")
    addr_bytes = 4 * (parent_addr_cells.to_num() if parent_addr_cells is not None else 2)
    return [
        (dtlib.to_num(data[offset : offset + addr_bytes]), reg.size)
        for offset, reg in zip(range(0, len(data), width), regs, strict=True)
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
    return [
        (cpu_addr, seg_size)
        for raw_addr, raw_size in _host_node_raw_regs(host_node)
        for _, cpu_addr, seg_size in _translate_host_reg_segments(
            raw_addr, raw_size, host_node.parent
        )
    ]


def host_contiguous_cpu_regs(host_node: edtlib.Node) -> list[tuple[int, int]] | None:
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


def edt_node_is_cpu(node: edtlib.Node) -> bool:
    raw_type = node._node.props.get("device_type")
    return raw_type is not None and "cpu" in raw_type.to_strings()


def _host_node_is_memory(host_node: edtlib.Node) -> bool:
    raw_type = host_node._node.props.get("device_type")
    if raw_type is not None and "memory" in raw_type.to_strings():
        return True
    return "mmio-sram" in host_node.compats


def build_host_snapshot(host_edt: edtlib.EDT) -> zvisorlib.HostSnapshot:
    sram = host_edt.chosen_node("zephyr,sram")
    ram_start, ram_size = 0, 0
    if sram is not None:
        sram_regs = host_contiguous_cpu_regs(sram)
        if not sram_regs:
            raise zvisorlib.ZvisorError(
                f"{sram.path}: chosen Host SRAM requires a contiguous physical range"
            )
        ram_start, ram_size = sram_regs[0]
    irq_users: dict[tuple[str, int, int], list[str]] = {}
    active_regs: list[tuple[int, int, str]] = []
    for host_node in host_edt.nodes:
        if host_node.status not in ("okay", "ok"):
            continue
        for specifier in host_node.interrupts:
            mapped = zvisorlib.edt_specifier_irq(specifier)
            if mapped is not None:
                irq_users.setdefault((mapped[0], mapped[1], mapped[2]), []).append(host_node.path)
        if (
            host_node.path in ("/", "/cpus", "/reserved-memory")
            or host_node.path.startswith(("/cpus/", "/reserved-memory/"))
            or _host_node_is_memory(host_node)
        ):
            continue
        for cpu_addr, seg_size in host_active_cpu_regs(host_node):
            active_regs.append((cpu_addr, seg_size, host_node.path))
    return zvisorlib.HostSnapshot(
        ram_start=ram_start,
        ram_size=ram_size,
        irq_users={key: tuple(paths) for key, paths in irq_users.items()},
        active_regs=tuple(active_regs),
    )


def guest_timebase(cpu: zvisorlib.Node, cpus: zvisorlib.Node) -> int:
    prop = cpu.prop("timebase-frequency") or cpus.prop("timebase-frequency")
    if prop is None:
        raise cpu.source.error("missing timebase-frequency")
    return zvisorlib.join_cells(prop.numbers())


def edt_timebase(cpu: edtlib.Node) -> int | None:
    for node in (cpu, cpu.parent):
        prop = node._node.props.get("timebase-frequency")
        if prop is not None:
            return zvisorlib.join_cells(tuple(prop.to_nums()))
    return None
