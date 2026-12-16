"""Prepare the pinned llama.cpp checkout and verify its patched source tree."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

UPSTREAM = "https://github.com/ggml-org/llama.cpp.git"
COMMIT = "b3fa69955ea81c3b60e77e3c1e2224c4a826ffb9"
PATCH = Path(__file__).resolve().parents[1] / "patches" / "llama-cuda.patch"


def git(directory, *args, capture=False, env=None):
    return subprocess.run(
        ["git", "-c", "core.autocrlf=false", "-c", "core.longpaths=true", "-C", str(directory), *args],
        check=True, stdout=subprocess.PIPE if capture else None, text=True, env=env,
    ).stdout


def tile_layers():
    layers = ["platform-tile", "platform-kernel-names"]
    if os.name == "nt":
        layers.append("platform-sm120a-getrows")
    return layers


def verify(directory, platform_v2=False, tiles=False):
    if git(directory, "rev-parse", "HEAD", capture=True).strip() != COMMIT:
        raise ValueError("Unexpected llama.cpp commit")
    with tempfile.TemporaryDirectory() as tmp:
        index = dict(os.environ, GIT_INDEX_FILE=str(Path(tmp) / "expected.index"))
        git(directory, "read-tree", COMMIT, env=index)
        git(directory, "apply", "--cached", "--whitespace=nowarn", str(PATCH), env=index)
        if platform_v2:
            overlay = PATCH.with_name("platform-v2.patch")
            identity = json.loads(PATCH.with_name("platform-v2.identity.json").read_bytes())
            if (identity["upstream"] != COMMIT or hashlib.sha256(overlay.read_bytes()).hexdigest() != identity["patch_sha256"]
                    or git(directory, "write-tree", capture=True, env=index).strip() != identity["legacy_tree"]):
                raise ValueError("Unexpected platform patch or legacy tree")
            git(directory, "apply", "--cached", "--whitespace=nowarn", str(overlay), env=index)
        expected = git(directory, "write-tree", capture=True, env=index).strip()
        if platform_v2 and expected != identity["tree"]:
            raise ValueError("Unexpected integrated llama.cpp tree")
        if tiles:
            for name in tile_layers():
                overlay = PATCH.with_name(name + ".patch")
                layer = json.loads(PATCH.with_name(name + ".identity.json").read_bytes())
                if not platform_v2 or expected != layer["base_tree"] or hashlib.sha256(overlay.read_bytes()).hexdigest() != layer["patch_sha256"]:
                    raise ValueError("Unexpected overlay or prerequisite tree for " + name)
                git(directory, "apply", "--cached", "--whitespace=nowarn", str(overlay), env=index)
                expected = git(directory, "write-tree", capture=True, env=index).strip()
                if expected != layer["tree"]:
                    raise ValueError("Unexpected patched source identity for " + name)
    if git(directory, "write-tree", capture=True).strip() != expected:
        raise ValueError("The dependency differs from the current project patch. Use a fresh build directory.")
    git(directory, "diff", "--quiet")
    if git(directory, "ls-files", "--others", "--exclude=__pycache__/", capture=True).strip():
        raise ValueError("Unexpected files in the dependency checkout")


def prepare(destination, repository, platform_v2=False, tiles=False):
    if destination.exists():
        verify(destination, platform_v2, tiles)
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        tree = Path(tmp) / "llama.cpp"
        tree.mkdir()
        git(tree, "init", "--quiet")
        git(tree, "fetch", "--no-tags", "--depth=1", repository, COMMIT)
        git(tree, "checkout", "--quiet", "--detach", COMMIT)
        git(tree, "apply", "--index", "--whitespace=nowarn", str(PATCH))
        if platform_v2:
            git(tree, "apply", "--index", "--whitespace=nowarn", str(PATCH.with_name("platform-v2.patch")))
        if tiles:
            for name in tile_layers():
                git(tree, "apply", "--index", "--whitespace=nowarn", str(PATCH.with_name(name + ".patch")))
        verify(tree, platform_v2, tiles)
        os.rename(tree, destination)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--repository", default=UPSTREAM, help="Optional local Git mirror containing the pinned commit")
    parser.add_argument("--platform-v2", action="store_true")
    parser.add_argument("--platform-tiles", action="store_true")
    args = parser.parse_args()
    prepare(args.destination.resolve(), args.repository, args.platform_v2 or args.platform_tiles, args.platform_tiles)
