"""Run with a built CLI. No third-party modules required."""
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve())


def run(*args, fail=False):
    p = subprocess.run([cli, *args], cwd=root, capture_output=True, text=True)
    assert (p.returncode != 0) == fail, (args, p.stdout, p.stderr)
    return p.stdout


def stats(*args):
    run("input.txt", "--config", "test.ini", "--stats-json", "s.json", *args)
    return json.loads((root / "s.json").read_text())


with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
    root = Path(tmp)
    r2 = Path(__file__).resolve().parents[1] / "configs" / "R2.ini"
    assert run("--bandwidth") == run("--bandwidth", "--config", str(r2))
    catalog = run("--list-config").splitlines()
    assert catalog == run("--list-config", "--config", str(r2)).splitlines()
    values = dict(line.split("\t")[1].split("=", 1) for line in catalog)
    assert values["device.selected.mocs_selected"] == "8192"
    assert values["execution.media_timing.sense_ps"] == "2000000"
    (root / "partial.ini").write_text("[host]\nsend_policy=fcfs\n")
    partial = run("--list-config", "--config", "partial.ini")
    assert "device.geometry.host_channels=2\t" in partial
    assert len(catalog) == len({s.split("\t")[1].split("=")[0] for s in catalog})
    for kind, key in [("microarchitecture", "mode"), ("parameter", "bandwidth_bytes_per_second"),
                      ("policy", "scheduler")]:
        lines = run("--list-config", "--kind", kind).splitlines()
        assert all(s.startswith(kind + "\t") for s in lines)
        assert any("execution.core_data_link." + key + "=" in s for s in lines)
    run("--list-config", "--kind", "invalid", fail=True)
    run("--bandwidth", "--set", "execution.ucie.accounting=unknown", fail=True)
    run("--bandwidth", "--set", "output.bandwidth_begin_ps=4", "--set", "output.bandwidth_end_ps=4", fail=True)
    (root / "test.ini").write_text("""[device]
ucie_speed_grade=3
[device.geometry]
host_channels=1
[execution.core_data_link]
mode=shared_link
bandwidth_bytes_per_second=128000000000
[execution.tsv]
mode=grouped
scope=command_and_data
[execution.core_command_link]
mode=shared_link
sense_occupancy_ps=16000
[execution.core_link]
organization=shared
[execution.ecc]
mode=engine_pool
latency_ps=100000
initiation_interval_ps=32000
[execution.sram]
mode=separate
read_bandwidth_bytes_per_second=64000000000
write_bandwidth_bytes_per_second=64000000000
""")
    (root / "input.txt").write_text("""HBF_EVENTLAB_WORKLOAD 1
WRITE 1 0 4096 content=1
WRITE 2 4096 4096 content=1
WRITE 3 8192 4096 content=1
READ 4 0 4096 after=1,2,3 expect=1
""")
    opts = ("--config", "test.ini")
    report = run("--bandwidth", *opts)
    assert report == run(*opts, "--bandwidth")
    assert "read_response_ps=426" in report
    assert "command_plus_data 85.333" in report
    assert "ecc_decode 128 " in report
    mode = ("--set", "execution.ucie.accounting=effective_payload")
    assert "read_response_ps=341" in run("--bandwidth", *opts, *mode)
    assert "read_request_ps=86" in run("--bandwidth", *opts, *mode)
    baseline = stats("--dump-config", "effective.ini", "--stats-events", "legacy.jsonl")
    assert report == run("--bandwidth", "--config", "effective.ini")
    assert baseline == stats("--set", "execution.ucie.accounting=legacy_additive",
                             "--stats-events", "explicit.jsonl")
    assert (root / "legacy.jsonl").read_bytes() == (root / "explicit.jsonl").read_bytes()
    updated = stats(*mode)
    assert updated["at"] < baseline["at"]
    b = baseline["summary"]["bandwidth"]
    assert b["bytes"] == updated["summary"]["bandwidth"]["bytes"]
    for key in ("host_read", "ucie_read_payload", "sense", "core_data", "tsv_data", "ecc_decode", "sram_fill"):
        assert b["bytes"][key] == 4096, (key, b)
    for key in ("host_write", "ucie_write_payload", "program"):
        assert b["bytes"][key] == 3 * 4096
    assert b["bytes"]["sram_read"] == 63 * 64
    assert b["sense_per_host_read"] == b["sense_per_unique_page"] == 1
    assert math.isclose(b["GBps"]["sense"], 4096000 / baseline["at"])
    assert math.isclose(b["busy_fraction"]["tsv"], 48000 / baseline["at"])
    cut = baseline["at"] - 2000
    first = stats("--set", f"output.bandwidth_end_ps={cut}")["summary"]["bandwidth_window"]
    last = stats("--set", f"output.bandwidth_begin_ps={cut}")["summary"]["bandwidth_window"]
    for k, count in b["bytes"].items():
        assert first["bytes"][k] + last["bytes"][k] == count
    assert last["bytes"]["host_read"] == 4096 and last["sense_per_unique_page"] is None
    assert not stats("--set", "output.bandwidth_begin_ps=999999999")["summary"]["bandwidth_window"]
    separate = stats("--set", "execution.core_link.organization=separate")["summary"]["bandwidth"]
    assert math.isclose(separate["busy_fraction"]["tsv_data"], 32000 / separate["duration_ps"])
    assert math.isclose(separate["busy_fraction"]["tsv_command"], 16000 / separate["duration_ps"])
    # Differential throughput cancels initialization and fixed propagation delay.
    (root / "test.ini").write_text("[device]\nucie_speed_grade=3\n[device.geometry]\nhost_channels=1\n")
    for overrides, service in [((), 426), (mode, 341)]:
        times = []
        for n in [1024, 2048]:
            (root / "input.txt").write_text("HBF_EVENTLAB_WORKLOAD 1\nWRITE 1 0 4096 content=1\n" +
                "".join(f"READ {i+2} 0 64 after=1 expect=1\n" for i in range(n)))
            hot = stats(*overrides)
            assert hot["summary"]["bandwidth"]["bytes"]["sense"] == 0
            times.append(hot["at"])
        assert times[1] - times[0] == 1024 * service
    trace = root / "bridge.csv"
    trace.write_text("event,id,source,tick_ps,address,bytes,write\n"
                     "INGRESS,1,0,10,0,32,0\nCOMPLETED,1,0,15,0,32,0\nRETURNED,1,0,20,0,32,0\n")
    tool = Path(__file__).resolve().parents[1] / "experiments/simulated_gpu/bandwidth.py"
    gpu = json.loads(subprocess.check_output([sys.executable, tool, trace, "--begin-ps", "10",
                                             "--end-ps", "20", "--useful-bytes", "16"]))
    assert gpu["bytes"] == {"gpu_read": 32, "gpu_write": 0, "application": 16}
    assert gpu["GBps"]["gpu_read"] == 3200
    print("legacy / effective (ps)", baseline["at"], updated["at"], b)
