"""Replay the retained two-phase target on CPU without loading a model or changing evidence."""
import json
from pathlib import Path
import subprocess
import sys

from online_config import ROOT, require

sys.path.insert(0, str(ROOT / "reproduction"))
from online_statistics import EVENTS, digest, read


def verify(args):
    run, build, out = (p.resolve() for p in (args.run_dir, args.build, args.out))
    require(not out.is_relative_to(run) and not out.is_relative_to(ROOT), "use a new output outside the input and source")
    require(read(run / "retention.json")["full_trace_available"], "compact result has no full event stream")
    require(args.job.isidentifier() and args.job != "native", "expected a media job")
    folder = run / args.job
    require(folder.resolve() == folder, "redirected job directory")
    results = read(run / "results.json")
    case = next((c for c in results["cases"] if c["case_id"] == args.job), None)
    require(case and case["statistics"], "job is absent from results")
    record = read(folder / "record.json")
    ids = results["identities"]
    require(record["identities"] == ids == read(run / "identity.json") and
            record["session"] == read(folder / "session.json") and
            record["contract"] == "gpu_ra_live_gate_v1", "session or identity mismatch")
    image = run / "gate.fp16"
    cpu = build / "cpu18"
    require(digest(image) == ids["image"] and digest(cpu) == ids["cpu"], "image or replay executable mismatch")
    library = build / "libgpu-ra-source.so"
    keys = [v for k, v in ids["libs"].items() if Path(k).name == library.name]
    require(keys == [digest(library)], "replay library mismatch")
    phases = record["comparator_only"]
    expected = read(folder / "cpu.json")
    checked = read(folder / "checked.json")
    require(len(expected) == len(phases) == len(checked["phases"]) == 2 and checked["stamp"] == phases,
            "incomplete or altered target record")
    for i, phase in enumerate(phases):
        target = phase["target"]
        require(digest(folder / "observed" / str(i) / "publication.u64") ==
                checked["phases"][i]["publication_sha256"], "publication evidence changed")
        measured = case["statistics"]["phases"][i]
        require(measured["origin_ps"] == target["begin_ps"] and measured["completed_ps"] == target["completed_ps"]
                and measured["drain_tail_ps"] == target["end_ps"] - target["completed_ps"], "reported endpoints differ")
        require(expected[i] == dict(start=target["begin_ps"], last=target["completed_ps"],
                                    end=target["end_ps"], counts=target["per_channel_reads"]) and
                target["header"] == case["statistics"]["effective_ini"], "record endpoint mismatch")
        for kind in EVENTS:
            name = kind + ".u64"
            require(digest(folder / "observed" / str(i) / name) == phase["events"][kind] ==
                    digest(folder / "replay" / str(i) / name), "stored event mismatch: " + name)
    out.mkdir()
    actual = json.loads(subprocess.check_output([cpu, folder / "session.json", image, out]))
    require(actual == expected, "CPU replay endpoints or channel counts differ")
    for i, phase in enumerate(phases):
        for kind in EVENTS:
            require(digest(out / str(i) / (kind + ".u64")) == phase["events"][kind],
                    "CPU replay event mismatch: " + kind)
    result = dict(status="passed", job=args.job, phases=actual, event_files=2*len(EVENTS), replay_delta_ps=0)
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
