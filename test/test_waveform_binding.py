from pathlib import Path


binding = Path("libs/functional_ui/ImGui.ylc").read_text()
ui = Path("fn_ui.ylc").read_text()

assert "extern fn Ptr -> Array of Double -> Int -> Int -> Int -> ()" in binding
assert '(cstr (array_fill 256' not in ui
