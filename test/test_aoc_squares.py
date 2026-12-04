"""Check square orientations and grid boundaries through day03."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DAY = ROOT / "aoc/aoc_2026"
CASES = [
    ("#.#.#\n.....\n#.#.#\n.....\n#.#.#", 5, 6),
    ("..#..\n....#\n.#...\n...#.", 0, 1),
    ("..#.\n#...\n...#\n.#..", 0, 1),
    ("###\n###\n###", 5, 6),
    ("...\n...", 0, 0),
]

source = (DAY / "day03.ylc").read_text()
with tempfile.TemporaryDirectory(prefix="ylc-squares-") as directory:
    temp = Path(directory)
    (temp / "IO.ylc").write_text((DAY / "IO.ylc").read_text())
    script = temp / "squares.ylc"
    script.write_text(source)
    for grid, aligned, total in CASES:
        # A final newline must not change the grid's square count.
        for ending in ("", "\n"):
            (temp / "day03.txt").write_text(grid + ending)
            result = subprocess.run(
                [str(ROOT / "build/ylc"), "--base", str(ROOT), str(script)],
                cwd=temp, capture_output=True, text=True, timeout=10,
            )
            output = result.stdout + result.stderr
            assert result.returncode == 0, output
            assert f"part1 num squares {aligned}\n" in output, output
            assert f"part2 num squares {total}\n" in output, output

print("Square counting: passed")
