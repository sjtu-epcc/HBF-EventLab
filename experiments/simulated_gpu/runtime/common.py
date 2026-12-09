"""Process timing, provenance and CSV summaries shared by the runtime experiments."""
import csv
import gzip
import hashlib
import json
import os
import platform
import statistics
import subprocess


def timed(run, command, env, cpu):
    run.mkdir(parents=True)
    if cpu is not None:
        command = ["taskset", "-c", str(cpu), *command]
    (run / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (run / "run.log").open("w") as log:
        subprocess.run(["/usr/bin/time", "-o", "time.txt", "-f", "%e %M",
                        *command], cwd=run, env=env, stdout=log,
                       stderr=subprocess.STDOUT, check=True)
    wall, rss = (run / "time.txt").read_text().split()
    content = (run / "run.log").read_text()
    with gzip.open(run / "run.log.gz", "wt") as archive:
        archive.write(content)
    (run / "run.log").unlink()
    if float(wall) <= 0 or int(rss) <= 0:
        raise ValueError(f"Measurement below timer resolution: {run}")
    return dict(wall_s=float(wall), peak_rss_kib=int(rss)), content


def write_csv(path, rows):
    with path.open("w", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def summary(rows, keys, measures):
    groups = {}
    for row in rows:
        groups.setdefault(tuple(row[key] for key in keys), []).append(row)
    for group, samples in groups.items():
        result = dict(zip(keys, group), samples=len(samples))
        for measure in measures:
            values = [sample[measure] for sample in samples]
            result.update({measure + "_median": statistics.median(values),
                           measure + "_min": min(values), measure + "_max": max(values)})
        yield result


def benchmark_environment():
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("HBF_") and key not in ("PTX_SIM_DEBUG", "PTX_SIM_DEBUG_THREAD_UID")}
    env["LC_ALL"] = "C"
    return env


def record_metadata(out, args, inputs, **extra):
    metadata = dict(cpu=args.cpu, platform=platform.platform(), python=platform.python_version(),
                    lscpu=subprocess.check_output(["lscpu"], text=True), **extra,
                    sha256={str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs})
    (out / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
