from pathlib import Path


source = Path("libs/gui/imgui_panel.cpp").read_text()
selection = source.index("selection->second.first[row] = index;")
callback = source.index("call_int(item.callback, row);", selection)
assert callback - selection < 128
