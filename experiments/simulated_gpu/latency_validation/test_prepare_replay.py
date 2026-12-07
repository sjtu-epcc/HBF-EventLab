"""CPU-only protocol fixtures; these are NOT traces captured from a GPU."""
import copy
import json
import lzma
from pathlib import Path
import tempfile
import unittest

import prepare_replay as replay


READ_BASE = 0x7f0000000000
OUT_BASE = READ_BASE + 0x100000


def memory(pc, opcode, destinations, sources, values, compression):
    prefix = [f"{pc:04x}", "ffffffff", str(len(destinations)), *destinations,
              opcode, str(len(sources)), *sources, "4", str(compression)]
    if compression == 0:
        encoded = [hex(x) for x in values]
    elif compression == 1:
        encoded = [hex(values[0]), str(values[1] - values[0])]
    else:
        encoded = [hex(values[0])] + [str(b - a) for a, b in zip(values, values[1:])]
    return " ".join(prefix + encoded + ["17"]) + "\n"


def fixture(root, mode="serial", compression=1, broken_dependency=False):
    root.mkdir()
    (root / "traces").mkdir()
    metadata = {"schema_version": 1, "mode": mode, "capture": True, "correct": True,
                "gpu_name": "SYNTHETIC FIXTURE; no physical GPU", "physical_compute_capability": "8.0",
                "driver_version": 0, "runtime_version": 0, "binary_version": 80,
                "steps": 4, "compute_iterations": 0, "blocks": 1, "threads": 128,
                "page_bytes": 4096, "read_buffer": {"address": READ_BASE, "bytes": 4 * 4096},
                "output_buffer": {"address": OUT_BASE, "bytes": 512},
                "results": [6] * 32 + list(range(33, 129))}
    (root / "capture.json").write_text(json.dumps(metadata))
    native = copy.deepcopy(metadata)
    native["capture"] = False
    (root / "native.json").write_text(json.dumps(native))
    lines = [f"-kernel name = hbf_latency_{mode}\n", "-binary version = 80\n",
             "-nvbit version = 1.7.6\n", "-accelsim tracer version = 5\n",
             "-enable lineinfo = 0\n", "-grid dim = (1,1,1)\n", "-block dim = (128,1,1)\n",
             "#BEGIN_TB\n", "thread block = 0,0,0\n"]
    for warp in range(4):
        insts = []
        if warp == 0:
            for step in range(4):
                if mode == "serial":
                    register = "R20" if broken_dependency else "R4"
                    insts.append(f"0010 ffffffff 1 R2 IMAD 1 {register} 0 0\n")
                    destinations = ["R4"]
                else:
                    destinations = [f"R{4 + step}"]
                insts.append(memory(32 + step * 16, "LDG.E", destinations, ["R2"],
                                    [READ_BASE + step * 4096 + lane * 4 for lane in range(32)], compression))
        insts.append("0100 ffffffff 0 BAR.SYNC 0 0 0\n")
        insts.append(memory(272, "STG.E", [], ["R30", "R31"],
                            [OUT_BASE + (warp * 32 + lane) * 4 for lane in range(32)], compression))
        lines.extend([f"warp = {warp}\n", f"insts = {len(insts)}\n", *insts])
    lines.append("#END_TB\n")
    name = "kernel-1-ctx_0x1.traceg.xz"
    (root / "traces/kernelslist.g").write_text(f"MemcpyHtoD,0,4\n{name}\n")
    path = root / "traces" / name
    with lzma.open(path, "wt") as stream:
        stream.writelines(lines)
    return path


class PrepareTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def mutate(self, path, before, after):
        with lzma.open(path, "rt") as stream:
            content = stream.read()
        self.assertIn(before, content)
        with lzma.open(path, "wt") as stream:
            stream.write(content.replace(before, after, 1))

    def test_modes_and_compression_preserve_stores_and_immediates(self):
        for mode in ("serial", "parallel"):
            for compression in range(3):
                with self.subTest(mode=mode, compression=compression):
                    capture = self.root / f"{mode}-{compression}"
                    source = fixture(capture, mode, compression)
                    original_hash = replay.digest(source)
                    output = capture / "replay"
                    manifest = replay.prepare(capture, output)
                    self.assertEqual(original_hash, replay.digest(source))
                    self.assertEqual(manifest["mapped_lane_reads"], 128)
                    self.assertEqual(manifest["unique_read_64b_keys"], 8)
                    self.assertEqual((output / "image-pages.txt").read_text(), "0\n1\n2\n3\n")
                    names = (output / "kernelslist.g").read_text().splitlines()
                    self.assertEqual(names, [source.name])
                    with lzma.open(output / names[0], "rt") as stream:
                        mapped_lines = stream.readlines()
                    with lzma.open(source, "rt") as stream:
                        raw_lines = stream.readlines()
                    self.assertEqual([x for x in raw_lines if "STG.E" in x], [x for x in mapped_lines if "STG.E" in x])
                    loads = [x.split() for x in mapped_lines if "LDG.E" in x]
                    for index, tokens in enumerate(loads):
                        inst = replay.instruction(tokens)
                        addresses, end = replay.addresses(tokens, inst["width_index"], 32)
                        self.assertEqual(addresses, [replay.HBF_BASE + index * 4096 + lane * 4 for lane in range(32)])
                        self.assertEqual(tokens[end:], ["17"])

    def test_rejects_broken_serial_dependency(self):
        capture = self.root / "capture"
        fixture(capture, broken_dependency=True)
        with self.assertRaisesRegex(ValueError, "lost its dependency"):
            replay.prepare(capture, capture / "replay")

    def test_parallel_page_order_can_change_within_a_batch(self):
        capture = self.root / "capture"
        source = fixture(capture, "parallel")
        with lzma.open(source, "rt") as stream:
            lines = stream.readlines()
        positions = [index for index, line in enumerate(lines) if "LDG.E" in line]
        first, last = positions[0], positions[-1]
        lines[first], lines[last] = lines[last], lines[first]
        with lzma.open(source, "wt") as stream:
            stream.writelines(lines)
        manifest = replay.prepare(capture, capture / "replay")
        self.assertEqual([entry["target_page"] for entry in manifest["read_instructions"]],
                         [3, 1, 2, 0])

    def test_rejects_parallel_destination_reuse(self):
        capture = self.root / "capture"
        source = fixture(capture, "parallel")
        self.mutate(source, "1 R5 LDG.E", "1 R4 LDG.E")
        with self.assertRaisesRegex(ValueError, "reuses a live"):
            replay.prepare(capture, capture / "replay")

    def test_rejects_early_parallel_consumer(self):
        capture = self.root / "capture"
        source = fixture(capture, "parallel")
        self.mutate(source, "0030 ffffffff 1 R5 LDG.E 1 R2", "0030 ffffffff 1 R5 LDG.E 1 R4")
        with self.assertRaisesRegex(ValueError, "address depends"):
            replay.prepare(capture, capture / "replay")

    def test_rejects_wrong_architecture_and_truncation(self):
        mutations = [("-binary version = 80", "-binary version = 89", "Unexpected binary version"),
                     ("insts = 10", "insts = 11", "truncated trace"),
                     ("#END_TB", "", "Incomplete CTA"),
                     ("-enable lineinfo = 0", "-enable lineinfo = 1", "lineinfo=0")]
        for index, (before, after, error) in enumerate(mutations):
            with self.subTest(mutation=before):
                capture = self.root / str(index)
                source = fixture(capture)
                self.mutate(source, before, after)
                with self.assertRaisesRegex(ValueError, error):
                    replay.prepare(capture, capture / "replay")
                self.assertFalse((capture / "replay/manifest.json").exists())

    def test_rejects_writes_to_read_buffer(self):
        capture = self.root / "capture"
        source = fixture(capture)
        self.mutate(source, "LDG.E", "STG.E")
        with self.assertRaisesRegex(ValueError, "non-global-load"):
            replay.prepare(capture, capture / "replay")

    def test_rejects_native_capture_mismatch(self):
        capture = self.root / "capture"
        fixture(capture)
        path = capture / "native.json"
        native = json.loads(path.read_text())
        native["results"][0] = 123
        path.write_text(json.dumps(native))
        with self.assertRaisesRegex(ValueError, "disagree on results"):
            replay.prepare(capture, capture / "replay")

    def test_refuses_to_overwrite(self):
        capture = self.root / "capture"
        fixture(capture)
        output = capture / "replay"
        output.mkdir()
        (output / "keep").write_text("original")
        with self.assertRaises(FileExistsError):
            replay.prepare(capture, output)
        self.assertEqual((output / "keep").read_text(), "original")


if __name__ == "__main__":
    unittest.main()
