"""Standalone adapter for the unchanged live19 projection and its exact replay."""
import sys
import time
from pathlib import Path
from types import SimpleNamespace

base = Path(__file__).resolve().parents[2] / 'integrations/real_gpu'
sys.path.insert(0, str(base / 'scripts'))
import online_config
import projection_run


def run(root, model, out, sense):
    # Hold off the *check*, outside all measured intervals, until utilization
    # samples from the previous child have aged out. Keep the stock guard.
    guard = projection_run.gpu_free

    def settled(path):
        time.sleep(1.3)
        guard(path)

    projection_run.gpu_free = settled
    ini = out / 'device.ini'
    original = online_config.BASE.read_text()
    assert original.count('sense_ps=15000000') == 1
    ini.write_text(original.replace('sense_ps=15000000', f'sense_ps={sense}'))
    online_config.BASE = ini
    projection_run.run(SimpleNamespace(
        build=root/'gpu', identity=root/'build-info/identity.json',
        config=online_config.DEFAULT, jobs=base/'examples/online-read/projection.ini',
        model=model, prompt=base/'examples/prompt.txt', out=out/'live'))


if __name__ == '__main__':
    run(*map(Path, sys.argv[1:4]), int(sys.argv[4]))
