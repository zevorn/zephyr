# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import argparse
import json
import pickle
import sys
from pathlib import Path

GUEST_MANIFEST_SCHEMA_VERSION = 2
_COMMON_MANAGED_COMPATS = frozenset({"mmio-sram"})
_COMMON_MANAGED_BINDING_BASES = ("uart-controller.yaml",)


def _zvisor_modules():
    script_dir = str(Path(__file__).resolve().parent)
    if script_dir not in sys.path:
        sys.path.insert(0, script_dir)
    import zvisorlib

    import arch

    return zvisorlib, arch


def _value(value):
    if isinstance(value, (list, tuple)):
        return [_value(item) for item in value]
    if hasattr(value, "controller"):
        return value.controller.path, value.data
    if hasattr(value, "path"):
        return value.path
    return value


def _chosen_paths(edt, required_names=()):
    from devicetree import dtlib

    try:
        chosen = edt._dt.get_node("/chosen")
    except dtlib.DTError:
        return {}
    paths = {}
    for name, prop in chosen.props.items():
        if name in required_names or name.startswith("zephyr,") or prop.type == dtlib.Type.PATH:
            try:
                paths[name] = prop.to_path().path
            except dtlib.DTError as error:
                raise ValueError(f"/chosen {name} does not reference a node") from error
    return paths


def _check_chosen(edt, expected_edt):
    expected = _chosen_paths(expected_edt)
    actual = _chosen_paths(edt, expected)
    if actual != expected:
        raise ValueError(f"Guest /chosen differs: {actual}; expected {expected}")


def _node_props_for_compare(node):
    props = {}
    for name, prop in node.props.items():
        if (node.path == "/" and name == "model") or name == "status":
            continue
        props[name] = _value(prop.val)
    return props


def check(edt, manifest, expected_edt=None):
    expected = {item["path"]: [(item["gpa"], item["size"])] for item in manifest["memory"]}
    expected.update(
        {
            item["path"]: [tuple(reg) for reg in item["registers"]]
            for item in manifest["devices"]
            if item["registers"]
        }
    )
    expected.update(
        {
            item["path"]: [tuple(reg) for reg in item["registers"]]
            for item in manifest.get("passthrough", [])
            if item["registers"]
        }
    )
    actual = {}
    cpus = []
    for node in edt.nodes:
        if node.status not in ("okay", "ok"):
            continue
        if node.path != "/" and node.compats and node.binding_path is None:
            raise ValueError(f"target Zephyr has no binding for {node.path}: {node.compats}")
        if node.parent is not None and node.parent.path == "/cpus" and node.regs:
            cpus.extend(reg.addr for reg in node.regs)
        elif node.regs:
            actual[node.path] = [(reg.addr, reg.size) for reg in node.regs]
    if actual != expected or sorted(cpus) != sorted(manifest["vcpus"]):
        raise ValueError(
            f"compiled Guest resources differ: registers={actual}, CPUs={cpus}; "
            f"expected registers={expected}, CPUs={manifest['vcpus']}"
        )
    actual_by_path = {node.path: node for node in edt.nodes}
    for device in manifest["devices"]:
        node = actual_by_path.get(device["path"])
        if node is None or node.status not in ("okay", "ok") or device["model"] not in node.compats:
            raise ValueError(f"Guest device {device['path']} is missing or changed")
    if expected_edt is not None:
        zvisorlib, arch = _zvisor_modules()
        managed_compats = _COMMON_MANAGED_COMPATS
        arch_bases: tuple[str, ...] = ()
        if "arch" in manifest:
            try:
                backend = arch.get_arch(manifest["arch"])
                arch_bases = backend.managed_binding_bases
                managed_compats = managed_compats | backend.supported_virt_models
            except zvisorlib.ZvisorError as error:
                raise ValueError(str(error)) from error
        managed_bases = (*_COMMON_MANAGED_BINDING_BASES, *arch_bases)
        expected_by_path = {node.path: node for node in expected_edt.nodes}
        for node in edt.nodes:
            if node.status not in ("okay", "ok"):
                continue
            if (
                node.interrupts
                or (set(node.compats) & managed_compats)
                or zvisorlib.binding_includes(node.binding, *managed_bases)
            ):
                expected_node = expected_by_path.get(node.path)
                if expected_node is None or expected_node.status not in ("okay", "ok"):
                    raise ValueError(f"Guest overlay added unassigned hardware node {node.path}")
        for expected_node in expected_edt.nodes:
            if not expected_node.compats or expected_node.status not in ("okay", "ok"):
                continue
            node = actual_by_path.get(expected_node.path)
            if (
                node is None
                or node.status not in ("okay", "ok")
                or node.compats != expected_node.compats
                or [_value(irq) for irq in node.interrupts]
                != [_value(irq) for irq in expected_node.interrupts]
                or _node_props_for_compare(node) != _node_props_for_compare(expected_node)
            ):
                raise ValueError(f"Guest hardware properties changed at {expected_node.path}")
        _check_chosen(edt, expected_edt)


def main():
    parser = argparse.ArgumentParser(
        description="Check a built Guest EDT against an exported VM manifest and Guest devicetree.",
        allow_abbrev=False,
    )
    parser.add_argument("--zephyr-base", type=Path, required=True)
    parser.add_argument("--edt-pickle", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.zephyr_base / "scripts/dts/python-devicetree/src"))
    from devicetree import dtlib, edtlib

    try:
        with args.edt_pickle.open("rb") as stream:
            edt = pickle.load(stream)
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        if manifest["schema_version"] != GUEST_MANIFEST_SCHEMA_VERSION:
            raise ValueError("unsupported Guest resource manifest")
        zephyr_bindings = str(args.zephyr_base / "dts/bindings")
        bindings = [str(path) for path in getattr(edt, "bindings_dirs", ())]
        if zephyr_bindings not in bindings:
            bindings.append(zephyr_bindings)
        expected = edtlib.EDT(str(args.manifest.parent / "guest.dts"), bindings)
        check(edt, manifest, expected)
    except (
        OSError,
        ValueError,
        KeyError,
        pickle.PickleError,
        dtlib.DTError,
        edtlib.EDTError,
    ) as error:
        print(f"Guest resource check failed: {error}", file=sys.stderr)
        return 1
    print("Guest DTS matches the assigned VM resources")
    return 0


if __name__ == "__main__":
    sys.exit(main())
