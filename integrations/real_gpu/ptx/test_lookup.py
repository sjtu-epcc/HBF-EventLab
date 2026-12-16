"""Execute the emitted integer/branch prefix up to the gate, diagnostic, or native load.

The CUDA protocol and native values are exercised separately by the online probes.
This fixture supplies two disjoint synthetic ranges and does not need a device.
"""
import operator
import unittest

from rewrite_ptx import instrument_load, LOAD, guard_immutable, MEMORY


RANGES = [(0x10000, 8192, 7), (0x14000, 64, 0)]
BINARY = {"add": operator.add, "sub": operator.sub, "shl": operator.lshift,
          "shr": operator.rshift, "and": operator.and_}
COMPARE = {"eq": operator.eq, "ne": operator.ne, "lt": operator.lt, "gt": operator.gt,
           "le": operator.le, "ge": operator.ge}
MASK = 2**64 - 1


def evaluate(code, indirect_base, predicate=True, gate_bytes=4096):
    memory = {"gpu_ra_page_state_convert": 0x1000, 0x1000: 0x2000, 0x1008: len(RANGES), 0x1050: 0x4000,
              0x1058: gate_bytes-1, 0x1060: gate_bytes.bit_length()-1}
    for index, (base, size, first_page) in enumerate(RANGES):
        entry = 0x2000 + 64 * index
        memory.update({entry: base, entry+8: size, entry+16: first_page, entry+32: index})
    registers = {"%rd": indirect_base, "%p": predicate}
    instructions = [line.strip() for line in code.splitlines() if line.strip() not in ("", "{", "}")
                    and not line.strip().startswith(".reg")]
    labels = {line[:-1]: i for i, line in enumerate(instructions) if line.endswith(":")}

    def value(name):
        return registers[name] if name.startswith("%") else int(name, 0)

    pc = 0
    for _ in range(250):
        line = instructions[pc]
        pc += 1
        if line.endswith("_fault:"):
            return ("error",)
        if line.endswith("_load:"):
            return ("native",)
        if line.endswith(":"):
            continue
        if line.startswith("@"):
            test, line = line.split(maxsplit=1)
            inverted = test.startswith("@!")
            if bool(value(test[2 if inverted else 1:])) == inverted:
                continue
        opcode, operands = line.rstrip(";").split(maxsplit=1)
        words = [v.strip() for v in operands.split(",")]
        op = opcode.split(".")[0]
        if op == "bra":
            pc = labels[words[0]]
        elif opcode == "ld.acquire.gpu.global.u64":
            return ("gate", registers["%f_index"], registers["%f_page_index"], registers["%f_in_page"])
        elif op == "ld":
            address = words[1][1:-1]
            if address in memory:
                registers[words[0]] = memory[address]
            else:
                base, _, offset = address.partition("+")
                registers[words[0]] = memory[value(base) + int(offset or 0)]
        elif op == "mov":
            registers[words[0]] = value(words[1])
        elif op == "setp":
            registers[words[0]] = COMPARE[opcode.split(".")[1]](value(words[1]), value(words[2]))
        else:
            registers[words[0]] = BINARY[op](value(words[1]), value(words[2])) & MASK
    raise AssertionError("lookup did not terminate")


class RangeTests(unittest.TestCase):
    def test_load_boundaries(self):
        for width, suffix, sink in ((4, "u32", "%r0"), (16, "v4.u32", "{%r0,%r1,%r2,%r3}")):
            for delta, spelling in ((16, "+0x10"), (-4, "-4")):
                line = f"@%p ld.global.{suffix} {sink}, [%rd{spelling}];"
                for detailed in (False, True):
                    code = instrument_load(line, "convert", 0, LOAD.match(line), width, detailed)
                    for base, size, _ in RANGES:
                        for offset in (-width, -2, 0, 1, 2, 4096-width, 4094, 4096, size-width, size-2, size, size+32):
                            address = base+offset
                            containing = next(((i, b, n, start) for i, (b, n, start) in enumerate(RANGES) if b <= address < b+n), None)
                            overlaps = any(address < b+n and address+width > b for b, n, _ in RANGES)
                            if containing:
                                i, b, n, start = containing
                                at = address-b
                                expected = ("error",) if at%2 or at+width>n or at%4096+width>4096 else ("gate", i, start+at//4096, at%4096)
                            else:
                                expected = ("error",) if overlaps else ("native",)
                            with self.subTest(width=width, address=address, delta=delta, detail=detailed):
                                self.assertEqual(evaluate(code, address-delta), expected)
                                self.assertEqual(evaluate(code, address-delta, False), ("native",))

    def test_sector_offsets(self):
        line = "ld.global.u32 %r1, [%rd];"
        code = instrument_load(line, "convert", 0, LOAD.match(line), 4, False)
        for width in (32, 64):
            self.assertEqual(evaluate(code, RANGES[0][0]+width+4, gate_bytes=width), ("gate", 0, 8, 4))
            self.assertEqual(evaluate(code, RANGES[0][0]+width-2, gate_bytes=width), ("error",))

    def test_other_memory_operands(self):
        for line in ("@%p st.global.u32 [%rd], %r0;", "@%p atom.global.add.u32 %r0,[%rd],%r1;",
                     "@%p cp.async.ca.shared.global [%r0], [%rd], 16;"):
            code = guard_immutable(line, "convert", 1, MEMORY.match(line))
            for address in (RANGES[0][0], RANGES[1][0], RANGES[1][0]-2):
                self.assertEqual(evaluate(code, address), ("error",))
                self.assertEqual(evaluate(code, address, False), ("native",))
            self.assertEqual(evaluate(code, RANGES[1][0]+64), ("native",))


if __name__ == "__main__":
    unittest.main()
