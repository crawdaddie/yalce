#include "../../lang/ylc_datatypes.h"
extern "C" {
#include "../../lang/common.h"
void __ylc_dup(void *ptr);
}
#include "vendor/imgui/backends/imgui_impl_sdl3.h"
#include "vendor/imgui/backends/imgui_impl_sdlrenderer3.h"
#include "vendor/imgui/imgui.h"
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

extern "C" int ctx_main_scope_read(double *dst, int max_frames);
extern "C" int ctx_sample_rate();

constexpr double min_time_delta = 0.001;
constexpr char app_id[] = "ylc-imgui";
constexpr double signal_display_limit = 4.;
constexpr float panel_height = 300.f;
constexpr float signal_item_height = 120.f;
constexpr float spectrum_item_height = 220.f;
constexpr float meter_bar_height = 26.f;
constexpr float meter_channel_step = 34.f;
constexpr float meter_overlay_height =
    meter_channel_step + meter_bar_height + 4.f;
constexpr int signal_history_size = 2048;
constexpr double scope_min_zoom = 0.125;
constexpr double scope_max_zoom = 8.;
constexpr float meter_warning = 0.7f;
constexpr float meter_clip = 0.9f;
constexpr int meter_segments = 48;
constexpr double meter_full_scale = 1.;
constexpr int spectrum_band_count = 96;
constexpr double spectrum_min_frequency = 40.;
constexpr double spectrum_max_frequency = 20000.;
constexpr double spectrum_floor_db = -72.;
constexpr double spectrum_silence = 1e-12;
constexpr float spectrum_attack_seconds = 0.025f;
constexpr float spectrum_release_seconds = 0.18f;
constexpr float spectrum_peak_hold_seconds = 0.75f;
constexpr float spectrum_peak_fall_per_second = 0.6f;
constexpr double two_pi = 6.283185307179586;
const ImVec4 overlay_slider_bg(0.f, 0.f, 0.f, 0.f);
const ImVec4 overlay_slider_hovered(0.f, 0.f, 0.f, 0.f);
const ImVec4 overlay_slider_active(0.f, 0.f, 0.f, 0.f);
const std::string panel_prefix = "\x01"
                                 "panel:";
const std::string static_group_prefix = "\x01"
                                        "static-group:";
const std::string overlay_prefix = "\x01"
                                   "overlay:";
const std::string overlay_shift_prefix = "\x01"
                                         "overlay-shift:";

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
    ImVec4(0.86f, 0.88f, 0.91f, 1.f), ImVec4(0.82f, 0.84f, 0.87f, 1.f),
    ImVec4(0.78f, 0.80f, 0.84f, 1.f), ImVec4(0.84f, 0.78f, 0.80f, 1.f),
    ImVec4(0.92f, 0.70f, 0.73f, 1.f), ImVec4(0.68f, 0.70f, 0.74f, 1.f),
    ImVec4(0.72f, 0.74f, 0.78f, 1.f), ImVec4(0.12f, 0.13f, 0.16f, 1.f),
    IM_COL32(105, 112, 124, 255),     IM_COL32(110, 116, 128, 150),
    IM_COL32(145, 48, 62, 255),       IM_COL32(190, 48, 65, 255),
    IM_COL32(245, 246, 248, 255),     IM_COL32(210, 45, 62, 255),
    IM_COL32(205, 208, 214, 255),     IM_COL32(125, 130, 140, 255),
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

void call_int(YlcClosure callback, int32_t value) {
  if (callback.fn) {
    reinterpret_cast<void (*)(int32_t)>(callback.fn)(value);
  }
}

void call_adshr(YlcClosure callback, double attack, double decay,
                double sustain, double hold, double release,
                double attack_curve, double decay_curve, double release_curve) {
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
  Bars,
  Envelope,
  DynamicEnvelope,
  Matrix,
  Markov,
  Dropdown,
  ADSR,
  ADSRValues,
  Oscilloscope,
  Meter,
  Spectrum,
  Waveform,
  Timeline,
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
  _DoubleArray flat_matrix;
  int matrix_rows;
  int matrix_cols;
  int selected_segment;
  int sample_rate;
  struct {
    int block = -1;
    int page = 0;
    int drag = -1;
    int offset = 0;
    bool resize = false;
  } timeline{};
};

struct WindowSpec {
  std::string title;
  int width;
  int height;
  std::vector<Item> items;
};

struct SignalHistory {
  std::vector<double> samples;
  int channels;
  int write;
  int count;
};

struct SignalSelection {
  int start;
  int end;
  bool active;
};

struct SpectrumState {
  float levels[spectrum_band_count] = {};
  float peaks[spectrum_band_count] = {};
  float peak_age[spectrum_band_count] = {};
};

double display_sample(double sample) {
  return std::isfinite(sample)
             ? std::clamp(sample, -signal_display_limit, signal_display_limit)
             : 0.;
}

void update_spectrum(SpectrumState &spectrum, const double *samples, int frames,
                     int sample_rate, double max_frequency, float dt) {
  constexpr int channels = 2;
  double band_ratio = std::pow(max_frequency / spectrum_min_frequency,
                               1. / (double)spectrum_band_count);
  const float attack = 1.f - std::exp(-dt / spectrum_attack_seconds);
  const float release = 1.f - std::exp(-dt / spectrum_release_seconds);

  int window_frames = 0;
  double window_sum = 0.;
  double windowed[signal_history_size * channels];

  // Widen the Hann response for treble so tones between bands stay visible.
  constexpr double hann_3db_bins = 1.44;
  for (int band = 0; band < spectrum_band_count; band++) {
    double frequency =
        spectrum_min_frequency * std::pow(band_ratio, band + 0.5);
    double spacing = frequency * (band_ratio - 1.);
    int count =
        (int)std::min(double(frames), hann_3db_bins * sample_rate / spacing);
    if (count != window_frames) {
      window_frames = count;
      window_sum = 0.;
      for (int frame = 0; frame < count; frame++) {
        double window =
            count > 1 ? 0.5 - 0.5 * std::cos(two_pi * frame / (count - 1)) : 1.;
        window_sum += window;
        for (int channel = 0; channel < channels; channel++) {
          windowed[(size_t)frame * channels + channel] =
              samples[(frames - count + frame) * channels + channel] * window;
        }
      }
    }

    double coefficient = 2. * std::cos(two_pi * frequency / sample_rate);
    double power = 0.;
    for (int channel = 0; channel < channels; channel++) {
      double previous = 0.;
      double before_previous = 0.;
      for (int frame = 0; frame < count; frame++) {
        double current = windowed[(size_t)frame * channels + channel] +
                         coefficient * previous - before_previous;
        before_previous = previous;
        previous = current;
      }

      power +=
          std::max(0., previous * previous + before_previous * before_previous -
                           coefficient * previous * before_previous);
    }

    double magnitude =
        window_sum > 0. ? 2. * std::sqrt(power / channels) / window_sum : 0.;
    double db = 20. * std::log10(std::max(magnitude, spectrum_silence));
    float level = std::clamp(1. - db / spectrum_floor_db, 0., 1.);
    float &shown = spectrum.levels[band];
    shown += (level - shown) * (level > shown ? attack : release);

    // Hold raw transients even when the displayed trace is still rising.
    float &held = spectrum.peaks[band];
    float &age = spectrum.peak_age[band];
    if (level >= held) {
      held = level;
      age = 0.f;
      continue;
    }

    age += dt;
    if (age > spectrum_peak_hold_seconds) {
      float fall_time = std::min(dt, age - spectrum_peak_hold_seconds);
      held = std::max(level, held - spectrum_peak_fall_per_second * fall_time);
    }
  }
}

// Flatten the tangent at each turning point so narrow peaks keep their height.
float spectrum_at(const float *levels, float position) {
  float index = std::clamp(position * spectrum_band_count - 0.5f, 0.f,
                           float(spectrum_band_count - 1));
  int i = std::min(int(index), spectrum_band_count - 2);
  float t = index - i;
  auto slope = [](float a, float b) {
    return a * b > 0.f ? 2.f * a * b / (a + b) : 0.f;
  };

  float left = levels[i];
  float right = levels[i + 1];
  float delta = right - left;
  float start = slope(left - levels[std::max(0, i - 1)], delta);
  float end =
      slope(delta, levels[std::min(spectrum_band_count - 1, i + 2)] - right);
  return left + t * t * (3.f - 2.f * t) * delta +
         t * (1.f - t) * ((1.f - t) * start - t * end);
}

void draw_spectrum(ImDrawList *draw, ImVec2 origin, ImVec2 bottom,
                   const SpectrumState &spectrum, double max_frequency,
                   const ImVec2 *mouse) {
  const float font = ImGui::GetFontSize();
  ImVec2 lo(origin.x + 3.f * font, origin.y + font * 0.75f);
  ImVec2 hi(bottom.x - font, bottom.y - font - 7.f);
  float width = hi.x - lo.x;
  float height = hi.y - lo.y;
  if (width <= 0.f || height <= 0.f) {
    return;
  }

  const ImU32 grid = ImGui::GetColorU32(ui_theme.grid, 0.42f);
  const ImU32 labels = ImGui::GetColorU32(ImGuiCol_Text, 0.78f);
  draw->AddRectFilled(lo, hi, ui_theme.knob_bg);
  constexpr int db_step = 12;
  for (int db = 0; db >= spectrum_floor_db; db -= db_step) {
    float y = lo.y + height * (db / spectrum_floor_db);
    draw->AddLine(ImVec2(lo.x, y), ImVec2(hi.x, y), grid);
    char text[16];
    std::snprintf(text, sizeof(text), db == 0 ? "%d dB" : "%d", db);
    draw->AddText(
        ImVec2(lo.x - ImGui::CalcTextSize(text).x - 6.f, y - font * 0.5f),
        labels, text);
  }

  draw->AddText(ImVec2(lo.x - ImGui::CalcTextSize("Hz").x - 6.f, hi.y + 3.f),
                labels, "Hz");
  const double range = max_frequency / spectrum_min_frequency;
  float next_label = lo.x;
  for (double hz :
       {50., 100., 200., 500., 1000., 2000., 5000., 10000., 20000.}) {
    if (hz > max_frequency) {
      break;
    }

    float x =
        lo.x + width * std::log(hz / spectrum_min_frequency) / std::log(range);
    draw->AddLine(ImVec2(x, lo.y), ImVec2(x, hi.y), grid);
    char text[16];
    if (hz >= 1000.) {
      std::snprintf(text, sizeof(text), "%.0fk", hz / 1000.);
    } else {
      std::snprintf(text, sizeof(text), "%.0f", hz);
    }
    float label_width = ImGui::CalcTextSize(text).x;
    float start = x - label_width * 0.5f;
    if (start >= next_label) {
      draw->AddText(ImVec2(start, hi.y + 3.f), labels, text);
      next_label = start + label_width + font * 0.5f;
    }
  }

  constexpr int steps_per_band = 4;
  constexpr int steps = spectrum_band_count * steps_per_band;
  ImVec2 trace[steps + 1], peaks[steps + 1];
  for (int i = 0; i <= steps; i++) {
    float position = float(i) / steps;
    float x = lo.x + position * width;
    float level = spectrum_at(spectrum.levels, position);
    float peak = spectrum_at(spectrum.peaks, position);
    trace[i] = ImVec2(x, hi.y - height * level);
    peaks[i] = ImVec2(x, hi.y - height * std::max(level, peak));
  }

  // Fade each strip to the baseline without antialiased seams between strips.
  const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
  const ImU32 top = ImGui::GetColorU32(ui_theme.plot_active, 0.32f);
  const ImU32 base = ImGui::GetColorU32(ui_theme.plot_active, 0.03f);
  constexpr int vertices_per_strip = 6;
  draw->PrimReserve(steps * vertices_per_strip, steps * vertices_per_strip);
  for (int i = 1; i <= steps; i++) {
    ImVec2 a = trace[i - 1], b = trace[i];
    draw->PrimVtx(a, uv, top);
    draw->PrimVtx(b, uv, top);
    draw->PrimVtx(ImVec2(b.x, hi.y), uv, base);
    draw->PrimVtx(a, uv, top);
    draw->PrimVtx(ImVec2(b.x, hi.y), uv, base);
    draw->PrimVtx(ImVec2(a.x, hi.y), uv, base);
  }
  draw->AddPolyline(peaks, steps + 1, ImGui::GetColorU32(ui_theme.plot, 0.6f),
                    1.f);
  draw->AddPolyline(trace, steps + 1, ui_theme.plot_active, 2.f);

  if (!mouse || !ImGui::IsMouseHoveringRect(lo, hi)) {
    return;
  }

  float x = mouse->x;
  float position = (x - lo.x) / width;
  double hz = spectrum_min_frequency * std::pow(range, position);
  float level = spectrum_at(spectrum.levels, position);
  float peak = std::max(level, spectrum_at(spectrum.peaks, position));
  float y = hi.y - height * level;
  draw->AddLine(ImVec2(x, lo.y), ImVec2(x, hi.y), ui_theme.border);
  draw->AddLine(ImVec2(lo.x, y), ImVec2(x, y), ui_theme.border);
  draw->AddCircleFilled(ImVec2(x, y), 4.f, ui_theme.plot_active);
  draw->AddCircleFilled(ImVec2(x, y), 2.f, ui_theme.point);
  char frequency[24];
  if (hz >= 1000.) {
    std::snprintf(frequency, sizeof(frequency), "%.2f kHz", hz / 1000.);
  } else {
    std::snprintf(frequency, sizeof(frequency), "%.0f Hz", hz);
  }
  ImGui::SetTooltip("%s\nLevel  %.1f dB\nPeak   %.1f dB", frequency,
                    spectrum_floor_db * (1.f - level),
                    spectrum_floor_db * (1.f - peak));
}

std::vector<Item> items;
std::vector<Item> *item_target = &items;
std::vector<std::string> groups;
int row_depth = 0;
std::vector<WindowSpec> extra_windows;
WindowSpec main_window;
bool main_window_registered = false;
bool stacked_windows = false;
float stack_scroll = 0.f;
std::unordered_map<std::string, bool> section_open;
std::unordered_map<std::string, bool> panel_open;
std::unordered_map<const Item *, SignalHistory> signal_histories;
std::unordered_map<const Item *, SpectrumState> spectrum_states;
std::unordered_map<const Item *, double> signal_view_starts;
std::unordered_map<const Item *, SignalSelection> signal_selections;
std::unordered_map<const Item *, float> signal_pan_x;
std::unordered_map<const Item *, bool> signal_pan_down;
bool signal_wheel_consumed = false;
std::unordered_map<std::string, std::vector<std::string>> markov_choices;
std::unordered_map<std::string, std::pair<int32_t *, int32_t>> markov_selection;
std::unordered_map<std::string, std::pair<int32_t *, int32_t>> markov_active;
struct MarkovFlash {
  int state;
  double time;
};
std::unordered_map<std::string, MarkovFlash> markov_flash;
struct MarkovControls {
  _DoubleArray dur;
  _DoubleArray pitch;
  _DoubleArray vel;
};
std::unordered_map<std::string, MarkovControls> markov_controls;

std::vector<Item> &item_list() { return *item_target; }

void add(Kind kind, const char *label, _DoubleArray data, double min,
         double max, YlcClosure callback = {}) {
  if (!label || !data.data || data.size <= 0 || max <= min)
    return;
  item_list().push_back({kind,
                         label,
                         data,
                         {},
                         {},
                         {},
                         min,
                         max,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

void add_signal(Kind kind, const char *label, const double *samples, int frames,
                int layout, int sample_rate = 0) {
  if (!label || !samples || frames <= 0 || layout <= 0)
    return;
  _DoubleArray data = {frames, layout, const_cast<double *>(samples)};
  item_list().push_back({kind,
                         label,
                         data,
                         {},
                         {},
                         {},
                         -1.,
                         1.,
                         groups,
                         {},
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         kind == Kind::Oscilloscope ? scope_min_zoom : 1.});
  // Construction can move items, so immutable metadata stays on the item.
  item_list().back().sample_rate = sample_rate;
}

void add_live_signal(Kind kind, const char *label, int frames) {
  if (!label || frames <= 0)
    return;
  _DoubleArray data = {frames, 2, nullptr};
  item_list().push_back({kind,
                         label,
                         data,
                         {},
                         {},
                         {},
                         -1.,
                         1.,
                         groups,
                         {},
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         kind == Kind::Oscilloscope ? scope_min_zoom : 1.});
}

float plot_value(void *raw, int index) {
  auto *item = static_cast<Item *>(raw);
  return static_cast<float>(item->data.data[index]);
}

bool is_overlay(const Item &item) {
  for (const std::string &group : item.groups)
    if (group.rfind(overlay_prefix, 0) == 0)
      return true;
  return false;
}

// Reserve the wheel before ImGui and the panel both try to scroll.
float zoom_wheel() {
  ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
  float wheel = ImGui::GetIO().MouseWheel;
  if (wheel != 0.f) {
    signal_wheel_consumed = true;
  }
  return wheel;
}

void draw_item(Item &item);

namespace timeline {
enum Field { Start, Length, Row, Fields };
enum Page { Piano, Volume, Cutoff, Pages };
constexpr int notes = 32;
constexpr int envelope = 4 * Fields;
constexpr int automation = Fields * (1 + notes);
constexpr int stride = automation + 2 * envelope;
constexpr int steps = 32;
constexpr int tracks = 4;
constexpr int pitches = 24;
constexpr int top_note = 83;
constexpr int beat = 4;

void grid(Item &item, double *data, int count, int width, int rows) {
  auto &state = item.timeline;
  const bool roll = width == Fields;
  const float h = roll ? 16.f : 36.f;
  const float w =
      std::max(1.f, (ImGui::GetContentRegionAvail().x - 40.f) / steps);
  auto origin = ImGui::GetCursorScreenPos();
  origin.x += 40.f;
  auto pos = [&](float x, float y) {
    return ImVec2(origin.x + x * w, origin.y + y * h);
  };
  ImGui::SetCursorScreenPos(origin);
  ImGui::InvisibleButton(roll ? "notes" : "blocks", {steps * w, rows * h});
  auto *draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(origin, pos(steps, rows), ui_theme.knob_bg);
  constexpr const char *names[] = {"C",  "C#", "D",  "D#", "E",  "F",
                                   "F#", "G",  "G#", "A",  "A#", "B"};
  for (int r = 0; r < rows; r++) {
    int key = top_note - r;
    char label[16];
    if (roll) {
      std::snprintf(label, sizeof label, "%s%d", names[key % 12], key / 12 - 1);
      if (names[key % 12][1]) {
        draw->AddRectFilled(pos(0, r), pos(steps, r + 1),
                            IM_COL32(0, 0, 0, 60));
      }
    } else {
      std::snprintf(label, sizeof label, "T%d", r + 1);
    }
    draw->AddText({origin.x - 38, pos(0, r).y},
                  ImGui::GetColorU32(ImGuiCol_Text), label);
    draw->AddLine(pos(0, r), pos(steps, r), ui_theme.grid);
  }
  for (int x = 0; x <= steps; x++) {
    draw->AddLine(pos(x, 0), pos(x, rows),
                  x % beat ? ui_theme.grid : ui_theme.border);
  }

  auto mouse = ImGui::GetIO().MousePos;
  float x = (mouse.x - origin.x) / w;
  int col = int(std::clamp(x, 0.f, float(steps - 1)));
  int row = int(std::clamp((mouse.y - origin.y) / h, 0.f, float(rows - 1)));
  int hit = -1, empty = -1;
  for (int i = 0; i < count; i++) {
    auto *p = data + i * width;
    if (p[Length] <= 0) {
      if (empty < 0) {
        empty = i;
      }
      continue;
    }
    if (!(p[Start] >= 0 && p[Start] + p[Length] <= steps && p[Row] >= 0 &&
          p[Row] < rows)) {
      continue;
    }
    if (p[Row] == row && col >= p[Start] && col < p[Start] + p[Length]) {
      hit = i;
    }
    auto lo = pos(p[Start], p[Row]);
    auto hi = pos(p[Start] + p[Length], p[Row] + 1);
    lo.y += 1;
    hi.y -= 1;
    draw->AddRectFilled(lo, hi,
                        !roll && state.block == i ? ui_theme.plot_active
                                                  : ui_theme.knob_track,
                        3.f);
    draw->AddLine({hi.x - 3, lo.y}, {hi.x - 3, hi.y}, ui_theme.point, 2.f);
    if (!roll) {
      char title[16];
      std::snprintf(title, sizeof title, "%02d", i + 1);
      draw->AddText({lo.x + 2, lo.y + 6}, ui_theme.knob_bg, title);
    }
  }

  bool changed = false;
  if (ImGui::IsItemClicked()) {
    state.drag = hit;
    if (hit < 0 && empty >= 0) {
      auto *p = data + empty * width;
      std::fill_n(p, width, 0.);
      p[Start] = col;
      p[Length] = 1;
      p[Row] = row;
      if (!roll) {
        // Each envelope spans one block, independent of its timeline length.
        for (int i = automation; i < stride; i += Fields) {
          p[i] = 0.5;
          p[i + 1] = 1. / 3.;
        }
      }
      state.drag = empty;
      state.resize = true;
      changed = true;
    } else if (hit >= 0) {
      auto *p = data + hit * width;
      state.offset = col - int(p[Start]);
      state.resize = (p[Start] + p[Length] - x) * w < std::min(7.f, w * 0.35f);
      if (!roll && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        state.block = hit;
        state.drag = -1;
        item.selected_point = -1;
      }
    }
  }
  if (hit >= 0 && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
    data[hit * width + Length] = 0;
    if (!roll && state.block == hit) {
      state.block = -1;
    }
    changed = true;
  }
  if (ImGui::IsItemActive() && state.drag >= 0 &&
      ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
    auto *p = data + state.drag * width;
    double start = state.resize ? p[Start]
                                : std::clamp(double(col - state.offset), 0.,
                                             steps - p[Length]);
    double length = state.resize ? std::max(1., col + 1 - start) : p[Length];
    double lane = state.resize ? p[Row] : row;

    // Keep every event reachable on its own lane.
    for (int i = 0; i < count; i++) {
      auto *other = data + i * width;
      if (other != p && other[Length] > 0 && other[Row] == lane &&
          start < other[Start] + other[Length] &&
          start + length > other[Start]) {
        return;
      }
    }

    changed = start != p[Start] || length != p[Length] || lane != p[Row];
    p[Start] = start;
    p[Length] = length;
    p[Row] = lane;
  }
  if (changed && item.callback.fn) {
    call(item.callback);
  }
}

void display(Item &item) {
  auto &state = item.timeline;
  ImGui::TextUnformatted(item.label.c_str());
  ImGui::TextDisabled("Drag empty space to draw | Drag body to move | Drag "
                      "right edge to resize | Right-click to delete");
  ImGui::TextDisabled("Double-click a block to edit");
  grid(item, item.data.data, item.data.size / stride, stride, tracks);
  if (state.block < 0) {
    return;
  }

  ImGui::Separator();
  ImGui::Text("Block %02d", state.block + 1);
  ImGui::SameLine();
  if (ImGui::Button("Next editor")) {
    state.page = (state.page + 1) % Pages;
    item.selected_point = -1;
  }
  ImGui::SameLine();
  if (ImGui::Button("Close")) {
    state.block = -1;
    return;
  }
  auto *block = item.data.data + state.block * stride;
  if (state.page == Piano) {
    ImGui::TextUnformatted("Piano roll");
    grid(item, block + Fields, notes, Fields, pitches);
    return;
  }

  Item editor = item;
  editor.kind = Kind::Envelope;
  editor.label = state.page == Volume ? "Volume" : "Cutoff";
  editor.data = {envelope, 0,
                 block + automation + (state.page - Volume) * envelope};
  draw_item(editor);
  item.selected_point = editor.selected_point;
  item.dragging = editor.dragging;
  item.drag_offset_x = editor.drag_offset_x;
  item.curve_dragging = editor.curve_dragging;
}
} // namespace timeline

void draw_item(Item &item) {
  if (item.kind == Kind::Timeline) {
    ImGui::PushID(item.label.c_str());
    timeline::display(item);
    ImGui::PopID();
    return;
  }

  if (item.kind == Kind::Slider) {
    bool overlay = is_overlay(item);
    float start_y = ImGui::GetCursorPosY();
    std::string slider_label = item.label;
    if (overlay) {
      float slider_width = ImGui::GetContentRegionAvail().x - 24.f;
      slider_label = "##" + item.label;
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 12.f);
      ImGui::SetNextItemWidth(slider_width);
      float padding = (meter_overlay_height - ImGui::GetFontSize()) * 0.5f;
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                          ImVec2(ImGui::GetStyle().FramePadding.x, padding));
      ImGui::PushStyleColor(ImGuiCol_FrameBg, overlay_slider_bg);
      ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, overlay_slider_hovered);
      ImGui::PushStyleColor(ImGuiCol_FrameBgActive, overlay_slider_active);
    }
    if (ImGui::SliderScalar(slider_label.c_str(), ImGuiDataType_Double,
                            item.data.data, &item.min, &item.max) &&
        item.callback.fn)
      call_double(item.callback, item.data.data[0]);
    if (overlay)
      ImGui::PopStyleColor(3);
    if (overlay) {
      ImGui::PopStyleVar();
      float used = ImGui::GetCursorPosY() - start_y;
      ImGui::Dummy(ImVec2(0.f, std::max(0.f, signal_item_height - used)));
    }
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
    ImGui::BeginGroup();
    ImGui::TextUnformatted(item.label.c_str());
    ImVec2 size(72.f, 72.f);
    std::string id = "##knob_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);
    double old = item.data.data[0];
    if (ImGui::IsItemActive()) {
      double range = item.max - item.min;
      item.data.data[0] -= ImGui::GetIO().MouseDelta.y * range / 180.0;
      item.data.data[0] =
          std::max(item.min, std::min(item.max, item.data.data[0]));
    }
    bool changed = item.data.data[0] != old;

    ImVec2 center = ImGui::GetItemRectMin();
    center.x += size.x * 0.5f;
    center.y += size.y * 0.5f;
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const float start = 2.35f;
    const float end = 7.07f;
    float norm =
        (float)((item.data.data[0] - item.min) / (item.max - item.min));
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
    ImGui::EndGroup();
    if (changed && item.callback.fn)
      call_double(item.callback, item.data.data[0]);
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
        !ImGui::GetIO().WantTextInput && item.callback.fn) {
      for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END;
           key++) {
        // A held key should trigger only one note.
        if (ImGui::IsKeyPressed((ImGuiKey)key, false)) {
          call_int(item.callback, key);
        }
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
      item.kind == Kind::Spectrum || item.kind == Kind::Waveform) {
    ImGui::TextUnformatted(item.label.c_str());

    // Take one contiguous window instead of joining snapshots across UI frames.
    int frames =
        item.kind == Kind::Spectrum ? signal_history_size : item.data.size;
    int layout = std::max(1, item.data.offset);
    ImVec2 origin = ImGui::GetCursorScreenPos();
    float item_height =
        item.kind == Kind::Spectrum ? spectrum_item_height : signal_item_height;
    ImVec2 size(ImGui::GetContentRegionAvail().x, item_height);
    bool signal_hovered = false;
    if (item.kind == Kind::Spectrum || item.kind == Kind::Waveform) {
      std::string signal_id = "##signal_" + item.label;
      ImGui::InvisibleButton(signal_id.c_str(), size);
      signal_hovered =
          ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    } else {
      ImGui::Dummy(size);
    }

    bool full_waveform = item.kind == Kind::Waveform && item.data.data;

    ImVec2 mouse = ImGui::GetIO().MousePos;
    bool hovered = signal_hovered;
    if ((item.kind == Kind::Oscilloscope || item.kind == Kind::Waveform) &&
        hovered) {
      float wheel = zoom_wheel();
      if (wheel != 0.f) {
        double old_span = std::min(1., item.view_duration) * item.data.size;
        double cursor = (mouse.x - origin.x) / size.x;
        double anchor = signal_view_starts[&item] *
                            std::max(0., item.data.size - old_span) +
                        cursor * old_span;
        item.view_duration =
            std::max(scope_min_zoom,
                     std::min(scope_max_zoom,
                              item.view_duration * std::pow(1.25, -wheel)));
        double new_span = std::min(1., item.view_duration) * item.data.size;
        double available = std::max(0., item.data.size - new_span);
        signal_view_starts[&item] =
            available > 0.
                ? std::max(0., std::min(1., (anchor - cursor * new_span) /
                                                available))
                : 0.;
      }

      if (full_waveform && hovered &&
          ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        double span = std::min(1., item.view_duration) * item.data.size;
        double available = std::max(0., item.data.size - span);
        if (available > 0.) {
          float previous_x = signal_pan_x[&item];
          if (!signal_pan_down[&item])
            previous_x = mouse.x;
          double start = signal_view_starts[&item] * available -
                         (mouse.x - previous_x) / size.x * span;
          signal_view_starts[&item] =
              std::max(0., std::min(1., start / available));
        }
        signal_pan_x[&item] = mouse.x;
        signal_pan_down[&item] = true;
      } else {
        signal_pan_down[&item] = false;
      }
    }

    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 bottom(origin.x + size.x, origin.y + size.y);
    draw->PushClipRect(origin, bottom, true);
    draw->AddRect(origin, bottom, ui_theme.border);

    std::vector<double> live_samples;
    int source_frames = frames;
    if (!item.data.data) {
      live_samples.resize((size_t)frames * 2);
      source_frames = ctx_main_scope_read(live_samples.data(), frames);
      layout = 2;
    }

    if (item.kind == Kind::Spectrum) {
      int sample_rate = ctx_sample_rate();
      double max_frequency = std::min(spectrum_max_frequency, sample_rate * 0.5);
      if (source_frames > 0 && max_frequency > spectrum_min_frequency) {
        for (double &sample : live_samples) {
          sample = display_sample(sample);
        }

        SpectrumState &spectrum = spectrum_states[&item];
        update_spectrum(spectrum, live_samples.data(), source_frames, sample_rate,
                        max_frequency, ImGui::GetIO().DeltaTime);
        draw_spectrum(draw, origin, bottom, spectrum, max_frequency,
                      signal_hovered ? &mouse : nullptr);
      }
      draw->PopClipRect();
      return;
    }

    SignalHistory &history = signal_histories[&item];
    int channels = std::min(2, layout);
    if (history.samples.empty() || history.channels != channels) {
      history.samples.assign((size_t)signal_history_size * channels, 0.);
      history.channels = channels;
      history.write = 0;
      history.count = 0;
    }

    double peak[2] = {0., 0.};
    double sum[2] = {0., 0.};
    if (!full_waveform) {
      for (int frame = 0; frame < source_frames; frame++) {
        for (int channel = 0; channel < channels; channel++) {
          double sample = item.data.data
                              ? item.data.data[frame * layout + channel]
                              : live_samples[(size_t)frame * layout + channel];
          history.samples[(size_t)history.write * channels + channel] =
              display_sample(sample);
        }
        history.write = (history.write + 1) % signal_history_size;
        history.count = std::min(signal_history_size, history.count + 1);
      }
    }

    auto sample_at = [&](int index, int channel) {
      if (full_waveform)
        return item.data.data[index * layout + channel];

      int first = (history.write - history.count + signal_history_size) %
                  signal_history_size;
      return history
          .samples[(size_t)((first + index) % signal_history_size) * channels +
                   channel];
    };
    int visible = full_waveform ? source_frames : history.count;
    for (int index = 0; index < visible; index++) {
      for (int channel = 0; channel < channels; channel++) {
        double sample = sample_at(index, channel);
        peak[channel] = std::max(peak[channel], std::abs(sample));
        sum[channel] += sample * sample;
      }
    }
    double rms[2] = {visible > 0 ? std::sqrt(sum[0] / (double)visible) : 0.,
                     visible > 0 ? std::sqrt(sum[1] / (double)visible) : 0.};

    if (item.kind == Kind::Oscilloscope || item.kind == Kind::Waveform) {
      if (visible == 0) {
        draw->PopClipRect();
        return;
      }

      int span = std::max(
          1, std::min(visible, (int)std::lround(visible * item.view_duration)));
      int start = visible - span;
      if (full_waveform)
        start = (int)std::lround(signal_view_starts[&item] * (visible - span));

      if (full_waveform && hovered) {
        SignalSelection &selection = signal_selections[&item];
        auto sample_from_mouse = [&]() {
          double position = (mouse.x - origin.x) / size.x;
          position = std::max(0., std::min(1., position));
          return start + (int)std::lround(position * (span - 1));
        };
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
          selection.start = sample_from_mouse();
          selection.end = selection.start;
          selection.active = true;
        } else if (selection.active &&
                   ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
          selection.end = sample_from_mouse();
        }
      }

      if (full_waveform) {
        int sample_rate = item.sample_rate;
        if (sample_rate > 0) {
          double start_time = (double)start / sample_rate;
          double end_time = (double)(start + span - 1) / sample_rate;
          double raw_tick = (end_time - start_time) / 6.;
          double magnitude = std::pow(10., std::floor(std::log10(raw_tick)));
          double normalized_tick = raw_tick / magnitude;
          double tick = normalized_tick <= 1.   ? magnitude
                        : normalized_tick <= 2. ? 2. * magnitude
                        : normalized_tick <= 5. ? 5. * magnitude
                                                : 10. * magnitude;
          double first_tick = std::ceil(start_time / tick) * tick;
          for (double time = first_tick; time <= end_time; time += tick) {
            float x = origin.x + (float)((time - start_time) /
                                         (end_time - start_time) * size.x);
            draw->AddLine(ImVec2(x, origin.y), ImVec2(x, bottom.y),
                          ui_theme.grid, 1.f);
            char text[32];
            std::snprintf(text, sizeof(text), "%.3g", time);
            draw->AddText(ImVec2(x + 3.f, origin.y + 3.f),
                          ImGui::ColorConvertFloat4ToU32(ui_theme.text), text);
          }
        }

        SignalSelection &selection = signal_selections[&item];
        if (selection.active) {
          int selection_start = std::min(selection.start, selection.end);
          int selection_end = std::max(selection.start, selection.end);
          float x0 = origin.x + (float)(selection_start - start) /
                                    std::max(1, span - 1) * size.x;
          float x1 = origin.x + (float)(selection_end - start) /
                                    std::max(1, span - 1) * size.x;
          draw->AddRectFilled(
              ImVec2(x0, origin.y), ImVec2(x1, bottom.y),
              ImGui::GetColorU32(ImVec4(0.75f, 0.12f, 0.20f, 0.16f)));
        }
      }

      for (int channel = 0; channel < channels; channel++) {
        float lane_y = origin.y + size.y * (float)channel / (float)channels;
        float lane_height = size.y / (float)channels;
        float center = lane_y + lane_height * 0.5f;
        draw->AddLine(ImVec2(origin.x, center), ImVec2(bottom.x, center),
                      ui_theme.grid, 1.f);
        draw->AddText(ImVec2(origin.x + 4.f, lane_y + 3.f),
                      ImGui::ColorConvertFloat4ToU32(ui_theme.text),
                      channel == 0 ? "L" : "R");
        ImVec2 previous(origin.x, center - (float)sample_at(start, channel) *
                                               lane_height * 0.45f);
        for (int x = 1; x < (int)size.x; x++) {
          int frame = start + x * (span - 1) / std::max(1, (int)size.x - 1);
          float y =
              center - (float)sample_at(frame, channel) * lane_height * 0.45f;
          ImVec2 current(origin.x + (float)x, y);
          ImU32 color = channel == 0 ? ui_theme.plot_active : ui_theme.plot;
          draw->AddLine(previous, current, color, 2.f);
          previous = current;
        }
      }
    } else {
      for (int channel = 0; channel < channels; channel++) {
        float level = (float)std::min(1., peak[channel]);
        float rms_level = (float)std::min(1., rms[channel]);
        float y_offset = channel * meter_channel_step;
        ImVec2 bar_min(origin.x + 12.f, origin.y + 24.f + y_offset);
        ImVec2 bar_max(bottom.x - 12.f,
                       origin.y + 24.f + meter_bar_height + y_offset);
        draw->AddRectFilled(bar_min, bar_max, ui_theme.knob_bg);
        for (int segment = 0; segment < meter_segments; segment++) {
          float start = (float)segment / (float)meter_segments;
          float end = (float)(segment + 1) / (float)meter_segments;
          if (start >= level)
            break;

          float t = (start + end) * 0.5f;
          ImVec4 color;
          if (t < meter_warning) {
            float blend = t / meter_warning;
            color = ImVec4(blend, 0.8f + 0.2f * blend, 0.12f, 1.f);
          } else if (t < meter_clip) {
            float blend = (t - meter_warning) / (meter_clip - meter_warning);
            color = ImVec4(1.f, 1.f - 0.55f * blend, 0.08f, 1.f);
          } else {
            float blend = (t - meter_clip) / (1.f - meter_clip);
            color = ImVec4(1.f, 0.45f - 0.3f * blend, 0.08f, 1.f);
          }

          float right = std::min(end, level);
          draw->AddRectFilled(
              ImVec2(bar_min.x + (bar_max.x - bar_min.x) * start, bar_min.y),
              ImVec2(bar_min.x + (bar_max.x - bar_min.x) * right, bar_max.y),
              ImGui::ColorConvertFloat4ToU32(color));
        }
        float rms_x = bar_min.x + (bar_max.x - bar_min.x) * rms_level;
        draw->AddLine(ImVec2(rms_x, bar_min.y - 4.f),
                      ImVec2(rms_x, bar_max.y + 4.f), ui_theme.point_active,
                      2.f);
      }
      char text[96];
      std::snprintf(text, sizeof(text), "L %.3f / %.3f   R %.3f / %.3f",
                    peak[0], rms[0], peak[1], rms[1]);
      draw->AddText(ImVec2(origin.x + 12.f, origin.y + 92.f),
                    ImGui::ColorConvertFloat4ToU32(ui_theme.text), text);
      if (peak[0] >= meter_full_scale || peak[1] >= meter_full_scale)
        draw->AddText(ImVec2(bottom.x - 42.f, origin.y + 92.f),
                      ui_theme.point_active, "CLIP");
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

    float wheel = ImGui::IsItemHovered() ? zoom_wheel() : 0.f;
    if (wheel != 0.f) {
      double zoom = std::pow(1.15, -wheel);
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
        double direction =
            points[index].value >= points[index - 1].value ? 1. : -1.;
        points[index - 1].curve =
            std::max(-1., std::min(1., points[index - 1].curve -
                                           ImGui::GetIO().MouseDelta.y * 0.02 *
                                               direction));
      } else {
        double normalized = 1. - (mouse.y - plot_y) / plot_height;
        points[index].value =
            item.min +
            std::max(0., std::min(1., normalized)) * (item.max - item.min);
        if (index > 0) {
          double time =
              (mouse.x - item.drag_offset_x - plot_x) / plot_width * duration;
          double maximum = index + 1 < (int)points.size()
                               ? points[index + 1].time - min_time_delta
                               : duration;
          points[index].time = std::max(points[index - 1].time + min_time_delta,
                                        std::min(maximum, time));
        }
      }
      int callback_index = item.curve_dragging ? index - 1 : index;
      call_point(item.callback, 0, callback_index, points[callback_index].time,
                 points[callback_index].value, points[callback_index].curve);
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
    double tick = normalized_tick <= 1.   ? magnitude
                  : normalized_tick <= 2. ? 2. * magnitude
                  : normalized_tick <= 5. ? 5. * magnitude
                                          : 10. * magnitude;
    for (double time = 0.; time <= duration + tick * 0.01; time += tick) {
      float x = plot_x + (float)(time / duration * plot_width);
      draw->AddLine(ImVec2(x, plot_y), ImVec2(x, plot_y + plot_height),
                    ui_theme.grid, 1.f);
      char text[32];
      std::snprintf(text, sizeof(text), "%.3g", time);
      ImVec2 text_size = ImGui::CalcTextSize(text);
      draw->AddText(ImVec2(x - text_size.x * 0.5f, plot_y + plot_height + 3.f),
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
      ImU32 color =
          index == item.selected_point ? ui_theme.point_active : ui_theme.point;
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
    bool changed = false;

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
      double y = (item.data.data[index * 3] - item.min) / (item.max - item.min);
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
      return ImVec2(plot_x +
                        (float)(((x0 + (x1 - x0) * t) / duration) * plot_width),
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
              item.selected_point = segment + 1;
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
      item.dragging = item.curve_dragging || item.selected_point >= 0;
      if (item.dragging && !item.curve_dragging)
        item.drag_offset_x =
            ImGui::GetIO().MousePos.x - point_screen(item.selected_point).x;
    }

    if (item.dragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      int index = item.selected_point;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      bool curve_drag = item.curve_dragging;
      if (curve_drag && index > 0) {
        double &curve = item.data.data[(index - 1) * 3 + 2];
        double direction =
            item.data.data[index * 3] >= item.data.data[(index - 1) * 3] ? 1.
                                                                         : -1.;
        curve = std::max(-1., std::min(1., curve - ImGui::GetIO().MouseDelta.y *
                                                       0.02 * direction));
      } else {
        double y = 1. - (mouse.y - plot_y) / plot_height;
        y = std::max(0., std::min(1., y));
        item.data.data[index * 3] = item.min + y * (item.max - item.min);
      }

      if (!curve_drag && index > 0 && index < point_count - 1) {
        double x =
            (mouse.x - item.drag_offset_x - plot_x) / plot_width * duration;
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
      changed = true;

    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      item.dragging = false;
    }

    if (item.selected_point >= 0) {
      int index = item.selected_point;
      if (index > 0) {
        double &curve = item.data.data[(index - 1) * 3 + 2];
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
          curve = std::min(1., curve + 0.1), changed = true;
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
          curve = std::max(-1., curve - 0.1), changed = true;
        if (ImGui::IsKeyPressed(ImGuiKey_0))
          curve = 0., changed = true;
      }
    }

    if (changed && item.callback.fn)
      call(item.callback);

    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                       true);
    draw->AddRect(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                  ui_theme.border);
    double raw_tick = duration / 6.;
    double magnitude = std::pow(10., std::floor(std::log10(raw_tick)));
    double normalized_tick = raw_tick / magnitude;
    double tick = normalized_tick <= 1.   ? magnitude
                  : normalized_tick <= 2. ? 2. * magnitude
                  : normalized_tick <= 5. ? 5. * magnitude
                                          : 10. * magnitude;
    for (double time = 0.; time <= duration + tick * 0.01; time += tick) {
      float x = plot_x + (float)(time / duration * plot_width);
      draw->AddLine(ImVec2(x, plot_y), ImVec2(x, plot_y + plot_height),
                    ui_theme.grid, 1.f);
      char text[32];
      std::snprintf(text, sizeof(text), "%.3g", time);
      ImVec2 text_size = ImGui::CalcTextSize(text);
      draw->AddText(ImVec2(x - text_size.x * 0.5f, plot_y + plot_height + 3.f),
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
      ImU32 color =
          i == item.selected_point ? ui_theme.point_active : ui_theme.point;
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
    float wheel = ImGui::IsItemHovered() ? zoom_wheel() : 0.f;
    if (wheel != 0.f) {
      double zoom = std::pow(1.15, -wheel);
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
      item.selected_segment = -1;
      float closest = 24.f * 24.f;
      ImVec2 mouse = ImGui::GetIO().MousePos;
      bool shift = ImGui::GetIO().KeyShift;
      if (shift) {
        for (int segment : {0, 1, 3}) {
          ImVec2 start = point_screen(segment);
          ImVec2 end = point_screen(segment + 1);
          double curve = segment == 0   ? attack_curve
                         : segment == 1 ? decay_curve
                                        : release_curve;
          for (int step = 1; step <= 24; step++) {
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
              item.selected_segment = segment;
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
      item.dragging = item.curve_dragging || item.selected_point >= 0;
    }

    if (item.dragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      ImVec2 mouse = ImGui::GetIO().MousePos;
      double time =
          std::max(0., (double)(mouse.x - plot_x) / plot_width * duration);
      double value = std::max(
          0., std::min(1., 1. - (double)(mouse.y - plot_y) / plot_height));
      if (item.curve_dragging) {
        int segment = item.selected_segment;
        double direction = segment == 0   ? 1.
                           : segment == 1 ? sustain - 1.
                                          : -sustain;
        double *curve = segment == 0   ? &item.data.data[5]
                        : segment == 1 ? &item.data.data[6]
                                       : &item.data.data[7];
        *curve =
            std::max(-1., std::min(1., *curve - ImGui::GetIO().MouseDelta.y *
                                                    0.02 * direction));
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
      if (item.kind == Kind::ADSRValues)
        call_adshr(item.callback, attack, decay, sustain, hold, release,
                   attack_curve, decay_curve, release_curve);
      else
        call(item.callback);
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
      double curve = segment == 0   ? attack_curve
                     : segment == 1 ? decay_curve
                                    : release_curve;
      for (int step = 1; step <= 24; step++) {
        double t = (double)step / 24.;
        double y0 = segment == 0 ? 0. : segment == 1 ? 1. : sustain;
        double y1 = segment == 0 ? 1. : segment == 1 ? sustain : 0.;
        double value = env_y(t, y0, y1, curve);
        ImVec2 current(point_screen(segment).x + (point_screen(segment + 1).x -
                                                  point_screen(segment).x) *
                                                     (float)t,
                       plot_y + (float)((1. - value) * plot_height));
        draw->AddLine(previous, current,
                      item.dragging && item.curve_dragging &&
                              item.selected_segment == segment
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
      draw->AddCircleFilled(point_screen(index), 4.f,
                            !item.curve_dragging && index == item.selected_point
                                ? ui_theme.point_active
                                : ui_theme.point);
    }
    draw->PopClipRect();
    return;
  }

  if (item.kind == Kind::Matrix) {
    ImGui::TextUnformatted(item.label.c_str());
    int rows = item.matrix_rows;
    int cols = item.matrix_cols;
    if (rows <= 0 || cols <= 0)
      return;

    ImGui::PushID(item.label.c_str());
    if (ImGui::BeginTable("matrix", cols, ImGuiTableFlags_SizingFixedFit)) {
      for (int row = 0; row < rows; row++) {
        ImGui::TableNextRow();
        for (int col = 0; col < cols; col++) {
          ImGui::TableSetColumnIndex(col);
          ImGui::PushID(row * cols + col);
          ImVec2 size(28.f, 28.f);
          ImGui::InvisibleButton("dial", size);
          double &value = item.flat_matrix.data[row * cols + col];
          double old = value;
          if (ImGui::IsItemActive()) {
            value -= ImGui::GetIO().MouseDelta.y * (item.max - item.min) / 180.;
            value = std::max(item.min, std::min(item.max, value));
          }
          if (value != old)
            call(item.callback);
          ImVec2 center = ImGui::GetItemRectMin();
          center.x += size.x * 0.5f;
          center.y += size.y * 0.5f;
          float norm = (float)((value - item.min) / (item.max - item.min));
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

  if (item.kind == Kind::Markov) {
    ImGui::TextUnformatted(item.label.c_str());
    int rows = item.matrix_rows;
    int cols = item.matrix_cols;
    if (rows <= 0 || cols <= 0)
      return;

    ImGui::PushID(item.label.c_str());
    auto active = markov_active.find(item.label);
    if (active != markov_active.end() && active->second.first &&
        active->second.second > 0) {
      int state = active->second.first[0];
      auto flash = markov_flash.find(item.label);
      if (flash == markov_flash.end() || flash->second.state != state) {
        markov_flash[item.label] = {state, ImGui::GetTime()};
      }
    }
    if (ImGui::BeginTable("markov", cols + 4, ImGuiTableFlags_SizingFixedFit)) {
      for (int row = 0; row < rows; row++) {
        ImGui::TableNextRow();
        auto flash = markov_flash.find(item.label);
        if (flash != markov_flash.end() && flash->second.state == row) {
          double age = ImGui::GetTime() - flash->second.time;
          if (age < 0.22)
            ImGui::TableSetBgColor(
                ImGuiTableBgTarget_RowBg0,
                IM_COL32(190, 55, 75, (int)(48. * (1. - age / 0.22))));
        }
        for (int col = 0; col < cols; col++) {
          ImGui::TableSetColumnIndex(col);
          ImGui::PushID(row * cols + col);
          ImVec2 size(28.f, 28.f);
          ImGui::InvisibleButton("dial", size);
          double &value = item.flat_matrix.data[row * cols + col];
          if (ImGui::IsItemActive()) {
            value -= ImGui::GetIO().MouseDelta.y * (item.max - item.min) / 180.;
            value = std::max(item.min, std::min(item.max, value));
          }
          ImVec2 center = ImGui::GetItemRectMin();
          center.x += size.x * 0.5f;
          center.y += size.y * 0.5f;
          float norm = (float)((value - item.min) / (item.max - item.min));
          const float start = 2.35f;
          const float end = 7.07f;
          ImDrawList *draw = ImGui::GetWindowDrawList();
          draw->AddCircleFilled(center, 10.f, ui_theme.knob_bg);
          draw->PathArcTo(center, 12.f, start, end, 16);
          draw->PathStroke(ui_theme.knob_track, false, 2.f);
          draw->PathArcTo(center, 12.f, start, start + (end - start) * norm,
                          16);
          draw->PathStroke(ui_theme.knob_value, false, 2.f);
          ImGui::PopID();
        }

        ImGui::TableSetColumnIndex(cols);
        ImGui::PushID(row);
        auto choices = markov_choices.find(item.label);
        auto selection = markov_selection.find(item.label);
        if (choices == markov_choices.end() || choices->second.empty() ||
            selection == markov_selection.end() || !selection->second.first ||
            row >= selection->second.second) {
          ImGui::PopID();
          continue;
        }
        int selected = selection->second.first[row];
        selected =
            std::max(0, std::min(selected, (int)choices->second.size() - 1));
        const std::string &selected_text = choices->second[selected];
        const char *preview =
            selected_text.empty() ? "(rest)" : selected_text.c_str();
        ImGui::SetNextItemWidth(120.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(ImGui::GetStyle().FramePadding.x, 6.f));
        if (ImGui::BeginCombo("Sound", preview)) {
          for (int index = 0; index < (int)choices->second.size(); index++) {
            const std::string &choice = choices->second[index];
            const char *text = choice.empty() ? "(rest)" : choice.c_str();
            bool active = index == selected;
            if (ImGui::Selectable(text, active)) {
              selection->second.first[row] = index;
              call_int(item.callback, row);
            }
            if (active)
              ImGui::SetItemDefaultFocus();
          }
          ImGui::EndCombo();
        }
        ImGui::PopStyleVar();
        ImGui::PopID();

        auto controls = markov_controls.find(item.label);
        if (controls != markov_controls.end() &&
            row < controls->second.dur.size &&
            row < controls->second.pitch.size &&
            row < controls->second.vel.size) {
          const char *names[] = {"Dur", "Pitch", "Vel"};
          _DoubleArray *data[] = {&controls->second.dur,
                                  &controls->second.pitch,
                                  &controls->second.vel};
          const double mins[] = {0., -24., 0.};
          const double maxs[] = {2., 24., 1.};
          ImGui::PushID(row);
          for (int control = 0; control < 3; control++) {
            ImGui::TableSetColumnIndex(cols + 1 + control);
            ImGui::PushID(control);
            ImGui::SetNextItemWidth(72.f);
            ImGui::SliderScalar(names[control], ImGuiDataType_Double,
                                &data[control]->data[row], &mins[control],
                                &maxs[control], "%.2f");
            ImGui::PopID();
          }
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

  if (item.kind == Kind::Array || item.kind == Kind::Bars) {
    ImGui::TextUnformatted(item.label.c_str());
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size(ImGui::GetContentRegionAvail().x, 140.f);
    std::string id = "##plot_" + item.label;
    ImGui::InvisibleButton(id.c_str(), size);
    int edited_index = -1;

    if (ImGui::IsItemActive() && item.data.size > 0) {
      ImVec2 mouse = ImGui::GetIO().MousePos;
      float x = (mouse.x - origin.x) / size.x;
      float y = 1.f - (mouse.y - origin.y) / size.y;
      int index = (int)(x * (item.data.size - 1) + 0.5f);
      index = std::max(0, std::min(index, item.data.size - 1));
      edited_index = index;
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
    if (item.kind == Kind::Array) {
      for (int i = 1; i < item.data.size; i++) {
        float x0 =
            origin.x + size.x * (float)(i - 1) / (float)(item.data.size - 1);
        float x1 = origin.x + size.x * (float)i / (float)(item.data.size - 1);
        float y0 = origin.y +
                   size.y * (1.f - (float)((item.data.data[i - 1] - item.min) /
                                           (item.max - item.min)));
        float y1 =
            origin.y + size.y * (1.f - (float)((item.data.data[i] - item.min) /
                                               (item.max - item.min)));
        draw->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), ui_theme.knob_track, 2.f);
      }
      for (int i = 0; i < item.data.size; i++) {
        float x = origin.x +
                  size.x * (float)i / (float)std::max(1, item.data.size - 1);
        float y =
            origin.y + size.y * (1.f - (float)((item.data.data[i] - item.min) /
                                               (item.max - item.min)));
        draw->AddCircleFilled(ImVec2(x, y), 4.f,
                              ImGui::IsItemActive() ? ui_theme.point_active
                                                    : ui_theme.point);
      }
    } else {
      float bar_width = size.x / (float)item.data.size;
      for (int i = 0; i < item.data.size; i++) {
        float normalized =
            (float)((item.data.data[i] - item.min) / (item.max - item.min));
        float y = origin.y + size.y * (1.f - normalized);
        float x = origin.x + bar_width * (float)i;
        draw->AddRectFilled(
            ImVec2(x + 1.f, y), ImVec2(x + bar_width - 1.f, bottom.y),
            i == edited_index ? ui_theme.point_active : ui_theme.knob_track);
      }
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
  std::string overlay_group;
  ImVec2 overlay_origin;
  float overlay_end_y = 0.f;
  int previous_row = 0;
  bool has_header = false;
  auto is_open = [](const std::unordered_map<std::string, bool> &states,
                    const std::string &key) {
    auto it = states.find(key);
    return it == states.end() || it->second;
  };
  auto item_visible = [&](const Item &item) {
    for (const std::string &group : item.groups) {
      if (group.rfind(panel_prefix, 0) == 0) {
        if (!is_open(panel_open, group))
          return false;
      } else if (group.rfind(static_group_prefix, 0) == 0) {
        continue;
      } else if (group.rfind(overlay_prefix, 0) != 0 &&
                 group.rfind(overlay_shift_prefix, 0) != 0 &&
                 !is_open(section_open, group)) {
        return false;
      }
    }
    return true;
  };
  for (Item &item : items) {
    std::string current_overlay;
    float current_shift = 0.f;
    for (const std::string &group : item.groups) {
      if (group.rfind(overlay_prefix, 0) == 0)
        current_overlay = group;
      if (group.rfind(overlay_shift_prefix, 0) == 0)
        current_shift = std::stof(group.substr(overlay_shift_prefix.size()));
    }

    if (current_overlay != overlay_group) {
      if (!overlay_group.empty())
        ImGui::SetCursorPos(ImVec2(overlay_origin.x, overlay_end_y));
      overlay_group = current_overlay;
      if (!overlay_group.empty()) {
        overlay_origin = ImGui::GetCursorPos();
        overlay_end_y = overlay_origin.y;
      }
    }
    if (!overlay_group.empty()) {
      ImGui::SetCursorPos(
          ImVec2(overlay_origin.x, overlay_origin.y + current_shift));
    }

    size_t common = 0;
    while (common < open.size() && common < item.groups.size() &&
           open[common] == item.groups[common])
      common++;

    while (open.size() > common) {
      if (open.back().rfind(panel_prefix, 0) == 0) {
        if (is_open(panel_open, open.back()))
          ImGui::EndChild();
      } else if (open.back().rfind(static_group_prefix, 0) == 0) {
        ImGui::Unindent();
      } else if (open.back().rfind(overlay_prefix, 0) == 0) {
      } else if (open.back().rfind(overlay_shift_prefix, 0) == 0) {
      } else if (is_open(section_open, open.back()))
        ImGui::Unindent();
      open.pop_back();
    }

    while (open.size() < item.groups.size()) {
      const std::string &group = item.groups[open.size()];
      if (group.rfind(overlay_prefix, 0) == 0 ||
          group.rfind(overlay_shift_prefix, 0) == 0) {
      } else if (group.rfind(panel_prefix, 0) == 0) {
        if (has_header)
          ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x);
        if (has_header)
          ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                               ImGui::GetTextLineHeightWithSpacing());
        std::string title = group.substr(panel_prefix.size());
        auto [panel_it, panel_inserted] = panel_open.emplace(group, true);
        bool &visible = panel_it->second;
        ImGui::PushID(title.c_str());
        bool expanded = ImGui::CollapsingHeader(title.c_str(),
                                                ImGuiTreeNodeFlags_DefaultOpen);
        ImGui::PopID();
        visible = expanded;
        if (visible)
          ImGui::BeginChild(title.c_str(), ImVec2(0.f, panel_height),
                            ImGuiChildFlags_Borders |
                                ImGuiChildFlags_AlwaysUseWindowPadding);
        has_header = true;
      } else if (group.rfind(static_group_prefix, 0) == 0) {
        if (has_header) {
          ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x);
          ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                               ImGui::GetTextLineHeightWithSpacing());
        }
        std::string title = group.substr(static_group_prefix.size());
        ImGui::TextUnformatted(title.c_str());
        ImGui::Indent();
        has_header = true;
      } else {
        if (has_header)
          ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x);
        if (has_header)
          ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                               ImGui::GetTextLineHeightWithSpacing());
        auto [section_it, section_inserted] = section_open.emplace(group, true);
        bool &visible = section_it->second;
        ImGui::PushID(group.c_str());
        bool expanded = ImGui::CollapsingHeader(group.c_str(),
                                                ImGuiTreeNodeFlags_DefaultOpen);
        ImGui::PopID();
        visible = expanded;
        if (visible)
          ImGui::Indent();
        has_header = true;
      }
      open.push_back(group);
    }

    if (item.row_depth > 0 && previous_row == item.row_depth)
      ImGui::SameLine();

    if (item_visible(item))
      draw_item(item);
    if (!overlay_group.empty())
      overlay_end_y = std::max(overlay_end_y, ImGui::GetCursorPos().y);
    previous_row = item.row_depth;
  }

  if (!overlay_group.empty())
    ImGui::SetCursorPos(ImVec2(overlay_origin.x, overlay_end_y));

  while (!open.empty()) {
    if (open.back().rfind(panel_prefix, 0) == 0) {
      if (is_open(panel_open, open.back()))
        ImGui::EndChild();
    } else if (open.back().rfind(static_group_prefix, 0) == 0) {
      ImGui::Unindent();
    } else if (open.back().rfind(overlay_prefix, 0) == 0 ||
               open.back().rfind(overlay_shift_prefix, 0) == 0) {
    } else if (is_open(section_open, open.back()))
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

void draw_main_items() {
  ImGui::BeginChild("##main_scroll", ImVec2(0.f, 0.f));
  signal_wheel_consumed = false;
  draw_items(main_window.items);
  if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
    float wheel = ImGui::GetIO().MouseWheel;
    if (wheel != 0.f && !signal_wheel_consumed)
      ImGui::SetScrollY(ImGui::GetScrollY() - wheel * 48.f);
  }
  ImGui::EndChild();
}

void draw_stack_scrollbar(float content_height) {
  ImGuiViewport *viewport = ImGui::GetMainViewport();
  float track_y = viewport->WorkPos.y + 8.f;
  float track_height = viewport->WorkSize.y - 16.f;
  float max_scroll = std::max(0.f, content_height - viewport->WorkSize.y);
  if (max_scroll <= 0.f || track_height <= 0.f)
    return;

  stack_scroll = std::max(0.f, std::min(stack_scroll, max_scroll));
  float handle_height =
      std::max(24.f, track_height * viewport->WorkSize.y / content_height);
  float handle_range = track_height - handle_height;
  float handle_y = track_y + handle_range * stack_scroll / max_scroll;
  float track_x = viewport->WorkPos.x + viewport->WorkSize.x - 18.f;

  ImGui::SetCursorScreenPos(ImVec2(track_x, track_y));
  ImGui::InvisibleButton("##stack_scrollbar", ImVec2(16.f, track_height));
  if (ImGui::IsItemActive() && handle_range > 0.f) {
    float mouse_y = ImGui::GetIO().MousePos.y;
    float position = std::max(track_y, std::min(mouse_y - handle_height * .5f,
                                                track_y + handle_range));
    stack_scroll = (position - track_y) / handle_range * max_scroll;
    handle_y = position;
  }

  ImDrawList *draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(ImVec2(track_x + 4.f, track_y),
                      ImVec2(track_x + 12.f, track_y + track_height),
                      IM_COL32(190, 194, 201, 255), 4.f);
  draw->AddRectFilled(ImVec2(track_x + 3.f, handle_y),
                      ImVec2(track_x + 13.f, handle_y + handle_height),
                      IM_COL32(120, 126, 138, 255), 4.f);
}

} // namespace

extern "C" void ylc_imgui_slider(const char *label, _DoubleArray data,
                                 double min, double max, YlcClosure callback) {
  add(Kind::Slider, label, data, min, max, callback);
}

extern "C" void ylc_imgui_drag(const char *label, _DoubleArray data, double min,
                               double max, YlcClosure callback) {
  add(Kind::Drag, label, data, min, max, callback);
}

extern "C" void ylc_imgui_knob(const char *label, _DoubleArray data, double min,
                               double max, YlcClosure callback) {
  add(Kind::Knob, label, data, min, max, callback);
}

extern "C" void ylc_imgui_checkbox(const char *label, _DoubleArray data,
                                   YlcClosure callback) {
  add(Kind::Checkbox, label, data, 0., 1., callback);
}

extern "C" void ylc_imgui_button(const char *label, YlcClosure callback) {
  if (!label)
    return;
  item_list().push_back({Kind::Button,
                         label,
                         {},
                         {},
                         {},
                         {},
                         0.,
                         1.,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

extern "C" void ylc_imgui_key_input(const char *label, YlcClosure callback) {
  if (!label || !callback.fn)
    return;
  item_list().push_back({Kind::KeyInput,
                         label,
                         {},
                         {},
                         {},
                         {},
                         0.,
                         1.,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

extern "C" void ylc_imgui_value(const char *label, _DoubleArray data) {
  add(Kind::Value, label, data, 0., 1.);
}

extern "C" void ylc_imgui_text(const char *text) {
  if (!text)
    return;
  item_list().push_back({Kind::Text,
                         text,
                         {},
                         {},
                         {},
                         {},
                         0.,
                         1.,
                         groups,
                         {},
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

extern "C" void ylc_imgui_array(const char *label, _DoubleArray data,
                                double min, double max, YlcClosure callback) {
  add(Kind::Array, label, data, min, max, callback);
}

extern "C" void ylc_imgui_bars(const char *label, _DoubleArray data, double min,
                               double max, YlcClosure callback) {
  add(Kind::Bars, label, data, min, max, callback);
}

extern "C" void ylc_imgui_oscilloscope(const char *label, const double *samples,
                                       int frames, int layout) {
  add_signal(Kind::Oscilloscope, label, samples, frames, layout);
}

extern "C" void ylc_imgui_oscilloscope_live(const char *label, int frames) {
  add_live_signal(Kind::Oscilloscope, label, frames);
}

extern "C" void ylc_imgui_meter(const char *label, const double *samples,
                                int frames, int layout) {
  add_signal(Kind::Meter, label, samples, frames, layout);
}

extern "C" void ylc_imgui_meter_live(const char *label, int frames) {
  add_live_signal(Kind::Meter, label, frames);
}

extern "C" void ylc_imgui_spectrum_live(const char *label, int frames) {
  add_live_signal(Kind::Spectrum, label, frames);
}

extern "C" void ylc_imgui_waveform(const char *label, const double *samples,
                                   int frames, int layout, int sample_rate) {
  add_signal(Kind::Waveform, label, samples, frames, layout, sample_rate);
}

extern "C" void ylc_imgui_matrix(const char *label, uint64_t matrix_desc,
                                 double *matrix_data, int rows, int cols,
                                 double min, double max, YlcClosure callback) {
  _DoubleArray matrix = {(int32_t)matrix_desc, (int32_t)(matrix_desc >> 32),
                         matrix_data};
  if (!label || !matrix.data || rows <= 0 || cols <= 0 ||
      matrix.size < rows * cols || max <= min)
    return;
  __ylc_dup(matrix.data - matrix.offset);
  item_list().push_back({Kind::Matrix,
                         label,
                         {},
                         {},
                         {},
                         {},
                         min,
                         max,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
  Item &item = item_list().back();
  item.flat_matrix = matrix;
  item.matrix_rows = rows;
  item.matrix_cols = cols;
}

extern "C" void ylc_imgui_markov(const char *label, uint64_t matrix_desc,
                                 double *matrix_data, int rows, int cols,
                                 uint64_t choices_desc, _String *choices_data,
                                 uint64_t selected_desc, int32_t *selected_data,
                                 uint64_t dur_desc, double *dur_data,
                                 uint64_t pitch_desc, double *pitch_data,
                                 uint64_t vel_desc, double *vel_data,
                                 uint64_t active_desc, int32_t *active_data,
                                 YlcClosure callback) {
  _DoubleArray matrix = {(int32_t)matrix_desc, (int32_t)(matrix_desc >> 32),
                         matrix_data};
  _StringArray choices = {(int32_t)choices_desc, (int32_t)(choices_desc >> 32),
                          choices_data};
  int32_t selected_size = (int32_t)selected_desc;
  int32_t selected_offset = (int32_t)(selected_desc >> 32);
  _DoubleArray dur = {(int32_t)dur_desc, (int32_t)(dur_desc >> 32), dur_data};
  _DoubleArray pitch = {(int32_t)pitch_desc, (int32_t)(pitch_desc >> 32),
                        pitch_data};
  _DoubleArray vel = {(int32_t)vel_desc, (int32_t)(vel_desc >> 32), vel_data};
  int32_t active_size = (int32_t)active_desc;
  int32_t active_offset = (int32_t)(active_desc >> 32);
  if (!label || !matrix.data || rows <= 0 || cols <= 0 ||
      matrix.size < rows * cols || !choices.data || choices.size <= 0 ||
      !selected_data || selected_size < rows || !dur.data || !pitch.data ||
      !vel.data || !active_data || active_size < 1)
    return;
  __ylc_dup(matrix.data - matrix.offset);
  __ylc_dup(choices.data - choices.offset);
  __ylc_dup(selected_data - selected_offset);
  __ylc_dup(dur.data - dur.offset);
  __ylc_dup(pitch.data - pitch.offset);
  __ylc_dup(vel.data - vel.offset);
  __ylc_dup(active_data - active_offset);
  markov_selection[label] = {selected_data, selected_size};
  markov_active[label] = {active_data, active_size};
  markov_controls[label] = {dur, pitch, vel};
  item_list().push_back({Kind::Markov,
                         label,
                         {},
                         {},
                         choices,
                         {},
                         0.,
                         1.,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
  Item &item = item_list().back();
  item.flat_matrix = matrix;
  item.matrix_rows = rows;
  item.matrix_cols = cols;
  std::vector<std::string> &texts = markov_choices[label];
  texts.clear();
  for (int index = 0; index < choices.size; index++) {
    const _String &choice = choices.data[index];
    texts.emplace_back(choice.chars + choice.offset, choice.size);
  }
}

extern "C" void ylc_imgui_dropdown(const char *label, uint64_t choices_desc,
                                   _String *choices_data,
                                   uint64_t selected_desc,
                                   double *selected_data, YlcClosure callback) {
  _StringArray choices = {(int32_t)choices_desc, (int32_t)(choices_desc >> 32),
                          choices_data};
  _DoubleArray selected = {(int32_t)selected_desc,
                           (int32_t)(selected_desc >> 32), selected_data};
  if (!label || !choices.data || choices.size <= 0 || !selected.data ||
      selected.size <= 0)
    return;
  __ylc_dup(choices.data - choices.offset);
  __ylc_dup(selected.data - selected.offset);
  item_list().push_back({Kind::Dropdown,
                         label,
                         selected,
                         {},
                         choices,
                         {},
                         0.,
                         choices.size - 1.,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

extern "C" void ylc_imgui_dropdown_at(const char *label, uint64_t choices_desc,
                                      _String *choices_data,
                                      uint64_t selected_desc,
                                      double *selected_data, int32_t index,
                                      YlcClosure callback) {
  _StringArray choices = {(int32_t)choices_desc, (int32_t)(choices_desc >> 32),
                          choices_data};
  _DoubleArray selected = {(int32_t)selected_desc,
                           (int32_t)(selected_desc >> 32), selected_data};
  if (!label || !choices.data || choices.size <= 0 || !selected.data ||
      index < 0 || index >= selected.size)
    return;
  __ylc_dup(choices.data - choices.offset);
  __ylc_dup(selected.data - selected.offset);
  selected.data += index;
  selected.size = 1;
  selected.offset = 0;
  item_list().push_back({Kind::Dropdown,
                         label,
                         selected,
                         {},
                         choices,
                         {},
                         0.,
                         choices.size - 1.,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

extern "C" int ylc_imgui_block_size() { return timeline::stride; }

extern "C" void ylc_imgui_timeline(const char *label, _DoubleArray data,
                                   YlcClosure callback) {
  if (data.size % timeline::stride == 0) {
    add(Kind::Timeline, label, data, 0., 1., callback);
  }
}

extern "C" void ylc_imgui_envelope(const char *label, _DoubleArray data,
                                   double min, double max,
                                   YlcClosure callback) {
  add(Kind::Envelope, label, data, min, max, callback);
}

extern "C" void ylc_imgui_adshr(const char *label, _DoubleArray data,
                                YlcClosure callback) {
  if (!label || !data.data || data.size < 8)
    return;
  add(Kind::ADSR, label, data, 0., 1., callback);
}

extern "C" void ylc_imgui_adshr_values(const char *label, _DoubleArray data,
                                       YlcClosure callback) {
  if (!label || !data.data || data.size < 8)
    return;
  add(Kind::ADSRValues, label, data, 0., 1., callback);
}

extern "C" void ylc_imgui_dynamic_envelope(const char *label, _ListArray list,
                                           double min, double max,
                                           YlcClosure callback) {
  if (!label || !list.data || list.size <= 0 || max <= min)
    return;
  item_list().push_back({Kind::DynamicEnvelope,
                         label,
                         {},
                         {},
                         {},
                         list,
                         min,
                         max,
                         groups,
                         callback,
                         row_depth,
                         -1,
                         false,
                         0.f,
                         false,
                         0.});
}

extern "C" void ylc_imgui_group(const char *label, YlcClosure build) {
  groups.emplace_back(label ? label : "Group");
  call(build);
  groups.pop_back();
}

extern "C" void ylc_imgui_static_group(const char *label, YlcClosure build) {
  groups.push_back(static_group_prefix + (label ? label : "Group"));
  call(build);
  groups.pop_back();
}

extern "C" void ylc_imgui_panel(const char *label, YlcClosure build) {
  groups.push_back(panel_prefix + (label ? label : "Panel"));
  call(build);
  groups.pop_back();
}

extern "C" void ylc_imgui_overlay(YlcClosure build) {
  groups.push_back(overlay_prefix);
  call(build);
  groups.pop_back();
}

extern "C" void ylc_imgui_overlay_shift(double offset, YlcClosure build) {
  groups.push_back(overlay_shift_prefix + std::to_string(offset));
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

extern "C" void ylc_imgui_column(YlcClosure build) { call(build); }

namespace {
struct Listener {
  void *context;
  void (*tick)(void *);
  void (*close)(void *);
};
std::vector<Listener> listeners;
}

extern "C" void ylc_imgui_listener(void *context, void (*tick)(void *),
                                   void (*close)(void *)) {
  listeners.push_back({context, tick, close});
}

void imgui_loop(YlcHostTickFn tick, void *tick_ctx) {
  if (!main_window_registered)
    return;

  SDL_SetHint(SDL_HINT_APP_ID, app_id);
  if (!SDL_Init(SDL_INIT_VIDEO))
    return;

  SDL_Window *window =
      SDL_CreateWindow(main_window.title.c_str(), main_window.width,
                       main_window.height, SDL_WINDOW_RESIZABLE);
  SDL_Renderer *renderer =
      window ? SDL_CreateRenderer(window, nullptr) : nullptr;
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
    if (stacked_windows) {
      float column_x = 8.f;
      float column_y = 8.f;
      constexpr float column_gap = 6.f;
      float scroll = stack_scroll;

      ImGui::SetNextWindowPos(ImVec2(column_x, column_y - scroll),
                              ImGuiCond_Always);
      ImGui::SetNextWindowSize(
          ImVec2((float)main_window.width, (float)main_window.height),
          ImGuiCond_FirstUseEver);
      bool main_visible = ImGui::Begin(main_window.title.c_str());
      if (main_visible)
        draw_main_items();
      column_y += ImGui::GetWindowHeight() + column_gap;
      ImGui::End();

      for (WindowSpec &extra : extra_windows) {
        ImGui::SetNextWindowPos(ImVec2(column_x, column_y - scroll),
                                ImGuiCond_Always);
        ImGui::SetNextWindowSize(
            ImVec2((float)extra.width, (float)extra.height),
            ImGuiCond_FirstUseEver);
        bool extra_visible = ImGui::Begin(extra.title.c_str());
        if (extra_visible)
          draw_items(extra.items);
        column_y += ImGui::GetWindowHeight() + column_gap;
        ImGui::End();
      }
      float content_height = column_y + 8.f;
      float max_scroll =
          std::max(0.f, content_height - ImGui::GetMainViewport()->WorkSize.y);
      if (ImGui::GetIO().MouseWheel != 0.f && max_scroll > 0.f &&
          !signal_wheel_consumed)
        stack_scroll = std::max(
            0.f, std::min(max_scroll,
                          stack_scroll - ImGui::GetIO().MouseWheel * 48.f));
      draw_stack_scrollbar(content_height);
    } else {
      ImGui::SetNextWindowSize(
          ImVec2((float)main_window.width, (float)main_window.height),
          ImGuiCond_FirstUseEver);
      bool main_visible = ImGui::Begin(main_window.title.c_str());
      keep_window_visible();
      if (main_visible)
        draw_main_items();
      ImGui::End();

      for (WindowSpec &extra : extra_windows) {
        ImGui::SetNextWindowSize(
            ImVec2((float)extra.width, (float)extra.height),
            ImGuiCond_FirstUseEver);
        bool extra_visible = ImGui::Begin(extra.title.c_str());
        if (extra_visible)
          draw_items(extra.items);
        ImGui::End();
      }
    }
    ImGui::Render();

    SDL_SetRenderDrawColor(renderer, 220, 224, 230, 255);
    SDL_RenderClear(renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
    SDL_RenderPresent(renderer);
    if (tick)
      tick(tick_ctx);
    for (auto listener : listeners) {
      listener.tick(listener.context);
    }
    SDL_Delay(8);
  }

  for (auto listener : listeners) {
    listener.close(listener.context);
  }
  listeners.clear();
  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
  extra_windows.clear();
  main_window_registered = false;
}

extern "C" void ylc_imgui_open(const char *title, int width, int height,
                               YlcClosure build) {
  main_window.title = title ? title : "YLC";
  main_window.width = width;
  main_window.height = height;
  build_items(build, main_window.items);
  main_window_registered = true;
  ylc_host_loop_register(imgui_loop);
}

extern "C" void ylc_imgui_stack_windows(bool enabled) {
  stacked_windows = enabled;
}
