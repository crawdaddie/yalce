from pathlib import Path


source = Path("libs/gui/imgui_panel.cpp").read_text()
zoom = source.index("float wheel = ImGui::GetIO().MouseWheel;")
owner = source.rfind("ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);", 0, zoom)

assert owner >= 0
assert zoom - owner < 128

# Both envelope editors must also block the panel's manual scroll.
assert "signal_wheel_consumed = true;" in source[zoom:source.index("return wheel;", zoom)]
assert source.count("ImGui::IsItemHovered() ? zoom_wheel() : 0.f") == 2
