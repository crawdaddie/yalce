from pathlib import Path


source = Path("libs/gui/imgui_panel.cpp").read_text()
zoom = source.index("float wheel = ImGui::GetIO().MouseWheel;")
owner = source.rfind("ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);", 0, zoom)

assert owner >= 0
assert zoom - owner < 128
