#include "../libs/gui/imgui_panel.cpp"
#include <cassert>

extern "C" int ctx_main_scope_read(double *, int) { return 0; }
extern "C" int ctx_sample_rate() { return 48000; }
extern "C" void __ylc_dup(void *) {}
extern "C" void ylc_host_loop_register(YlcHostLoopFn) {}

int main() {
  ImGui::CreateContext();
  auto &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.DisplaySize = {1024, 800};
  unsigned char *pixels;
  int w, h;
  io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

  using namespace timeline;
  double data[2 * stride] = {};
  ylc_imgui_timeline("Test", {2 * stride, 0, data}, {});
  auto &item = items.back();
  auto frame = [&](float x, float y, int button = -1) {
    io.AddMousePosEvent(x, y);
    for (int i = 0; i < 2; i++) {
      io.AddMouseButtonEvent(i, button == i);
    }
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("Test");
    draw_item(item);
    auto origin = ImGui::GetItemRectMin();
    ImGui::End();
    ImGui::Render();
    return origin;
  };

  auto grid_pos = frame(0, 0);
  float x = grid_pos.x + 10, y = grid_pos.y + 10;
  frame(x, y, 0);
  frame(x + 95, y, 0);
  frame(x + 95, y);
  assert(data[Length] == 4);
  frame(x, y, 0);
  auto roll = frame(x, y);
  assert(item.timeline.block == 0);
  frame(roll.x + 10, roll.y + 18, 0);
  frame(roll.x + 10, roll.y + 18);
  assert(data[Fields + Length] == 1 && data[Fields + Row] == 1);

  auto next = [&]() {
    float bx = grid_pos.x + 45;
    float by = roll.y - 2 * ImGui::GetTextLineHeightWithSpacing();
    frame(bx, by, 0);
    frame(bx, by);
  };
  next();
  assert(item.timeline.page == Volume);
  auto env = frame(0, 0);
  frame(env.x + 12, env.y + 61, 0);
  frame(env.x + 12, env.y + 30, 0);
  frame(env.x + 12, env.y + 30);
  assert(data[automation] > 0.5 && data[automation + envelope] == 0.5);
  next();
  assert(item.timeline.page == Cutoff);
  next();
  assert(item.timeline.page == Piano);
  frame(x, y, 0);
  frame(x + 65, y + 36, 0);
  frame(x + 65, y + 36);
  assert(data[Start] == 2 && data[Row] == 1);
  frame(x + 65, y + 36, 1);
  assert(data[Length] == 0 && item.timeline.block == -1);
  ImGui::DestroyContext();
}
