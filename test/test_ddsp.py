"""Numerical checks for the native DDSP port. Pass --cuda for the Qwen launcher."""
import math
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def run(path, level):
    result = subprocess.run(
        [ROOT / "build/ylc", level, "--verify-ir", "--base", ROOT, path],
        cwd=ROOT, text=True, capture_output=True, timeout=60, check=True,
    )
    return result.stdout.strip()


def check(actual, expected):
    assert len(actual) == len(expected)
    for value, reference in zip(actual, expected):
        assert math.isclose(value, reference, abs_tol=1e-6), (value, reference)


def derivative(fn, x):
    delta = 1e-6
    return (fn(x + delta) - fn(x - delta)) / (2 * delta)


def spectral(mid):
    # Three samples fit one padded frame at every scale. Use a direct DFT.
    loss = 0
    for size in (64, 128, 256, 512, 1024, 2048):
        a = math.sin(math.pi / size) ** 2
        b = math.sin(2 * math.pi / size) ** 2
        for k in range(size // 2 + 1):
            angle = math.tau * k / size
            z = complex(math.cos(angle), math.sin(angle))
            loss += abs(abs(mid * a - b * z) - abs(a + b * z)) / (size // 2 + 1)
    return loss


def test_ddsp():
    for level in ("-O0", "-O3"):
        rows = [list(map(float, row.split())) for row in run("test/ddsp.ylc", level).splitlines()]
        osc, chain, stft, synths, step, effects = rows
        df = derivative(lambda f: sum(math.sin(math.tau * (f + i / 4)) for i in range(3)), .25)
        check(osc, [1, -1, df, -1])
        check(chain, [1, -1, 1, -3 * math.pi])
        check(stft, [spectral(0), derivative(spectral, 0)])
        check(synths, [1, 1, 1, .5, .5, 8])
        assert 0 < step[1] < step[0]
        check(effects, [.5, 1, 0, 0, 0])


if __name__ == "__main__":
    test_ddsp()
    if "--cuda" in sys.argv:
        output = run("examples/ddsp/check_cuda.ylc", "-O3")
        assert "Mismatch" not in output and output.endswith("CUDA complete"), output
    print("DDSP checks passed")
