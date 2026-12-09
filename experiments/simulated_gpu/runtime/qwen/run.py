"""Experiment 4B: closed-loop Qwen runtime across CTA counts."""
import argparse
import hashlib
import lzma
from pathlib import Path
import re
import shutil

from ..common import benchmark_environment, record_metadata, summary, timed, write_csv


def qwen_cta(source, output, count=1):
    """Extract the first CTA blocks, retaining the original full page image."""
    output.mkdir()
    name, = (source / "kernelslist.g").read_text().split()
    original = source / name
    with lzma.open(original, "rt") as trace, lzma.open(output / name, "wt") as subset:
        header = []
        for line in trace:
            if line.strip() == "#BEGIN_TB":
                break
            header.append(line)
        else:
            raise ValueError("Qwen trace has no CTA blocks")
        header = "".join(header)
        original_grid = "-grid dim = (64,1,1)"
        if original_grid not in header:
            raise ValueError("Unexpected kernel 7979 grid")
        subset.write(header.replace(original_grid, f"-grid dim = ({count},1,1)"))
        subset.write(line)
        cta = 0
        coordinate_seen = False
        for line in trace:
            subset.write(line)
            if line.strip().startswith("thread block ="):
                if line.strip() != f"thread block = {cta},0,0":
                    raise ValueError(f"Unexpected CTA coordinates at index {cta}")
                coordinate_seen = True
            if line.strip() == "#END_TB":
                if not coordinate_seen:
                    raise ValueError(f"Missing coordinates for CTA {cta}")
                cta += 1
                coordinate_seen = False
                if cta == count:
                    break
        else:
            raise ValueError(f"Qwen trace ended before CTA {count}")
    (output / "kernelslist.g").write_text(name + "\n")
    shutil.copyfile(source / "image-pages.txt", output / "image-pages.txt")
    return hashlib.sha256(original.read_bytes()).hexdigest()


def run_gpu(args, out, env, workloads):
    rows = []
    for workload, replay, repeats in workloads:
        for repetition in range(1, repeats + 1):
            pair = []
            for mode in ("native", "hbf"):
                print(workload, mode, repetition, flush=True)
                run = out / workload / mode / str(repetition)
                command = [str(args.accel_sim), "-config", str(out / "gpu.config"),
                           "-trace", str(replay / "kernelslist.g"),
                           "-gpgpu_deadlock_detect", "0"]
                case_env = env.copy()
                if mode == "native":
                    command += ["-gpgpu_hbf_enabled", "0"]
                else:
                    command += ["-gpgpu_hbf_channel_bw_gbps", "188",
                                "-gpgpu_hbf_trace_level", "0"]
                    case_env.update(args.fast_paths)
                    case_env.update(HBF_BACKEND="eventlab", HBF_EVENTLAB_GPU_MSHRS="512",
                                    HBF_EVENTLAB_PRELOAD_IMAGE="1", HBF_EVENTLAB_SEED_IMAGE="0",
                                    HBF_EVENTLAB_DEVICE_CONFIG=str(out / "backend.ini"),
                                    HBF_EVENTLAB_IMAGE_PAGE_FILE=str(replay / "image-pages.txt"))
                timing, log = timed(run, command, case_env, args.cpu)
                def statistic(name):
                    value, = re.findall(rf"(?m)^{name}\s*=\s*(\d+)", log)
                    return int(value)
                cycles, instructions = statistic("gpu_sim_cycle"), statistic("gpu_sim_insn")
                if mode == "hbf":
                    counts = re.search(r"EVENTLAB_GPU admitted=(\d+) completed=(\d+) returned=(\d+) failed=0 owned=0", log)
                    if not counts or len(set(counts.groups())) != 1 or int(counts[1]) == 0 or "drained=1" not in log:
                        raise ValueError(f"Incomplete HBF simulation: {run}")
                    sectors = int(counts[1])
                else:
                    sectors = 0
                qwen_prefix = re.fullmatch(r"qwen_(\d+)_cta", workload)
                ctas = (64 if workload == "qwen_full" else 1 if workload == "qwen_cta" else
                        int(qwen_prefix[1]) if qwen_prefix else None)
                if ctas and (instructions != 769_856 * ctas
                             or (mode == "hbf" and sectors != 16_384 * ctas)):
                    raise ValueError(f"Qwen CTA accounting differs from reference: {run}")
                pair.append(instructions)
                rows.append(dict(workload=workload, mode=mode, repetition=repetition,
                                 simulated_cycles=cycles, instructions=instructions,
                                 hbf_sectors=sectors, cycles_per_s=cycles / timing["wall_s"], **timing))
            if pair[0] != pair[1]:
                raise ValueError(f"Instruction counts differ for {workload}")
            write_csv(out / "closed_loop.csv", rows)
            write_csv(out / "closed_loop_summary.csv", list(summary(
                rows, ("workload", "mode"), ("simulated_cycles", "cycles_per_s", "wall_s", "peak_rss_kib"))))


def main(*, legacy=False):
    parser = argparse.ArgumentParser(description=__doc__)
    paths = ("accel-sim", "bundle", "output")
    if legacy:
        paths += ("backend", "latency-captures")
    for name in paths:
        parser.add_argument("--" + name, required=name == "output", type=lambda value: Path(value).resolve())
    parser.add_argument("--cpu", type=int, help="Pin benchmark child processes to one logical CPU")
    if legacy:
        parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--qwen-repeats", type=int, default=1)
    parser.add_argument("--icnt-reuse", type=int, choices=(0, 1, 2), default=0)
    parser.add_argument("--sm-wait-reuse", action="store_true")
    parser.add_argument("--bp-fast", action="store_true")
    parser.add_argument("--depbar-fast", action="store_true")
    qwen_mode = parser.add_mutually_exclusive_group()
    qwen_mode.add_argument("--qwen-ctas", nargs="+", type=int, metavar="CTA",
                           help="Only run the selected Qwen CTA counts in both memory modes")
    qwen_mode.add_argument("--full-qwen-only", action="store_true",
                        help="Run the original 64-CTA Qwen trace in both memory modes")
    args = parser.parse_args()
    if args.depbar_fast and not args.bp_fast:
        parser.error("--depbar-fast requires --bp-fast")
    args.fast_paths = {
        "HBF_ICNT_REUSE": str(args.icnt_reuse),
        "HBF_SM_WAIT_REUSE": str(int(args.sm_wait_reuse)),
        "HBF_BP_FAST": str(int(args.bp_fast)),
        "HBF_DEPBAR_FAST": str(int(args.depbar_fast)),
    }
    if args.qwen_repeats < 1 or (legacy and args.repeats < 1):
        parser.error("repeat counts must be positive")
    if args.qwen_ctas and any(not 1 <= count <= 64 for count in args.qwen_ctas):
        parser.error("CTA counts must be between 1 and 64")
    qwen_only = args.full_qwen_only or args.qwen_ctas or not legacy
    required = (["accel_sim", "bundle"] if qwen_only else
                ["backend", "accel_sim", "bundle", "latency_captures"])
    for name in required:
        if getattr(args, name) is None:
            parser.error("missing --" + name.replace("_", "-"))
    out = args.output
    out.mkdir(parents=True)
    env = benchmark_environment()
    inputs = [Path(__file__)]
    if legacy and args.backend is not None:
        inputs.append(args.backend)
    qwen = args.bundle / "qwen"
    shutil.copyfile(qwen / "common.config", out / "gpu.config")
    shutil.copyfile(qwen / "backend.ini", out / "backend.ini")
    if qwen_only:
        mapped = qwen / "mapped"
        trace = mapped / (mapped / "kernelslist.g").read_text().strip()
        source_sha = hashlib.sha256(trace.read_bytes()).hexdigest()
        workloads = []
        for count in sorted(set(args.qwen_ctas or ([64] if args.full_qwen_only else [1, 4, 16, 32, 64]))):
            workload = "qwen_full" if count == 64 else f"qwen_{count}_cta"
            replay = mapped
            if count < 64:
                replay = out / f"{workload}_trace"
                qwen_cta(mapped, replay, count)
            workloads.append((workload, replay, args.qwen_repeats))
    else:
        source_sha = qwen_cta(qwen / "mapped", out / "qwen_cta_trace")
        workloads = [(mode, args.latency_captures / "default" / mode / "replay", args.repeats)
                     for mode in ("parallel", "serial")]
        workloads.append(("qwen_cta", out / "qwen_cta_trace", args.qwen_repeats))
    inputs.extend([args.accel_sim, out / "gpu.config", out / "backend.ini"])
    for _, replay, _ in workloads:
        inputs.extend(replay / name for name in (
            "kernelslist.g", "image-pages.txt", (replay / "kernelslist.g").read_text().strip()))
    record_metadata(out, args, inputs, qwen_repeats=args.qwen_repeats,
                    qwen_source_trace_sha256=source_sha, hbf_fast_paths=args.fast_paths)
    if not qwen_only:
        from ..backend.run import run_backend

        run_backend(args, out, env)
    run_gpu(args, out, env, workloads)


if __name__ == "__main__":
    main()
