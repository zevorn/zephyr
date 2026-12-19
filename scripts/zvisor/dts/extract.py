# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import re
from dataclasses import replace

import zvisorlib
from devicetree import dtlib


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


def _virt_paths_from_root(root: zvisorlib.Node, vm_id: int) -> frozenset[str]:
    return frozenset(
        ref.path for ref in _ref_list(root, "zephyr,zvisor-virtual") if ref.vm_id == vm_id
    )


def _guest_node(
    node: zvisorlib.Node, virt_paths: frozenset[str], *, is_root: bool = False
) -> zvisorlib.Node:
    compatibles = node.strings("compatible")
    if is_root:
        return replace(
            node,
            children=tuple(_guest_node(child, virt_paths) for child in node.children),
        )
    virtualized = False
    if compatibles:
        if any(value.startswith(zvisorlib.ZVISOR_COMPAT) for value in compatibles):
            raise node.source.error("Guest hardware node cannot use a ZVisor compatible")
        virtualized = node.path in virt_paths
    return replace(
        node,
        children=tuple(_guest_node(child, virt_paths) for child in node.children),
        virtualized=virtualized,
    )


def _dt_node_compats(node: dtlib.Node) -> tuple[str, ...]:
    prop = node.props.get("compatible")
    if prop is None or prop.type not in (dtlib.Type.STRING, dtlib.Type.STRINGS):
        return ()
    return tuple(prop.to_strings())


def _dt_node_enabled(node: dtlib.Node) -> bool:
    prop = node.props.get("status")
    if prop is None:
        return True
    try:
        return prop.to_string() in ("okay", "ok")
    except dtlib.DTError as error:
        raise zvisorlib.ZvisorError(f"{node.path}: invalid status: {error}") from error


def _dt_single_cell(node: dtlib.Node, name: str) -> int:
    prop = node.props.get(name)
    if prop is None:
        raise zvisorlib.ZvisorError(f"{node.path}: missing {name}")
    if prop.type != dtlib.Type.NUM:
        raise zvisorlib.ZvisorError(f"{node.path}: invalid {name}")
    try:
        value = prop.to_num()
    except dtlib.DTError as error:
        raise zvisorlib.ZvisorError(f"{node.path}: invalid {name}") from error
    return zvisorlib.require_uint(value, node.path, zvisorlib.UINT32_MAX)


def find_zvisor_containers(root: dtlib.Node) -> tuple[dtlib.Node, ...]:
    found: list[dtlib.Node] = []

    def walk(node: dtlib.Node) -> None:
        if zvisorlib.ZVISOR_COMPAT in _dt_node_compats(node):
            if node.path == "/":
                raise zvisorlib.ZvisorError(f"root node cannot use {zvisorlib.ZVISOR_COMPAT}")
            found.append(node)
            return
        for child in node.nodes.values():
            walk(child)

    walk(root)
    return tuple(found)


def _normalize_dt_path(path: str) -> str:
    return re.sub(r"/+", "/", path).rstrip("/") or "/"


def path_in_subtrees(path: str, roots: tuple[str, ...]) -> bool:
    normalized = _normalize_dt_path(path)
    for root in roots:
        prefix = _normalize_dt_path(root)
        if prefix == "/" or normalized == prefix or normalized.startswith(prefix + "/"):
            return True
    return False


def _expand_host_path(dt: dtlib.DT, candidate: str) -> str:
    try:
        return dt.get_node(candidate).path
    except dtlib.DTError:
        pass
    if candidate.startswith("/"):
        return candidate
    alias, sep, rest = candidate.partition("/")
    target = dt.alias2node.get(alias)
    if target is None:
        return ""
    return (target.path.rstrip("/") + "/" + rest) if sep else target.path


def validate_no_host_references_to_containers(
    dt: dtlib.DT, container_paths: tuple[str, ...]
) -> None:
    for node in dt.node_iter():
        if path_in_subtrees(node.path, container_paths):
            continue
        for prop in node.props.values():
            if any(
                path_in_subtrees(target.path, container_paths)
                for target in prop.reference_targets.values()
            ):
                raise zvisorlib.ZvisorError(
                    f"{node.path}: Host property references a Guest resource"
                )
            if node.path == "/chosen" and prop.type in (dtlib.Type.STRING, dtlib.Type.STRINGS):
                for value in prop.to_strings():
                    candidates = (value, value.split(":", 1)[0]) if ":" in value else (value,)
                    for candidate in candidates:
                        resolved = _expand_host_path(dt, candidate) if candidate else ""
                        if resolved and path_in_subtrees(resolved, container_paths):
                            raise zvisorlib.ZvisorError(
                                f"{node.path}: Host property references a Guest resource"
                            )
    for alias, target in dt.alias2node.items():
        if path_in_subtrees(target.path, container_paths):
            raise zvisorlib.ZvisorError(f"/aliases: alias '{alias}' references a Guest resource")


def _resolve_relative_dt_node(root_node: dtlib.Node, path: str) -> dtlib.Node | None:
    if not path.startswith("/"):
        return None
    prefix = root_node.path.rstrip("/")
    try:
        target = root_node.dt.get_node(prefix + path)
    except dtlib.DTError:
        return None
    requested = [part for part in path.split("/") if part]
    actual = [part for part in target.path[len(prefix) :].split("/") if part]
    if any(
        "@" in part and zvisorlib.normalize_dt_name(part) != name
        for part, name in zip(requested, actual, strict=True)
    ):
        return None
    return target


def _resolve_guest_string_target(vm_dt_node: dtlib.Node, value: str) -> dtlib.Node | None:
    if not value:
        return None
    if value.startswith("/"):
        return _resolve_relative_dt_node(vm_dt_node, value)
    aliases = vm_dt_node.nodes.get("aliases")
    if aliases is None:
        return None
    alias_name, _, rest = value.partition("/")
    alias_prop = aliases.props.get(alias_name)
    if alias_prop is None:
        return None
    if alias_prop.type is dtlib.Type.PATH:
        base = alias_prop.to_path()
        if not path_in_subtrees(base.path, (vm_dt_node.path,)):
            return None
    elif alias_prop.type is dtlib.Type.STRING:
        base = _resolve_relative_dt_node(vm_dt_node, alias_prop.to_string())
    else:
        return None
    if base is None:
        return None
    return _resolve_relative_dt_node(base, "/" + rest) if rest else base


def _validate_guest_string_paths(
    root: zvisorlib.Node, vm_dt_node: dtlib.Node, dt: dtlib.DT, container_paths: tuple[str, ...]
) -> None:
    for node in root.walk():
        if node.path not in ("/aliases", "/chosen", "/config"):
            continue
        for prop in node.properties:
            if prop.kind != "strings":
                continue
            for value in prop.strings():
                if not value:
                    continue
                if node.path == "/aliases":
                    if _resolve_relative_dt_node(vm_dt_node, value) is not None:
                        continue
                    try:
                        resolved = dt.get_node(value).path
                    except dtlib.DTError:
                        resolved = value if value.startswith("/") else ""
                    if resolved and path_in_subtrees(resolved, container_paths):
                        raise node.source.error(
                            f"{prop.name}: cross-VM or container path reference is not allowed"
                        )
                    raise node.source.error(
                        f"{prop.name}: Guest alias path {value!r} does not exist in this VM"
                    )
                candidates = (value, value.split(":", 1)[0]) if ":" in value else (value,)
                if any(_resolve_guest_string_target(vm_dt_node, c) is not None for c in candidates):
                    continue
                for candidate in candidates:
                    if not candidate:
                        continue
                    try:
                        resolved = dt.get_node(candidate).path
                    except dtlib.DTError:
                        resolved = candidate if candidate.startswith("/") else ""
                    if resolved and path_in_subtrees(resolved, container_paths):
                        raise node.source.error(
                            f"{prop.name}: cross-VM or container path reference is not allowed"
                        )


def extract_from_dt(dt: dtlib.DT, containers: tuple[dtlib.Node, ...]) -> zvisorlib.ZvisorInput:
    container_paths = tuple(node.path for node in containers)
    enabled_containers = [node for node in containers if _dt_node_enabled(node)]
    if len(enabled_containers) > 1:
        raise zvisorlib.ZvisorError(
            f"exactly one enabled {zvisorlib.ZVISOR_COMPAT} node is required"
        )
    if not enabled_containers:
        return zvisorlib.ZvisorInput(())

    collection = enabled_containers[0]

    boundaries: dict[str, int] = {}
    for child in collection.nodes.values():
        if not _dt_node_enabled(child):
            continue
        if zvisorlib.VM_COMPAT not in _dt_node_compats(child):
            raise zvisorlib.ZvisorError(f"{child.path}: expected {zvisorlib.VM_COMPAT}")
        vm_id = _dt_single_cell(child, "reg")
        if vm_id in boundaries.values():
            raise zvisorlib.ZvisorError(f"{child.path}: duplicate VM identifier {vm_id}")
        boundaries[child.path] = vm_id

    pair_props = zvisorlib.vm_pair_props()
    vms = []
    for path, vm_id in sorted(boundaries.items(), key=lambda item: item[1]):
        vm_dt_node = dt.get_node(path)
        raw_root = zvisorlib.extract_node(vm_dt_node, boundaries)
        virt_paths = _virt_paths_from_root(raw_root, vm_id)
        root = _guest_node(raw_root, virt_paths, is_root=True)
        for node in root.walk():
            for prop in node.properties:
                allow_host = node.path == "/" and prop.name in pair_props
                for ref in prop.references:
                    if ref.vm_id not in (None, vm_id) or (
                        ref.vm_id is None and path_in_subtrees(ref.path, container_paths)
                    ):
                        raise node.source.error(f"{prop.name}: cross-VM reference is not allowed")
                    if ref.vm_id is None and not allow_host:
                        raise node.source.error(
                            f"{prop.name}: Guest property cannot reference Host node {ref.path}"
                        )
        _validate_guest_string_paths(root, vm_dt_node, dt, container_paths)
        vms.append(zvisorlib.VmInput(vm_id, root))
    return zvisorlib.ZvisorInput(tuple(vms))
