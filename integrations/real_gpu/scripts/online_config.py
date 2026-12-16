"""Public, stateless profile expansion for the fixed Qwen projection."""
import configparser
import csv
import hashlib
import io
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
DEFAULT = ROOT / "configs/online-read.json"
BASE = ROOT.parents[1] / "experiments/simulated_gpu/gpt2/config/gpt2-eventlab-device.ini"
CATALOG = ROOT / "configs/online-profiles.csv"
MODES = ("timing_only", "ram_store", "ssd_store")
CHANNEL_BYTES = 33554432
# Field order is the immutable 111-row template catalogue, including its aliases.
COLUMNS = (
    "id", "family", "address.interleave_bytes", "host.write_mode", "total_banks",
    "execution.bank_cache.pages_per_bank", "gpu_remap", "gpu_mshrs", "gpu_max_outstanding",
    "device.capabilities.mocs_supported", "device.selected.mocs_selected",
    "execution.buffers.ingress_entries", "execution.buffers.ingress_payload_bytes",
    "execution.buffers.egress_entries", "execution.buffers.egress_payload_bytes",
    "execution.read_dispatch.wait_ps", "execution.read_dispatch.threshold",
    "device.geometry.banks_per_die", "device.geometry.blocks_per_bank", "source", "canonical",
)
with CATALOG.open(encoding="utf-8", newline="") as stream:
    PROFILES = {r["id"]: r for r in csv.DictReader(stream, fieldnames=COLUMNS)}
if len(PROFILES) != 111 or len({r["canonical"] for r in PROFILES.values()}) != 109:
    raise ValueError("incomplete online profile catalogue")

CONTROLLER = {"gpu_cycle_ps", "gpu_issue_width", "gpu_max_outstanding", "gpu_mshrs",
              "gpu_remap", "gpu_read_window_ps", "gpu_merge_reads", "write_buffers"}
MEDIA = {s for s in COLUMNS if "." in s} - {"device.capabilities.mocs_supported"}
ZERO_OK = {"execution.read_dispatch.wait_ps", "execution.read_dispatch.threshold", "gpu_read_window_ps"}
BOUNDS = {"gpu_mshrs": (2, 4096), "gpu_max_outstanding": (1, 4096), "gpu_issue_width": (1, 32),
          "execution.buffers.ingress_payload_bytes": (4096, 2**64-1),
          "execution.buffers.egress_payload_bytes": (64, 2**64-1)}
ENUM = {"gpu_remap": {"identity", "c10", "c11", "c12", "c10_b11", "channel_xor22"},
        "host.write_mode": {"burst4096", "fragment64"}}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def unique(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, "repeated key " + key)
        result[key] = value
    return result


def normalize_limit(fields):
    return unique(("gpu_max_outstanding" if k == "issue_limit" else k, v) for k, v in fields.items())


def value_for(key, value):
    if key in ENUM:
        require(isinstance(value, str) and value in ENUM[key], "unknown " + key)
        return value
    if key in ("gpu_merge_reads", "keep_replay"):
        require(type(value) is bool, key + " must be boolean")
        return value
    require(type(value) is int or (isinstance(value, str) and value.isascii() and value.isdigit()),
            key + " must be an integer")
    low, high = BOUNDS.get(key, (int(key not in ZERO_OK), 2**64-1))
    n = int(value)
    require(low <= n <= high, key + " outside supported range")
    return n


def ini_sections(path):
    parser = configparser.ConfigParser(interpolation=None, delimiters=("=",))
    try:
        parser.read_string(path.read_text(encoding="utf-8-sig"), source=str(path))
    except configparser.Error as error:
        raise ValueError(str(error)) from error
    require(not parser.defaults() and parser.sections(), "empty INI or DEFAULT values")
    sections = {}
    for section in parser.sections():
        options = dict(parser[section])
        require(options, "empty INI section " + section)
        for key, value in options.items():
            if key in ("keep_replay", "gpu_merge_reads"):
                require(value.lower() in ("true", "false"), key + " requires true or false")
                options[key] = value.lower() == "true"
        sections[section] = options
    return sections


def media_options(sections):
    return unique((section + "." + key, value) for section, items in sections.items()
                  for key, value in items.items())


def ini_jobs(path):
    sections = ini_sections(path)
    spec = {"output": sections.pop("output", {}), "controller": sections.pop("controller", {}), "jobs": []}
    common = media_options({s: v for s, v in sections.items() if not s.startswith("job.")})
    require(common.keys() <= MEDIA, "unsupported INI section or media option: " + str(sorted(common.keys()-MEDIA)))
    for section, fields in sections.items():
        if not section.startswith("job."):
            continue
        require("profile" in fields and "data_mode" in fields, section + " requires profile and data_mode")
        job = {"name": section[4:], "from": fields.pop("profile"), "mode": fields.pop("data_mode")}
        if "ini" in fields:
            job["ini"] = fields.pop("ini")
        job["overrides"] = unique([*common.items(), *fields.items()])
        spec["jobs"].append(job)
    return spec


def validate(row, overrides):
    stripe = row["address.interleave_bytes"]
    require(64 <= stripe <= CHANNEL_BYTES and stripe & (stripe - 1) == 0,
            "interleave_bytes must be a power of two from 64 through 33554432")
    require(stripe >= 4096 or row["host.write_mode"] == "fragment64",
            "sub-page interleave requires host.write_mode=fragment64")
    require(row["gpu_remap"] != "channel_xor22" or stripe < 2**22,
            "channel_xor22 requires interleave_bytes below 4194304")
    require(row["device.selected.mocs_selected"] <= row["device.capabilities.mocs_supported"],
            "selected MOCS exceeds device support")
    banks, blocks = "device.geometry.banks_per_die", "device.geometry.blocks_per_bank"
    require(row[banks] in (8, 16, 32), "banks_per_die must be 8, 16 or 32 for this projection")
    if banks in overrides and blocks not in overrides:
        row[blocks] = 256 // row[banks]
    require(row[banks] * row[blocks] == 256, "banks_per_die * blocks_per_bank must remain 256")


def read_jobs(path):
    spec = (ini_jobs(path) if path.suffix.lower() == ".ini" else
            json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=unique))
    require(isinstance(spec, dict) and spec.keys() <= {"controller", "jobs", "output"}, "unknown job list field")
    require(isinstance(spec.get("jobs"), list) and spec["jobs"], "nonempty jobs required")
    output = spec.setdefault("output", {})
    require(isinstance(output, dict) and output.keys() <= {"keep_replay"}, "unknown output key")
    value_for("keep_replay", output.setdefault("keep_replay", True))
    control = spec.setdefault("controller", {})
    require(isinstance(control, dict), "controller must be an object")
    control = normalize_limit(control)
    require(control.keys() <= CONTROLLER, "unknown controller key")
    inputs, rows = [path.resolve()], {}
    for job in spec["jobs"]:
        require(isinstance(job, dict) and {"name", "from", "mode"} <= job.keys() <=
                {"name", "from", "mode", "overrides", "ini"}, "incorrect job fields")
        name, base = job["name"], job["from"]
        require(isinstance(name, str) and name.isidentifier() and name not in rows and
                name not in PROFILES and name != "native", "invalid, reserved or duplicate job name")
        require(isinstance(base, str) and base in PROFILES, "unknown profile")
        require(job["mode"] in MODES, "use timing_only, ram_store or ssd_store")
        over = job.get("overrides", {})
        require(isinstance(over, dict), "overrides must be an object")
        if "ini" in job:
            require(isinstance(job["ini"], str) and job["ini"], "invalid media INI path")
            file = (path.parent / job["ini"]).resolve()
            if file not in inputs:
                inputs.append(file)
            over = unique([*over.items(), *media_options(ini_sections(file)).items()])
        over = normalize_limit(over)
        unknown = over.keys() - MEDIA - CONTROLLER
        require(not unknown, "unsupported job override: " + str(sorted(unknown)))
        overrides = unique([*over.items(), *control.items()])
        fields = {k: v for k, v in PROFILES[base].items() if "." in k or k in CONTROLLER}
        row = {k: value_for(k, v) for k, v in (fields | overrides).items()}
        try:
            validate(row, overrides)
        except ValueError as error:
            raise ValueError(f"{name}: {error}") from error
        rows[name] = row
    return spec, rows, inputs


def make_session(cfg, row, mode, directory):
    ini = configparser.ConfigParser(interpolation=None)
    ini.read_string(BASE.read_text(encoding="utf-8"))
    for section, pairs in cfg["base"].items():
        if section not in ini:
            ini.add_section(section)
        ini[section].update({k: str(v) for k, v in pairs.items()})
    session = dict(cfg["controller"], **cfg["window"], protocol="live19", data_mode=mode)
    for key, value in row.items():
        if key in CONTROLLER:
            session[key] = value
        else:
            section, option = key.rsplit(".", 1)
            ini[section][option] = str(value)
    buf = io.StringIO()
    ini.write(buf, space_around_delimiters=False)
    session["effective_ini"] = buf.getvalue()
    if mode in ("ram_store", "ssd_store"):
        session["store_path"] = str(directory / "store")
    return session


def checkcfg(session, result):
    for key in (CONTROLLER | {"data_mode", "sector_requests"}) & session.keys():
        require(session[key] == result[key], "controller readback mismatch: " + key)
    expected = configparser.ConfigParser(interpolation=None)
    actual = configparser.ConfigParser(interpolation=None, strict=False)
    expected.read_string(session["effective_ini"])
    actual.read_string(result["header"])
    for section in ("address", "execution.buffers", "execution.bank_cache", "execution.read_dispatch",
                    "execution.nand_scheduler", "device.geometry", "device.selected", "device.capabilities", "host"):
        for k, v in expected[section].items():
            if k in ("zone_size_dlus", "read_burst", "write_burst", "max_logical_fragments", "read_hint_mode", "send_policy"):
                continue  # auto-resolved or serialized differently by EventLab
            require(actual[section][k] == v, "EventLab readback mismatch: " + section + "." + k)
    require(result["max_mshrs"] <= session["gpu_mshrs"] and
            result["max_outstanding"] <= session["gpu_max_outstanding"], "controller limit exceeded")
    require(max(result["per_channel_mocs_peak"]) <= expected.getint("device.selected", "mocs_selected"),
            "MOCS limit exceeded")


def prepare(path, config, library=None, out=Path(".")):
    spec, rows, inputs = read_jobs(path)
    cfg = json.loads(config.read_bytes(), object_pairs_hook=unique)["parameters"]
    fixed = json.loads(DEFAULT.read_bytes())["parameters"]
    require(cfg == fixed, "use the fixed online model contract; set experimental options in the job file")
    inputs = list(dict.fromkeys([*inputs, config.resolve(), CATALOG, BASE]))
    plans, sessions = [], {}
    if library is not None:
        sys.path.insert(0, str(ROOT / "src/runtime"))
        from source_session import resolved_config
    for job in spec["jobs"]:
        name, mode = job["name"], job["mode"]
        row = rows[name]
        session = make_session(cfg, row, mode, out / name)
        if library is not None:
            effective = resolved_config(library, dict(session, ticket_limit=session["parents"]))
            for key in (CONTROLLER | {"data_mode", "sector_requests"}) & session.keys():
                require(effective[key] == session[key], "native configuration mismatch: " + key)
            for key in ("write_buffers", "write_deadline_ps", "gpu_request_bytes"):
                session[key] = effective[key]
            # Keep the complete normalized INI for reporting. The model parses the original expansion.
            ini_hash = hashlib.sha256(effective["effective_ini"].encode()).hexdigest()
        else:
            ini_hash = None
        sessions[name] = session
        banks = 16 * 4 * row["device.geometry.banks_per_die"]
        pages = row["execution.bank_cache.pages_per_bank"]
        plans.append(dict(name=name, base=job["from"], data_mode=mode, host_channels=16,
                          interleave_bytes=row["address.interleave_bytes"], write_mode=row["host.write_mode"],
                          pages_per_bank=pages, total_banks=banks, total_cache_bytes=banks * pages * 4096,
                          mocs_selected=row["device.selected.mocs_selected"], effective_ini_sha256=ini_hash,
                          media={k: v for k, v in row.items() if "." in k},
                          **{k: session[k] for k in sorted(CONTROLLER) if k in session}))
    keep = spec["output"]["keep_replay"]
    plan = dict(validation="native_config" if library is not None else "schema",
                inputs=list(map(str, inputs)), jobs=plans, output=dict(keep_replay=keep,
                standalone="keep" if keep else "compact", registered="keep" if keep else "await_approval"))
    return cfg, spec, rows, sessions, plan
