"""Rewrite one compiler-emitted model PTX unit without a CUDA installation."""
import argparse
import hashlib
import json
import tempfile
from pathlib import Path

from rewrite_ptx import UNITS, rewrite


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--unit", choices=UNITS, required=True)
    parser.add_argument("--variant", choices=("result", "detail"), default="result")
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    target = args.output_dir.resolve()
    if target.exists():
        parser.error("choose a new output directory")
    source = args.input.read_bytes()
    text = source.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")
    code, sites = rewrite(text, args.unit, args.variant)
    product = code.encode("utf-8")
    manifest = {
        "unit": args.unit, "variant": args.variant, "input_sha256": hashlib.sha256(source).hexdigest(),
        "ptx_sha256": hashlib.sha256(product).hexdigest(), "sites": sites,
    }
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as temp:
        staging = Path(temp) / "output"
        staging.mkdir()
        (staging / "rewritten.ptx").write_bytes(product)
        (staging / "sites.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        staging.rename(target)
    print(json.dumps({"unit": args.unit, "variant": args.variant, "sites": len(sites), "output": str(target)}))


if __name__ == "__main__":
    main()
