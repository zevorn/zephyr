# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import json
import os
import re
import secrets
from dataclasses import asdict, dataclass
from functools import lru_cache
from pathlib import Path
from typing import Any

from devicetree import dtlib, edtlib

RESOURCE_SCHEMA_VERSION = 5
UINT64_MAX = (1 << 64) - 1
UINT32_MAX = (1 << 32) - 1
UINT16_MAX = (1 << 16) - 1

DEFAULT_BINDINGS_DIR = Path(__file__).resolve().parents[3] / "dts" / "bindings"

ZVISOR_COMPAT = "zephyr,zvisor"
VM_COMPAT = "zephyr,zvisor-vm"
IVSHMEM_FLAT_COMPAT = "qemu,ivshmem-flat"
VM_VCPUS_PROP = "zephyr,zvisor-vcpus"
VM_BOOT_CPU_PROP = "zephyr,zvisor-boot-cpu"
VM_MEMORY_PROP = "zephyr,zvisor-memory"
VM_PASSTHROUGH_PROP = "zephyr,zvisor-passthrough"
VM_VIRTUAL_PROP = "zephyr,zvisor-virtual"
VM_MAP_PROPS = frozenset(
    {
        VM_VCPUS_PROP,
        VM_BOOT_CPU_PROP,
        VM_MEMORY_PROP,
        VM_PASSTHROUGH_PROP,
        VM_VIRTUAL_PROP,
    }
)

_DTS_STRING_ESCAPES = {
    '"': '\\"',
    "\\": "\\\\",
    "\a": "\\a",
    "\b": "\\b",
    "\t": "\\t",
    "\n": "\\n",
    "\v": "\\v",
    "\f": "\\f",
    "\r": "\\r",
}


class ZvisorError(Exception):
    """Invalid VM declaration, resource assignment or serialized configuration."""


@dataclass(frozen=True)
class SourceLocation:
    filename: str
    line: int
    path: str

    def error(self, message: str) -> ZvisorError:
        return ZvisorError(f"{self.filename}:{self.line}: {self.path}: {message}")


@dataclass(frozen=True)
class NodeRef:
    vm_id: int | None
    path: str


@dataclass(frozen=True)
class Property:
    name: str
    kind: str
    value: bool | str | tuple[int | str | NodeRef, ...]

    def numbers(self) -> tuple[int, ...]:
        if (
            self.kind != "cells"
            or not isinstance(self.value, tuple)
            or any(not isinstance(cell, int) or isinstance(cell, bool) for cell in self.value)
        ):
            raise ZvisorError(f"{self.name}: expected numeric cells")
        return self.value

    def strings(self) -> tuple[str, ...]:
        if (
            self.kind != "strings"
            or not isinstance(self.value, tuple)
            or any(not isinstance(value, str) for value in self.value)
        ):
            raise ZvisorError(f"{self.name}: expected strings")
        return self.value

    @property
    def references(self) -> tuple[NodeRef, ...]:
        return (
            tuple(value for value in self.value if isinstance(value, NodeRef))
            if isinstance(self.value, tuple)
            else ()
        )


@dataclass(frozen=True)
class Node:
    path: str
    labels: tuple[str, ...]
    properties: tuple[Property, ...]
    children: tuple[Node, ...]
    source: SourceLocation
    virtualized: bool = False

    def prop(self, name: str) -> Property | None:
        return next((prop for prop in self.properties if prop.name == name), None)

    def strings(self, name: str, default: tuple[str, ...] = ()) -> tuple[str, ...]:
        prop = self.prop(name)
        return default if prop is None else prop.strings()

    def boolean(self, name: str) -> bool:
        prop = self.prop(name)
        if prop is not None and prop.kind != "flag":
            raise self.source.error(f"{name} requires a boolean property")
        return prop is not None

    def number(self, name: str, default: int | None = None) -> int:
        prop = self.prop(name)
        if prop is None and default is not None:
            return default
        if prop is None:
            raise self.source.error(f"missing {name}")
        values = prop.numbers()
        if len(values) != 1:
            raise self.source.error(f"{name} requires one cell")
        return values[0]

    @property
    def enabled(self) -> bool:
        return self.strings("status", ("okay",)) in (("okay",), ("ok",))

    def walk(self):
        yield self
        for child in self.children:
            yield from child.walk()


@dataclass(frozen=True)
class VmInput:
    id: int
    root: Node


@dataclass(frozen=True)
class ZvisorInput:
    vms: tuple[VmInput, ...]
    collection_path: str | None = None


@dataclass(frozen=True)
class VCPU:
    id: int
    pcpu: int
    boot: bool


@dataclass(frozen=True)
class MemorySource:
    path: str
    hpa: int
    size: int


@dataclass(frozen=True)
class MemoryWindow:
    path: str
    gpa: int
    size: int
    source: str
    permissions: str
    boot: bool
    source_offset: int = 0


@dataclass(frozen=True)
class Register:
    address: int
    size: int


@dataclass(frozen=True)
class Device:
    path: str
    model: str
    registers: tuple[Register, ...]
    irq: int | None = None
    priority: int = 0xA0
    irq_edge: bool = False
    group_id: int = 0


@dataclass(frozen=True)
class Passthrough:
    path: str
    host_path: str
    registers: tuple[Register, ...]
    host_registers: tuple[Register, ...]
    host_irq: int | None = None
    guest_irq: int | None = None
    priority: int = 0xA0


@dataclass(frozen=True)
class VM:
    id: int
    vcpus: tuple[VCPU, ...]
    physical_cpus: tuple[int, ...]
    memory: tuple[MemoryWindow, ...]
    devices: tuple[Device, ...]
    tree: Node
    passthrough: tuple[Passthrough, ...] = ()

    @property
    def boot_memory(self) -> MemoryWindow:
        return next(window for window in self.memory if window.boot)


@dataclass(frozen=True)
class Zvisor:
    arch: str
    memories: tuple[MemorySource, ...]
    vms: tuple[VM, ...]


@dataclass(frozen=True)
class HostSnapshot:
    primary_intc: Any
    ram_start: int
    ram_size: int
    irq_users: dict[int, tuple[str, ...]]
    active_regs: tuple[tuple[int, int, str], ...]


@dataclass(frozen=True)
class ResourceMap:
    vcpus: dict[str, NodeRef]
    memory: dict[str, NodeRef]
    host_devices: dict[str, NodeRef]
    virt_devices: frozenset[str]
    boot_cpu: int | None


@dataclass(frozen=True)
class HostKconfig:
    values: dict[str, str]

    def enabled(self, name: str) -> bool:
        return self.values.get(name) == "y"

    def number(self, name: str, default: int) -> int:
        raw = self.values.get(name, str(default))
        try:
            parsed = int(raw, 0)
        except ValueError as error:
            raise ZvisorError(f"{name}: invalid Host configuration value") from error
        if parsed < 0:
            raise ZvisorError(f"{name}: value must be nonnegative")
        return require_uint(parsed, name)

    def require(self, symbol: str, expected: str = "y", context: str = "Host") -> None:
        if self.values.get(symbol) != expected:
            raise ZvisorError(f"{context} requires {symbol}")

    def managed_sram(self) -> tuple[int, int]:
        base = self.number("CONFIG_SRAM_BASE_ADDRESS", 0)
        size = self.number("CONFIG_SRAM_SIZE", 0) * 1024
        return base, size


def read_host_config(path: Path) -> dict[str, str]:
    """Read the generated Host .config without evaluating another Kconfig tree."""
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("CONFIG_") and "=" in line:
            name, value = line.split("=", 1)
            values[name] = value
    return values


def require_uint(value: Any, context: str, maximum: int = UINT64_MAX) -> int:
    if not isinstance(value, int) or isinstance(value, bool) or value < 0 or value > maximum:
        raise ZvisorError(f"{context}: expected an unsigned integer up to {maximum:#x}")
    return value


def check_range(address: int, size: int, context: str) -> None:
    require_uint(address, context)
    require_uint(size, context)
    if size == 0 or size - 1 > UINT64_MAX - address:
        raise ZvisorError(f"{context}: empty or overflowing range")


# Public edtlib.Binding decoding over Zephyr's dts/bindings directories.
@lru_cache(maxsize=16)
def _binding_inventory(
    bindings_dirs: tuple[str, ...],
) -> tuple[tuple[str, ...], dict[str, str]]:
    paths: list[str] = []
    fname2path: dict[str, str] = {}
    for root in bindings_dirs:
        root_path = Path(root)
        if not root_path.is_dir():
            continue
        for path in sorted(root_path.rglob("*.yaml")):
            text = str(path)
            paths.append(text)
            fname2path.setdefault(path.name, text)
    return tuple(paths), fname2path


_COMPATIBLE_LINE_RE = re.compile(
    r'^compatible:\s*["\']?([^"\'\s#]+)["\']?\s*(?:#.*)?$',
    re.MULTILINE,
)


@lru_cache(maxsize=16)
def _compat_binding_paths(bindings_dirs: tuple[str, ...]) -> dict[str, tuple[str, ...]]:
    yaml_paths, _ = _binding_inventory(bindings_dirs)
    by_compat: dict[str, list[str]] = {}
    for path in yaml_paths:
        try:
            content = Path(path).read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            continue
        match = _COMPATIBLE_LINE_RE.search(content)
        if match is not None:
            by_compat.setdefault(match.group(1), []).append(path)
    return {compat: tuple(paths) for compat, paths in by_compat.items()}


@lru_cache(maxsize=256)
def _load_bindings_for_compat(
    bindings_dirs: tuple[str, ...], compatible: str
) -> tuple[edtlib.Binding, ...]:
    _, fname2path = _binding_inventory(bindings_dirs)
    candidates = _compat_binding_paths(bindings_dirs).get(compatible, ())
    if not candidates:
        return ()
    matches: list[edtlib.Binding] = []
    for path in candidates:
        try:
            binding = edtlib.Binding(path, fname2path)
        except edtlib.EDTError:
            continue
        if binding.compatible == compatible:
            matches.append(binding)
    return tuple(matches)


def bindings_for_compatible(compatible: str, host_edt: edtlib.EDT) -> tuple[edtlib.Binding, ...]:
    dirs = tuple(str(path) for path in getattr(host_edt, "bindings_dirs", ()))
    return _load_bindings_for_compat(dirs, compatible)


def binding_includes(binding: edtlib.Binding | None, *filenames: str) -> bool:
    """Return whether an EDT binding is or includes any of the given YAML files."""
    if binding is None:
        return False
    wanted = set(filenames)
    if binding.path is not None and Path(binding.path).name in wanted:
        return True
    return any(Path(path).name in wanted for path in (binding.included_binding_paths or ()))


def is_uart_compatible(
    compatibles: tuple[str, ...] | list[str],
    bindings_dirs: tuple[str, ...] | None = None,
) -> bool:
    """Return whether any compatible resolves to a Zephyr uart-controller binding."""
    dirs = bindings_dirs or (str(DEFAULT_BINDINGS_DIR),)
    return any(
        binding_includes(binding, "uart-controller.yaml")
        for compatible in compatibles
        for binding in _load_bindings_for_compat(dirs, compatible)
    )


def _binding_accepts_clock_frequency(binding: edtlib.Binding | None) -> bool:
    if binding is None:
        return False
    spec = binding.prop2specs.get("clock-frequency")
    return spec is not None and spec.type == "int"


def guest_accepts_clock_frequency(node: Node, host: edtlib.Node, host_edt: edtlib.EDT) -> bool:
    """Return whether a Guest binding declares an integer clock-frequency."""
    compatibles = node.strings("compatible")
    if (
        host.binding is not None
        and host.binding.compatible in compatibles
        and _binding_accepts_clock_frequency(host.binding)
    ):
        return True
    for compatible in compatibles:
        for binding in bindings_for_compatible(compatible, host_edt):
            if _binding_accepts_clock_frequency(binding):
                return True
    return False


# Shared DTS tree extraction, formatting and address/interrupt helpers.
def source_location(node: dtlib.Node) -> SourceLocation:
    return SourceLocation(node.filename, node.lineno, node.path)


def owner_ref(node: dtlib.Node, boundaries: dict[str, int]) -> NodeRef:
    for path, vm_id in boundaries.items():
        prefix = path.rstrip("/")
        if node.path == path or node.path.startswith(prefix + "/"):
            return NodeRef(vm_id, node.path[len(prefix) :] or "/")
    return NodeRef(None, node.path)


def property_references(prop: dtlib.Property) -> dict[int, dtlib.Node]:
    """Resolve path and phandle references embedded in a dtlib property."""
    refs: dict[int, dtlib.Node] = {}
    for offset, marker_type, _ in prop._markers:
        if marker_type is dtlib._MarkerType.PATH:
            end = prop.value.find(b"\0", offset)
            if end < 0:
                raise ZvisorError(
                    f"{prop.filename}:{prop.lineno}: {prop.name}: invalid path reference"
                )
            try:
                path = prop.value[offset:end].decode("utf-8")
                refs[offset] = prop.node.dt.get_node(path)
            except (UnicodeDecodeError, dtlib.DTError) as error:
                raise ZvisorError(f"{prop.filename}:{prop.lineno}: {prop.name}: {error}") from error
        elif marker_type is dtlib._MarkerType.PHANDLE:
            phandle = int.from_bytes(prop.value[offset : offset + 4], "big")
            target = prop.node.dt.phandle2node.get(phandle)
            if target is None:
                raise ZvisorError(
                    f"{prop.filename}:{prop.lineno}: {prop.name}: unresolved phandle reference"
                )
            refs[offset] = target
    return refs


def extract_property(
    prop: dtlib.Property,
    boundaries: dict[str, int],
    *,
    allow_labels: bool = False,
    host: bool = False,
) -> Property:
    if not allow_labels and (prop.labels or prop.offset_labels):
        raise ZvisorError(
            f"{prop.filename}:{prop.lineno}: {prop.name}: "
            "property value labels are not supported in VM declarations"
        )
    kind = prop.type
    if kind == dtlib.Type.EMPTY:
        return Property(prop.name, "flag", True)
    if kind in (dtlib.Type.STRING, dtlib.Type.STRINGS):
        return Property(prop.name, "strings", tuple(prop.to_strings()))
    if kind == dtlib.Type.BYTES:
        return Property(prop.name, "bytes", prop.to_bytes().hex())
    if kind == dtlib.Type.PATH:
        return Property(prop.name, "path", (owner_ref(prop.to_path(), boundaries),))
    if kind in (
        dtlib.Type.NUM,
        dtlib.Type.NUMS,
        dtlib.Type.PHANDLE,
        dtlib.Type.PHANDLES,
        dtlib.Type.PHANDLES_AND_NUMS,
    ):
        references = property_references(prop)
        values = tuple(
            owner_ref(references[offset], boundaries)
            if offset in references
            else int.from_bytes(prop.value[offset : offset + 4], "big")
            for offset in range(0, len(prop.value), 4)
        )
        return Property(prop.name, "cells", values)
    references = property_references(prop)
    if references:
        if host:
            ordered = tuple(
                owner_ref(references[offset], boundaries) for offset in sorted(references)
            )
            return Property(prop.name, "raw", (str(prop), *ordered))
        raise ZvisorError(
            f"{prop.filename}:{prop.lineno}: {prop.name}: unsupported mixed reference encoding"
        )
    return Property(prop.name, "raw", str(prop))


def extract_node(
    node: dtlib.Node,
    boundaries: dict[str, int],
    *,
    children: bool = True,
    allow_labels: bool = False,
    host: bool = False,
) -> Node:
    return Node(
        owner_ref(node, boundaries).path,
        tuple(node.labels),
        tuple(
            extract_property(prop, boundaries, allow_labels=allow_labels, host=host)
            for prop in node.props.values()
            if prop.name not in ("phandle", "linux,phandle")
        ),
        tuple(
            extract_node(child, boundaries, allow_labels=allow_labels, host=host)
            for child in node.nodes.values()
        )
        if children
        else (),
        source_location(node),
    )


def _dts_string(value: str) -> str:
    parts = ['"']
    for char in value:
        if char in _DTS_STRING_ESCAPES:
            parts.append(_DTS_STRING_ESCAPES[char])
        elif ord(char) < 0x20 or ord(char) == 0x7F:
            parts.append(f"\\x{ord(char):02x}")
        else:
            parts.append(char)
    parts.append('"')
    return "".join(parts)


def property_dts(prop: Property, reference_path) -> str:
    if prop.kind == "flag":
        return prop.name + ";"
    if prop.kind == "strings":
        value = ", ".join(_dts_string(item) for item in prop.value)
    elif prop.kind == "bytes":
        value = "[" + " ".join(prop.value[i : i + 2] for i in range(0, len(prop.value), 2)) + "]"
    elif prop.kind == "path":
        value = "&{" + reference_path(prop.references[0]) + "}"
    elif prop.kind == "cells":
        value = (
            "<"
            + " ".join(
                "&{" + reference_path(item) + "}" if isinstance(item, NodeRef) else hex(item)
                for item in prop.value
            )
            + ">"
        )
    elif prop.kind == "raw":
        return prop.value if isinstance(prop.value, str) else prop.value[0]
    else:
        raise ZvisorError(f"{prop.name}: invalid property encoding {prop.kind!r}")
    return f"{prop.name} = {value};"


def node_dts(node: Node, reference_path, indent: int = 0) -> str:
    prefix = "\t" * indent
    name = "/" if node.path == "/" else node.path.rsplit("/", 1)[1]
    label = "".join(value + ": " for value in node.labels)
    lines = [f"{prefix}{label}{name} {{"]
    for prop in node.properties:
        lines.extend(
            prefix + "\t" + line for line in property_dts(prop, reference_path).split("\n")
        )
    for child in node.children:
        lines.append(node_dts(child, reference_path, indent + 1))
    lines.append(prefix + "};")
    return "\n".join(lines)


def enabled_nodes(root: Node):
    if root.enabled:
        yield root
        for child in root.children:
            yield from enabled_nodes(child)


def parent_node(node: Node, nodes: dict[str, Node]) -> Node:
    return nodes[node.path.rpartition("/")[0] or "/"]


def one_ref(node: Node, name: str, owner: int | None) -> NodeRef:
    prop = node.prop(name)
    if (
        prop is None
        or not isinstance(prop.value, tuple)
        or len(prop.value) != 1
        or not isinstance(prop.value[0], NodeRef)
        or prop.value[0].vm_id != owner
    ):
        raise node.source.error(f"{name}: expected one reference in the required address space")
    return prop.value[0]


def join_cells(cells: tuple[int, ...]) -> int:
    if not 1 <= len(cells) <= 2:
        raise ZvisorError("address and size must use one or two cells")
    result = 0
    for cell in cells:
        result = (result << 32) | cell
    return result


def registers(node: Node, nodes: dict[str, Node]) -> tuple[Register, ...]:
    """Interpret CPU-addressable registers within a VM, stopping at its root."""
    prop = node.prop("reg")
    if prop is None:
        return ()
    parent = parent_node(node, nodes)
    address_cells = parent.number("#address-cells", 2)
    size_cells = parent.number("#size-cells", 1)
    if address_cells not in (1, 2) or size_cells not in (1, 2):
        raise node.source.error("memory or MMIO requires address and size cells")
    width = address_cells + size_cells
    values = prop.numbers()
    if not values or len(values) % width:
        raise node.source.error("invalid reg cell count")
    result = []
    for offset in range(0, len(values), width):
        address = join_cells(values[offset : offset + address_cells])
        size = join_cells(values[offset + address_cells : offset + width])
        check_range(address, size, node.path)
        bus = parent
        while bus.path != "/":
            ranges = bus.prop("ranges")
            if ranges is None:
                raise node.source.error(f"{bus.path}: no ranges translation to Guest CPU space")
            outer = parent_node(bus, nodes)
            if ranges.kind != "flag":
                child_count = bus.number("#address-cells", 2)
                parent_count = outer.number("#address-cells", 2)
                length_count = bus.number("#size-cells", 1)
                if any(count not in (1, 2) for count in (child_count, parent_count, length_count)):
                    raise bus.source.error("unsupported ranges cell widths")
                stride = child_count + parent_count + length_count
                entries = ranges.numbers()
                if not entries or len(entries) % stride:
                    raise bus.source.error("invalid ranges cell count")
                translated = None
                for index in range(0, len(entries), stride):
                    child = join_cells(entries[index : index + child_count])
                    boundary = index + child_count
                    target = join_cells(entries[boundary : boundary + parent_count])
                    length = join_cells(entries[boundary + parent_count : index + stride])
                    check_range(child, length, bus.path)
                    check_range(target, length, bus.path)
                    if child <= address and address - child + size <= length:
                        if translated is not None:
                            raise bus.source.error("ambiguous ranges translation")
                        translated = target + address - child
                if translated is None:
                    raise node.source.error(f"reg does not fit {bus.path} ranges")
                address = translated
            bus = outer
        check_range(address, size, node.path)
        result.append(Register(address, size))
    return tuple(result)


def interrupts(node: Node, nodes: dict[str, Node]) -> tuple[tuple[NodeRef, tuple[int, ...]], ...]:
    """Resolve native interrupt specifiers, retaining each controller identity."""
    direct = node.prop("interrupts")
    extended = node.prop("interrupts-extended")
    if direct is not None and extended is not None:
        raise node.source.error("use either interrupts or interrupts-extended")
    if direct is None and extended is None:
        return ()
    if extended is None:
        parent = node
        while parent.prop("interrupt-parent") is None and parent.path != "/":
            parent = parent_node(parent, nodes)
        refs = parent.prop("interrupt-parent")
        if refs is None or len(refs.references) != 1:
            raise node.source.error("missing interrupt-parent")
        ref = refs.references[0]
        if ref.path not in nodes:
            raise node.source.error("interrupt-parent is not an enabled node")
        count = nodes[ref.path].number("#interrupt-cells")
        cells = direct.numbers()
        if count <= 0 or len(cells) % count:
            raise node.source.error("invalid interrupt specifier length")
        return tuple((ref, cells[start : start + count]) for start in range(0, len(cells), count))
    cells = list(extended.value)
    result = []
    while cells:
        ref = cells.pop(0)
        if not isinstance(ref, NodeRef) or ref.path not in nodes:
            raise node.source.error("invalid interrupt controller reference")
        count = nodes[ref.path].number("#interrupt-cells")
        if (
            count <= 0
            or len(cells) < count
            or any(not isinstance(cell, int) or isinstance(cell, bool) for cell in cells[:count])
        ):
            raise node.source.error("invalid extended interrupt specifier")
        result.append((ref, tuple(cells[:count])))
        del cells[:count]
    return tuple(result)


def _existing_mode(path: Path) -> int | None:
    try:
        return path.stat().st_mode & 0o777
    except FileNotFoundError:
        return None


def _create_temporary_file(directory: Path, prefix: str) -> tuple[Path, int]:
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    for _ in range(100):
        candidate = directory / f"{prefix}{secrets.token_hex(6)}"
        try:
            return candidate, os.open(candidate, flags, 0o666)
        except FileExistsError:
            continue
    raise ZvisorError(f"could not create temporary file in {directory}")


# Shared file publication.
def write_if_changed(path: Path, content: str) -> None:
    """Publish one complete output without changing an identical file's timestamp."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    existing_mode = _existing_mode(path)
    temporary, fd = _create_temporary_file(path.parent, path.name + ".")
    try:
        try:
            stream = os.fdopen(fd, "w", encoding="utf-8")
        except BaseException:
            os.close(fd)
            raise
        with stream:
            stream.write(content)
        if existing_mode is not None:
            os.chmod(temporary, existing_mode)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def write_zvisor(zvisor: Zvisor, path: Path) -> None:
    """Publish resolved resources for independent output generators."""
    data = {"schema_version": RESOURCE_SCHEMA_VERSION, "kind": "zvisor", **asdict(zvisor)}
    write_if_changed(path, json.dumps(data, ensure_ascii=False, indent=2) + "\n")
