#!/usr/bin/env python3
"""Compatibility entry point for queued Qwen scaling jobs."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3]))

from experiments.simulated_gpu.runtime.qwen.plot import main

if __name__ == "__main__":
    main()
