"""Compare EventLab and TokenSim-style HBF service on the same Qwen GPU trace."""
import argparse
import configparser
from pathlib import Path
import re
import shutil

from ..runtime.common import benchmark_environment, record_metadata, timed, write_csv
from ..runtime.qwen.run import qwen_cta


def extract_stats(log, pattern, *groups):
    match, = re.finditer(pattern, log, re.MULTILINE)
    values = tuple(int(match[group]) for group in groups)
    return values[0] if len(values) == 1 else values


def run_case(args, out, replay, count, model, env):
    run = out / f"{count}_cta" / model
    command = [str(args.accel_sim), "-config", str(out / "gpu.config"),
               "-trace", str(replay / "kernelslist.g"), "-gpgpu_deadlock_detect", "0",
               "-gpgpu_hbf_channel_bw_gbps", "188", "-gpgpu_hbf_trace_level", "0"]
    backend_config = out / "backend.ini"
    case_env = dict(env, HBF_BACKEND="eventlab", HBF_EVENTLAB_GPU_MSHRS="512",
                    HBF_EVENTLAB_PRELOAD_IMAGE="1", HBF_EVENTLAB_SEED_IMAGE="0",
                    HBF_EVENTLAB_DEVICE_CONFIG=str(backend_config),
                    HBF_EVENTLAB_IMAGE_PAGE_FILE=str(replay / "image-pages.txt"))
    if model == "tokensim":
        case_env["HBF_EVENTLAB_MODEL"] = "tokensim"
        case_env.update(args.tokensim_settings)
    timing, log = timed(run, command, case_env, args.cpu)
    cycles = extract_stats(log, r"^gpu_sim_cycle\s*=\s*(\d+)", 1)
    instructions = extract_stats(log, r"^gpu_sim_insn\s*=\s*(\d+)", 1)
    admitted, completed, returned, sectors = extract_stats(
        log, r"^EVENTLAB_GPU admitted=(\d+) completed=(\d+) returned=(\d+) failed=0 owned=0 sector32=(\d+)\b",
        1, 2, 3, 4)
    if instructions != 769_856 * count or (admitted, completed, returned, sectors) != (16_384 * count,) * 4:
        raise ValueError(f"Unexpected or incomplete GPU accounting: {run}")
    if model == "eventlab":
        senses = extract_stats(log, r"^EVENTLAB_DEVICE senses=(\d+) [^\n]*\bdrained=1\s*$", 1)
        service_calls = None
    else:
        senses = None
        service_calls = extract_stats(log, r"^EVENTLAB_TOKENSIM_RESULT reads=(\d+) drained=1\s*$", 1)
        if service_calls != sectors:
            raise ValueError(f"Expected one analytical service per sector: {run}")
    return dict(ctas=count, model=model, cycles=cycles, instructions=instructions,
                hbf_sectors=sectors, nand_senses=senses, analytical_reads=service_calls, **timing)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("bundle", "accel-sim", "output"):
        parser.add_argument("--" + name, required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--ctas", type=int, nargs="+", default=[1, 4, 16, 32, 64])
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--tokensim-read-ps", type=int,
                        help="Fixed read time in ps; default is the detailed INI sense_ps")
    parser.add_argument("--tokensim-seq-read-bps", type=int, default=128 * (1 << 30))
    parser.add_argument("--tokensim-random-read-bps", type=int,
                        help="Small/random bandwidth in bytes/s; default is 80%% of sequential")
    args = parser.parse_args()
    counts = sorted(set(args.ctas))
    if not all(1 <= count <= 64 for count in counts):
        parser.error("CTA counts must be between 1 and 64")
    if args.tokensim_read_ps is not None and args.tokensim_read_ps < 0:
        parser.error("Fixed read latency must be nonnegative")
    if args.tokensim_seq_read_bps <= 0 or (args.tokensim_random_read_bps is not None
                                           and args.tokensim_random_read_bps <= 0):
        parser.error("Bandwidth must be positive")

    qwen = args.bundle / "qwen"
    mapped = qwen / "mapped"
    cfg = configparser.ConfigParser()
    with (qwen / "backend.ini").open() as source:
        cfg.read_file(source)
    fixed = (cfg.getint("execution.media_timing", "sense_ps")
             if args.tokensim_read_ps is None else args.tokensim_read_ps)
    args.tokensim_settings = dict(HBF_TOKENSIM_READ_PS=str(fixed),
                                  HBF_TOKENSIM_SEQ_READ_BPS=str(args.tokensim_seq_read_bps))
    if args.tokensim_random_read_bps is not None:
        args.tokensim_settings["HBF_TOKENSIM_RANDOM_READ_BPS"] = str(args.tokensim_random_read_bps)

    out = args.output
    out.mkdir(parents=True)
    shutil.copyfile(qwen / "common.config", out / "gpu.config")
    shutil.copyfile(qwen / "backend.ini", out / "backend.ini")
    inputs = [Path(__file__), args.accel_sim, out / "gpu.config", out / "backend.ini"]
    replays = {}
    for count in counts:
        replay = mapped if count == 64 else out / f"{count}_cta_trace"
        if count < 64:
            qwen_cta(mapped, replay, count)
        replays[count] = replay
        inputs += [replay / name for name in ("kernelslist.g", "image-pages.txt",
                                             (replay / "kernelslist.g").read_text().strip())]
    record_metadata(out, args, inputs, ctas=counts, tokensim_commit="ca65c0c7e4a4fe32e61b91f121303ccbb1ff585c",
                    tokensim_settings=args.tokensim_settings,
                    tokensim_default_random_fraction=0.8)
    env = benchmark_environment()
    rows, comparison = [], []
    for count, replay in replays.items():
        for model in ("eventlab", "tokensim"):
            print(f"Starting {count} CTA {model}", flush=True)
            rows.append(run_case(args, out, replay, count, model, env))
            write_csv(out / "runs.csv", rows)
            print(f"Completed {count} CTA {model}: {rows[-1]['cycles']} GPU cycles", flush=True)
        detailed, simple = rows[-2:]
        comparison.append(dict(ctas=count, eventlab_cycles=detailed["cycles"], tokensim_cycles=simple["cycles"],
                               tokensim_over_eventlab=simple["cycles"] / detailed["cycles"],
                               eventlab_nand_senses=detailed["nand_senses"],
                               tokensim_analytical_reads=simple["analytical_reads"],
                               gpu_instructions=detailed["instructions"], hbf_sectors=detailed["hbf_sectors"]))
        write_csv(out / "comparison.csv", comparison)


if __name__ == "__main__":
    main()
