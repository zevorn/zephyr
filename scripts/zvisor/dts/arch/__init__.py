# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

from pathlib import Path
from typing import Protocol

from devicetree import edtlib
from zvisorlib import (
    VCPU,
    VM,
    Device,
    HostKconfig,
    HostSnapshot,
    Node,
    NodeRef,
    Passthrough,
    Register,
    Zvisor,
    ZvisorError,
)

from arch.arm64 import Arm64Backend


class ArchBackend(Protocol):
    name: str
    kconfig_symbol: str
    elf_machine: str
    elf_machine_label: str
    entry_alignment: int
    entry_instruction_size: int
    required_zephyr_models: frozenset[str]
    supported_virt_models: frozenset[str]
    managed_binding_bases: tuple[str, ...]
    max_vcpus_per_vm: int
    max_virtual_irqs: int
    max_passthrough_irqs: int

    def primary_intc(self, host_edt: edtlib.EDT) -> edtlib.Node | None: ...

    def host_intid(self, specifier, primary_intc: edtlib.Node | None) -> int | None: ...

    def resolve_vcpus(
        self,
        root: Node,
        guest_cpus: Node,
        host_edt: edtlib.EDT,
        host_kconfig: HostKconfig,
        vcpu_map: dict[str, NodeRef],
        boot_cpu: int | None,
    ) -> tuple[tuple[VCPU, ...], tuple[int, ...]]: ...

    def validate_smp(self, root: Node, guest_cpus: Node, vcpus: tuple[VCPU, ...]) -> None: ...

    def validate_emulated_device(
        self,
        node: Node,
        model: str,
        regs: tuple[Register, ...],
        nodes: dict[str, Node],
        host_edt: edtlib.EDT,
        host_kconfig: HostKconfig,
        vcpu_count: int,
    ) -> tuple[int | None, int, bool]: ...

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
    ) -> tuple[int, int, int]: ...

    def render_header_macros(
        self, resolved: Zvisor, host_kconfig: HostKconfig
    ) -> tuple[list[str], list[str]]: ...

    def canonical_labels(self, vm: VM) -> dict[str, str]: ...

    def generic_board_conf(self) -> tuple[str, ...]: ...

    def render_zephyr_conf(self, vm: VM, zephyr_base: Path, max_irq: int) -> list[str]: ...


_BACKENDS: tuple[ArchBackend, ...] = (Arm64Backend(),)
ARCH_BACKENDS: dict[str, ArchBackend] = {backend.name: backend for backend in _BACKENDS}


def get_arch(name: str) -> ArchBackend:
    backend = ARCH_BACKENDS.get(name)
    if backend is None:
        raise ZvisorError(f"unsupported architecture: {name}")
    return backend


def detect_arch(host_kconfig: HostKconfig) -> ArchBackend | None:
    matches = [
        backend
        for backend in ARCH_BACKENDS.values()
        if host_kconfig.enabled(backend.kconfig_symbol)
    ]
    if len(matches) > 1:
        names = ", ".join(backend.name for backend in matches)
        raise ZvisorError(f"Host enables multiple ZVisor architectures: {names}")
    return matches[0] if matches else None


def require_arch(host_kconfig: HostKconfig) -> ArchBackend:
    backend = detect_arch(host_kconfig)
    if backend is None:
        supported = ", ".join(backend.kconfig_symbol for backend in ARCH_BACKENDS.values())
        raise ZvisorError(f"Host must select a supported architecture ({supported})")
    return backend


def default_arch() -> ArchBackend:
    if len(ARCH_BACKENDS) != 1:
        raise ZvisorError("architecture must be specified explicitly")
    return next(iter(ARCH_BACKENDS.values()))
