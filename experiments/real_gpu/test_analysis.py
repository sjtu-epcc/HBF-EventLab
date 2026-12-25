"""CPU-only checks for the comparison adapter and rejection of incomplete data."""

import tempfile
import unittest
from pathlib import Path

from analysis import aggregate, issue, locate
from lab import save
from micro import probe_check


class Tests(unittest.TestCase):
    def test_latency(self):
        # 2-wide, 1 ns, completion in the middle of a cycle.
        self.assertEqual(issue(1550, 0, 2), 1550)
        self.assertEqual(issue(1550, 0, 3), 2550)
        self.assertEqual(issue(1550, 1, 3, limit=2), 4550)
        self.assertEqual(issue(1550, 0, 4, parent=2, span=1), 4550)

    def test_parent_dependency(self):
        # 32 roots with 16 sectors each. One outstanding group of 128
        # finishes before the fifth group can take its slots.
        self.assertEqual(issue(15000583, 0, 512, parent=16), 4 * 15001000 + 64000 - 417)
        self.assertEqual(
            issue(15000583, 0, 98304, parent=16), 768 * 15001000 + 64000 - 417
        )

    def test_no_partial_statistics(self):
        rows = [{"k": "x", "rep": i, "value": i} for i in range(1, 6)]
        self.assertEqual(aggregate(rows, ["k"])[0]["value_iqr"], 2)
        with self.assertRaises(AssertionError):
            aggregate(rows[:4], ["k"])
        with self.assertRaises(AssertionError):
            aggregate(rows[:4] + [rows[2]], ["k"])

    def test_failed_process(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            d = root / "p/try"
            d.mkdir(parents=True)
            save(d.parent / "done.json", {"attempt": "try"})
            save(d / "status.json", {"exit": 75})
            with self.assertRaises(AssertionError):
                locate(root, "p")

    def test_reject_early_consumer(self):
        with tempfile.TemporaryDirectory() as t:
            d = Path(t)
            save(d / "input.json", {"mode": "integration", "blocks": 1, "size": 64})
            save(d / "probe.json", {"core_ns": 15, "bytes": 64, "parents": 0})
            (d / "gate.csv").write_text(
                "cta,post_host_ns,release_host_ns,seen,start_gpu_ns,computed_gpu_ns,"
                "acquire_gpu_ns,consume_gpu_ns,result,expected\n0,1,3,1,5,6,8,7,42,42\n"
            )
            with self.assertRaises(AssertionError):
                probe_check(d)


if __name__ == "__main__":
    unittest.main()
