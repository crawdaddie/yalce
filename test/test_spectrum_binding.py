from pathlib import Path


binding = Path("libs/functional_ui/ImGui.ylc").read_text()
panel = Path("libs/gui/imgui_panel.cpp").read_text()
ui = Path("fn_ui.ylc").read_text()

assert "let spectrum_live = fn label frames ->" in binding
assert "ylc_imgui_spectrum_live" in binding
assert 'extern "C" void ylc_imgui_spectrum_live' in panel
assert "constexpr int spectrum_band_count = 96;" in panel
assert "spectrum_peak_hold_seconds" in panel
assert "ImGui::SetTooltip" in panel
assert 'spectrum_live "Main spectrum"' in ui

# Read one continuous window and smooth by elapsed time.
assert "item.kind == Kind::Spectrum ? signal_history_size" in panel
assert "spectrum_attack_seconds" in panel
assert "spectrum_release_seconds" in panel
assert "AddPolyline" in panel
