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
from devicetree import dtlib, edtlib  # noqa: E402

_IGNORED_DEVICE_PROPS = frozenset(
    {
        "status",
        "compatible",
        "reg",
        "reg-names",
        "interrupts",
        "interrupts-extended",
        "interrupt-parent",
        "interrupt-controller",
        "interrupt-names",
        "phandle",
        "linux,phandle",
        "label",
    }
)
_REF_PROP_TYPES = frozenset({"phandle", "phandles", "phandle-array", "path"})
_GIC_COMPATS = frozenset({"arm,gic", "arm,gic-v2", "arm,gic-v3"})
_GICV3_GICR_FRAME_SIZE = 0x20000
_GIC_LAYOUT_PROPS = frozenset({"redistributor-stride", "redistributor-regions"})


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


def _expected_prop_value(prop: zvisorlib.Property, edt_prop: edtlib.Property):
    if prop.kind == "flag":
        return True
    if prop.kind == "strings":
        vals = prop.strings()
        return vals[0] if edt_prop.type == "string" and len(vals) == 1 else list(vals)
    if prop.kind == "cells" and not prop.references:
        nums = prop.numbers()
        if edt_prop.type == "int" and 1 <= len(nums) <= 2:
            return zvisorlib.join_cells(nums)
        return list(nums)
    if prop.kind == "bytes":
        return bytes.fromhex(prop.value)
    return None


def _raw_prop_matches(prop: zvisorlib.Property, raw: dtlib.Property) -> bool:
    if raw.reference_targets:
        return False
    if prop.kind == "flag":
        return raw.type == dtlib.Type.EMPTY
    if prop.kind == "strings":
        return (
            raw.type in (dtlib.Type.STRING, dtlib.Type.STRINGS)
            and tuple(raw.to_strings()) == prop.strings()
        )
    if prop.kind == "bytes":
        return raw.type == dtlib.Type.BYTES and raw.to_bytes().hex() == prop.value
    if prop.kind == "cells" and not prop.references:
        expected_bytes = b"".join(cell.to_bytes(4, "big") for cell in prop.numbers())
        return raw.value == expected_bytes
    if prop.kind == "raw":
        return str(raw) == prop.value
    return False


def _check_guest_device_props(node: edtlib.Node, assigned: zvisorlib.Node) -> None:
    skip_props = _IGNORED_DEVICE_PROPS
    if _GIC_COMPATS & set(node.compats):
        expected_stride = assigned.number("redistributor-stride", 0) or _GICV3_GICR_FRAME_SIZE
        expected_regions = assigned.number("redistributor-regions", 1)
        stride = node.props.get("redistributor-stride")
        regions = node.props.get("redistributor-regions")
        actual_stride = (
            (stride.val or _GICV3_GICR_FRAME_SIZE) if stride is not None else _GICV3_GICR_FRAME_SIZE
        )
        actual_regions = regions.val if regions is not None else 1
        if actual_stride != expected_stride:
            raise ValueError(
                f"Guest property 'redistributor-stride' differs at {node.path}: "
                f"{actual_stride:#x}; expected {expected_stride:#x}"
            )
        if actual_regions != expected_regions:
            raise ValueError(
                f"Guest property 'redistributor-regions' differs at {node.path}: "
                f"{actual_regions}; expected {expected_regions}"
            )
        skip_props = _IGNORED_DEVICE_PROPS | _GIC_LAYOUT_PROPS

    assigned_names: set[str] = set()
    for prop in assigned.properties:
        if prop.name.startswith("#") or prop.name in skip_props or prop.references:
            continue
        assigned_names.add(prop.name)
        actual = node.props.get(prop.name)
        if actual is None:
            raw_actual = node._node.props.get(prop.name)
            if raw_actual is None:
                raise ValueError(f"Guest property '{prop.name}' is missing at {node.path}")
            if not _raw_prop_matches(prop, raw_actual):
                raise ValueError(
                    f"Guest property '{prop.name}' differs at {node.path}: {raw_actual}"
                )
            continue
        if actual.type in _REF_PROP_TYPES:
            continue
        expected = _expected_prop_value(prop, actual)
        if expected is not None and actual.val != expected:
            raise ValueError(
                f"Guest property '{prop.name}' differs at {node.path}: "
                f"{actual.val!r}; expected {expected!r}"
            )

    if not assigned.virtualized:
        return

    prop2specs = node.binding.prop2specs if node.binding is not None else {}
    for name in node._node.props:
        if name.startswith("#") or name in skip_props or name in assigned_names:
            continue
        actual = node.props.get(name)
        if actual is None or actual.type in _REF_PROP_TYPES:
            continue
        spec = prop2specs.get(name)
        default = spec.default if spec is not None else None
        if default is None or actual.val != default:
            raise ValueError(
                f"Guest property '{name}' differs at {node.path}: "
                f"{actual.val!r}; expected {default!r}"
            )


def _guest_irq_line(irq) -> int:
    num = irq.data.get("irq")
    if not isinstance(num, int) or isinstance(num, bool):
        return 0
    controller = irq.controller
    if controller is not None and (_GIC_COMPATS & set(controller.compats)):
        irq_type = irq.data.get("type")
        if irq_type == 0:
            return 32 + num
        if irq_type == 1:
            return 16 + num
    return num


def _check_guest_device(
    edt: edtlib.EDT,
    node: edtlib.Node,
    assigned: zvisorlib.Node,
    nodes: dict[str, zvisorlib.Node],
) -> int:
    _check_guest_device_props(node, assigned)
    if zvisorlib.IVSHMEM_FLAT_COMPAT in node.compats:
        num_vectors = node.props.get("num-vectors")
        if num_vectors is not None and num_vectors.val != 1:
            raise ValueError(f"Guest {node.path} only supports num-vectors = <1>")
    bindings_dirs = (
        tuple(Path(path).resolve() for path in edt.bindings_dirs)
        if edt.bindings_dirs
        else (zvisorlib.DEFAULT_BINDINGS_DIR,)
    )
    expected = []
    for ref, cells in zvisorlib.interrupts(assigned, nodes):
        ctrl_compats = nodes[ref.path].strings("compatible")
        edt_ctrl = edt.get_node(ref.path)
        cell_names = (
            edt_ctrl.binding.specifier2cells.get("interrupt")
            if edt_ctrl is not None and edt_ctrl.binding is not None
            else None
        )
        data = zvisorlib.decode_irq_cells(
            ctrl_compats,
            cells,
            assigned.path,
            cell_names=cell_names,
            bindings_dirs=bindings_dirs,
        )
        expected.append((ref.path, {k: v for k, v in data.items() if k != "priority"}))
    actual = [
        (irq.controller.path, {k: v for k, v in irq.data.items() if k != "priority"})
        for irq in node.interrupts
    ]
    if actual != expected:
        raise ValueError(f"Guest interrupts differ at {node.path}: {actual}; expected {expected}")
    min_irqs = 0
    for irq in node.interrupts:
        min_irqs = max(min_irqs, _guest_irq_line(irq) + 1)
    return min_irqs


def check_guest(edt: edtlib.EDT, vm: zvisorlib.VM, config: dict[str, str]) -> None:
    nodes = {node.path: node for node in zvisorlib.enabled_nodes(vm.tree)}
    _check_guest_cpus(edt, vm, nodes["/cpus"], config)
    count = len(vm.vcpus)
    smp = config.get("CONFIG_SMP") == "y"
    if smp and count < 2:
        raise ValueError("CONFIG_SMP requires at least two assigned vCPUs")
    if int(config["CONFIG_MP_MAX_NUM_CPUS"], 0) != count:
        raise ValueError(f"CONFIG_MP_MAX_NUM_CPUS must equal {count}")
    has_psci = any(dev.model.startswith("arm,psci") for dev in vm.devices)
    if count > 1 and not smp and not has_psci:
        raise ValueError("A multi-vCPU Guest without CONFIG_SMP requires PSCI")
    if (
        count > 1
        and has_psci
        and (config.get("CONFIG_PM_CPU_OPS") != "y" or config.get("CONFIG_PM_CPU_OPS_PSCI") != "y")
    ):
        raise ValueError(
            "Multi-vCPU Guest with PSCI requires CONFIG_PM_CPU_OPS=y and CONFIG_PM_CPU_OPS_PSCI=y"
        )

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

    min_irqs = 0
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
            min_irqs = max(min_irqs, _check_guest_device(edt, node, assigned, nodes))
        elif node.interrupts:
            raise ValueError(f"unassigned Guest device {node.path}")

    missing = devices.union(expected_regs)
    if missing:
        raise ValueError(f"Guest node {min(missing)} is missing")
    if min_irqs > 0:
        num_irqs = int(config.get("CONFIG_NUM_IRQS", "0"), 0)
        if num_irqs < min_irqs:
            raise ValueError(f"CONFIG_NUM_IRQS must be at least {min_irqs}")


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
