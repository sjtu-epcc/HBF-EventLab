"""Finalize only a new standalone output after validation. Registered runs are immutable here."""
import hashlib
import json
import os
from pathlib import Path
import stat


def registered(root):
    flags = ("GPU_RA_RUN_RECORD", "GPU_RA_RUN_DIR", "GPU_RA_EXPERIMENT_ID", "GPU_RA_RUN_ID",
             "GPU_RA_CODE_COMMIT", "GPU_RA_RESOURCE_ROOT")
    return any(k in os.environ for k in flags) or any(
        (p / "run.json").exists() or (p / "launch.ps1").exists()
        or (p.name == "data" and p.parent.parent.parent.name == "runs")
        for p in (root, *root.parents))


def candidates(jobs):
    for job in jobs:
        name, mode = job["name"], job["mode"]
        if not name.isidentifier() or name == "native" or mode not in ("timing_only", "ram_store", "ssd_store"):
            raise ValueError("invalid retention scope")
        for side in ("observed", "replay"):
            for phase in ("0", "1"):
                folder = Path(name) / side / phase
                for key in ("parents", "sectors", "sources", "device"):
                    yield folder / (key + ".u64")
                if side == "observed":
                    yield folder / "publication.u64"
        if mode != "timing_only":
            yield Path(name) / "store.io.tsv"
        if mode == "ram_store":
            yield Path(name) / "store.memory.tsv"


def fingerprint(root, relative):
    path = root / relative
    if path.resolve(strict=True) != path or not path.is_relative_to(root):
        raise ValueError("trace path redirected: " + str(relative))
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or not info.st_size:
        raise ValueError("expected a nonempty regular trace with exactly one link: " + str(relative))
    with path.open("rb") as stream:
        sha = hashlib.file_digest(stream, "sha256").hexdigest()
    return dict(path=relative.as_posix(), bytes=info.st_size, sha256=sha)


def write(path, value):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(value, stream, indent=2, ensure_ascii=False, allow_nan=False)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())


def finalize(root, request, results):
    """Called once, after every case, numerical check, replay, and ledger reconciliation passed."""
    if root != root.resolve(strict=True) or not root.is_dir():
        raise ValueError("invalid output root")
    if (root / "retention.json").exists() or (root / "intermediates.json").exists():
        raise ValueError("output already finalized")
    keep = request["output"]["keep_replay"]
    jobs = request["jobs"]
    managed = registered(root)
    if (type(keep) is not bool or not jobs or json.loads((root / "results.json").read_bytes()) != results or
            json.loads((root / "summary.json").read_bytes())["requested"] != request or
            results["schema"] != "gpu_ra_online_statistics_v1" or
            [(c["case_id"], c["data_mode"]) for c in results["cases"]] !=
            [("native", "native")] + [(j["name"], j["mode"]) for j in jobs] or
            any(c["statistics"]["replay_delta_ps"] != 0 for c in results["cases"][1:])):
        raise ValueError("missing or inconsistent checked results")
    paths = list(candidates(jobs))
    if len(set(paths)) != len(paths):
        raise ValueError("duplicate trace path")
    entries = [fingerprint(root, p) for p in paths]
    policy = "keep" if keep else ("await_approval" if managed else "compact")
    total = sum(row["bytes"] for row in entries)
    record = dict(schema="gpu_ra_online_retention_v1", registered=managed, keep_replay=keep,
                  policy=policy, files=len(entries), bytes=total, root=str(root))
    write(root / "intermediates.json", dict(record, entries=entries))
    removed = 0
    if policy == "compact":
        # Never recurse or follow glob patterns. An interrupted cleanup leaves its exact plan and journal.
        with (root / "cleanup.jsonl").open("x", encoding="utf-8") as log:
            for rel, entry in zip(paths, entries):
                if fingerprint(root, rel) != entry:
                    raise ValueError("intermediate changed during finalization: " + str(rel))
                (root / rel).unlink()
                removed += entry["bytes"]
                log.write(json.dumps(entry) + "\n")
                log.flush()
                os.fsync(log.fileno())
    receipt = dict(record, removed_bytes=removed, full_trace_available=not removed)
    write(root / "retention.json", receipt)
    return receipt
