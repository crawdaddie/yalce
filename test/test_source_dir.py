"""Resolve assets beside the declaring module, even when launched elsewhere."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    project = Path(tmp) / "sample project"
    module = project / "voices"
    module.mkdir(parents=True)
    (module / "Kit.ylc").write_text('let sample = `{__DIR__}/kick.wav`;\n')
    main = project / "main.ylc"
    main.write_text('import voices/Kit; print `{__DIR__}\\n{Kit.sample}\\n`;\n')
    for script in (main, main.relative_to(tmp)):
        output = subprocess.check_output(
            [root / "build/ylc", "--verify-ir", script], cwd=tmp, text=True
        )
        paths = [(Path(tmp) / line).resolve() for line in output.splitlines()]
        assert paths == [project, module / "kick.wav"], output
