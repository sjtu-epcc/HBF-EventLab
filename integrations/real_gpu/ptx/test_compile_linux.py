"""Exercise the Linux NVCC launcher without requiring an installed CUDA toolkit."""
import sys
import unittest
from unittest.mock import patch

from compile_cuda import nvcc_tail


@unittest.skipUnless(sys.platform.startswith("linux"), "Linux NVCC command syntax")
class LinuxCompilerTests(unittest.TestCase):
    plan = [
        '#$ PATH=/cuda/bin:/usr/bin',
        '#$ gcc -E "model input.cu"',
        '#$ ptxas -arch=sm_89 "build dir/unit.ptx" -o "build dir/unit.cubin"',
        '#$ fatbinary --create="build dir/unit.fatbin" --embedded-fatbin="build dir/unit.fatbin.c"',
        '#$ gcc -c "build dir/unit.cudafe1.cpp" -o "build dir/unit.o"',
    ]

    def test_quoted_intermediate_paths(self):
        with patch("compile_cuda.shutil.which", side_effect=lambda name, path: "/tools/" + name):
            env, commands = nvcc_tail("\n".join(self.plan))
        self.assertEqual(env["PATH"], "/cuda/bin:/usr/bin")
        self.assertEqual(commands[0], ["/tools/ptxas", "-arch=sm_89", "build dir/unit.ptx", "-o", "build dir/unit.cubin"])
        self.assertEqual(commands[1][1], "--create=build dir/unit.fatbin")
        self.assertEqual(commands[2][-1], "build dir/unit.o")

    def test_multiple_device_images_are_rejected(self):
        multiple = self.plan[:3] + [self.plan[2]] + self.plan[3:]
        with self.assertRaisesRegex(ValueError, "expected one device image"):
            nvcc_tail("\n".join(multiple))
