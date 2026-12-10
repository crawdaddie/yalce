#include "../../lang/ylc_datatypes.h"
#include "vendor/imgui/imgui.h"
#include "vendor/imgui/backends/imgui_impl_sdl3.h"
#include "vendor/imgui/backends/imgui_impl_sdlrenderer3.h"
#include <SDL3/SDL.h>

#include <string>
#include <vector>
#include <unordered_map>
#include <cmath>
#include <cstdio>

namespace {

constexpr double min_time_delta = 0.001;
constexpr double signal_display_limit = 4.;
constexpr float panel_height = 300.f;
constexpr int signal_history_size = 2048;
const std::string panel_prefix = "\x01" "panel:";

double env_y(double t, double y0, double y1, double curve) {
  t = std::max(0., std::min(1., t));
  if (std::abs(curve) < 0.001)
    return y0 + (y1 - y0) * t;

  double sign = curve > 0. ? 1. : -1.;
  double amount = std::abs(curve) * 3.;
  double k = std::exp(sign * amount);
  double denominator = k - 1.;
  if (std::abs(denominator) < 1e-12)
    return y0 + (y1 - y0) * t;

  double shaped = (std::exp(sign * amount * t) - 1.) / denominator;
  return y0 + (y1 - y0) * shaped;
}

struct YlcClosure {
  void (*fn)();
};

struct ListPoint {
  double time;
  double value;
  double curve;
  ListPoint *next;
};

struct PendingPoint {
  YlcClosure callback;
  int op;
  int index;
  double time;
  double value;
  double curve;
};

std::vector<PendingPoint> pending_points;

// Static studio theme. Keep plot colors here so custom draw code follows ImGui.
struct UiTheme {
  ImVec4 window_bg;
  ImVec4 child_bg;
  ImVec4 frame_bg;
  ImVec4 frame_hovered;
  ImVec4 frame_active;
  ImVec4 title_bg;
  ImVec4 title_active;
  ImVec4 text;
  ImU32 border;
  ImU32 grid;
  ImU32 plot;
  ImU32 plot_active;
  ImU32 point;
  ImU32 point_active;
  ImU32 knob_bg;
  ImU32 knob_track;
  ImU32 knob_value;
};

const UiTheme ui_theme = {
    ImVec4(0.86f, 0.88f, 0.91f, 1.f),
    ImVec4(0.82f, 0.84f, 0.87f, 1.f),
    ImVec4(0.78f, 0.80f, 0.84f, 1.f),
    ImVec4(0.84f, 0.78f, 0.80f, 1.f),
    ImVec4(0.92f, 0.70f, 0.73f, 1.f),
    ImVec4(0.68f, 0.70f, 0.74f, 1.f),
    ImVec4(0.72f, 0.74f, 0.78f, 1.f),
    ImVec4(0.12f, 0.13f, 0.16f, 1.f),
    IM_COL32(105, 112, 124, 255),
    IM_COL32(110, 116, 128, 150),
    IM_COL32(145, 48, 62, 255),
    IM_COL32(190, 48, 65, 255),
    IM_COL32(245, 246, 248, 255),
    IM_COL32(210, 45, 62, 255),
    IM_COL32(205, 208, 214, 255),
    IM_COL32(125, 130, 140, 255),
    IM_COL32(180, 42, 60, 255),
};

void apply_theme() {
  ImGuiStyle &style = ImGui::GetStyle();
  style.Colors[ImGuiCol_WindowBg] = ui_theme.window_bg;
  style.Colors[ImGuiCol_ChildBg] = ui_theme.child_bg;
  style.Colors[ImGuiCol_FrameBg] = ui_theme.frame_bg;
  style.Colors[ImGuiCol_FrameBgHovered] = ui_theme.frame_hovered;
  style.Colors[ImGuiCol_FrameBgActive] = ui_theme.frame_active;
  style.Colors[ImGuiCol_TitleBg] = ui_theme.title_bg;
  style.Colors[ImGuiCol_TitleBgActive] = ui_theme.title_active;
  style.Colors[ImGuiCol_Text] = ui_theme.text;
  style.Colors[ImGuiCol_Button] = ui_theme.frame_bg;
  style.Colors[ImGuiCol_ButtonHovered] = ui_theme.frame_hovered;
  style.Colors[ImGuiCol_ButtonActive] = ui_theme.frame_active;
  style.Colors[ImGuiCol_SliderGrab] = ImVec4(0.70f, 0.16f, 0.22f, 1.f);
  style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.86f, 0.18f, 0.25f, 1.f);
  style.Colors[ImGuiCol_CheckMark] = ImVec4(0.75f, 0.12f, 0.20f, 1.f);
}

void call(YlcClosure callback) {
  if (callback.fn)
    callback.fn();
}

void call_double(YlcClosure callback, double value) {
  if (callback.fn)
    reinterpret_cast<void (*)(double)>(callback.fn)(value);
}

void call_adshr(YlcClosure callback, double attack, double decay,
                double sustain, double hold, double release,
                double attack_curve, double decay_curve,
                double release_curve) {
  if (callback.fn)
    reinterpret_cast<void (*)(double, double, double, double, double, double,
                              double, double)>(callback.fn)(
        attack, decay, sustain, hold, release, attack_curve, decay_curve,
        release_curve);
}

void call_choice(YlcClosure callback, int index, const _String &label) {
  if (!callback.fn)
    return;

  const char *chars = label.chars + label.offset;
  reinterpret_cast<void (*)(int32_t, int32_t, int32_t, const char *)>(
      callback.fn)(index, label.size, 0, chars);
}

void call_bool(YlcClosure callback, bool value) {
  if (callback.fn)
    reinterpret_cast<void (*)(bool)>(callback.fn)(value);
}

void call_point(YlcClosure callback, int op, int index, double time,
                double value, double curve) {
  if (callback.fn)
    pending_points.push_back({callback, op, index, time, value, curve});
}

void keep_window_visible() {
  ImGuiViewport *viewport = ImGui::GetMainViewport();
  ImVec2 position = ImGui::GetWindowPos();
  ImVec2 size = ImGui::GetWindowSize();
  ImVec2 minimum = viewport->WorkPos;
  ImVec2 maximum(viewport->WorkPos.x + viewport->WorkSize.x,
                viewport->WorkPos.y + viewport->WorkSize.y);

  float maximum_x = std::max(minimum.x, maximum.x - size.x);
  float maximum_y = std::max(minimum.y, maximum.y - size.y);
  position.x = std::max(minimum.x, std::min(position.x, maximum_x));
  position.y = std::max(minimum.y, std::min(position.y, maximum_y));
  ImGui::SetWindowPos(position, ImGuiCond_Always);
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
  DynamicEnvelope,
  Matrix,
  Dropdown,
  ADSR,
  Oscilloscope,
  Meter,
  Waveform,
};

struct Item {
  Kind kind;
  std::string label;
  _DoubleArray data;
  _DoubleArrayMatrix matrix;
  _StringArray choices;
  _ListArray list;
  double min;
  double max;
  std::vector<std::string> groups;
  YlcClosure callback;
  int row_depth;
  int selected_point;
  bool dragging;
  float drag_offset_x;
  bool curve_dragging;
  double view_duration;
};

struct WindowSpec {
  std::string title;
  int width;
  int height;
  std::vector<Item> items;
};

struct SignalHistory {
  std::vector<double> samples;
  int write;
  int count;
};

std::vector<Item> items;
std::vector<Item> *item_target = &items;
std::vector<std::string> groups;
int row_depth = 0;
std::vector<WindowSpec> extra_windows;
std::unordered_map<const Item *, SignalHistory> signal_histories;

std::vector<Item> &item_list() { return *item_target; }

void add(Kind kind, const char *label, _DoubleArray data, double min,
         double max, YlcClosure callback = {}) {
  if (!label || !data.data || data.size <= 0 || max <= min)
    return;
  item_list().push_back({kind, label, data, {}, {}, {}, min, max, groups, callback,
                         row_depth, -1, false, 0.f, false, 0.});
}

void add_signal(Kind kind, const char *label, const double *samples,
                int frames, int layout) {
  if (!label || !samples || frames <= 0 || layout <= 0)
    return;
  _DoubleArray data = {frames, layout, const_cast<double *>(samples)};
  item_list().push_back({kind, label, data, {}, {}, {}, -1., 1., groups, {},
                         row_depth, -1, false, 0.f, false, 1.});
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
    draw->AddCircleFilled(center, 22.f, ui_theme.knob_bg);
    draw->PathArcTo(center, 30.f, start, end, 32);
    draw->PathStroke(ui_theme.knob_track, false, 4.f);
    draw->PathArcTo(center, 30.f, start, start + (end - start) * norm, 32);
    draw->PathStroke(ui_theme.knob_value, false, 4.f);
    float angle = start + (end - start) * norm;
    draw->AddLine(center,
                  ImVec2(center.x + std::cos(angle) * 19.f,
                         center.y + std::sin(angle) * 19.f),
                  ui_theme.point_active, 3.f);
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
          reinterpret_cast<void (*)(int)>(item.callback.fn)(key);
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

  if (item.kind == Kind::Oscilloscope || item.kind == Kind::Meter ||
      item.kind == Kind::Waveform) {
    ImGui::TextUnformatted(item.label.c_str());
    int frames = item.data.size;
    int layout = std::max(1, item.data.offset);
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size(ImGui::GetContentRegionAvail().x, 120.f);
    std::string id = item.kind == Kind::Meter
                         ? "##meter_"
                         : item.kind == Kind::Waveform ? "##waveform_"
                                                       : "##scope_";
    id += item.label;
    ImGui::InvisibleButton(id.c_str(), size);

    if (item.kind == Kind::Oscilloscope && ImGui::IsItemHovered()) {
      float wheel = ImGui::GetIO().MouseWheel;
      if (wheel != 0.f)
        item.view_duration = std::max(
            0.125, std::min(8., item.view_duration * std::pow(1.25, -wheel)));
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 bottom(origin.x + size.x, origin.y + size.y);
    draw->PushClipRect(origin, bottom, true);
    draw->AddRect(origin, bottom, ui_theme.border);

    SignalHistory &history = signal_histories[&item];
    if (history.samples.empty()) {
      history.samples.assign(signal_history_size, 0.);
      history.write = 0;
      history.count = 0;
    }

    double peak = 0.;
    double sum = 0.;
    for (int frame = 0; frame < frames; frame++) {
      double sample = item.data.data[frame * layout];
      if (!std::isfinite(sample))
        sample = 0.;
      sample = std::max(-signal_display_limit,
                        std::min(signal_display_limit, sample));
      history.samples[(size_t)history.write] = sample;
      history.write = (history.write + 1) % signal_history_size;
      history.count = std::min(signal_history_size, history.count + 1);
    }

    auto sample_at = [&](int index) {
      int first = (history.write - history.count + signal_history_size) %
                  signal_history_size;
      return history.samples[(size_t)((first + index) % signal_history_size)];
    };
    int visible = history.count;
    for (int index = 0; index < visible; index++) {
      double sample = sample_at(index);
      peak = std::max(peak, std::abs(sample));
      sum += sample * sample;
    }
    double rms = visible > 0 ? std::sqrt(sum / (double)visible) : 0.;

    if (item.kind == Kind::Oscilloscope || item.kind == Kind::Waveform) {
      float center = origin.y + size.y * 0.5f;
      draw->AddLine(ImVec2(origin.x, center), ImVec2(bottom.x, center),
                    ui_theme.grid, 1.f);
      if (visible == 0) {
        draw->PopClipRect();
        return;
      }

      int span = std::max(1, std::min(
                                 visible, (int)std::lround(visible *
                                                            item.view_duration)));
      int start = visible - span;

      ImVec2 previous(origin.x,
                      center - (float)sample_at(start) * size.y * 0.45f);
      for (int x = 1; x < (int)size.x; x++) {
        int frame = start + x * (span - 1) /
                              std::max(1, (int)size.x - 1);
        float y = center - (float)sample_at(frame) * size.y * 0.45f;
        ImVec2 current(origin.x + (float)x, y);
        draw->AddLine(previous, current,
                      item.kind == Kind::Waveform ? ui_theme.plot
                                                  : ui_theme.plot_active,
                      2.f);
        previous = current;
      }
    } else {
      float level = (float)std::min(1., peak);
      float rms_level = (float)std::min(1., rms);
      ImVec2 bar_min(origin.x + 12.f, origin.y + 24.f);
      ImVec2 bar_max(bottom.x - 12.f, origin.y + 50.f);
      draw->AddRectFilled(bar_min, bar_max, ui_theme.knob_bg);
      draw->AddRectFilled(bar_min,
                          ImVec2(bar_min.x + (bar_max.x - bar_min.x) * level,
                                 bar_max.y),
                          ui_theme.plot_active);
      float rms_x = bar_min.x + (bar_max.x - bar_min.x) * rms_level;
      draw->AddLine(ImVec2(rms_x, bar_min.y - 4.f),
                    ImVec2(rms_x, bar_max.y + 4.f), ui_theme.point_active, 2.f);
      char text[64];
      std::snprintf(text, sizeof(text), "Peak %.3f  RMS %.3f", peak, rms);
      draw->AddText(ImVec2(bar_min.x, bar_max.y + 12.f),
                    ImGui::ColorConvertFloat4ToU32(ui_theme.text), text);
    }
    draw->PopClipRect();
    return;
  }

  if (item.kind == Kind::DynamicEnvelope) {
    ImGui::TextUnformatted(item.label.c_str());

    auto roots = item.list.data ? item.list.data - item.list.offset : nullptr;
    auto *point = roots && item.list.size > 0
                      ? static_cast<ListPoint *>(roots[0])
                      : nullptr;
    std::vector<ListPoint> points;
    for (int count = 0; point && count < 4096; count++) {
      points.push_back(*point);
      point = point->next;
    }
    if (points.size() < 2)
      return;

    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size(ImGui::GetContentRegionAvail().x, 170.f);
    std::string id = "##dynamic_envelope_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);

    double duration = item.view_duration;
    if (duration <= 0.)
      duration = std::max(1., points.back().time * 1.05);

    if (ImGui::IsItemHovered() && ImGui::GetIO().MouseWheel != 0.) {
      double zoom = std::pow(1.15, -ImGui::GetIO().MouseWheel);
      item.view_duration = std::max(0.05, std::min(1000., duration * zoom));
      duration = item.view_duration;
    }
    float plot_x = origin.x + 12.f;
    float plot_y = origin.y + 12.f;
    float plot_width = size.x - 24.f;
    float plot_height = size.y - 36.f;
    auto point_screen = [&](int index) {
      double x = points[index].time / duration;
      double y = (points[index].value - item.min) / (item.max - item.min);
      return ImVec2(plot_x + (float)(x * plot_width),
                    plot_y + (float)((1. - y) * plot_height));
    };
    auto curve_screen = [&](int segment, double t) {
      const auto &a = points[segment];
      const auto &b = points[segment + 1];
      double y = env_y(t, a.value, b.value, a.curve);
      double normalized_y = (y - item.min) / (item.max - item.min);
      return ImVec2(plot_x + (float)((a.time + (b.time - a.time) * t) /
                                     duration * plot_width),
                    plot_y + (float)((1. - normalized_y) * plot_height));
    };

    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
      item.selected_point = -1;
      item.curve_dragging = false;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      bool shift = ImGui::IsKeyDown(ImGuiKey_LeftShift) ||
                   ImGui::IsKeyDown(ImGuiKey_RightShift);
      float closest = (shift ? 12.f : 20.f) * (shift ? 12.f : 20.f);
      if (shift) {
        for (int segment = 0; segment + 1 < (int)points.size(); segment++) {
          for (int step = 0; step <= 24; step++) {
            ImVec2 p = curve_screen(segment, (double)step / 24.);
            float dx = p.x - mouse.x;
            float dy = p.y - mouse.y;
            float distance = dx * dx + dy * dy;
            if (distance <= closest) {
              closest = distance;
              item.selected_point = segment + 1;
              item.curve_dragging = true;
            }
          }
        }
      } else {
        for (int index = 0; index < (int)points.size(); index++) {
          ImVec2 p = point_screen(index);
          float dx = p.x - mouse.x;
          float dy = p.y - mouse.y;
          float distance = dx * dx + dy * dy;
          if (distance <= closest) {
            closest = distance;
            item.selected_point = index;
          }
        }
      }
      item.dragging = item.selected_point >= 0;
      if (item.dragging && !item.curve_dragging)
        item.drag_offset_x = mouse.x - point_screen(item.selected_point).x;
    }

    if (item.dragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      int index = item.selected_point;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      if (item.curve_dragging && index > 0) {
        double direction = points[index].value >= points[index - 1].value ? 1.
                                                                         : -1.;
        points[index - 1].curve = std::max(
            -1., std::min(1., points[index - 1].curve -
                                  ImGui::GetIO().MouseDelta.y * 0.02 * direction));
      } else {
        double normalized = 1. - (mouse.y - plot_y) / plot_height;
        points[index].value = item.min +
                              std::max(0., std::min(1., normalized)) *
                                  (item.max - item.min);
        if (index > 0) {
          double time = (mouse.x - item.drag_offset_x - plot_x) /
                        plot_width * duration;
          double maximum = index + 1 < (int)points.size()
                               ? points[index + 1].time - min_time_delta
                               : duration;
          points[index].time = std::max(points[index - 1].time + min_time_delta,
                                        std::min(maximum, time));
        }
      }
      int callback_index = item.curve_dragging ? index - 1 : index;
      call_point(item.callback, 0, callback_index,
                 points[callback_index].time,
                 points[callback_index].value,
                 points[callback_index].curve);
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      item.dragging = false;
    }

    if (item.selected_point >= 0 && item.selected_point < (int)points.size() &&
        item.selected_point > 0) {
      double &curve = points[item.selected_point - 1].curve;
      if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        curve = std::min(1., curve + 0.1);
        call_point(item.callback, 0, item.selected_point - 1,
                   points[item.selected_point - 1].time,
                   points[item.selected_point - 1].value, curve);
      }
      if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        curve = std::max(-1., curve - 0.1);
        call_point(item.callback, 0, item.selected_point - 1,
                   points[item.selected_point - 1].time,
                   points[item.selected_point - 1].value, curve);
      }
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                       true);
    draw->AddRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                  ui_theme.border);

    double raw_tick = duration / 6.;
    double magnitude = std::pow(10., std::floor(std::log10(raw_tick)));
    double normalized_tick = raw_tick / magnitude;
    double tick = normalized_tick <= 1. ? magnitude
                                       : normalized_tick <= 2. ? 2. * magnitude
                                       : normalized_tick <= 5. ? 5. * magnitude
                                                               : 10. * magnitude;
    for (double time = 0.; time <= duration + tick * 0.01; time += tick) {
      float x = plot_x + (float)(time / duration * plot_width);
      draw->AddLine(ImVec2(x, plot_y),
                    ImVec2(x, plot_y + plot_height),
                    ui_theme.grid, 1.f);
      char text[32];
      std::snprintf(text, sizeof(text), "%.3g", time);
      ImVec2 text_size = ImGui::CalcTextSize(text);
      draw->AddText(ImVec2(x - text_size.x * 0.5f,
                           plot_y + plot_height + 3.f),
                    ImGui::ColorConvertFloat4ToU32(ui_theme.text), text);
    }
    for (int line = 1; line < 4; line++) {
      float y = plot_y + plot_height * (float)line / 4.f;
      draw->AddLine(ImVec2(plot_x, y), ImVec2(plot_x + plot_width, y),
                    ui_theme.grid, 1.f);
    }

    for (int index = 1; index < (int)points.size(); index++) {
      ImVec2 previous = point_screen(index - 1);
      ImU32 color = item.curve_dragging && item.selected_point == index
                        ? ui_theme.plot_active
                        : ui_theme.knob_track;
      for (int step = 1; step <= 24; step++) {
        ImVec2 current = curve_screen(index - 1, (double)step / 24.);
        draw->AddLine(previous, current, color, 2.f);
        previous = current;
      }
    }
    for (int index = 0; index < (int)points.size(); index++) {
      ImU32 color = index == item.selected_point
                        ? ui_theme.point_active
                        : ui_theme.point;
      draw->AddCircleFilled(point_screen(index), 4.f, color);
    }
    draw->PopClipRect();

    ImGui::NewLine();
    ImGui::PushID(item.label.c_str());
    if (ImGui::Button("+ Point")) {
      int index = item.selected_point >= 0 ? item.selected_point + 1
                                          : (int)points.size();
      double time = index == 0 ? 0. : points[index - 1].time;
      double next = index < (int)points.size()
                        ? points[index].time
                        : time + std::max(0.1, duration * 0.1);
      if (index < (int)points.size()) {
        time = (time + next) * 0.5;
      } else {
        item.view_duration = std::max(duration, next * 1.05);
        time = next;
      }
      double value = index > 0 ? points[index - 1].value : points[0].value;
      call_point(item.callback, 1, index, time, value, 0.);
      item.selected_point = index;
      item.dragging = false;
      ImGui::PopID();
      return;
    }
    ImGui::SameLine();
    if (ImGui::Button("- Point") && points.size() > 2 &&
        item.selected_point > 0) {
      call_point(item.callback, 2, item.selected_point, 0., 0., 0.);
      item.selected_point = std::max(0, item.selected_point - 1);
      item.dragging = false;
      ImGui::PopID();
      return;
    }
    ImGui::PopID();
    return;
  }

  if (item.kind == Kind::Envelope) {
    ImGui::TextUnformatted(item.label.c_str());
    ImGui::TextDisabled("Drag points; Shift-drag or Up/Down changes curve");
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size(ImGui::GetContentRegionAvail().x, 140.f);
    std::string id = "##envelope_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);

    const int point_count = item.data.size / 3;
    if (point_count < 2) {
      return;
    }

    auto point_x = [&](int index) {
      double x = 0.;
      for (int i = 1; i <= index; i++)
        x += item.data.data[(i - 1) * 3 + 1];
      return x;
    };
    double duration = point_x(point_count - 1) * 1.05;
    if (duration <= 0.)
      duration = 1.;
    float plot_x = origin.x + 12.f;
    float plot_y = origin.y + 12.f;
    float plot_width = size.x - 24.f;
    float plot_height = size.y - 42.f;
    auto point_screen = [&](int index) {
      double x = point_x(index) / duration;
      double y = (item.data.data[index * 3] - item.min) /
                 (item.max - item.min);
      return ImVec2(plot_x + (float)(x * plot_width),
                    plot_y + (float)((1. - y) * plot_height));
    };
    auto curve_screen = [&](int segment, double t) {
      double x0 = point_x(segment);
      double x1 = point_x(segment + 1);
      double y0 = item.data.data[segment * 3];
      double y1 = item.data.data[(segment + 1) * 3];
      double y = env_y(t, y0, y1, item.data.data[segment * 3 + 2]);
      double normalized_y = (y - item.min) / (item.max - item.min);
      return ImVec2(plot_x + (float)(((x0 + (x1 - x0) * t) / duration) *
                                    plot_width),
                    plot_y + (float)((1. - normalized_y) * plot_height));
    };

    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
      item.selected_point = -1;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      item.curve_dragging = false;
      bool shift = ImGui::IsKeyDown(ImGuiKey_LeftShift) ||
                   ImGui::IsKeyDown(ImGuiKey_RightShift);
      if (shift) {
        float closest = 12.f * 12.f;
        for (int segment = 0; segment < point_count - 1; segment++) {
          for (int step = 0; step <= 24; step++) {
            ImVec2 p = curve_screen(segment, (double)step / 24.);
            float dx = p.x - mouse.x;
            float dy = p.y - mouse.y;
            float distance = dx * dx + dy * dy;
            if (distance <= closest) {
              closest = distance;
              item.selected_point = segment;
              item.curve_dragging = true;
            }
          }
        }
      } else {
        float closest = 20.f * 20.f;
        for (int i = 0; i < point_count; i++) {
          ImVec2 p = point_screen(i);
          float dx = p.x - mouse.x;
          float dy = p.y - mouse.y;
          float distance = dx * dx + dy * dy;
          if (distance <= closest) {
            closest = distance;
            item.selected_point = i;
          }
        }
      }
      item.dragging = item.selected_point >= 0;
      if (item.dragging && !item.curve_dragging)
        item.drag_offset_x = ImGui::GetIO().MousePos.x -
                             point_screen(item.selected_point).x;
    }

    if (item.dragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      int index = item.selected_point;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      bool curve_drag = item.curve_dragging;
      if (curve_drag && index > 0) {
        double &curve = item.data.data[(index - 1) * 3 + 2];
        double direction = item.data.data[index * 3] >=
                                   item.data.data[(index - 1) * 3]
                               ? 1.
                               : -1.;
        curve = std::max(-1., std::min(1., curve -
            ImGui::GetIO().MouseDelta.y * 0.02 * direction));
      } else {
        double y = 1. - (mouse.y - plot_y) / plot_height;
        y = std::max(0., std::min(1., y));
        item.data.data[index * 3] = item.min + y * (item.max - item.min);
      }

      if (!curve_drag && index > 0 && index < point_count - 1) {
        double x = (mouse.x - item.drag_offset_x - plot_x) /
                   plot_width * duration;
        x = std::max(0., std::min(duration, x));
        double current = point_x(index);
        double delta = x - current;
        double &previous = item.data.data[(index - 1) * 3 + 1];
        double &next = item.data.data[index * 3 + 1];
        double shift = std::max(min_time_delta - previous,
                                std::min(next - min_time_delta, delta));
        previous += shift;
        next -= shift;
      }

    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      item.dragging = false;
    }

    if (item.selected_point >= 0) {
      int index = item.selected_point;
      if (index > 0) {
        double &curve = item.data.data[(index - 1) * 3 + 2];
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
          curve = std::min(1., curve + 0.1);
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
          curve = std::max(-1., curve - 0.1);
        if (ImGui::IsKeyPressed(ImGuiKey_0))
          curve = 0.;
      }
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                       true);
    draw->AddRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                  ui_theme.border);
    double raw_tick = duration / 6.;
    double magnitude = std::pow(10., std::floor(std::log10(raw_tick)));
    double normalized_tick = raw_tick / magnitude;
    double tick = normalized_tick <= 1. ? magnitude
                                       : normalized_tick <= 2. ? 2. * magnitude
                                       : normalized_tick <= 5. ? 5. * magnitude
                                                               : 10. * magnitude;
    for (double time = 0.; time <= duration + tick * 0.01; time += tick) {
      float x = plot_x + (float)(time / duration * plot_width);
      draw->AddLine(ImVec2(x, plot_y),
                    ImVec2(x, plot_y + plot_height),
                    ui_theme.grid, 1.f);
      char text[32];
      std::snprintf(text, sizeof(text), "%.3g", time);
      ImVec2 text_size = ImGui::CalcTextSize(text);
      draw->AddText(ImVec2(x - text_size.x * 0.5f,
                           plot_y + plot_height + 3.f),
                    ImGui::ColorConvertFloat4ToU32(ui_theme.text), text);
    }
    for (int line = 1; line < 4; line++) {
      float y = plot_y + plot_height * (float)line / 4.f;
      draw->AddLine(ImVec2(plot_x, y), ImVec2(plot_x + plot_width, y),
                    ui_theme.grid, 1.f);
    }
    for (int i = 1; i < point_count; i++) {
      ImVec2 start = point_screen(i - 1);
      ImVec2 end = point_screen(i);
      double curve = item.data.data[(i - 1) * 3 + 2];
      ImVec2 previous = start;
      for (int step = 1; step <= 24; step++) {
        double t = (double)step / 24.;
        double y0 = item.data.data[(i - 1) * 3];
        double y1 = item.data.data[i * 3];
        double y = env_y(t, y0, y1, curve);
        double normalized_y = (y - item.min) / (item.max - item.min);
        ImVec2 current(start.x + (float)(end.x - start.x) * (float)t,
                       plot_y + (float)((1. - normalized_y) * plot_height));
        ImU32 color = item.curve_dragging && item.selected_point == i
                          ? ui_theme.plot_active
                          : ui_theme.knob_track;
        draw->AddLine(previous, current, color, 2.f);
        previous = current;
      }
    }
    for (int i = 0; i < point_count; i++) {
      ImVec2 point = point_screen(i);
      ImU32 color = i == item.selected_point ? ui_theme.point_active
                                             : ui_theme.point;
      draw->AddCircleFilled(point, 4.f, color);
    }
    draw->PopClipRect();
    return;
  }

  if (item.kind == Kind::ADSR) {
    ImGui::TextUnformatted(item.label.c_str());
    ImGui::TextDisabled("Attack, decay, sustain, hold, release");
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size(ImGui::GetContentRegionAvail().x, 140.f);
    std::string id = "##adsr_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);

    double attack = std::max(0., item.data.data[0]);
    double decay = std::max(0., item.data.data[1]);
    double sustain = std::max(0., std::min(1., item.data.data[2]));
    double hold = std::max(0., item.data.data[3]);
    double release = std::max(0., item.data.data[4]);
    double attack_curve = std::max(-1., std::min(1., item.data.data[5]));
    double decay_curve = std::max(-1., std::min(1., item.data.data[6]));
    double release_curve = std::max(-1., std::min(1., item.data.data[7]));
    double total = attack + decay + hold + release;
    double duration = item.view_duration;
    if (duration <= 0.) {
      duration = std::max(1., total * 1.25);
      item.view_duration = duration;
    }
    if (ImGui::IsItemHovered() && ImGui::GetIO().MouseWheel != 0.) {
      double zoom = std::pow(1.15, -ImGui::GetIO().MouseWheel);
      item.view_duration = std::max(0.05, std::min(1000., duration * zoom));
      duration = item.view_duration;
    }
    float plot_x = origin.x + 12.f;
    float plot_y = origin.y + 12.f;
    float plot_width = size.x - 24.f;
    float plot_height = size.y - 42.f;
    auto point_screen = [&](int index) {
      double time = index == 0 ? 0. : attack;
      double value = index == 0 ? 0. : 1.;
      if (index >= 2) {
        time = attack + decay;
        value = sustain;
      }
      if (index == 3) {
        time += hold;
      }
      if (index == 4) {
        time += hold + release;
        value = 0.;
      }
      return ImVec2(plot_x + (float)(time / duration * plot_width),
                    plot_y + (float)((1. - value) * plot_height));
    };

    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
      item.selected_point = -1;
      item.curve_dragging = false;
      float closest = 16.f * 16.f;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      bool shift = ImGui::IsKeyDown(ImGuiKey_LeftShift) ||
                   ImGui::IsKeyDown(ImGuiKey_RightShift);
      if (shift) {
        for (int segment : {0, 1, 3}) {
          ImVec2 start = point_screen(segment);
          ImVec2 end = point_screen(segment + 1);
          double curve = segment == 0 ? attack_curve
                                      : segment == 1 ? decay_curve
                                                     : release_curve;
          for (int step = 0; step <= 24; step++) {
            double t = (double)step / 24.;
            double value = env_y(t, (1. - (start.y - plot_y) / plot_height),
                                 (1. - (end.y - plot_y) / plot_height), curve);
            ImVec2 point(start.x + (end.x - start.x) * (float)t,
                         plot_y + (float)((1. - value) * plot_height));
            float dx = point.x - mouse.x;
            float dy = point.y - mouse.y;
            float distance = dx * dx + dy * dy;
            if (distance <= closest) {
              closest = distance;
              item.selected_point = segment;
              item.curve_dragging = true;
            }
          }
        }
      } else {
        for (int index : {1, 2, 3, 4}) {
          ImVec2 point = point_screen(index);
          float dx = point.x - mouse.x;
          float dy = point.y - mouse.y;
          float distance = dx * dx + dy * dy;
          if (distance <= closest) {
            closest = distance;
            item.selected_point = index;
          }
        }
      }
      item.dragging = item.selected_point >= 0;
    }

    if (item.dragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      ImVec2 mouse = ImGui::GetIO().MousePos;
      double time = std::max(
          0., (double)(mouse.x - plot_x) / plot_width * duration);
      double value = std::max(
          0., std::min(1., 1. - (double)(mouse.y - plot_y) / plot_height));
      if (item.curve_dragging) {
        double direction = item.selected_point == 0 ? 1.
                           : item.selected_point == 1 ? sustain - 1.
                                                       : -sustain;
        double *curve = item.selected_point == 0
                            ? &item.data.data[5]
                            : item.selected_point == 1 ? &item.data.data[6]
                                                       : &item.data.data[7];
        *curve = std::max(-1., std::min(1., *curve -
            ImGui::GetIO().MouseDelta.y * 0.02 * direction));
      } else if (item.selected_point == 1) {
        attack = std::min(time, duration - decay - hold - release);
        item.data.data[0] = std::max(0., attack);
      } else if (item.selected_point == 2) {
        double boundary = std::max(attack, time);
        double maximum = duration - hold - release;
        boundary = std::min(boundary, maximum);
        item.data.data[1] = std::max(0., boundary - attack);
        item.data.data[2] = value;
      } else if (item.selected_point == 3) {
        double boundary = std::max(attack + decay, time);
        item.data.data[3] = std::max(0., boundary - attack - decay);
        item.data.data[2] = value;
      } else {
        double boundary = std::max(attack + decay + hold, time);
        item.data.data[4] = std::max(0., boundary - attack - decay - hold);
      }
      attack = std::max(0., item.data.data[0]);
      decay = std::max(0., item.data.data[1]);
      sustain = std::max(0., std::min(1., item.data.data[2]));
      hold = std::max(0., item.data.data[3]);
      release = std::max(0., item.data.data[4]);
      attack_curve = std::max(-1., std::min(1., item.data.data[5]));
      decay_curve = std::max(-1., std::min(1., item.data.data[6]));
      release_curve = std::max(-1., std::min(1., item.data.data[7]));
      total = attack + decay + hold + release;
      if (total >= duration * 0.95) {
        duration = std::max(duration, total * 1.25);
        item.view_duration = duration;
      }
      call_adshr(item.callback, attack, decay, sustain, hold, release,
                 attack_curve, decay_curve, release_curve);
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      item.dragging = false;
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                       true);
    draw->AddRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                  ui_theme.border);
    double tick = duration / 6.;
    for (int index = 0; index <= 6; index++) {
      float x = plot_x + plot_width * (float)index / 6.f;
      draw->AddLine(ImVec2(x, plot_y), ImVec2(x, plot_y + plot_height),
                    ui_theme.grid, 1.f);
      char text[32];
      std::snprintf(text, sizeof(text), "%.3g", tick * index);
      draw->AddText(ImVec2(x - ImGui::CalcTextSize(text).x * 0.5f,
                           plot_y + plot_height + 3.f),
                    ImGui::ColorConvertFloat4ToU32(ui_theme.text), text);
    }
    for (int index = 1; index < 4; index++) {
      float y = plot_y + plot_height * (float)index / 4.f;
      draw->AddLine(ImVec2(plot_x, y), ImVec2(plot_x + plot_width, y),
                    ui_theme.grid, 1.f);
    }
    for (int segment : {0, 1, 3}) {
      ImVec2 previous = point_screen(segment);
      double curve = segment == 0 ? attack_curve
                                  : segment == 1 ? decay_curve : release_curve;
      for (int step = 1; step <= 24; step++) {
        double t = (double)step / 24.;
        double y0 = segment == 0 ? 0. : segment == 1 ? 1. : sustain;
        double y1 = segment == 0 ? 1. : segment == 1 ? sustain : 0.;
        double value = env_y(t, y0, y1, curve);
        ImVec2 current(point_screen(segment).x +
                           (point_screen(segment + 1).x - point_screen(segment).x) *
                               (float)t,
                       plot_y + (float)((1. - value) * plot_height));
        draw->AddLine(previous, current,
                      item.dragging && item.curve_dragging &&
                              item.selected_point == segment
                          ? ui_theme.plot_active
                          : ui_theme.knob_track,
                      2.f);
        previous = current;
      }
    }
    draw->AddLine(point_screen(2), point_screen(3),
                  item.dragging && item.selected_point == 2
                      ? ui_theme.plot_active
                      : ui_theme.knob_track,
                  2.f);
    for (int index : {0, 1, 2, 3, 4}) {
      draw->AddCircleFilled(
          point_screen(index), 4.f,
          !item.curve_dragging && index == item.selected_point
              ? ui_theme.point_active
              : ui_theme.point);
    }
    draw->PopClipRect();
    return;
  }

  if (item.kind == Kind::Matrix) {
    ImGui::TextUnformatted(item.label.c_str());
    int rows = item.matrix.size;
    int cols = rows > 0 ? item.matrix.data[0].size : 0;
    if (rows <= 0 || cols <= 0)
      return;

    ImGui::PushID(item.label.c_str());
    if (ImGui::BeginTable("matrix", cols, ImGuiTableFlags_SizingFixedFit)) {
      for (int row = 0; row < rows; row++) {
        if (item.matrix.data[row].size != cols)
          continue;
        ImGui::TableNextRow();
        for (int col = 0; col < cols; col++) {
          ImGui::TableSetColumnIndex(col);
          ImGui::PushID(row * cols + col);
          ImVec2 size(28.f, 28.f);
          ImGui::InvisibleButton("dial", size);
          double &value = item.matrix.data[row].data[col];
          double old = value;
          if (ImGui::IsItemActive()) {
            value -= ImGui::GetIO().MouseDelta.y *
                     (item.max - item.min) / 180.;
            value = std::max(item.min, std::min(item.max, value));
          }
          if (value != old)
            call(item.callback);

          ImVec2 center = ImGui::GetItemRectMin();
          center.x += size.x * 0.5f;
          center.y += size.y * 0.5f;
          float norm = (float)((value - item.min) /
                               (item.max - item.min));
          float start = 2.35f;
          float end = 7.07f;
          ImDrawList *draw = ImGui::GetWindowDrawList();
          draw->AddCircleFilled(center, 10.f, ui_theme.knob_bg);
          draw->PathArcTo(center, 12.f, start, end, 16);
          draw->PathStroke(ui_theme.knob_track, false, 2.f);
          float angle = start + (end - start) * norm;
          draw->PathArcTo(center, 12.f, start, angle, 16);
          draw->PathStroke(ui_theme.knob_value, false, 2.f);
          ImGui::PopID();
        }
      }
      ImGui::EndTable();
    }
    ImGui::PopID();
    return;
  }

  if (item.kind == Kind::Dropdown) {
    int selected = (int)item.data.data[0];
    selected = std::max(0, std::min(selected, item.choices.size - 1));
    std::string preview(item.choices.data[selected].chars +
                            item.choices.data[selected].offset,
                        item.choices.data[selected].size);
    if (ImGui::BeginCombo(item.label.c_str(), preview.c_str())) {
      for (int i = 0; i < item.choices.size; i++) {
        const _String &choice = item.choices.data[i];
        std::string text(choice.chars + choice.offset, choice.size);
        bool active = i == selected;
        if (ImGui::Selectable(text.c_str(), active)) {
          item.data.data[0] = i;
          call_choice(item.callback, i, choice);
        }
        if (active)
          ImGui::SetItemDefaultFocus();
      }
      ImGui::EndCombo();
    }
    return;
  }

  if (item.kind == Kind::Array) {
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
      if (item.data.data[index] != value) {
        item.data.data[index] = value;
        call(item.callback);
      }
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 bottom(origin.x + size.x, origin.y + size.y);
    draw->PushClipRect(origin, bottom, true);
    draw->AddRect(origin, bottom, ui_theme.border);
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
                    ui_theme.knob_track, 2.f);
    }
    for (int i = 0; i < item.data.size; i++) {
      float x = origin.x + size.x * (float)i /
                              (float)std::max(1, item.data.size - 1);
      float y = origin.y + size.y *
                              (1.f - (float)((item.data.data[i] - item.min) /
                                             (item.max - item.min)));
      draw->AddCircleFilled(ImVec2(x, y), 4.f,
                            ImGui::IsItemActive() ? ui_theme.point_active
                                                  : ui_theme.point);
    }
    draw->PopClipRect();
    return;
  }

  ImGui::TextUnformatted(item.label.c_str());
  std::string id = "##plot_" + item.label;
  ImGui::PlotLines(id.c_str(), plot_value, &item, item.data.size, 0, nullptr,
                   (float)item.min, (float)item.max, ImVec2(-1.f, 90.f));
}

void draw_items(std::vector<Item> &items) {
  std::vector<std::string> open;
  int previous_row = 0;
  for (Item &item : items) {
    size_t common = 0;
    while (common < open.size() && common < item.groups.size() &&
           open[common] == item.groups[common])
      common++;

    while (open.size() > common) {
      if (open.back().rfind(panel_prefix, 0) == 0)
        ImGui::EndChild();
      else
        ImGui::Unindent();
      open.pop_back();
    }

    while (open.size() < item.groups.size()) {
      const std::string &group = item.groups[open.size()];
      if (group.rfind(panel_prefix, 0) == 0) {
        std::string title = group.substr(panel_prefix.size());
        ImGui::BeginChild(title.c_str(), ImVec2(0.f, panel_height),
                          ImGuiChildFlags_Borders |
                          ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::SeparatorText(title.c_str());
      } else {
        ImGui::SeparatorText(group.c_str());
        ImGui::Indent();
      }
      open.push_back(group);
    }

    if (item.row_depth > 0 && previous_row == item.row_depth)
      ImGui::SameLine();

    draw_item(item);
    previous_row = item.row_depth;
  }

  while (!open.empty()) {
    if (open.back().rfind(panel_prefix, 0) == 0)
      ImGui::EndChild();
    else
      ImGui::Unindent();
    open.pop_back();
  }

  for (const PendingPoint &pending : pending_points) {
    reinterpret_cast<void (*)(int32_t, int32_t, double, double, double)>(
        pending.callback.fn)(pending.op, pending.index, pending.time,
                             pending.value, pending.curve);
  }
  pending_points.clear();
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
  item_list().push_back({Kind::Button, label, {}, {}, {}, {}, 0., 1., groups,
                         callback, row_depth, -1, false, 0.f, false, 0.});
}

extern "C" void ylc_imgui_key_input(const char *label, YlcClosure callback) {
  if (!label || !callback.fn)
    return;
  item_list().push_back({Kind::KeyInput, label, {}, {}, {}, {}, 0., 1., groups,
                         callback, row_depth, -1, false, 0.f, false, 0.});
}

extern "C" void ylc_imgui_value(const char *label, _DoubleArray data) {
  add(Kind::Value, label, data, 0., 1.);
}

extern "C" void ylc_imgui_text(const char *text) {
  if (!text)
    return;
  item_list().push_back({Kind::Text, text, {}, {}, {}, {}, 0., 1., groups, {},
                         row_depth, -1, false, 0.f, false, 0.});
}

extern "C" void ylc_imgui_array(const char *label, _DoubleArray data,
                                 double min, double max, YlcClosure callback) {
  add(Kind::Array, label, data, min, max, callback);
}

extern "C" void ylc_imgui_oscilloscope(const char *label,
                                        const double *samples, int frames,
                                        int layout) {
  add_signal(Kind::Oscilloscope, label, samples, frames, layout);
}

extern "C" void ylc_imgui_meter(const char *label, const double *samples,
                                 int frames, int layout) {
  add_signal(Kind::Meter, label, samples, frames, layout);
}

extern "C" void ylc_imgui_waveform(const char *label, const double *samples,
                                    int frames, int layout) {
  add_signal(Kind::Waveform, label, samples, frames, layout);
}

extern "C" void ylc_imgui_matrix(const char *label, _DoubleArrayMatrix matrix,
                                  double min, double max,
                                  YlcClosure callback) {
  if (!label || !matrix.data || matrix.size <= 0 || max <= min)
    return;
  item_list().push_back({Kind::Matrix, label, {}, matrix, {}, {}, min, max, groups,
                         callback, row_depth, -1, false, 0.f, false, 0.});
}

extern "C" void ylc_imgui_dropdown(const char *label, _StringArray choices,
                                    _DoubleArray selected,
                                    YlcClosure callback) {
  if (!label || !choices.data || choices.size <= 0 || !selected.data ||
      selected.size <= 0)
    return;
  item_list().push_back({Kind::Dropdown, label, selected, {}, choices, {}, 0.,
                         choices.size - 1., groups, callback, row_depth, -1,
                         false, 0.f, false, 0.});
}

extern "C" void ylc_imgui_envelope(const char *label, _DoubleArray data,
                                    double min, double max) {
  add(Kind::Envelope, label, data, min, max);
}

extern "C" void ylc_imgui_adshr(const char *label, _DoubleArray data,
                                 YlcClosure callback) {
  if (!label || !data.data || data.size < 8)
    return;
  add(Kind::ADSR, label, data, 0., 1., callback);
}

extern "C" void ylc_imgui_dynamic_envelope(
    const char *label, _ListArray list, double min, double max,
    YlcClosure callback) {
  if (!label || !list.data || list.size <= 0 || max <= min)
    return;
  item_list().push_back({Kind::DynamicEnvelope, label, {}, {}, {}, list, min, max,
                         groups, callback, row_depth, -1, false, 0.f, false, 0.});
}

extern "C" void ylc_imgui_group(const char *label, YlcClosure build) {
  groups.emplace_back(label ? label : "Group");
  call(build);
  groups.pop_back();
}

extern "C" void ylc_imgui_panel(const char *label, YlcClosure build) {
  groups.push_back(panel_prefix + (label ? label : "Panel"));
  call(build);
  groups.pop_back();
}

void build_items(YlcClosure build, std::vector<Item> &target) {
  target.clear();
  groups.clear();
  row_depth = 0;
  item_target = &target;
  call(build);
  item_target = &items;
  groups.clear();
}

extern "C" void ylc_imgui_monitor_window(const char *title, int width,
                                           int height, YlcClosure build) {
  WindowSpec spec;
  spec.title = title ? title : "Monitoring";
  spec.width = width;
  spec.height = height;
  build_items(build, spec.items);
  extra_windows.push_back(std::move(spec));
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
  WindowSpec main;
  main.title = title ? title : "YLC";
  main.width = width;
  main.height = height;
  build_items(build, main.items);

  if (!SDL_Init(SDL_INIT_VIDEO))
    return;
  SDL_Window *window = SDL_CreateWindow(main.title.c_str(), main.width,
                                        main.height,
                                        SDL_WINDOW_RESIZABLE);
  SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
  if (!window || !renderer)
    return;

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::StyleColorsLight();
  apply_theme();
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
    ImGui::Begin(main.title.c_str());
    keep_window_visible();
    draw_items(main.items);
    ImGui::End();

    for (WindowSpec &extra : extra_windows) {
      ImGui::SetNextWindowSize(ImVec2((float)extra.width, (float)extra.height),
                               ImGuiCond_FirstUseEver);
      ImGui::Begin(extra.title.c_str());
      draw_items(extra.items);
      ImGui::End();
    }
    ImGui::Render();

    SDL_SetRenderDrawColor(renderer, 220, 224, 230, 255);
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
  extra_windows.clear();
}
