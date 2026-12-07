#!/usr/bin/env python3
"""Compatibility entry point for existing runtime commands and queued jobs."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3]))

from experiments.simulated_gpu.runtime.backend import run as backend
from experiments.simulated_gpu.runtime.qwen import run as qwen

if __name__ == "__main__":
    if "--backend-only" in sys.argv:
        sys.argv.remove("--backend-only")
        backend.main()
    else:
        qwen.main(legacy=True)
