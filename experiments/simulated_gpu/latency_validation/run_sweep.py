#!/usr/bin/env python3
"""Run audited latency traces in isolated Accel-Sim processes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from prepare_replay import digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "gpu-config", "backend-config", "captures", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--added-ps", type=int, nargs="+",
                        default=[0, 500000, 2000000, 8000000])
    parser.add_argument("--groups", nargs="+", choices=("default", "no_compute"),
                        default=("default", "no_compute"))
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args()
    delays = sorted(set(args.added_ps))
    if delays[0] < 0 or args.timeout <= 0:
        parser.error("use nonnegative delays and a positive timeout")
    binary, gpu_config, output = (p.resolve() for p in
                                  (args.binary, args.gpu_config, args.output))
    backend = args.backend_config.read_text()
    ucie = re.search(r"(?m)^\[execution\.ucie\][^\n]*\n([^[]*)", backend)
    setting = re.search(r"(?m)^response_fixed_latency_ps\s*=\s*(\d+)\s*$",
                        ucie[1] if ucie else "")
    base_ps = int(setting[1]) if setting else 100
    if ucie and not setting:
        parser.error("provide an explicit response_fixed_latency_ps in the existing UCIe section")
    output.mkdir(parents=True)
    shutil.copyfile(gpu_config, output / "gpu.config")
    shutil.copyfile(args.backend_config, output / "backend-base.ini")
    clock_mhz = float(re.search(r"(?m)^-gpgpu_clock_domains\s+([\d.]+):",
                                gpu_config.read_text())[1])
    (output / "settings.json").write_text(json.dumps({
        "base_ps": base_ps, "added_ps": delays, "groups": list(args.groups),
        "core_clock_mhz": clock_mhz,
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
    }, indent=2) + "\n")

    env = {key: value for key, value in os.environ.items()
           if not key.startswith("HBF_EVENTLAB_") and key != "HBF_DIAG_OUTPUT"}
    env.update(HBF_BACKEND="eventlab", HBF_EVENTLAB_PRELOAD_IMAGE="1",
               HBF_EVENTLAB_SEED_IMAGE="0", HBF_EVENTLAB_GPU_MSHRS="512")
    for group in dict.fromkeys(args.groups):
        for mode in ("serial", "parallel"):
            replay = (args.captures / group / mode / "replay").resolve()
            manifest = json.loads((replay / "manifest.json").read_text())
            kernel_list = replay / "kernelslist.g"
            trace = replay / kernel_list.read_text().strip()
            if (digest(kernel_list) != manifest["kernel_list_sha256"]
                    or digest(replay / "image-pages.txt") != manifest["image_pages_sha256"]
                    or digest(trace) != manifest["output_sha256"]):
                raise ValueError(f"Replay inputs differ from the audited manifest: {replay}")
            for delay in delays:
                print(group, mode, delay, flush=True)
                run = output / group / mode / str(delay)
                run.mkdir(parents=True)
                fixed = f"response_fixed_latency_ps={base_ps + delay}"
                config = (backend[:ucie.start(1) + setting.start()] + fixed + "\n"
                          + backend[ucie.start(1) + setting.end():] if ucie else
                          backend + f"\n[execution.ucie]\n{fixed}\n")
                (run / "backend.ini").write_text(config)
                run_env = dict(env, HBF_EVENTLAB_DEVICE_CONFIG="backend.ini",
                               HBF_EVENTLAB_IMAGE_PAGE_FILE=str(replay / "image-pages.txt"),
                               HBF_EVENTLAB_TRACE="eventlab.csv", HBF_EVENTLAB_GPU_RETURNS="gpu-returns.csv",
                               HBF_EVENTLAB_WARP_TRACE="warp.csv",
                               HBF_EVENTLAB_READ_OBSERVATIONS="reads.txt")
                command = [str(binary), "-config", str(output / "gpu.config"),
                           "-trace", str(kernel_list),
                           "-gpgpu_deadlock_detect", "0", "-gpgpu_hbf_channel_bw_gbps", "188"]
                (run / "command.json").write_text(json.dumps(command, indent=2) + "\n")
                with (run / "run.log").open("w") as log:
                    subprocess.run(command, cwd=run, env=run_env, stdout=log,
                                   stderr=subprocess.STDOUT, timeout=args.timeout, check=True)
                log = (run / "run.log").read_text()
                if "drained=1" not in log or not (run / "warp.csv").stat().st_size:
                    raise RuntimeError(f"Incomplete replay: {run}")
                (run / "trace-sha256.txt").write_text(manifest["output_sha256"] + "\n")


if __name__ == "__main__":
    main()
