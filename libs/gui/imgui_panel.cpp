#include "../../lang/ylc_datatypes.h"
#include "vendor/imgui/imgui.h"
#include "vendor/imgui/backends/imgui_impl_sdl3.h"
#include "vendor/imgui/backends/imgui_impl_sdlrenderer3.h"
#include <SDL3/SDL.h>

#include <string>
#include <vector>
#include <cmath>

namespace {

struct YlcClosure {
  void (*fn)(void *);
  void *env;
};

void call(YlcClosure callback) {
  if (callback.fn)
    callback.fn(callback.env);
}

void call_double(YlcClosure callback, double value) {
  if (callback.fn)
    reinterpret_cast<void (*)(void *, double)>(callback.fn)(callback.env,
                                                            value);
}

void call_bool(YlcClosure callback, bool value) {
  if (callback.fn)
    reinterpret_cast<void (*)(void *, bool)>(callback.fn)(callback.env, value);
}

void call_envelope(YlcClosure callback, int index, double value,
                   double slope) {
  double edit_data[] = {(double)index, value, slope};
  _DoubleArray edit = {3, 0, edit_data};
  if (callback.fn)
    reinterpret_cast<void (*)(void *, _DoubleArray)>(callback.fn)(callback.env,
                                                                   edit);
}

enum class Kind {
  Slider,
  Drag,
  Knob,
  Checkbox,
  Button,
  KeyInput,
  Value,
  Text,
  Array,
  Envelope,
};

struct Item {
  Kind kind;
  std::string label;
  _DoubleArray data;
  _DoubleArray slopes;
  double min;
  double max;
  std::vector<std::string> groups;
  YlcClosure callback;
  int row_depth;
};

std::vector<Item> items;
std::vector<std::string> groups;
int row_depth = 0;

void add(Kind kind, const char *label, _DoubleArray data, double min,
         double max, YlcClosure callback = {}, _DoubleArray slopes = {}) {
  if (!label || !data.data || data.size <= 0 || max <= min)
    return;
  items.push_back(
      {kind, label, data, slopes, min, max, groups, callback, row_depth});
}

float plot_value(void *raw, int index) {
  auto *item = static_cast<Item *>(raw);
  return static_cast<float>(item->data.data[index]);
}

void draw_item(Item &item) {
  if (item.kind == Kind::Slider) {
    if (ImGui::SliderScalar(item.label.c_str(), ImGuiDataType_Double,
                            item.data.data, &item.min, &item.max) &&
        item.callback.fn)
      call_double(item.callback, item.data.data[0]);
    return;
  }

  if (item.kind == Kind::Drag) {
    if (ImGui::DragScalar(item.label.c_str(), ImGuiDataType_Double,
                          item.data.data, 0.01f, &item.min, &item.max) &&
        item.callback.fn)
      call_double(item.callback, item.data.data[0]);
    return;
  }

  if (item.kind == Kind::Knob) {
    ImGui::TextUnformatted(item.label.c_str());
    ImVec2 size(72.f, 72.f);
    std::string id = "##knob_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);
    double old = item.data.data[0];
    if (ImGui::IsItemActive()) {
      double range = item.max - item.min;
      item.data.data[0] -= ImGui::GetIO().MouseDelta.y * range / 180.0;
      item.data.data[0] = std::max(item.min,
                                   std::min(item.max, item.data.data[0]));
    }
    if (item.data.data[0] != old && item.callback.fn)
      call_double(item.callback, item.data.data[0]);

    ImVec2 center = ImGui::GetItemRectMin();
    center.x += size.x * 0.5f;
    center.y += size.y * 0.5f;
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const float start = 2.35f;
    const float end = 7.07f;
    float norm = (float)((item.data.data[0] - item.min) /
                         (item.max - item.min));
    draw->AddCircleFilled(center, 25.f, IM_COL32(55, 58, 68, 255));
    draw->PathArcTo(center, 30.f, start, end, 32);
    draw->PathStroke(IM_COL32(75, 78, 88, 255), false, 5.f);
    draw->PathArcTo(center, 30.f, start, start + (end - start) * norm, 32);
    draw->PathStroke(IM_COL32(100, 190, 255, 255), false, 5.f);
    float angle = start + (end - start) * norm;
    draw->AddLine(center,
                  ImVec2(center.x + std::cos(angle) * 19.f,
                         center.y + std::sin(angle) * 19.f),
                  IM_COL32(235, 240, 250, 255), 3.f);
    return;
  }

  if (item.kind == Kind::Checkbox) {
    bool value = item.data.data[0] != 0.;
    if (ImGui::Checkbox(item.label.c_str(), &value)) {
      item.data.data[0] = value ? 1. : 0.;
      if (item.callback.fn)
        call_bool(item.callback, value);
    }
    return;
  }

  if (item.kind == Kind::Button) {
    if (ImGui::Button(item.label.c_str()) && item.callback.fn)
      call(item.callback);
    return;
  }

  if (item.kind == Kind::KeyInput) {
    ImGui::TextUnformatted(item.label.c_str());
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        item.callback.fn) {
      for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END;
           key++) {
        if (ImGui::IsKeyPressed((ImGuiKey)key))
          reinterpret_cast<void (*)(void *, int)>(item.callback.fn)(
              item.callback.env, key);
      }
    }
    return;
  }

  if (item.kind == Kind::Value) {
    ImGui::Text("%s: %.0f", item.label.c_str(), item.data.data[0]);
    return;
  }

  if (item.kind == Kind::Text) {
    ImGui::TextUnformatted(item.label.c_str());
    return;
  }

  if (item.kind == Kind::Envelope || item.kind == Kind::Array) {
    ImGui::TextUnformatted(item.label.c_str());
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size(ImGui::GetContentRegionAvail().x, 140.f);
    std::string id = "##plot_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);

    if (ImGui::IsItemActive() && item.data.size > 0) {
      ImVec2 mouse = ImGui::GetIO().MousePos;
      float x = (mouse.x - origin.x) / size.x;
      float y = 1.f - (mouse.y - origin.y) / size.y;
      int index = (int)(x * (item.data.size - 1) + 0.5f);
      index = std::max(0, std::min(index, item.data.size - 1));
      y = std::max(0.f, std::min(y, 1.f));
      double value = item.min + y * (item.max - item.min);
      if (item.kind == Kind::Envelope && item.slopes.data &&
          item.slopes.size == item.data.size && ImGui::GetIO().KeyShift) {
        double slope = -(mouse.y - origin.y) / size.y *
                       (item.max - item.min) * 4.;
        if (item.slopes.data[index] != slope) {
          item.slopes.data[index] = slope;
          call_envelope(item.callback, index, item.data.data[index], slope);
        }
      } else if (item.data.data[index] != value) {
        item.data.data[index] = value;
        if (item.kind == Kind::Envelope)
          call_envelope(item.callback, index, value,
                        item.slopes.data && item.slopes.size == item.data.size
                            ? item.slopes.data[index]
                            : 0.);
        else
          call(item.callback);
      }
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 bottom(origin.x + size.x, origin.y + size.y);
    draw->AddRect(origin, bottom, IM_COL32(90, 90, 100, 255));
    for (int i = 1; i < item.data.size; i++) {
      float x0 = origin.x + size.x * (float)(i - 1) /
                                      (float)(item.data.size - 1);
      float x1 = origin.x + size.x * (float)i /
                                      (float)(item.data.size - 1);
      float y0 = origin.y + size.y *
                              (1.f - (float)((item.data.data[i - 1] - item.min) /
                                             (item.max - item.min)));
      float y1 = origin.y + size.y *
                              (1.f - (float)((item.data.data[i] - item.min) /
                                             (item.max - item.min)));
      draw->AddLine(ImVec2(x0, y0), ImVec2(x1, y1),
                    IM_COL32(100, 190, 255, 255), 2.f);
    }
    if (item.kind == Kind::Envelope && item.slopes.data &&
        item.slopes.size == item.data.size) {
      for (int i = 0; i < item.data.size; i++) {
        float x = origin.x + size.x * (float)i /
                                (float)std::max(1, item.data.size - 1);
        float y = origin.y + size.y *
                                (1.f - (float)((item.data.data[i] - item.min) /
                                               (item.max - item.min)));
        float dx = size.x / (float)std::max(1, item.data.size - 1) * 0.18f;
        float dy = (float)(item.slopes.data[i] / (item.max - item.min) *
                           size.y * 0.18f);
        draw->AddLine(ImVec2(x - dx, y + dy), ImVec2(x + dx, y - dy),
                      IM_COL32(230, 170, 90, 180), 1.f);
      }
    }
    for (int i = 0; i < item.data.size; i++) {
      float x = origin.x + size.x * (float)i /
                              (float)std::max(1, item.data.size - 1);
      float y = origin.y + size.y *
                              (1.f - (float)((item.data.data[i] - item.min) /
                                             (item.max - item.min)));
      draw->AddCircleFilled(ImVec2(x, y), 5.f, IM_COL32(235, 240, 250, 255));
    }
    return;
  }

  ImGui::TextUnformatted(item.label.c_str());
  std::string id = "##plot_" + item.label;
  ImGui::PlotLines(id.c_str(), plot_value, &item, item.data.size, 0, nullptr,
                   (float)item.min, (float)item.max, ImVec2(-1.f, 90.f));
}

void draw_items() {
  std::vector<std::string> open;
  int previous_row = 0;
  for (Item &item : items) {
    size_t common = 0;
    while (common < open.size() && common < item.groups.size() &&
           open[common] == item.groups[common])
      common++;

    while (open.size() > common) {
      ImGui::Unindent();
      open.pop_back();
    }

    while (open.size() < item.groups.size()) {
      const std::string &group = item.groups[open.size()];
      ImGui::SeparatorText(group.c_str());
      ImGui::Indent();
      open.push_back(group);
    }

    if (item.row_depth > 0 && previous_row == item.row_depth)
      ImGui::SameLine();

    draw_item(item);
    previous_row = item.row_depth;
  }

  while (!open.empty()) {
    ImGui::Unindent();
    open.pop_back();
  }
}

} // namespace

extern "C" void ylc_imgui_slider(const char *label, _DoubleArray data,
                                  double min, double max, YlcClosure callback) {
  add(Kind::Slider, label, data, min, max, callback);
}

extern "C" void ylc_imgui_drag(const char *label, _DoubleArray data,
                                double min, double max, YlcClosure callback) {
  add(Kind::Drag, label, data, min, max, callback);
}

extern "C" void ylc_imgui_knob(const char *label, _DoubleArray data,
                                double min, double max, YlcClosure callback) {
  add(Kind::Knob, label, data, min, max, callback);
}

extern "C" void ylc_imgui_checkbox(const char *label, _DoubleArray data,
                                    YlcClosure callback) {
  add(Kind::Checkbox, label, data, 0., 1., callback);
}

extern "C" void ylc_imgui_button(const char *label, YlcClosure callback) {
  if (!label)
    return;
  items.push_back({Kind::Button, label, {}, {}, 0., 1., groups, callback,
                   row_depth});
}

extern "C" void ylc_imgui_key_input(const char *label, YlcClosure callback) {
  if (!label || !callback.fn)
    return;
  items.push_back({Kind::KeyInput, label, {}, {}, 0., 1., groups, callback,
                   row_depth});
}

extern "C" void ylc_imgui_value(const char *label, _DoubleArray data) {
  add(Kind::Value, label, data, 0., 1.);
}

extern "C" void ylc_imgui_text(const char *text) {
  if (!text)
    return;
  items.push_back({Kind::Text, text, {}, {}, 0., 1., groups, {}, row_depth});
}

extern "C" void ylc_imgui_array(const char *label, _DoubleArray data,
                                 double min, double max, YlcClosure callback) {
  add(Kind::Array, label, data, min, max, callback);
}

extern "C" void ylc_imgui_envelope(const char *label, _DoubleArray data,
                                    _DoubleArray slopes, double min,
                                    double max, YlcClosure callback) {
  add(Kind::Envelope, label, data, min, max, callback, slopes);
}

extern "C" void ylc_imgui_group(const char *label, YlcClosure build) {
  groups.emplace_back(label ? label : "Group");
  call(build);
  groups.pop_back();
}

extern "C" void ylc_imgui_row(YlcClosure build) {
  row_depth++;
  call(build);
  row_depth--;
}

extern "C" void ylc_imgui_column(YlcClosure build) {
  call(build);
}

extern "C" void ylc_imgui_open(const char *title, int width, int height,
                                YlcClosure build) {
  items.clear();
  groups.clear();
  row_depth = 0;
  call(build);

  if (!SDL_Init(SDL_INIT_VIDEO))
    return;
  SDL_Window *window = SDL_CreateWindow(title ? title : "YLC", width, height,
                                        SDL_WINDOW_RESIZABLE);
  SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
  if (!window || !renderer)
    return;

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::StyleColorsDark();
  ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
  ImGui_ImplSDLRenderer3_Init(renderer);

  bool running = true;
  while (running) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      ImGui_ImplSDL3_ProcessEvent(&event);
      if (event.type == SDL_EVENT_QUIT)
        running = false;
    }

    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ImGui::Begin(title ? title : "YLC");
    draw_items();
    ImGui::End();
    ImGui::Render();

    SDL_SetRenderDrawColor(renderer, 18, 18, 22, 255);
    SDL_RenderClear(renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
    SDL_RenderPresent(renderer);
    SDL_Delay(8);
  }

  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
}
