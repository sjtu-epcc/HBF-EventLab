"""Independent post-run checks for the fixed two-phase online projection (standard library)."""
import configparser
import csv
import hashlib
import io
import json
import struct

SIZE = 6 * 1024 * 1024
PARENTS = SIZE // 1024
SECTORS = SIZE // 64
NUMERIC = {f"{key}-{i}.{ext}" for key, ext, phases in
           (("logits", "f32", (0, 1)), ("kv", "bin", (0, 1)), ("consumer", "bin", (1, 2))) for i in phases}
EVENTS = ("parents", "sectors", "sources", "device")
COUNTERS = ("issued", "completed", "failed", "mshr_hits", "issue_stalls", "input_backpressure",
            "requested_read_bytes", "media_read_bytes", "senses", "cache_hits", "repeated_senses")


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def check_store(directory, mode, preload, external):
    """Check actual successful store jobs, independently of the model counters."""
    ledger = directory / "store.io.tsv"
    memory = directory / "store.memory.tsv"
    if mode == "timing_only":
        require(not ledger.exists() and not memory.exists() and not (directory / "store").exists(),
                "unexpected resident store")
        return None
    pending, totals = {}, {"read": 0, "write": 0}
    with ledger.open(encoding="utf-8", newline="") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            key = row["session"], row["job_slot"], row["job"]
            op = row["action"]
            binding = op, row["extent"], row["generation"], row["offset"]
            require(op in totals and row["status"] == "Ok" and row["system_error"] == "0"
                    and row["region"] == "Nand" and int(row["expected_bytes"]) == 4096, "invalid store job")
            if row["event"] == "submit":
                require(key not in pending and int(row["actual_bytes"]) == 0, "duplicate store job")
                pending[key] = ("submit", binding)
            elif row["event"] == "complete":
                require(pending.get(key) == ("submit", binding)
                        and int(row["actual_bytes"]) == 4096, "incomplete store job")
                pending[key] = ("complete", binding)
            else:
                require(row["event"] == "terminal" and pending.pop(key, None) == ("complete", binding)
                        and int(row["actual_bytes"]) == 4096, "missing or invalid store terminal")
                totals[op] += 4096
    require(not pending and totals == {"read": external, "write": preload}, "store bytes disagree")
    if mode == "ram_store":
        last = None
        with memory.open(encoding="utf-8", newline="") as stream:
            for last in csv.DictReader(stream, delimiter="\t"):
                pass
        require(last and last["event"] == "close" and int(last["read_bytes"]) == external
                and int(last["write_bytes"]) == preload and all(int(last[k]) == 0 for k in
                ("registered_bytes", "reserved_bytes", "backing_bytes", "valid_bytes", "staging_bytes")),
                "RAM store totals or release mismatch")
    else:
        require(mode == "ssd_store" and (directory / "store").stat().st_size >= preload, "missing SSD store")
    return totals


def events_for_phase(directory, phase, row, channels, endpoint):
    raw = directory / "observed" / str(phase)
    replay = directory / "replay" / str(phase)
    for kind in EVENTS:
        file = kind + ".u64"
        require(digest(raw / file) == digest(replay / file) == row["events"][kind], "event mismatch: " + file)
    require(digest(raw / "publication.u64") == row["publication_sha256"], "publication mismatch")
    count, peak = [0]*16, [0]*16
    for kind, _, channel, _, occupancy, _, _ in struct.iter_unpack("<7Q", (raw / "device.u64").read_bytes()):
        if kind == 1:
            count[channel] += 1
            peak[channel] = max(peak[channel], occupancy)
    require(count == channels and max(peak) == row["mocs_peak"], "channel accept/peak mismatch")
    parents = list(struct.iter_unpack("<10Q", (raw / "parents.u64").read_bytes()))
    require(len(parents) == row["parents"] == PARENTS and sum(p[3] for p in parents) == SIZE and
            max(p[7] for p in parents) == endpoint, "parent count/endpoint")
    return peak


def media(directory, row, model, plan, identities):
    cfg = read(directory / "session.json")
    rec = read(directory / "record.json")
    replay = read(directory / "cpu.json")
    mode = row["mode"]
    require(rec["identities"] == identities and rec["session"] == cfg and cfg["protocol"] == "live19"
            and cfg["data_mode"] == plan["data_mode"] == mode and len(rec["corruptions"]) == 7, "record identity")
    require(len(replay) == len(row["phases"]) == 2, "expected two measured phases")
    header = (directory / "effective.ini").read_text(encoding="utf-8")
    require(hashlib.sha256(header.encode()).hexdigest() == plan["effective_ini_sha256"], "effective INI drift")
    ini = configparser.ConfigParser(interpolation=None, strict=False)
    ini.read_string(header)
    for name, value in plan["media"].items():
        section, option = name.rsplit(".", 1)
        require(ini[section][option] == str(value), "media option mismatch: " + name)
    stripe = ini.getint("address", "interleave_bytes")
    # For a 16-channel aligned sweep, each 1 KiB parent starts a new working page.
    # Every sub-1-KiB stripe inside that parent crosses into another channel.
    expected_read = 0 if mode == "timing_only" else PARENTS * 4096 * max(1, 1024 // stripe)
    preload = 0 if mode == "timing_only" else SIZE
    h2d = preload
    previous, phases, per_channel, maxima, external = {}, [], [0]*16, [0]*16, 0
    control = {k: v for k, v in cfg.items() if k.startswith("gpu_") or k in
               ("write_buffers", "write_deadline_ps", "sector_requests")}
    for i, sample in enumerate(model["model_reads"]):
        z, phase, cpu = sample["source"], row["phases"][i], replay[i]
        data = z["data"]
        require(phase["phase"] == i and z["data_mode"] == data["data_mode"] == mode and
                z["header"] == header and all(z[k] == v == plan.get(k, v) for k, v in control.items()),
                "phase settings differ")
        require(all(z[k] == plan[k] for k in ("total_banks", "pages_per_bank", "total_cache_bytes")),
                "bank geometry mismatch")
        start, last, end = z["begin_ps"], z["completed_ps"], z["end_ps"]
        require((start, last, end) == (cpu["start"], cpu["last"], cpu["end"]) ==
                (phase["first_ps"], phase["last_ps"], phase["drain_ps"]), "replay endpoint mismatch")
        require(start == previous.get("end_ps", z["origin_ps"]) and start < last <= end and
                end - start == z["time_ps"] and last - start == phase["read_ps"], "target time mismatch")
        cur = z["per_channel_reads"]
        counts = [a-b for a, b in zip(cur, per_channel)]
        require(len(cur) == 16 and cur == cpu["counts"] and sum(counts) == SECTORS
                and counts == phase["channels"], "channel counts")
        peaks = events_for_phase(directory, i, phase, counts, last)
        maxima = list(map(max, maxima, peaks))
        require(maxima == z["per_channel_mocs_peak"] and max(maxima) <= plan["mocs_selected"] and
                z["max_mshrs"] <= cfg["gpu_mshrs"] and z["max_outstanding"] <= cfg["gpu_max_outstanding"],
                "resource peaks")
        diff = {k: z[k] - previous.get(k, 0) for k in COUNTERS}
        require(diff["issued"] == diff["completed"] == SECTORS and z["failed"] == z["pending_parents"]
                == z["pending_dlus"] == 0 and diff["senses"] == phase["nand"]
                and diff["cache_hits"] == phase["cache"] and diff["senses"] + diff["cache_hits"] == SECTORS
                and diff["mshr_hits"] == 0 and z["repeated_senses"] == z["senses"] - z["unique_sensed_page_versions"]
                and diff["requested_read_bytes"] == diff["media_read_bytes"] == SIZE, "read counters")
        actual = data["external_read_bytes"] - external
        require((actual, data["preload_store_bytes"], z["h2d"]) == (expected_read, preload, h2d)
                and actual == phase["external_B"] and not any(data[k] for k in
                ("host_failures", "outstanding_attempts", "outstanding_tickets")), "delivery mismatch")
        phases.append(dict(diff, phase=i, origin_ps=start, completed_ps=last, elapsed_ps=last-start,
                           drain_tail_ps=end-last, parent_reads=PARENTS, per_channel_reads=counts,
                           per_channel_mocs_peak=peaks, effective_read_GBps=1000*SIZE/(last-start),
                           read_amplification=diff["media_read_bytes"]/SIZE, cache_hit_rate=diff["cache_hits"]/SECTORS,
                           external_read_bytes=actual, delivered_h2d_bytes=h2d, host_ns=z["host_elapsed_ns"]))
        per_channel, previous, external = cur, z, data["external_read_bytes"]
    read_ps = sum(p["elapsed_ps"] for p in phases)
    tail_ps = sum(p["drain_tail_ps"] for p in phases)
    require(row["target_ps"] == read_ps + tail_ps and row["external"] == external
            and row["h2d"] == 2*h2d, "session totals")
    store = check_store(directory, mode, preload, external)
    return dict(phases=phases, effective_ini=header, controller=control, total_banks=z["total_banks"],
                pages_per_bank=z["pages_per_bank"], total_cache_bytes=z["total_cache_bytes"],
                max_mshrs=z["max_mshrs"], max_outstanding=z["max_outstanding"],
                unique_accessed_pages=z["unique_accessed_pages"], unique_sensed_page_versions=z["unique_sensed_page_versions"],
                repeated_senses=z["repeated_senses"], senses_minus_accessed_pages=z["senses"]-z["unique_accessed_pages"],
                external_read_bytes=external, preload_store_bytes=preload, delivered_h2d_bytes=row["h2d"],
                store_completed_bytes=store, read_ps=read_ps, drain_tail_ps=tail_ps,
                effective_read_GBps=1000*2*SIZE/read_ps, replay_delta_ps=0, replay_wall_ns=rec["replay_ns"])


def collect_online(root):
    batch, plan = read(root / "summary.json"), read(root / "plan.json")
    rows = batch["rows"]
    expected = [(j["name"], j["mode"]) for j in batch["requested"]["jobs"]]
    require(batch["task"] == "delivery" and plan["validation"] == "native_config" and expected and
            expected == [(p["name"], p["data_mode"]) for p in plan["jobs"]] and
            [("native", "native"), *expected] == [(r["name"], r["mode"]) for r in rows] and
            len(rows) == len({r["name"] for r in rows}), "job list mismatch")
    require(digest(root / "gate.fp16") == batch["identities"]["image"], "input image mismatch")
    cases = []
    for i, row in enumerate(rows):
        name, mode = row["name"], row["mode"]
        d = root / name
        require(name.isidentifier() and d.resolve().parent == root.resolve() and not d.is_symlink() and
                row == read(d / "checked.json"), "job summary mismatch")
        model, num = read(d / "model.json"), read(d / "numerics.json")
        require(num == batch["reference"] and model["tokens"] == num["tokens"] and
                model["input_ids"] == num["ids"] and model["kv_positions"] == num["positions"] and
                set(num["files"]) == NUMERIC and all(digest(d / k) == v for k, v in num["files"].items()), "numerics")
        require(mode == model["mode"] and len(model["clocks_ns"]) == len(model["model_reads"]) == 2 and
                sum(c-a for a, b, c in model["clocks_ns"]) == row["wall_ns"], "mode/clock mismatch")
        case = dict(case_id=name, data_mode=mode, model_sha256=digest(d / "model.json"), wall_ns=row["wall_ns"],
                    load_ns=model["load_ns"], init_ns=model["init_ns"], sync_ns=row["sync_ns"])
        if not i:
            require(all("source" not in m for m in model["model_reads"]), "native reference used media")
            case.update(statistics=None, null_reason="no_media_session")
        else:
            case.update(statistics=media(d, row, model, plan["jobs"][i-1], batch["identities"]))
        cases.append(case)
    return dict(schema="gpu_ra_online_statistics_v1", case_count=len(cases), cases=cases,
                identities=batch["identities"], units=dict(time="target ps, host ns", bytes="B",
                bandwidth="decimal GB/s excluding drain tails", peaks="MSHR and outstanding per session, MOCS per phase",
                repeated="difference in senses minus unique sensed page versions across the session"))


def phase_csv(results):
    """One row for each measured media phase. Native has no media session."""
    table = io.StringIO(newline="")
    writer = None
    for case in results["cases"]:
        stats = case["statistics"]
        if stats is None:
            continue
        for phase in stats["phases"]:
            row = dict(case_id=case["case_id"], data_mode=case["data_mode"], **phase)
            for key in ("per_channel_reads", "per_channel_mocs_peak"):
                row[key] = json.dumps(row[key], separators=(",", ":"))
            if writer is None:
                writer = csv.DictWriter(table, fieldnames=row.keys(), lineterminator="\n")
                writer.writeheader()
            writer.writerow(row)
    return table.getvalue()
