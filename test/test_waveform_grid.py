from pathlib import Path


source = Path("libs/gui/imgui_panel.cpp").read_text()

assert "int sample_rate;" in source
assert "item_list().back().sample_rate = sample_rate;" in source
assert "signal_sample_rates" not in source
