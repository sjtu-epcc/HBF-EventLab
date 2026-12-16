"""Plan or execute an immutable projection from one INI or a legacy JSON job list."""
import argparse
import json
from pathlib import Path

from online_config import DEFAULT, ROOT, prepare, read_jobs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version="GPU_RA " + (ROOT / "VERSION").read_text().strip())
    cmds = parser.add_subparsers(dest="action", required=True)
    for action in ("plan", "run"):
        sub = cmds.add_parser(action)
        job = sub.add_mutually_exclusive_group(required=True)
        job.add_argument("--ini", type=Path, help="experiment INI including [job.NAME] and optional [output]")
        job.add_argument("--jobs", type=Path, help="JSON job list or experiment INI")
        sub.add_argument("--config", type=Path, default=DEFAULT, help="fixed projection contract")
        if action == "plan":
            sub.add_argument("--library", type=Path, help="resolve each job in the native library")
        else:
            for opt in ("build", "identity", "model", "out"):
                sub.add_argument("--"+opt, type=Path, required=True)
            sub.add_argument("--prompt", type=Path, default=ROOT/"examples/prompt.txt")
    replay = cmds.add_parser("replay", help="verify a retained online job using CPU events")
    for opt in ("run-dir", "build", "out"):
        replay.add_argument("--"+opt, type=Path, required=True)
    replay.add_argument("--job", required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error("Python optimization disables required scientific checks")
    if getattr(args, "ini", None) is not None:
        if args.ini.suffix.lower() != ".ini":
            parser.error("--ini requires a .ini file")
        args.jobs = args.ini
    try:
        if args.action == "plan":
            print(json.dumps(prepare(args.jobs, args.config, args.library)[-1], indent=2))
        elif args.action == "replay":
            from online_replay import verify
            verify(args)
        else:
            from projection_run import run
            run(args)
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
