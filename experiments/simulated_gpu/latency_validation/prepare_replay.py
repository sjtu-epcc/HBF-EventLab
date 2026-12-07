#!/usr/bin/env python3
"""Audit one microbenchmark capture and remap only its read buffer into HBF.

This does not execute a GPU simulation or validate simulated consumer timing.
The raw trace is kept intact. A manifest is written only after all checks pass.
"""
from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import json
import lzma
from pathlib import Path
import re

HBF_BASE = 274877906944
HBF_SIZE = 549755813888
PAGE_BYTES = 4096


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def read_text(path):
    return lzma.open(path, "rt") if path.suffix == ".xz" else path.open()


def instruction(tokens):
    """Pinned tracer v5, lineinfo=0. Return offsets as well as register operands."""
    mask = int(tokens[1], 16)
    require(0 <= mask <= 0xffffffff, "Invalid warp mask")
    destination_count = int(tokens[2])
    require(0 <= destination_count <= 32, "Invalid destination count")
    op_index = 3 + destination_count
    source_count = int(tokens[op_index + 1])
    require(0 <= source_count <= 32, "Invalid source count")
    width_index = op_index + 2 + source_count
    return {
        "pc": tokens[0], "mask": mask,
        "destinations": tokens[3:op_index],
        "sources": tokens[op_index + 2:width_index],
        "opcode": tokens[op_index], "width": int(tokens[width_index]),
        "width_index": width_index,
    }


def addresses(tokens, width_index, lanes):
    mode = int(tokens[width_index + 1])
    start = width_index + 2
    if mode == 0:
        values = [int(x, 16) for x in tokens[start:start + lanes]]
        end = start + lanes
    elif mode == 1:
        base, stride = int(tokens[start], 16), int(tokens[start + 1])
        values = [base + i * stride for i in range(lanes)]
        end = start + 2
    elif mode == 2:
        values = [int(tokens[start], 16)]
        for value in tokens[start + 1:start + lanes]:
            values.append(values[-1] + int(value))
        end = start + lanes
    else:
        raise ValueError(f"Unsupported address compression mode {mode}")
    require(len(values) == lanes and all(x >= 0 for x in values), "Truncated/invalid memory addresses")
    return values, end


def prepare(capture: Path, output: Path):
    metadata_path = capture / "capture.json"
    metadata = json.loads(metadata_path.read_text())
    native = json.loads((capture / "native.json").read_text())
    require(metadata["schema_version"] == 1, "Unsupported capture metadata version")
    require(metadata["capture"] is True and native["capture"] is False, "Wrong capture/native metadata")
    require(metadata["correct"] is True and native["correct"] is True, "Native result verification failed")
    for field in ("mode", "steps", "compute_iterations", "blocks", "threads", "binary_version", "results"):
        require(metadata[field] == native[field], f"Native/captured executions disagree on {field}")
    mode = metadata["mode"]
    steps = metadata["steps"]
    require(mode in ("serial", "parallel"), "Unknown benchmark mode")
    require(4 <= steps <= 4096 and steps % 4 == 0, "Invalid read step count")
    require(metadata["binary_version"] == 80, "Only SM80 captures are accepted")
    require((metadata["blocks"], metadata["threads"], metadata["page_bytes"]) == (1, 128, PAGE_BYTES), "Unexpected launch/layout")
    require(len(metadata["results"]) == 128, "Missing output verification values")
    base = metadata["read_buffer"]["address"]
    size = metadata["read_buffer"]["bytes"]
    out_base = metadata["output_buffer"]["address"]
    out_size = metadata["output_buffer"]["bytes"]
    require(base % 128 == 0 and size == steps * PAGE_BYTES and out_size == 512, "Unexpected allocation layout")
    require(base + size <= out_base or out_base + out_size <= base, "Overlapping allocations")
    require(out_base + out_size <= HBF_BASE or out_base >= HBF_BASE + HBF_SIZE, "Output allocation overlaps HBF target range")

    raw_list = capture / "traces/kernelslist.g"
    entries = [x.strip() for x in raw_list.read_text().splitlines() if x.strip()]
    require(all(x.startswith("kernel-") or x.startswith("Memcpy") for x in entries), "Unknown kernel-list record")
    names = [x for x in entries if x.startswith("kernel-")]
    require(len(names) == 1, "Expected exactly one captured kernel per case")
    name = names[0]
    require(re.fullmatch(r"kernel-[A-Za-z0-9_.-]+\.traceg(?:\.xz)?", name), "Unsafe or unsupported trace filename")
    source = capture / "traces" / name
    output.mkdir(parents=True, exist_ok=False)
    mapped_name = name if name.endswith(".xz") else name + ".xz"
    destination = output / mapped_name
    header = {}
    seen_warps = set()
    warp = None
    expected_instructions = None
    actual_instructions = 0
    instruction_counts = {}
    barriers = Counter()
    block_count = end_count = 0
    loads = []
    stores = Counter()
    taints = {}  # warp-0 register -> dynamic read indices feeding it
    batch_pending = set()
    batch_destinations = set()

    def finish_warp():
        if warp is not None:
            require(expected_instructions is not None and expected_instructions == actual_instructions,
                    f"Warp {warp}: truncated trace or wrong instruction count")
            instruction_counts[str(warp)] = actual_instructions

    with read_text(source) as reader, lzma.open(destination, "wt", preset=1) as writer:
        for line_number, line in enumerate(reader, 1):
            stripped = line.strip()
            if stripped.startswith("-") and "=" in stripped:
                key, value = stripped[1:].split("=", 1)
                header[key.strip()] = value.strip()
            elif stripped == "#BEGIN_TB":
                block_count += 1
            elif stripped == "#END_TB":
                end_count += 1
            elif stripped.startswith("thread block ="):
                require(stripped.split("=", 1)[1].strip() == "0,0,0", "Expected only CTA (0,0,0)")
            elif stripped.startswith("warp ="):
                finish_warp()
                warp = int(stripped.split("=", 1)[1])
                require(warp in range(4) and warp not in seen_warps, "Unexpected/duplicate warp")
                seen_warps.add(warp)
                expected_instructions = None
                actual_instructions = 0
            elif stripped.startswith("insts ="):
                require(warp is not None and expected_instructions is None, "Unexpected instruction count")
                expected_instructions = int(stripped.split("=", 1)[1])
            elif stripped and re.fullmatch(r"[0-9a-fA-F]+", stripped.split()[0]):
                require(header.get("enable lineinfo") == "0", "Expected lineinfo=0; do not reinterpret a different trace format")
                require(warp is not None, "Instruction outside a warp")
                tokens = stripped.split()
                inst = instruction(tokens)
                actual_instructions += 1
                if not inst["mask"]:
                    writer.write(line)
                    continue
                opcode = inst["opcode"]
                require(not opcode.startswith(("LDL", "STL")), "Register spills/local memory would confound this experiment")
                incoming = set().union(*(taints.get(reg, set()) for reg in inst["sources"])) if warp == 0 else set()
                new_load = None
                if inst["width"]:
                    lane_count = bin(inst["mask"]).count("1")
                    values, end = addresses(tokens, inst["width_index"], lane_count)
                    overlaps = [address < base + size and address + inst["width"] > base for address in values]
                    if any(overlaps):
                        require(all(overlaps) and opcode.startswith("LDG"), "Read buffer accessed by a non-global-load or mixed allocation instruction")
                        require(warp == 0 and inst["mask"] == 0xffffffff and inst["width"] == 4, "Unexpected read shape")
                        index = len(loads)
                        page = (values[0] - base) // PAGE_BYTES
                        expected = [base + page * PAGE_BYTES + lane * 4 for lane in range(32)]
                        require(index < steps and values == expected, "Expected a page-aligned read with 32 contiguous uint32 lanes")
                        if mode == "serial":
                            require(page == index, "Serial page order differs from the dependency chain")
                        else:
                            batch_pages = {load["target_page"] for load in loads[index - index % 4:]}
                            require(page // 4 == index // 4 and page not in batch_pages,
                                    "Expected each group of four parallel pages exactly once")
                        require(inst["destinations"], "Missing load destination registers")
                        if mode == "serial" and index:
                            require(index - 1 in incoming, "Serial load address lost its dependency on the previous read")
                        if mode == "parallel":
                            require(not incoming, "Parallel read address depends on loaded data")
                            require(not batch_destinations.intersection(inst["destinations"]), "Parallel batch reuses a live load destination register")
                            batch_pending.add(index)
                            batch_destinations.update(inst["destinations"])
                            if index % 4 == 3:
                                batch_pending.clear()
                                batch_destinations.clear()
                        new_load = index
                        loads.append({"index": index, "pc": inst["pc"], "warp": warp,
                                      "destinations": inst["destinations"], "sources": inst["sources"],
                                      "target_page": page})
                        mapped = [HBF_BASE + address - base for address in values]
                        # Expand to explicit addresses, preserving trailing immediate fields.
                        line = " ".join(tokens[:inst["width_index"] + 1] + ["0"] + [hex(x) for x in mapped] + tokens[end:]) + "\n"
                    elif opcode.startswith(("LDG", "STG", "ATOM", "RED")):
                        require(opcode.startswith("STG") and inst["width"] == 4, "Unexpected global memory traffic outside read buffer")
                        active_lanes = [lane for lane in range(32) if inst["mask"] & (1 << lane)]
                        require(values == [out_base + (warp * 32 + lane) * 4 for lane in active_lanes], "Unexpected output store addresses")
                        stores.update(values)
                if warp == 0:
                    if mode == "parallel" and new_load is None:
                        require(not incoming.intersection(batch_pending), "A parallel load was consumed before the four-load batch was issued")
                    for reg in inst["destinations"]:
                        if reg != "R255":
                            taints[reg] = {new_load} if new_load is not None else incoming.copy()
                if opcode.startswith("BAR"):
                    barriers[warp] += 1
                    if warp == 0:
                        require(len(loads) == steps, "Reader reached the barrier before all reads")
            elif stripped and not stripped.startswith("#"):
                raise ValueError(f"Unrecognized trace record at line {line_number}: {stripped[:80]}")
            writer.write(line)
    finish_warp()

    expected_header = {"binary version": "80", "nvbit version": "1.7.6", "accelsim tracer version": "5",
                       "enable lineinfo": "0", "grid dim": "(1,1,1)", "block dim": "(128,1,1)"}
    for key, value in expected_header.items():
        require(header.get(key) == value, f"Unexpected {key}: {header.get(key)!r}; expected {value!r}")
    require(header.get("kernel name", "").startswith("hbf_latency_" + mode), "Wrong kernel captured")
    require(block_count == end_count == 1 and seen_warps == set(range(4)), "Incomplete CTA/warp trace")
    require(barriers == Counter({i: 1 for i in range(4)}), "Expected one barrier per warp")
    require(len(loads) == steps, "Wrong number of captured reads")
    require(stores == Counter({out_base + i * 4: 1 for i in range(128)}), "Missing/duplicate output stores")

    # Memcpy records concern real-GPU setup, not simulated timed accesses. The
    # HBF image below initializes symbolic pages; no tensor values are replayed.
    (output / "kernelslist.g").write_text(mapped_name + "\n")
    (output / "image-pages.txt").write_text("".join(f"{page}\n" for page in range(steps)))
    manifest = {
        "schema_version": 1, "mode": mode, "capture": metadata,
        "hbf_base": HBF_BASE, "page_bytes": PAGE_BYTES,
        "mapping": {"source_base": base, "target_base": HBF_BASE, "bytes": size},
        "kernel_count": 1, "initialized_pages": steps,
        "mapped_warp_loads": steps, "mapped_lane_reads": steps * 32,
        "unique_read_64b_keys": steps * 2, "global_store_lane_count": sum(stores.values()),
        "warp_instruction_counts": instruction_counts, "read_instructions": loads,
        "trace_header": header, "input_sha256": digest(source), "output_sha256": digest(destination),
        "capture_metadata_sha256": digest(metadata_path),
        "kernel_list_sha256": digest(output / "kernelslist.g"),
        "image_pages_sha256": digest(output / "image-pages.txt"),
        "audit": "passed: layout, counts, native outputs, and recorded vector-register read dependencies",
        "timing_validation": "pending: replay completion, cache/routing accounting, and consumer issue timing",
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        result = prepare(args.capture, args.output)
    except (ValueError, OSError, KeyError, IndexError) as error:
        parser.exit(1, f"ERROR: {error}\nPartial output, if any, is not a validated replay input.\n")
    print(json.dumps({key: result[key] for key in ("mode", "mapped_warp_loads", "mapped_lane_reads", "unique_read_64b_keys", "timing_validation")}, indent=2))


if __name__ == "__main__":
    main()
