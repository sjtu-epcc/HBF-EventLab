"""Real GPU laboratory. Source env.sh before launching."""

import argparse
import os
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
import micro
import report
from lab import CTAS, DEFAULT, ROOT, SENSES, environment, idle, models, read, save


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "action",
        choices=[
            "check",
            "smoke",
            "correctness",
            "overhead",
            "tokensim",
            "all",
            "verify",
            "plot",
        ],
    )
    ap.add_argument(
        "--out",
        type=Path,
        help="external run directory, reused only for complete matched points",
    )
    ap.add_argument("--ctas", type=int, choices=CTAS, nargs="+", default=CTAS)
    ap.add_argument("--sense-us", type=int, choices=SENSES, nargs="+", default=SENSES)
    args = ap.parse_args()
    if not os.environ.get("RUNROOT"):
        ap.error("source ~/HBF-EventLab-real-gpu/env.sh first")
    smoke = args.action == "smoke"
    out = (
        args.out
        or DEFAULT / (("smoke-" + str(time.time_ns())) if smoke else "ada-1222-01")
    ).resolve()
    if out.is_relative_to(ROOT):
        ap.error("use a directory outside the repository")
    print(args.action, out, flush=True)
    if args.action in ("verify", "plot"):
        report.run(out, args.action == "verify")
        return
    env = environment()
    if args.action == "check":
        import gguf
        import matplotlib
        import pynvml

        print(gguf.__name__, matplotlib.__version__, pynvml.__name__)
        idle()
        print(env["git"], env["cuda"], env["gpu"], sep="\n")
        return
    out.mkdir(exist_ok=True, parents=True)
    flag = out / "smoke.json"
    if (out / "environment.json").exists() and flag.exists() != smoke:
        ap.error("keep smoke and formal runs separate")
    if smoke and not flag.exists():
        save(flag, {"smoke": True})
    if (out / "environment.json").exists():
        before = read(out / "environment.json")
        assert all(
            env[k] == before[k] for k in ["git", "identity", "base", "cuda", "packages"]
        )
    else:
        save(out / "environment.json", env)
    save(out / f"run-{time.time_ns()}.json", {"command": sys.argv, "environment": env})
    micro.build(out)
    if args.action in ("correctness", "tokensim", "all", "smoke"):
        micro.correctness(out, smoke)
        models(out, [15] if smoke else args.sense_us, smoke)
    if args.action in ("overhead", "all", "smoke"):
        micro.overhead(out, [1] if smoke else args.ctas, smoke)
    if args.action in ("tokensim", "all", "smoke"):
        micro.comparison(out, smoke)
    if args.action == "all" and args.ctas == CTAS and args.sense_us == SENSES:
        report.run(out, True)
    print("completed", args.action, flush=True)


if __name__ == "__main__":
    main()
