#!/usr/bin/env python3
"""Audit microbenchmark replays and summarize backend, warp and kernel latency."""
import argparse
from collections import Counter, defaultdict
import csv
import gzip
import json
from pathlib import Path
import re
from statistics import median

from prepare_replay import instruction, read_text


def require(condition, message):
    if not condition:
        raise ValueError(message)


def open_run_file(path):
    """Read the raw observation or its losslessly archived equivalent."""
    if path.exists():
        return path.open()
    return gzip.open(path.with_name(path.name + ".gz"), "rt")


def trace_instructions(replay):
    warps = defaultdict(list)
    with read_text(replay / (replay / "kernelslist.g").read_text().strip()) as trace:
        for line in trace:
            stripped = line.strip()
            if stripped.startswith("warp ="):
                warp = int(stripped.split("=")[1])
            elif re.match(r"^[a-fA-F0-9]+\s", stripped):
                warps[warp].append(instruction(stripped.split()))
    return warps


def lifecycle(run, base, pages):
    events = defaultdict(dict)
    with (run / "eventlab.csv").open() as source:
        for row in csv.DictReader(source):
            records = events[row["id"]]
            require(row["event"] not in records, f"Duplicate sector event in {run}")
            records[row["event"]] = row
    addresses = Counter()
    page_events = defaultdict(list)
    for records in events.values():
        require(records.keys() == {"INGRESS", "COMPLETED", "RETURNED"},
                f"Incomplete sector lifecycle in {run}")
        ingress, completed, returned = (records[event] for event in
                                        ("INGRESS", "COMPLETED", "RETURNED"))
        require(int(ingress["tick_ps"]) <= int(completed["tick_ps"]) <= int(returned["tick_ps"]),
                f"Nonmonotonic sector lifecycle in {run}")
        for row in records.values():
            require(row["address"] == ingress["address"] and row["write"] == "0"
                    and row["bytes"] == "32", f"Unexpected sector shape in {run}")
        address = int(ingress["address"])
        addresses[address] += 1
        page_events[(address - base) // 4096].append(
            (int(ingress["tick_ps"]), int(returned["tick_ps"])))
    require(addresses == Counter(base + page * 4096 + offset
                                  for page in range(pages) for offset in range(0, 128, 32)),
            f"Unexpected HBF addresses, cache hits, or duplicate requests in {run}")
    return len(events), page_events


def device_delays(run, expected_reads):
    issue, delivery = {}, {}
    keys = set()
    with open_run_file(run / "reads.txt") as source:
        for line in source:
            fields = line.split()
            if not fields:
                continue
            if fields[0] in {"response-issue", "delivered"}:
                event, tick, channel, identity = fields
                records = issue if event == "response-issue" else delivery
                key = (channel, identity)
                require(key not in records, f"Duplicate device event {key} in {run}")
                records[key] = int(tick)
            elif fields[0] == "mapping":
                keys.add(fields[2])

    require(issue.keys() == delivery.keys() and len(issue) == len(keys) == expected_reads,
            f"Unpaired device events or unexpected backend read count in {run}")
    return sorted(delivery[key] - issue[key] for key in issue)


def warp_timing(run, replay, manifest):
    issues, releases = defaultdict(list), {}
    with open_run_file(run / "warp.csv") as source:
        for row in csv.DictReader(source):
            row.update({key: int(row[key]) for key in ("sm", "warp", "uid", "cycle", "load",
                                                        "barrier", "address")})
            require(row["sm"] == 0 and row["warp"] in range(4), f"Unexpected CTA placement in {run}")
            if row["event"] == "issue":
                issues[row["warp"]].append(row)
            elif row["event"] == "release":
                require(row["uid"] not in releases, f"Duplicate register release in {run}")
                releases[row["uid"]] = row
    trace = trace_instructions(replay)
    for warp in range(4):
        iss = issues[warp]
        require([int(row["pc"], 16) for row in iss] == [int(inst["pc"], 16) for inst in trace[warp]],
                f"Mismatch between issued and traced PCs for warp {warp} in {run}")

    loads = []
    pending = {}
    start, end = manifest["hbf_base"], manifest["hbf_base"] + manifest["mapping"]["bytes"]
    for row, inst in zip(issues[0], trace[0]):
        if not inst["mask"]:
            continue
        for register in set(inst["sources"]) & pending.keys():
            load = pending.pop(register)
            require("consumer_cycle" not in load, f"Multiple destination registers in {run}")
            load["consumer_cycle"] = row["cycle"]
            load["consumer_pc"] = row["pc"]
        require(not set(inst["destinations"]) & pending.keys(), f"Unconsumed load overwritten in {run}")
        if row["load"] and start <= row["address"] < end:
            release = releases[row["uid"]]
            require(len(inst["destinations"]) == 1 and release["cycle"] >= row["cycle"],
                    f"Unexpected load result in {run}")
            load = {"index": len(loads), "uid": row["uid"], "load_pc": row["pc"],
                    "page": (row["address"] - start) // 4096, "issue_cycle": row["cycle"],
                    "release_cycle": release["cycle"]}
            loads.append(load)
            pending[inst["destinations"][0]] = load
    require(not pending and [load["page"] for load in loads] ==
            [entry["target_page"] for entry in manifest["read_instructions"]],
            f"Missing consumer or read instruction in {run}")
    compute = []
    for warp in range(1, 4):
        compute.extend(row["cycle"] for row, inst in zip(issues[warp], trace[warp])
                       if inst["mask"] and inst["opcode"].startswith(("IADD", "IMAD", "LOP", "SHF")))
    windows = [(load["issue_cycle"], load["release_cycle"]) for load in loads]
    for load in loads:
        require(load["consumer_cycle"] >= load["release_cycle"],
                f"Consumer issued before register release in {run}")
        load["wait_cycles"] = load["consumer_cycle"] - load["issue_cycle"]
        load["release_wait_cycles"] = load["release_cycle"] - load["issue_cycle"]
    return loads, sum(any(begin <= cycle < end for begin, end in windows) for cycle in compute)


def write_csv(path, rows):
    with path.open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", type=Path)
    parser.add_argument("sweep", type=Path)
    args = parser.parse_args()
    settings = json.loads((args.sweep / "settings.json").read_text())
    require(settings["added_ps"][0] == 0, "The analyzed sweep needs a zero-injection baseline")
    groups, all_loads = [], []
    for group in settings.get("groups", ("default", "no_compute")):
        for mode in ("serial", "parallel"):
            replay = args.captures / group / mode / "replay"
            manifest = json.loads((replay / "manifest.json").read_text())
            for injected in settings["added_ps"]:
                run = args.sweep / group / mode / str(injected)
                with open_run_file(run / "run.log") as source:
                    log = source.read()
                cycles, = map(int, re.findall(r"(?m)^gpu_sim_cycle = (\d+)", log))
                require("drained=1" in log and "failed=0 owned=0" in log,
                        f"Simulation did not drain: {run}")
                sector_count, page_events = lifecycle(run, manifest["hbf_base"], manifest["initialized_pages"])
                device = device_delays(run, manifest["unique_read_64b_keys"])
                loads, overlap = warp_timing(run, replay, manifest)
                if injected == 0:
                    base_cycles, base_device, base_loads = cycles, device, loads
                require(all(actual - initial == injected for actual, initial in zip(device, base_device)),
                        f"Response issue-to-delivery increase did not equal configured injection in {run}")
                keys = {"group": group, "mode": mode, "added_ps": injected}
                for load, initial in zip(loads, base_loads):
                    load["added_wait_cycles"] = load["wait_cycles"] - initial["wait_cycles"]
                    load["added_release_wait_cycles"] = load["release_wait_cycles"] - initial["release_wait_cycles"]
                    sectors = page_events[load["page"]]
                    load["hbf_first_ingress_ps"] = min(ingress for ingress, _ in sectors)
                    load["hbf_last_return_ps"] = max(returned for _, returned in sectors)
                    all_loads.append(keys | load)
                groups.append(keys | {"kernel_cycles": cycles, "added_kernel_cycles": cycles - base_cycles,
                                      "device_reads": len(device), "hbf_sectors": sector_count,
                                      "device_response_ps": int(median(device)),
                                      "added_device_response_ps": int(median(device) - median(base_device)),
                                      "overlapping_compute_warp_instructions": overlap})
    write_csv(args.sweep / "summary.csv", groups)
    write_csv(args.sweep / "loads.csv", all_loads)


if __name__ == "__main__":
    main()
