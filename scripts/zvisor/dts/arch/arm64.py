# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

from pathlib import Path

from devicetree import edtlib
from extract import guest_timebase, host_timebase
from zvisorlib import (
    IVSHMEM_FLAT_COMPAT,
    UINT64_MAX,
    VCPU,
    VM,
    Device,
    HostKconfig,
    HostSnapshot,
    MemorySource,
    Node,
    NodeRef,
    Passthrough,
    Register,
    Zvisor,
    ZvisorError,
    enabled_nodes,
    interrupts,
    join_cells,
    require_uint,
)

GIC_COMPAT = "arm,gic-v3"
GIC_SPI_TYPE = 0
GIC_PPI_TYPE = 1
GIC_IRQ_TYPE_LEVEL = 2
GIC_IRQ_TYPE_EDGE = 4
GIC_MAX_INTID = 1020
GIC_VIRT_IRQ_COUNT = 64
GICD_SIZE = 0x10000
GICR_STRIDE = 0x20000
TIMER_COMPAT = "arm,armv8-timer"
PSCI_COMPAT = "arm,psci-0.2"
CPU_COMPAT_PREFIXES = ("arm,",)
DEFAULT_NUM_IRQS = 220

_STAGE2_LEAF = -1

# Per-VM limits of the GICv3 virtual interrupt controller driver.
# Matches GICV3_VIRT_VIRTUAL_SPI_MAX.
VIRTUAL_SPI_MAX = 64
# Matches GICV3_VIRT_MAX_OWNED_SPIS.
PASSTHROUGH_MAX = 64
# Matches the size of gicv3_state.phys_affinity.
VCPUS_PER_VM_MAX = 64

# Base EL1 Guest configuration needed when targeting a generic Host/QEMU board
# rather than the dedicated zvisor_vm virtual board.
_GENERIC_BOARD_CONF = (
    "CONFIG_ARM_MMU=n",
    "CONFIG_ARMV8_A_NS=y",
    "CONFIG_FPU=n",
    "CONFIG_XIP=n",
    "CONFIG_FLASH_SIZE=0",
    "CONFIG_UART_INTERRUPT_DRIVEN=n",
)


def gic_intid(cell_type: int, irq: int) -> int:
    """Translate a GIC specifier's irq cell to the architectural INTID."""
    if cell_type == GIC_SPI_TYPE:
        return irq + 32
    if cell_type == GIC_PPI_TYPE:
        return irq + 16
    raise ZvisorError("unsupported GIC interrupt type")


def virtual_gic_specifier(
    node: Node,
    nodes: dict[str, Node],
    *,
    edge: bool = False,
    max_intid: int = GIC_MAX_INTID,
) -> tuple[int, int] | None:
    specifiers = interrupts(node, nodes)
    if not specifiers:
        return None
    if len(specifiers) != 1:
        raise node.source.error("device IRQ routing requires one ARM64 virtual GIC SPI")
    ref, cells = specifiers[0]
    controller = nodes[ref.path]
    expected_flags = GIC_IRQ_TYPE_EDGE if edge else GIC_IRQ_TYPE_LEVEL
    if (
        GIC_COMPAT not in controller.strings("compatible")
        or not controller.virtualized
        or not controller.enabled
        or len(cells) != 4
        or cells[0] != GIC_SPI_TYPE
        or cells[2] != expected_flags
        or not 0 <= cells[1] < max_intid - 32
        or not 0 <= cells[3] <= 0xFF
    ):
        kind = "an edge" if edge else "a level"
        raise node.source.error(f"device IRQ requires {kind} SPI on the virtual GIC")
    return gic_intid(cells[0], cells[1]), cells[3]


def affinity_valid(value: int) -> bool:
    return (value & ~((0xFF << 32) | 0xFFFFFF)) == 0 and (value & 0xFF) <= 15


def stage2_regions(vm: VM, memories: dict[str, MemorySource]) -> list[tuple[int, int, int]]:
    """Return the mappings the ARM64 backend adds to Stage-2 translation."""
    regions = [
        (window.gpa, memories[window.source].hpa + window.source_offset, window.size)
        for window in vm.memory
    ]
    for item in vm.passthrough:
        for guest_reg, host_reg in zip(item.registers, item.host_registers, strict=True):
            regions.append((guest_reg.address, host_reg.address, guest_reg.size))
    return regions


def stage2_base_level(pa_bits: int, page_shift: int) -> int:
    ln_shift = page_shift - 3
    l3_shift = page_shift
    l2_shift = l3_shift + ln_shift
    l1_shift = l2_shift + ln_shift
    l0_shift = l1_shift + ln_shift
    if pa_bits > l0_shift + 4:
        return 0
    if pa_bits > l1_shift:
        return 1
    if pa_bits > l2_shift:
        return 2
    return 3


def stage2_table_count(
    regions: list[tuple[int, int, int]], host_config: HostKconfig | dict[str, str]
) -> int:
    """Mirror the Stage-2 allocator to count the tables a VM needs."""
    host_kconfig = host_config if isinstance(host_config, HostKconfig) else HostKconfig(host_config)
    page_size = host_kconfig.number("CONFIG_MMU_PAGE_SIZE", 4096)
    if page_size < 512 or page_size & (page_size - 1):
        raise ZvisorError("CONFIG_MMU_PAGE_SIZE must be a power of two")
    pa_bits = host_kconfig.number("CONFIG_ARM64_PA_BITS", 32)
    if pa_bits > 64:
        raise ZvisorError("CONFIG_ARM64_PA_BITS exceeds 64")
    page_shift = page_size.bit_length() - 1
    limit = 1 << pa_bits
    for gpa, hpa, size in regions:
        if gpa < 0 or hpa < 0 or size <= 0 or gpa + size > limit or hpa + size > limit:
            raise ZvisorError(
                f"Stage-2 region {gpa:#x}-{gpa + size:#x} exceeds CONFIG_ARM64_PA_BITS={pa_bits}"
            )

    base_level = stage2_base_level(pa_bits, page_shift)
    l0_shift = page_shift + (page_shift - 3) * 3
    root_tables = 1
    if base_level == 1 and pa_bits > l0_shift:
        root_tables = 1 << (pa_bits - l0_shift)
    tables: dict[int, dict[int, int]] = {index: {} for index in range(root_tables)}

    def level_shift(level: int) -> int:
        return page_shift + (page_shift - 3) * (3 - level)

    def map_level(table: int, level: int, gpa: int, hpa: int, size: int) -> int:
        while level <= 3:
            block_size = 1 << level_shift(level)
            index = (gpa >> level_shift(level)) & ((1 << (page_shift - 3)) - 1)
            entry = tables[table].get(index)
            if (
                level != 0
                and gpa % block_size == 0
                and hpa % block_size == 0
                and size >= block_size
            ):
                if entry is not None:
                    raise ZvisorError("overlapping Stage-2 regions")
                tables[table][index] = _STAGE2_LEAF
                return block_size
            if level == 3:
                raise ZvisorError("Stage-2 region is not page aligned")
            if entry is None:
                child = len(tables)
                tables[child] = {}
                tables[table][index] = child
                table = child
            elif entry == _STAGE2_LEAF:
                raise ZvisorError("overlapping Stage-2 regions")
            else:
                table = entry
            level += 1
        raise ZvisorError("Stage-2 mapping depth is invalid")

    for gpa, hpa, size in regions:
        offset = 0
        while offset < size:
            region_gpa = gpa + offset
            root = (region_gpa >> l0_shift) if base_level == 1 else 0
            offset += map_level(root, base_level, region_gpa, hpa + offset, size - offset)
    return len(tables)


def validate_stage2_emulated_mmio(vm: VM, host_config: HostKconfig | dict[str, str]) -> None:
    """Reject emulated MMIO windows that cannot be addressed by the Guest."""
    host_kconfig = host_config if isinstance(host_config, HostKconfig) else HostKconfig(host_config)
    pa_bits = host_kconfig.number("CONFIG_ARM64_PA_BITS", 32)
    if pa_bits > 64:
        raise ZvisorError("CONFIG_ARM64_PA_BITS exceeds 64")
    limit = 1 << pa_bits
    for device in vm.devices:
        for reg in device.registers:
            if reg.address < 0 or reg.size <= 0 or reg.address + reg.size > limit:
                raise ZvisorError(
                    f"emulated device MMIO {device.path} "
                    f"{reg.address:#x}-{reg.address + reg.size:#x} "
                    f"exceeds CONFIG_ARM64_PA_BITS={pa_bits}"
                )


def _validate_gic_v3(node: Node, regs: tuple[Register, ...], vcpu_count: int) -> None:
    if (
        tuple(reg.size for reg in regs) != (GICD_SIZE, GICR_STRIDE * vcpu_count)
        or not node.boolean("interrupt-controller")
        or node.number("#interrupt-cells") != 4
        or node.number("redistributor-regions", 1) != 1
        or node.number("redistributor-stride", GICR_STRIDE) != GICR_STRIDE
    ):
        raise node.source.error("GIC emulator requires one GICD and one GICR per vCPU")


def _validate_armv8_timer(node: Node, nodes: dict[str, Node], host_edt: edtlib.EDT) -> None:
    specifiers = interrupts(node, nodes)
    host_timers = host_edt.compat2okay.get(TIMER_COMPAT, [])
    if len(specifiers) != 4 or len(host_timers) != 1:
        raise node.source.error("ARM timer requires four PPIs and a Host timer")
    for ref, cells in specifiers:
        controller = nodes[ref.path]
        if (
            not controller.enabled
            or not controller.virtualized
            or GIC_COMPAT not in controller.strings("compatible")
            or len(cells) != 4
            or cells[0] != GIC_PPI_TYPE
            or cells[1] >= 16
            or cells[2] != 2
        ):
            raise node.source.error("ARM timer requires level PPIs on its virtual GIC")
    host_irqs = host_timers[0].interrupts
    if (
        len(host_irqs) < 3
        or host_irqs[2].data.get("type") != GIC_PPI_TYPE
        or specifiers[2][1][1] != host_irqs[2].data["irq"]
    ):
        raise node.source.error("virtual timer PPI must match the Host timer backend")


class Arm64Backend:
    name = "arm64"
    kconfig_symbol = "CONFIG_ARM64"
    elf_machine = "EM_AARCH64"
    elf_machine_label = "AArch64"
    entry_alignment = 4
    entry_instruction_size = 4
    required_zephyr_models = frozenset({GIC_COMPAT, TIMER_COMPAT})
    supported_virt_models = frozenset({GIC_COMPAT, TIMER_COMPAT, PSCI_COMPAT, IVSHMEM_FLAT_COMPAT})
    managed_binding_bases = ("arm_psci.yaml",)
    max_vcpus_per_vm = VCPUS_PER_VM_MAX
    max_virtual_irqs = VIRTUAL_SPI_MAX
    max_passthrough_irqs = PASSTHROUGH_MAX

    def primary_intc(self, host_edt: edtlib.EDT) -> edtlib.Node | None:
        """Locate the Host interrupt controller that owns architectural INTIDs."""
        chosen = host_edt.chosen_node("zephyr,intc")
        if chosen is not None and chosen.status in ("okay", "ok") and GIC_COMPAT in chosen.compats:
            return chosen
        candidates = [
            node
            for node in host_edt.nodes
            if node.status in ("okay", "ok") and GIC_COMPAT in node.compats
        ]
        if len(candidates) > 1:
            top_level = [
                node for node in candidates if node.parent is not None and node.parent.path == "/"
            ]
            if len(top_level) == 1:
                return top_level[0]
            raise ZvisorError(f"Host has multiple primary {GIC_COMPAT} interrupt controllers")
        return candidates[0] if candidates else None

    def host_intid(self, specifier, primary_intc: edtlib.Node | None) -> int | None:
        controller = specifier.controller
        if controller is None or GIC_COMPAT not in controller.compats:
            return None
        if primary_intc is not None and controller.path != primary_intc.path:
            return None
        data = specifier.data
        cell_type = data.get("type")
        irq = data.get("irq")
        if cell_type not in (GIC_SPI_TYPE, GIC_PPI_TYPE) or not isinstance(irq, int):
            return None
        return gic_intid(cell_type, irq)

    def resolve_vcpus(
        self,
        root: Node,
        guest_cpus: Node,
        host_edt: edtlib.EDT,
        host_kconfig: HostKconfig,
        vcpu_map: dict[str, NodeRef],
        boot_cpu: int | None,
    ) -> tuple[tuple[VCPU, ...], tuple[int, ...]]:
        if guest_cpus.number("#size-cells") != 0:
            raise guest_cpus.source.error("cpus requires #size-cells = <0>")
        vcpus: list[VCPU] = []
        for cpu in guest_cpus.children:
            if not cpu.enabled:
                continue
            if cpu.strings("device_type") != ("cpu",):
                if cpu.path.rsplit("/", 1)[1].startswith("cpu@"):
                    raise cpu.source.error("expected device_type = cpu")
                continue
            compatibles = cpu.strings("compatible")
            if not compatibles or any(
                not value.startswith(CPU_COMPAT_PREFIXES) for value in compatibles
            ):
                raise cpu.source.error("vCPU requires ARM Guest hardware compatibles")
            cpu_reg = cpu.prop("reg")
            if cpu_reg is None or len(cpu_reg.numbers()) != guest_cpus.number("#address-cells", 2):
                raise cpu.source.error("invalid CPU reg")
            cpu_id = require_uint(join_cells(cpu_reg.numbers()), cpu.path, UINT64_MAX)
            if not affinity_valid(cpu_id):
                raise cpu.source.error("invalid vCPU affinity")
            reference = vcpu_map.get(cpu.path)
            if reference is None:
                raise cpu.source.error("vCPU requires a Host CPU mapping in zephyr,zvisor-vcpus")
            phys_cpu = host_edt.get_node(reference.path)
            if (
                phys_cpu is None
                or phys_cpu.status not in ("okay", "ok")
                or phys_cpu.parent is None
                or phys_cpu.parent.path != "/cpus"
                or "device_type" not in phys_cpu._node.props
                or tuple(phys_cpu._node.props["device_type"].to_strings()) != ("cpu",)
                or len(phys_cpu.regs) != 1
                or phys_cpu.regs[0].addr is None
            ):
                raise cpu.source.error("physical CPU is not enabled in the Host")
            pcpu = require_uint(phys_cpu.regs[0].addr, reference.path, UINT64_MAX)
            timebase = guest_timebase(cpu, guest_cpus)
            host_tb = host_timebase(host_edt, phys_cpu)
            if host_tb is not None and timebase != host_tb:
                raise cpu.source.error(
                    f"timebase-frequency {timebase} differs from Host counter {host_tb}"
                )
            vcpus.append(VCPU(cpu_id, pcpu, cpu_id == (0 if boot_cpu is None else boot_cpu)))
        if not vcpus or len({cpu.id for cpu in vcpus}) != len(vcpus):
            raise root.source.error("missing or duplicate vCPUs")
        if len(vcpus) > self.max_vcpus_per_vm:
            raise root.source.error(
                f"{len(vcpus)} vCPUs exceed the per-VM vCPU limit of {self.max_vcpus_per_vm}"
            )
        mp_max_cpus = host_kconfig.number("CONFIG_MP_MAX_NUM_CPUS", 1)
        if len(vcpus) > mp_max_cpus:
            raise root.source.error(
                f"{len(vcpus)} vCPUs exceed CONFIG_MP_MAX_NUM_CPUS={mp_max_cpus}"
            )
        if sum(cpu.boot for cpu in vcpus) != 1:
            raise root.source.error("one boot vCPU is required")
        if len({cpu.pcpu for cpu in vcpus}) != len(vcpus):
            raise root.source.error("two vCPUs share one physical CPU")
        return tuple(vcpus), tuple(cpu.pcpu for cpu in vcpus)

    def validate_smp(self, root: Node, guest_cpus: Node, vcpus: tuple[VCPU, ...]) -> None:
        if len(vcpus) <= 1:
            return
        firmware = [
            node for node in enabled_nodes(root) if PSCI_COMPAT in node.strings("compatible")
        ]
        if len(firmware) != 1 or firmware[0].strings("method") not in (("hvc",), ("smc",)):
            raise root.source.error("ARM64 SMP requires one virtual PSCI conduit")
        for cpu in guest_cpus.children:
            if (
                cpu.enabled
                and cpu.strings("device_type") == ("cpu",)
                and cpu.strings("enable-method") != ("psci",)
            ):
                raise cpu.source.error("ARM64 SMP requires enable-method = psci")

    def validate_emulated_device(
        self,
        node: Node,
        model: str,
        regs: tuple[Register, ...],
        nodes: dict[str, Node],
        host_edt: edtlib.EDT,
        host_kconfig: HostKconfig,
        vcpu_count: int,
    ) -> tuple[int | None, int, bool]:
        if model == TIMER_COMPAT and not host_kconfig.enabled("CONFIG_ARM64_VTIMER"):
            raise node.source.error("Host requires CONFIG_ARM64_VTIMER")
        if model == GIC_COMPAT:
            _validate_gic_v3(node, regs, vcpu_count)
        elif model == TIMER_COMPAT:
            if regs:
                raise node.source.error(f"{TIMER_COMPAT} requires 0 register windows")
            _validate_armv8_timer(node, nodes, host_edt)
        elif model == PSCI_COMPAT:
            if regs:
                raise node.source.error(f"{PSCI_COMPAT} requires 0 register windows")
            if node.strings("method") not in (("hvc",), ("smc",)):
                raise node.source.error("ARM64 PSCI requires method = hvc or smc")
        elif model == IVSHMEM_FLAT_COMPAT:
            specifier = virtual_gic_specifier(node, nodes, edge=True, max_intid=GIC_VIRT_IRQ_COUNT)
            if specifier is None:
                return None, 0xA0, False
            return specifier[0], specifier[1], True
        return None, 0xA0, False

    def resolve_passthrough_irq(
        self,
        node: Node,
        host: edtlib.Node,
        nodes: dict[str, Node],
        host_kconfig: HostKconfig,
        host_snapshot: HostSnapshot,
        devices: list[Device],
        passthrough: list[Passthrough],
        host_path: str,
    ) -> tuple[int, int, int]:
        guest_specifier = virtual_gic_specifier(node, nodes)
        if guest_specifier is None:
            raise node.source.error("passthrough device requires one Guest SPI")
        guest_intid, priority = guest_specifier
        if len(host.interrupts) != 1:
            raise node.source.error("passthrough device requires one Host SPI")
        host_specifier = host.interrupts[0]
        host_controller = host_specifier.controller
        if (
            host_controller is None
            or GIC_COMPAT not in host_controller.compats
            or (
                host_snapshot.primary_intc is not None
                and host_controller.path != host_snapshot.primary_intc.path
            )
        ):
            raise node.source.error(
                f"passthrough Host interrupt must target the primary {GIC_COMPAT}"
            )
        host_data = host_specifier.data
        if (
            host_data.get("type") != GIC_SPI_TYPE
            or not isinstance(host_data.get("irq"), int)
            or host_data.get("flags") != 2
        ):
            raise node.source.error("passthrough Host interrupt must be a level SPI")
        host_irq = gic_intid(host_data["type"], host_data["irq"])
        max_intid = min(GIC_MAX_INTID, host_kconfig.number("CONFIG_NUM_IRQS", GIC_MAX_INTID))
        if host_irq >= max_intid:
            raise node.source.error("passthrough Host INTID exceeds CONFIG_NUM_IRQS")
        if host_irq != guest_intid:
            raise node.source.error(
                "passthrough Host and Guest INTIDs differ; vINTID must equal pINTID"
            )
        other_users = [
            user for user in host_snapshot.irq_users.get(host_irq, ()) if user != host_path
        ]
        if other_users:
            raise node.source.error("passthrough Host INTID is used by an enabled Host device")
        for other in passthrough:
            if other.host_irq == host_irq:
                raise node.source.error("passthrough Host INTID is assigned twice")
        for device in devices:
            if device.irq == guest_intid:
                raise node.source.error("passthrough Guest INTID collides with an emulated device")
        return host_irq, guest_intid, priority

    def render_header_macros(
        self, resolved: Zvisor, host_kconfig: HostKconfig
    ) -> tuple[list[str], list[str]]:
        memories = {memory.path: memory for memory in resolved.memories}
        for vm in resolved.vms:
            validate_stage2_emulated_mmio(vm, host_kconfig)
        table_counts = [
            stage2_table_count(stage2_regions(vm, memories), host_kconfig) for vm in resolved.vms
        ]
        table_initializer = ", ".join(map(str, table_counts)) or "0"
        scalars = [
            f"#define ZVISOR_GENERATED_STAGE2_TABLES_TOTAL {sum(table_counts)}",
            f"#define ZVISOR_GENERATED_STAGE2_TABLES_MAX {max(table_counts, default=0)}",
        ]
        arrays = ["#define ZVISOR_GENERATED_VM_STAGE2_TABLES { " + table_initializer + " }"]
        return scalars, arrays

    def canonical_labels(self, vm: VM) -> dict[str, str]:
        gic = next((dev.path for dev in vm.devices if dev.model == GIC_COMPAT), None)
        return {gic: "gic"} if gic is not None else {}

    def generic_board_conf(self) -> tuple[str, ...]:
        return _GENERIC_BOARD_CONF

    def render_zephyr_conf(self, vm: VM, zephyr_base: Path, max_irq: int) -> list[str]:
        lines: list[str] = []
        if len(vm.vcpus) > 1:
            lines.append("CONFIG_CACHE_MANAGEMENT=y")
        if max_irq >= DEFAULT_NUM_IRQS:
            lines.append(f"CONFIG_NUM_IRQS={max_irq + 1}")
        core_kconfig = zephyr_base / "arch/arm64/core/Kconfig"
        if core_kconfig.exists() and "config ARM64_SET_CNTFRQ_EL0\n" in core_kconfig.read_text(
            encoding="utf-8"
        ):
            lines.append("CONFIG_ARM64_SET_CNTFRQ_EL0=n")
        return lines
