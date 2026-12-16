"""A minimal bound-image record with native configuration defaults and two read cohorts."""
import argparse
import json
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parents[1] / "src/runtime"))
from source_session import Session, put, resolved_config, run_schedule
from source_replay import record

parser = argparse.ArgumentParser()
parser.add_argument("--library", type=Path, required=True)
parser.add_argument("--config", type=Path, default=here / "session.json")
parser.add_argument("--out", type=Path, required=True)
parser.add_argument("--data-mode", choices=("timing-only","timing_only","ram_store","ssd_store"),
                    help="override data_mode for this immutable example")
a = parser.parse_args()
a.out.mkdir(parents=True, exist_ok=False)
config = json.loads(a.config.read_text(encoding="utf-8"))
if a.data_mode:
    config["data_mode"] = a.data_mode.replace("-", "_")
effective = resolved_config(a.library, config, a.config.resolve().parent)
if config.get("store_path"):
    store_path = (a.config.parent / config["store_path"]).resolve()
else:
    store_path = (a.out / "image.store").resolve()
session_file = a.out / "session.json"
put(session_file, effective if effective["data_mode"]=="timing_only"
    else {**effective, "store_path": str(store_path)})
size = config["workload"]["bytes"]
base = config["workload"]["global_base"]
if size < 4224:
    raise ValueError("example cohorts require at least 4224 image bytes")
image = bytes(((i * 37) ^ (i >> 4) ^ (i >> 9)) & 255 for i in range(size))
(a.out / "image.bin").write_bytes(image)
steps = [{"compute_ps": 0, "reads": [[base+7, 19], [base+32, 17], [base+4090, 94]]},
         {"compute_ps": 7000, "reads": [[base, 32], [base+4096, 128]]}]


def check_payload(ticket, address, size, payload, completed):
    expected = b"" if effective["data_mode"] == "timing_only" else image[address-base:address-base+size]
    if payload != expected:
        raise ValueError(f"selected payload mismatch at address {address}, ticket {ticket}")


with Session(a.library, session_file, image) as session:
    logical = run_schedule(session, steps, check_payload)
    stats = session.stats()
    put(a.out / "stats.json", stats)
    capture = record(a.library, stats["resolved_config"], image, steps, logical, {"compute_ps": [0, 7000]})
put(a.out / "record.json", capture)
print(json.dumps({"status": "passed", "data_mode": effective["data_mode"],
                  "external_read_bytes": stats["data"]["external_read_bytes"], "parent_reads": len(logical["parents"]), "target_elapsed_ps": logical["target_elapsed_ps"]}))
