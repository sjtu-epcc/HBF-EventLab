"""Record resolved logical read cohorts and replay their model-selected completions."""
import argparse
import json
from pathlib import Path
import re
from source_session import Session, TIME, identity, js_hash, put, resolved_config, run_schedule, sha

FORMAT = "model_selected_logical_v2"
LOGICAL_FIELDS = ("origin_ps", "target_elapsed_ps", "parents", "selections", "per_channel_reads",
                  "backend_read_bytes", "unique_sensed_page_versions", "cache_hits", "pending_parents", "pending_dlus")
OVERRIDES = {"effective_ini", "eventlab_ini", "eventlab_ini_text", "gpu_remap", "gpu_mshrs",
             "gpu_max_outstanding", "issue_limit", "gpu_issue_width", "gpu_merge_reads", "gpu_read_window_ps",
             "gpu_cycle_ps", "gpu_request_bytes", "sector_requests", "write_buffers", "write_deadline_ps"}


def comparable(logical):
    return {field: logical[field] for field in LOGICAL_FIELDS}


def record(library, config, image, steps, logical, profile, *, config_dir=None):
    config = resolved_config(library, config, config_dir)
    if (config["time"] != TIME or not config["record_selections"] or not config["observe_sources"]
            or config["workload"]["bytes"] != len(image)):
        raise ValueError("logical recording requires the bound image, logical time and complete selections")
    header = {"library_sha256": identity(library), "image_sha256": sha(image), "config": config,
              "steps": steps, "profile": profile, "format": FORMAT, "logical_sha256": js_hash(comparable(logical))}
    return {"header": header, "header_sha256": js_hash(header), "logical": logical}


def replay(action, record, library, image, out, override=None, *, override_dir=None):
    h = record["header"]
    if (h["format"] not in (FORMAT, "model_selected_logical_v1") or js_hash(h) != record["header_sha256"]
            or not re.fullmatch("[0-9a-f]{64}", h["library_sha256"]) or sha(image) != h["image_sha256"]):
        raise ValueError("record format, integrity or image mismatch")
    reference = comparable(record["logical"])
    if h["format"] == FORMAT and h.get("logical_sha256") != js_hash(reference):
        raise ValueError("semantic replay mismatch: logical reference digest")
    if action not in ("verify", "simulate") or (action == "verify") != (override is None):
        raise ValueError("verify binds the original configuration; simulate requires an override")
    base = h["config"]
    if "effective_ini" not in base or resolved_config(library, base) != base:
        raise ValueError("record lacks a canonical resolved configuration; legacy implicit defaults are unsupported")
    if (base["time"] != TIME or not base["record_selections"] or not base["observe_sources"]
            or base["workload"]["bytes"] != len(image)):
        raise ValueError("unsupported logical time, observation or workload contract")
    config = dict(base)
    if override is not None:
        if not isinstance(override, dict) or set(override) - OVERRIDES:
            raise ValueError("unsupported counterfactual override")
        if "eventlab_ini" in override or "eventlab_ini_text" in override:
            del config["effective_ini"]
        if "issue_limit" in override or "gpu_max_outstanding" in override:
            del config["issue_limit"], config["gpu_max_outstanding"]
        config.update(override)
        config = resolved_config(library, config, override_dir)
        if config == base:
            raise ValueError("counterfactual has unchanged effective configuration")
    out = Path(out)
    out.mkdir(parents=True, exist_ok=False)
    put(out / "session.json", {**config, "data_mode": "timing_only"})
    with Session(library, out / "session.json", image) as session:
        logical = run_schedule(session, h["steps"])
        statistics = session.stats()["media_statistics"]
    if action == "verify" and comparable(logical) != reference:
        raise ValueError("semantic replay mismatch")
    result = {"status": "passed", "action": action, "source_header_sha256": record["header_sha256"],
              "producer_library_sha256": h["library_sha256"], "replay_library_sha256": identity(library),
              "effective_config_sha256": js_hash(config), "effective_config": config, "logical": logical,
              "arrival_source": TIME["arrival_source"], "execution": "symbolic_selected_image",
              "media_statistics": statistics}
    put(out / "result.json", result)
    return result


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("action", choices=["verify", "simulate"])
    for key in ("record", "library", "image", "out"):
        p.add_argument("--"+key, type=Path, required=True)
    p.add_argument("--override", type=Path)
    a = p.parse_args()
    replay(a.action, json.loads(a.record.read_text(encoding="utf-8")), a.library, a.image.read_bytes(), a.out,
           json.loads(a.override.read_text(encoding="utf-8")) if a.override else None,
           override_dir=a.override.parent if a.override else None)
    print(json.dumps({"status": "passed", "action": a.action, "result": str(a.out / "result.json")}))
