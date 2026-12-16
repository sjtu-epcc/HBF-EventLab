"""Acquire pinned HF inputs and convert the supported Qwen3-0.6B F16 checkpoint."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def check_file(path, size, sha256):
    if path.stat().st_size != size or digest(path) != sha256:
        raise ValueError('Size or SHA-256 mismatch: '+str(path))


def publish_verified(staged, destination, size, sha256):
    check_file(staged, size, sha256)
    try:
        if os.name == 'nt':
            staged.rename(destination)
        else:
            os.link(staged, destination)
    except FileExistsError:
        check_file(destination, size, sha256)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--input-dir', type=Path, required=True,
                   help='Directory named Qwen3-0.6B containing the pinned HF files')
    p.add_argument('--output', type=Path, help='GGUF to create or verify. Omit to check only the source files.')
    p.add_argument('--download', action='store_true', help='Download missing pinned HF files (about 1.5 GB)')
    p.add_argument('--llama-source', type=Path, default=ROOT/'build/dependencies/llama.cpp',
                   help='Patched llama.cpp checkout produced by the build')
    a = p.parse_args()
    source = json.loads((ROOT/'configs/checkpoint.json').read_text(encoding='utf-8'))
    if a.input_dir.name != 'Qwen3-0.6B':
        p.error('Use an input directory named Qwen3-0.6B to preserve converter naming')
    for row in source['source']['files']:
        dest = a.input_dir/row['name']
        if not dest.is_file():
            if not a.download:
                p.error('Missing pinned input: '+str(dest))
            dest.parent.mkdir(parents=True, exist_ok=True)
            url = ('https://huggingface.co/'+source['source']['repo']+'/resolve/'+
                   source['source']['revision']+'/'+row['name'])
            with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
                partial = Path(tmp)/dest.name
                urllib.request.urlretrieve(url, partial)
                publish_verified(partial, dest, row['bytes'], row['sha256'])
        else:
            check_file(dest, row['bytes'], row['sha256'])
    print('PASS', len(source['source']['files']), 'pinned HF input files')
    if a.output:
        from prepare import verify
        if a.output.exists():
            check_file(a.output, source['gguf_bytes'], source['gguf_sha256'])
        else:
            verify(a.llama_source.resolve())
            a.output.parent.mkdir(parents=True, exist_ok=True)
            conversion_env = dict(os.environ)
            conversion_env.pop('NO_LOCAL_GGUF', None)
            with tempfile.TemporaryDirectory(dir=a.output.parent) as tmp:
                staged = Path(tmp).resolve()/a.output.name
                subprocess.run([sys.executable, '-B', str(a.llama_source.resolve()/'convert_hf_to_gguf.py'),
                                str(a.input_dir.resolve()), '--outtype', 'f16', '--outfile', str(staged)],
                               cwd=ROOT, env=conversion_env, check=True)
                publish_verified(staged, a.output, source['gguf_bytes'], source['gguf_sha256'])
        print('PASS GGUF SHA-256:', source['gguf_sha256'])


if __name__ == '__main__':
    main()
