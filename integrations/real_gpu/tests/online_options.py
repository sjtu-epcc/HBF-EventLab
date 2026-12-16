"""Small configuration and synthetic file-lifecycle tests. No GPU, weights or experiment data."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "reproduction")]
from online_config import DEFAULT, prepare, read_jobs
from online_retention import candidates, finalize, registered
from online_statistics import check_store

EX = ROOT / "examples/online-read"
SINGLE = "[job.one]\nprofile=A07\ndata_mode=timing_only\n"


class Options(unittest.TestCase):
    def parse(self, text):
        with TemporaryDirectory() as tmp:
            file = Path(tmp) / "options.ini"
            file.write_text(text, encoding="utf-8")
            return read_jobs(file)

    def test_equivalent_inputs_and_repeatable(self):
        one = prepare(EX / "projection.ini", DEFAULT)
        two = prepare(EX / "resident.json", DEFAULT)
        self.assertEqual(one[3], two[3])
        self.assertEqual(one, prepare(EX / "projection.ini", DEFAULT))
        self.assertTrue(two[1]["output"]["keep_replay"])
        plan = prepare(EX / "interleave.json", DEFAULT)[4]
        self.assertEqual([j["interleave_bytes"] for j in plan["jobs"]], [4096, 131072])

    def test_edges_and_auto_geometry(self):
        plan = prepare(EX / "edges.ini", DEFAULT)[4]
        self.assertEqual([j["total_cache_bytes"] for j in plan["jobs"]], [8388608, 8388608])
        self.assertEqual([j["interleave_bytes"] for j in plan["jobs"]], [64, 33554432])
        self.assertEqual(plan["jobs"][0]["media"]["device.geometry.blocks_per_bank"], 32)
        compact = prepare(EX / "compact.ini", DEFAULT)[4]
        self.assertFalse(compact["output"]["keep_replay"])
        self.assertEqual(compact["jobs"][0]["media"]["execution.read_dispatch.threshold"], 0)

    def test_controllers(self):
        cfg = self.parse("[controller]\ngpu_merge_reads=false\ngpu_mshrs=2\ngpu_issue_width=32\n"
                         "gpu_max_outstanding=4096\ngpu_read_window_ps=99\n" + SINGLE)
        self.assertIs(cfg[1]["one"]["gpu_merge_reads"], False)
        self.assertEqual(cfg[1]["one"]["gpu_read_window_ps"], 99)
        self.assertEqual(cfg[1]["one"]["gpu_mshrs"], 2)

    def test_rejected_options(self):
        for extra in ("gpu_mshrs=1", "gpu_mshrs=4097", "gpu_mshrs=true", "gpu_max_outstanding=0",
                      "gpu_issue_width=33", "gpu_merge_reads=1", "gpu_read_window_ps=-1",
                      "gpu_remap=channel_xor22\naddress.interleave_bytes=4194304",
                      "address.interleave_bytes=64", "address.interleave_bytes=96",
                      "address.interleave_bytes=67108864", "execution.bank_cache.pages_per_bank=0",
                      "device.geometry.banks_per_die=8\ndevice.geometry.blocks_per_bank=16",
                      "device.selected.mocs_selected=1025", "device.geometry.host_channels=2",
                      "execution.buffers.egress_payload_bytes=63", "execution.buffers.ingress_payload_bytes=64",
                      "gpu_mshrs=4\ngpu_mshrs=8", "gpu_mshrs=2\n[controller]\ngpu_mshrs=2",
                      "gpu_remap=unknown", "[output]\nkeep_replay=off", "[output]\nreplay=false",
                      "unused=0", "[job.two]\nprofile=A01", "[job.native]\nprofile=A01\ndata_mode=ssd_store"):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                self.parse(SINGLE + extra + "\n")

    def test_limit_alias_and_policy(self):
        self.assertEqual(self.parse(SINGLE + "issue_limit=5\n")[1]["one"]["gpu_max_outstanding"], 5)
        with self.assertRaises(ValueError):
            self.parse(SINGLE + "issue_limit=5\n[controller]\ngpu_max_outstanding=4\n")
        plan = prepare(EX / "compact.ini", DEFAULT)[4]["output"]
        self.assertEqual((plan["standalone"], plan["registered"]), ("compact", "await_approval"))

    def test_nested_paths_and_duplicate_overrides(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "media.ini").write_text("[address]\ninterleave_bytes=8192\n")
            file = root / "job.ini"
            file.write_text(SINGLE + "ini=media.ini\n")
            self.assertEqual(read_jobs(file)[1]["one"]["address.interleave_bytes"], 8192)
            file.write_text(SINGLE + "ini=media.ini\naddress.interleave_bytes=8192\n")
            with self.assertRaises(ValueError):
                read_jobs(file)

    def test_json_output_policy(self):
        with TemporaryDirectory() as tmp:
            file = Path(tmp) / "job.json"
            spec = json.loads((EX / "resident.json").read_bytes())
            spec["output"] = {"keep_replay": False}
            file.write_text(json.dumps(spec))
            self.assertIs(read_jobs(file)[0]["output"]["keep_replay"], False)
            spec["output"]["keep_replay"] = "false"
            file.write_text(json.dumps(spec))
            with self.assertRaises(ValueError):
                read_jobs(file)

    def test_catalogue_and_guard(self):
        matrix = ROOT / "experiments/gpu-gate-matrix-001/matrix.csv"
        guard = ROOT / "experiments/platform-da-source-001/gpu_region.py"
        catalogue = (ROOT / "configs/online-profiles.csv").read_bytes()
        self.assertEqual(hashlib.sha256(catalogue).hexdigest(),
                         "553168ab1575185eeab859d8211f048981ae77d59587a534a6998f0bb2cd54a2")
        if matrix.exists():
            self.assertEqual(catalogue, matrix.read_bytes())
            self.assertEqual((ROOT / "scripts/online_guard.py").read_text().split("def gpu_free")[1].strip(),
                             guard.read_text().split("def gpu_free")[1].split("def main")[0].strip())


class Scratch(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.req = {"output": {"keep_replay": False}, "jobs": [
            {"name": "a", "mode": "ram_store"}, {"name": "b", "mode": "ssd_store"}]}
        self.paths = [self.root / name for name in candidates(self.req["jobs"])]
        for file in self.paths:
            file.parent.mkdir(exist_ok=True, parents=True)
            file.write_bytes(b"fixture")
        self.results = {"schema": "gpu_ra_online_statistics_v1", "cases": [
            {"case_id": "native", "data_mode": "native", "statistics": None},
            *[{"case_id": j["name"], "data_mode": j["mode"], "statistics": {"replay_delta_ps": 0}}
              for j in self.req["jobs"]]]}
        self.persist()
        self.saved = ["a/logits-0.f32", "a/kv-0.bin", "a/consumer-1.bin", "gate.fp16", "a/observed/0/other.u64",
                      "b/store", "b/effective.ini", "b/record.json", "b/session.json"]
        for name in self.saved:
            (self.root / name).write_bytes(b"reference")

    def persist(self):
        (self.root / "results.json").write_text(json.dumps(self.results))
        (self.root / "summary.json").write_text(json.dumps({"requested": self.req}))

    def finish(self):
        return finalize(self.root, self.req, self.results)

    def test_standalone_only_exact_files(self):
        with patch.dict(os.environ, {}, clear=True):
            receipt = self.finish()
        self.assertEqual(receipt["policy"], "compact")
        self.assertEqual(receipt["removed_bytes"], 39*7)
        self.assertFalse(receipt["full_trace_available"])
        self.assertTrue(all(not x.exists() for x in self.paths))
        for name in self.saved:
            self.assertEqual((self.root / name).read_bytes(), b"reference")
        plan = json.loads((self.root / "intermediates.json").read_bytes())
        journal = [json.loads(s) for s in (self.root / "cleanup.jsonl").read_text().splitlines()]
        self.assertEqual(plan["entries"], journal)
        with self.assertRaises(ValueError):
            self.finish()

    def test_keep(self):
        self.req["output"]["keep_replay"] = True
        self.persist()
        self.assertEqual(self.finish()["policy"], "keep")
        self.assertTrue(all(x.exists() for x in self.paths))

    def test_managed_defers_even_if_false(self):
        with patch.dict(os.environ, {"GPU_RA_RUN_RECORD": "fixture"}):
            self.assertEqual(self.finish()["policy"], "await_approval")
        self.assertTrue(all(x.exists() for x in self.paths))
        with patch.dict(os.environ, {}, clear=True):
            self.assertFalse(registered(self.root / "runs/demo"))
            self.assertTrue(registered(self.root / "runs/id/name/data"))
            (self.root / "run.json").write_text("{}")
            self.assertTrue(registered(self.root))

    def test_incomplete_run(self):
        self.results["cases"][-1]["statistics"]["replay_delta_ps"] = 1
        self.persist()
        with self.assertRaises(ValueError):
            self.finish()
        self.assertTrue(all(x.exists() for x in self.paths))

    def test_missing_last_file_before_cleanup(self):
        self.paths[-1].unlink()
        with self.assertRaises(FileNotFoundError):
            self.finish()
        self.assertTrue(all(x.exists() for x in self.paths[:-1]))

    def test_hardlink_rejected(self):
        (self.root / "duplicate").hardlink_to(self.paths[-1])
        with self.assertRaises(ValueError):
            self.finish()
        self.assertTrue(all(x.exists() for x in self.paths))

    @unittest.skipIf(os.name == "nt", "unprivileged Windows symbolic links are optional")
    def test_redirect_rejected(self):
        self.paths[-1].unlink()
        self.paths[-1].symlink_to(self.root / "gate.fp16")
        with self.assertRaises(ValueError):
            self.finish()
        self.assertTrue(all(x.exists() for x in self.paths))
        self.assertEqual((self.root / "gate.fp16").read_bytes(), b"reference")

    def test_partial_io_ledger(self):
        (self.root / "store.io.tsv").write_text("event\n")
        with self.assertRaises(ValueError):
            check_store(self.root, "ram_store", 4096, 4096)

    def test_store_lifecycle(self):
        ledger = self.root / "store.io.tsv"
        (self.root / "store").write_bytes(bytes(4096))
        rows = ["session job job_slot event action region extent generation offset expected_bytes actual_bytes status system_error"]
        for job, action in enumerate(("write", "read"), start=1):
            for event in ("submit", "complete", "terminal"):
                actual = 0 if event == "submit" else 4096
                rows.append(f"1 {job} 0 {event} {action} Nand 2 1 8192 4096 {actual} Ok 0")
        def save(lines):
            ledger.write_text("\n".join(lines).replace(" ", "\t") + "\n")
        save(rows)
        self.assertEqual(check_store(self.root, "ssd_store", 4096, 4096), {"read": 4096, "write": 4096})
        for bad in (rows[:-1], rows + rows[-1:], rows[:-2] + rows[-1:], rows[:-1] + [rows[-1].replace("8192", "0")]):
            save(bad)
            with self.assertRaises(ValueError):
                check_store(self.root, "ssd_store", 4096, 4096)


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--out", type=Path)
    a = p.parse_args()
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if a.out:
        a.out.mkdir()
        (a.out / "tests.json").write_text(json.dumps(dict(tests=result.testsRun, skipped=len(result.skipped),
            failures=len(result.failures), errors=len(result.errors)), indent=2) + "\n")
    sys.exit(0 if result.wasSuccessful() else 1)
