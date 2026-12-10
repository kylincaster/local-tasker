#!/usr/bin/env python3
"""
gen_topology_reviewed.py — Generate topology.h from hwloc/lstopo XML.

Usage:
    python3 gen_topology_reviewed.py        # auto-select strategy
    python3 gen_topology_reviewed.py by_l2  # choose strategy
    python3 gen_topology_reviewed.py by_l2 --ht   # include SMT siblings (--ht)
    python3 gen_topology_reviewed.py --output topology.h --max-groups 32
    python3 gen_topology_reviewed.py --list       # report strategies as JSON

--list runs the same detection as a real generation but writes nothing and
prints one JSON object on stdout. ./make.py uses it to offer the available
grouping strategies (and their group counts) before writing topology.h.

Requires:
    lstopo (hwloc)

Notes:
  * CPU IDs are OS logical CPU IDs; they need not be contiguous.
  * The generated topology describes CPUs visible/allowed to hwloc.
  * Without --ht, one PU per Core is selected (lowest allowed OS CPU ID).
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any

STRATEGIES = ("by_l2", "by_core", "by_l1", "by_l3", "by_numa")
DEFAULT_AUTO_ORDER = ("by_l2", "by_core", "by_l1", "by_l3", "by_numa")


class TopologyError(RuntimeError):
    """Raised for invalid or inconsistent topology data."""


def parse_cpuset(value: str | None) -> list[int]:
    """Parse hwloc XML bitmap strings, including comma-separated 32-bit chunks.

    hwloc bitmap XML commonly uses hexadecimal bitmaps. Comma-separated chunks
    are interpreted from least-significant/rightmost chunk to most-significant.
    """
    if not value:
        return []
    s = value.strip().lower().replace("0x", "")
    if not s:
        return []
    chunks = s.split(",")
    cpus: set[int] = set()
    try:
        # hwloc's bitmap textual representation is a comma-separated list of
        # 32-bit hexadecimal words, most significant first; the rightmost word
        # holds the least-significant bits.  A zero word is emitted as an
        # empty field (e.g. "0x1,,,,0x1"), so an empty chunk means "32 zero
        # bits" and still advances the bit offset.
        for chunk_index, chunk in enumerate(reversed(chunks)):
            chunk = chunk.strip()
            bits = int(chunk, 16) if chunk else 0
            base = chunk_index * 32
            for bit in range(bits.bit_length()):
                if bits & (1 << bit):
                    cpus.add(base + bit)
    except ValueError as exc:
        raise TopologyError(f"Invalid hwloc cpuset bitmap {value!r}: {exc}") from exc
    return sorted(cpus)


def run_lstopo() -> ET.Element:
    try:
        proc = subprocess.run(
            ["lstopo", "--of", "xml"],
            capture_output=True,
            text=True,
            check=True,
            timeout=20,
        )
    except FileNotFoundError as exc:
        raise TopologyError("lstopo not found. Install hwloc (e.g. apt install hwloc).") from exc
    except subprocess.TimeoutExpired as exc:
        raise TopologyError("lstopo timed out after 20 seconds.") from exc
    except subprocess.CalledProcessError as exc:
        stderr = (exc.stderr or "").strip()
        raise TopologyError(f"lstopo failed (exit {exc.returncode}): {stderr}") from exc

    try:
        root = ET.fromstring(proc.stdout)
    except ET.ParseError as exc:
        raise TopologyError(f"lstopo returned invalid XML: {exc}") from exc

    if root.tag.lower() != "topology":
        raise TopologyError(f"Unexpected XML root element: {root.tag!r}")
    return root


def collect_objects(root: ET.Element) -> list[dict[str, Any]]:
    """Collect hwloc objects and their cpusets from XML."""
    objects: list[dict[str, Any]] = []

    def walk(el: ET.Element) -> None:
        if el.tag == "object":
            raw_index = el.get("os_index")
            try:
                os_index = int(raw_index) if raw_index is not None else -1
            except ValueError:
                os_index = -1
            objects.append(
                {
                    "type": el.get("type", ""),
                    "os_index": os_index,
                    "cpus": parse_cpuset(el.get("cpuset")),
                    "allowed_cpus": parse_cpuset(el.get("allowed_cpuset")),
                }
            )
        for child in el:
            walk(child)

    walk(root)
    return objects


def get_allowed_pus(objects: list[dict[str, Any]]) -> set[int]:
    """Prefer PU allowed_cpuset; fallback to PU cpuset."""
    pus = [obj for obj in objects if obj["type"] == "PU"]
    allowed: set[int] = set()
    for pu in pus:
        cpus = set(pu["allowed_cpus"]) or set(pu["cpus"])
        allowed.update(cpus)
    if not allowed:
        raise TopologyError("No PU CPU set found in lstopo XML.")
    return allowed


def select_primary_pus(objects: list[dict[str, Any]], allowed: set[int]) -> set[int]:
    """Select one allowed PU per Core, using lowest OS CPU ID as primary."""
    cores = [obj for obj in objects if obj["type"] == "Core"]
    selected: set[int] = set()
    for core in cores:
        candidates = sorted(set(core["cpus"]) & allowed)
        if candidates:
            selected.add(candidates[0])
    # If Core objects are unavailable, retain all allowed PUs rather than
    # accidentally generating an empty topology.
    return selected if selected else set(allowed)


def build_groups(
    strategy: str,
    objects: list[dict[str, Any]],
    allowed: set[int],
    include_ht: bool,
) -> list[dict[str, Any]] | None:
    numa_nodes = [obj for obj in objects if obj["type"] == "NUMANode"]
    cores = [obj for obj in objects if obj["type"] == "Core"]

    if include_ht:
        selected_pus = set(allowed)
    else:
        selected_pus = select_primary_pus(objects, allowed)

    def node_for(cpus: set[int]) -> int:
        matches = [
            (idx, node)
            for idx, node in enumerate(numa_nodes)
            if cpus and cpus.issubset(set(node["cpus"]) & allowed)
        ]
        if matches:
            # Prefer the smallest matching NUMA cpuset, i.e. the most specific.
            return min(matches, key=lambda item: len(item[1]["cpus"]))[0]
        # Some hwloc topologies have no NUMANode objects (UMA).
        if not numa_nodes:
            return 0
        # If an object spans multiple nodes, assigning node 0 would be misleading.
        raise TopologyError(f"Cannot map CPU set {sorted(cpus)} to a NUMA node.")

    def add_group(raw_cpus: set[int], node: int) -> dict[str, Any] | None:
        cpus = sorted(raw_cpus & selected_pus & allowed)
        if not cpus:
            return None
        return {"node": node, "pus": cpus}

    groups: list[dict[str, Any]] = []

    if strategy == "by_numa":
        if numa_nodes:
            for ni, node in enumerate(numa_nodes):
                group = add_group(set(node["cpus"]), ni)
                if group:
                    groups.append(group)
        else:
            group = add_group(set(allowed), 0)
            if group:
                groups.append(group)
        return groups or None

    type_map = {"by_l1": "L1Cache", "by_l2": "L2Cache", "by_l3": "L3Cache"}
    if strategy in type_map:
        cache_type = type_map[strategy]
        cache_objects = [obj for obj in objects if obj["type"] == cache_type]
        if not cache_objects:
            return None
        for cache in cache_objects:
            cpus = set(cache["cpus"]) & allowed
            if not cpus:
                continue
            node = node_for(cpus)
            group = add_group(cpus, node)
            if group:
                groups.append(group)
        return groups or None

    if strategy == "by_core":
        if not cores:
            return None
        for core in cores:
            cpus = set(core["cpus"]) & allowed
            if not cpus:
                continue
            node = node_for(cpus)
            group = add_group(cpus, node)
            if group:
                groups.append(group)
        return groups or None

    raise TopologyError(f"Unknown strategy: {strategy}")


def validate_groups(
    groups: list[dict[str, Any]],
    target_cpus: set[int],
    max_groups: int,
    strategy: str,
) -> list[str]:
    errors: list[str] = []
    if not groups:
        return ["No non-empty groups produced."]
    if len(groups) > max_groups:
        errors.append(f"{len(groups)} groups exceeds --max-groups={max_groups}.")
    seen: set[int] = set()
    for idx, group in enumerate(groups):
        cpus = set(group["pus"])
        if not cpus:
            errors.append(f"Group {idx} is empty.")
        overlap = seen & cpus
        if overlap:
            errors.append(f"Group {idx} overlaps earlier groups on CPUs {sorted(overlap)}.")
        seen.update(cpus)
        if not cpus.issubset(target_cpus):
            errors.append(f"Group {idx} contains disallowed CPUs {sorted(cpus-target_cpus)}.")
    missing = target_cpus - seen
    if missing:
        errors.append(f"Groups omit target CPUs {sorted(missing)}.")
    if strategy != "by_numa" and len(groups) == 1:
        errors.append("Strategy produces only one group (too coarse for automatic selection).")
    return errors


def strategy_quality(groups: list[dict[str, Any]], target_cpus: set[int]) -> tuple[int, float, int]:
    """Higher is better: group count first, then balance, then coverage."""
    if not groups:
        return (0, 0.0, 0)
    sizes = [len(g["pus"]) for g in groups]
    coverage = len(set(p for g in groups for p in g["pus"]) & target_cpus) / max(1, len(target_cpus))
    mean = sum(sizes) / len(sizes)
    # Balance score in [0,1], where 1 means equal-sized groups.
    balance = min(sizes) / max(sizes) if max(sizes) else 0.0
    return (len(groups), balance, int(coverage * 1000000))


def render_header(groups: list[dict[str, Any]], strategy: str, output: Path) -> None:
    if not groups:
        raise TopologyError("Cannot generate header from empty groups.")

    num_groups = len(groups)
    num_nodes = max(g["node"] for g in groups) + 1
    max_cpus_per_group = max(len(g["pus"]) for g in groups)
    all_cpus = sorted(set(cpu for group in groups for cpu in group["pus"]))
    max_os_cpu = max(all_cpus) + 1 if all_cpus else 1

    groups_by_node: dict[int, list[int]] = {node: [] for node in range(num_nodes)}
    for group_id, group in enumerate(groups):
        node_id = group["node"]
        if node_id < 0 or node_id >= num_nodes:
            raise TopologyError(f"Invalid node id {node_id} in group {group_id}.")
        groups_by_node[node_id].append(group_id)

    group_entries: list[str] = []
    for group_id, group in enumerate(groups):
        cpus = group["pus"]
        padded = cpus + [0] * (max_cpus_per_group - len(cpus))
        cpu_initializer = ", ".join(map(str, padded))
        group_entries.append(
            f"        [{group_id}] = {{.group_id={group_id}, .node_id={group['node']},"
            f" .num_cores={len(cpus)}, .free_count={len(cpus)},"
            f" .os_cpus={{{cpu_initializer}}}}}"
        )

    node_entries: list[str] = []
    for node_id in range(num_nodes):
        group_ids = groups_by_node[node_id]
        total_cpus = sum(len(groups[g]["pus"]) for g in group_ids)
        group_initializer = ", ".join(map(str, group_ids))
        node_entries.append(
            f"        [{node_id}] = {{.node_id={node_id}, .num_groups={len(group_ids)},"
            f" .num_cores={total_cpus}, .free_count={total_cpus},"
            f" .group_ids={{{group_initializer}}}}}"
        )

    def macro_line(text: str, indent: int = 0, continuation: bool = True) -> str:
        suffix = " \\" if continuation else ""
        return " " * indent + text + suffix

    macro_lines = [
        macro_line("#define TOPOLOGY_INIT"),
        macro_line("{"),
        macro_line(f".num_nodes = {num_nodes},"),
        macro_line(f".num_groups = {num_groups},"),
        macro_line(".groups = {"),
    ]
    for idx, entry in enumerate(group_entries):
        comma = "," if idx < len(group_entries) - 1 else ""
        macro_lines.append(macro_line(entry + comma, 8))
    macro_lines.append(macro_line("},"))
    macro_lines.append(macro_line(".nodes = {"))
    for idx, entry in enumerate(node_entries):
        comma = "," if idx < len(node_entries) - 1 else ""
        macro_lines.append(macro_line(entry + comma, 8))
    macro_lines.append(macro_line("}"))
    macro_lines.append("    }")

    # cpu_bind.h declares `int group_ids[MAX_GROUPS_PER_NODE]`, so the header
    # must define it. Emitting a topology.h without it does not compile.
    max_groups_per_node = max(len(v) for v in groups_by_node.values())

    header_lines = [
        "/* topology.h — AUTO-GENERATED. DO NOT EDIT. */",
        f"/* Strategy: {strategy} */",
        "#ifndef TOPOLOGY_H",
        "#define TOPOLOGY_H",
        "",
        f"#define NUM_NODES            {num_nodes}",
        f"#define NUM_GROUPS           {num_groups}",
        f"#define MAX_CORES_PER_GROUP  {max_cpus_per_group}",
        f"#define MAX_OS_CPU           {max_os_cpu}",
        f"#define MAX_GROUPS_PER_NODE  {max_groups_per_node}",
        "",
        *macro_lines,
        "",
        "#endif /* TOPOLOGY_H */",
        "",
    ]
    output.write_text("\n".join(header_lines), encoding="utf-8")
    print(f"Generated {output} (strategy={strategy})")
    print(f"NUMA nodes={num_nodes}, groups={num_groups}, PUs={len(all_cpus)}")
    for idx, group in enumerate(groups):
        print(f"  group {idx:3d}: node={group['node']:3d}, "
              f"{len(group['pus']):3d} CPUs: {group['pus']}")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("strategy", nargs="?", choices=STRATEGIES,
                        help="Grouping strategy (default: automatic selection)")
    parser.add_argument("--ht", action="store_true",
                        help="Include all allowed SMT siblings")
    parser.add_argument("--output", default="topology.h",
                        help="Output header path (default: topology.h)")
    parser.add_argument("--max-groups", type=int, default=32,
                        help="Maximum allowed number of groups (default: 32)")
    parser.add_argument("--list", action="store_true",
                        help="Write no header: print the evaluated strategies "
                             "as JSON (used by ./make.py)")
    return parser.parse_args()


def evaluate(objects: list[dict[str, Any]], allowed: set[int], selected: set[int],
             candidates: tuple[str, ...], max_groups: int, include_ht: bool,
             verbose: bool) -> list[dict[str, Any]]:
    """Run every candidate strategy and return one record per strategy.

    Only valid strategies are returned; `verbose` prints the same progress
    lines a normal run shows so a human can see why a strategy was dropped.
    """
    available: list[dict[str, Any]] = []
    for strategy in candidates:
        try:
            groups = build_groups(strategy, objects, allowed, include_ht)
        except TopologyError as exc:
            if verbose:
                print(f"  {strategy}: topology error: {exc}")
            continue
        if groups is None:
            if verbose:
                print(f"  {strategy}: unavailable")
            continue
        errors = validate_groups(groups, selected, max_groups, strategy)
        if errors:
            if verbose:
                print(f"  {strategy}: rejected: {'; '.join(errors)}")
            continue
        available.append({"strategy": strategy, "groups": groups, "errors": errors})
        if verbose:
            print(f"  {strategy}: {len(groups)} groups, "
                  f"{sum(len(g['pus']) for g in groups)} selected CPUs")
    return available


def main() -> int:
    args = parse_args()
    if args.max_groups < 1:
        print("ERROR: --max-groups must be >= 1", file=sys.stderr)
        return 2

    try:
        root = run_lstopo()
        objects = collect_objects(root)
        allowed = get_allowed_pus(objects)
        selected = allowed if args.ht else select_primary_pus(objects, allowed)

        pu_count = len(allowed)
        core_count = len([obj for obj in objects if obj["type"] == "Core"])
        numa_count = len([obj for obj in objects if obj["type"] == "NUMANode"])
        summary = (f"System: {pu_count} allowed PUs, {core_count} cores, "
                   f"{numa_count} NUMA nodes; "
                   f"{'SMT included' if args.ht else 'one PU/core'}")
        # --list keeps stdout machine-readable: everything human goes to stderr.
        print(summary, file=sys.stderr if args.list else sys.stdout)

        candidates = [args.strategy] if args.strategy else list(DEFAULT_AUTO_ORDER)
        available = evaluate(objects, allowed, selected, tuple(candidates),
                             args.max_groups, args.ht, verbose=not args.list)

        if args.list:
            # Strategies that failed are reported too, so make.py can explain
            # why one is not on offer instead of silently hiding it.
            rejected: dict[str, str] = {}
            for strategy in STRATEGIES:
                try:
                    groups = build_groups(strategy, objects, allowed, args.ht)
                except TopologyError as exc:
                    rejected[strategy] = str(exc)
                    continue
                if groups is None:
                    rejected[strategy] = "no matching hwloc objects"
                    continue
                errors = validate_groups(groups, selected, args.max_groups, strategy)
                if errors:
                    rejected[strategy] = "; ".join(errors)
            payload = {
                "system": {
                    "pus": pu_count,
                    "cores": core_count,
                    "numa_nodes": numa_count,
                    "include_ht": args.ht,
                    "max_groups": args.max_groups,
                },
                "available": [
                    {
                        "strategy": item["strategy"],
                        "groups": len(item["groups"]),
                        "cpus": sum(len(g["pus"]) for g in item["groups"]),
                        "pus": sorted(set(p for g in item["groups"] for p in g["pus"])),
                    }
                    for item in available
                ],
                "rejected": rejected,
                "default": available[0]["strategy"] if available else None,
            }
            print(json.dumps(payload, indent=2))
            return 0 if available else 1

        if not available:
            raise TopologyError(
                "No valid strategy found. Try an explicit strategy, --ht, "
                "or increase --max-groups."
            )

        # Preserve the declared preference order; choose first valid strategy.
        chosen = available[0]["strategy"]
        groups = available[0]["groups"]
        render_header(groups, chosen + ("_ht" if args.ht else ""), Path(args.output))
        return 0

    except TopologyError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"ERROR: file operation failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
