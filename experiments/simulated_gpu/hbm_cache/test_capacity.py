import json
from pathlib import Path
import tempfile
import unittest
from capacity import allocation_peak, estimate
from quick import HERE, SHORT, counters


class FootprintTests(unittest.TestCase):
    def test_interleaved_history_message(self):
        text=("HBM_CACHE fills=42 evictions=EVENTLAB_HISTORY_RETIRED requests=12 "
              "cumulative_completed=30\n0 replies=44\n")
        self.assertEqual(counters(text,"HBM_CACHE"),[{"fills":42,"evictions":0,"replies":44}])

    def test_lifetimes(self):
        records = [dict(address=0,bytes=8192,begin=0,end=2),
                   dict(address=4096,bytes=8192,begin=2,end=4)]
        self.assertEqual(allocation_peak(records,{0,1,2},65536,4096),8192)
        records[0]["end"]=3
        self.assertEqual(allocation_peak(records,{0,1,2},65536,4096),12288)
        with self.assertRaises(ValueError):
            allocation_peak(records,{3},65536,4096)
        with self.assertRaises(ValueError):
            allocation_peak(records,{0},4096,4096)

    def test_scope(self):
        gpu, listing = SHORT/"original.config",SHORT/"trace-two/kernelslist.g"
        default=HERE/"config/default.ini"
        report=estimate(gpu,listing,default)
        self.assertEqual(report["weight_pages"],13)
        self.assertEqual(report["required"],7*4096)
        self.assertEqual(estimate(gpu,listing,default,32768)["required"],32768)
        with self.assertRaises(ValueError):
            estimate(gpu,listing,default,1)
        with tempfile.TemporaryDirectory() as tmp:
            config=Path(tmp)/"all.ini"
            config.write_text("hbm_cache_ratio=1\n")
            self.assertEqual(estimate(gpu,listing,config)["status"],"FAIL")
            allocations=Path(tmp)/"alloc.json"
            allocations.write_text(json.dumps([]))
            with self.assertRaises(ValueError):
                estimate(gpu,listing,default,32768,allocations)


if __name__=="__main__":
    unittest.main()
