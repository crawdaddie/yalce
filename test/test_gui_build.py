from pathlib import Path
import subprocess


root = Path(__file__).resolve().parents[1]

# Check the default build even when shared libraries already exist.
result = subprocess.run(
    ["make", "-C", str(root / "libs/gui"), "-Bn"],
    check=True,
    capture_output=True,
    text=True,
)
assert "-o libgui.so " in result.stdout
assert "-o libgui_imgui.so " in result.stdout
