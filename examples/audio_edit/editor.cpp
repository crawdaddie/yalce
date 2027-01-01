#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"
#include "history.h"
#include "imgui.h"
#include "scarlett.h"
#include "timeline.h"
#include "misc/cpp/imgui_stdlib.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iomanip>
#include <sndfile.h>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#ifdef EDIT_OVERWITCH
#include "dn2.h"
#endif

extern "C" {
#include "../../lang/ylc_datatypes.h"
#include "../../libs/engine/sf_buffer.h"
_String string_concat(_String *, int);
}

namespace {
constexpr int block = 8192;
constexpr int max_channels = 2;
constexpr int peak_frames = 128;
constexpr int frame_delay = 8;
constexpr int scan_budget_ms = 3;
constexpr char wav_suffix[] = ".wav";
Timeline timeline;
auto &info = timeline.info;
SNDFILE *take;
enum class Card : int { Scarlett, DN2 };
struct Input {
  std::string name;
  Card card = Card::Scarlett;
  int first = 0, last = 1;

  int channels() const { return first == last ? 1 : 2; }
};
Input selected;
SoundIo *io;
bool input;
bool running, prompting;
char symbol_key;
std::string path, status, take_path;
float buffer[block * max_channels];
struct Range {
  float low = 0, high = 0;

  void include(float sample) {
    low = std::min(low, sample);
    high = std::max(high, sample);
  }
};
using Peak = std::array<Range, max_channels>;
std::vector<Peak> peaks, columns;
std::vector<Peak> live;
int record_start, record_rate;
int64_t recorded;
int scanned;

void error(std::string message) {
  status = std::move(message);
  fprintf(stderr, "%s\n", status.c_str());
}

using Loaded = void (*)(int, int, int);

void invalidate(int start) {
  scanned = std::min(scanned, start / peak_frames * peak_frames);
  peaks.resize((scanned + peak_frames - 1) / peak_frames);
  columns.clear();
}

bool load(const std::string &name, Loaded loaded) {
  // Playback can reopen the source after :cd.
  std::error_code ec;
  auto file_path = std::filesystem::absolute(name, ec);
  if (ec) {
    error(name + " - " + ec.message());
    return false;
  }

  SF_INFO next{};
  SNDFILE *file = sf_open(file_path.c_str(), SFM_READ, &next);
  if (!file) {
    error(name + " - " + sf_strerror(nullptr));
    return false;
  }
  if (next.channels > max_channels || next.frames > INT_MAX ||
      next.frames <= 0) {
    sf_close(file);
    error("Expected nonempty mono or stereo audio up to INT_MAX frames");
    return false;
  }
  timeline = {};
  timeline.add(AudioFile(file, sf_close), next, 0);
  path = file_path.string();
  invalidate(0);
  loaded(info.frames, info.samplerate, info.channels);
  return true;
}

std::string expand_home(std::string name) {
  const char *home = getenv("HOME");
  if (home && (name == "~" || name.compare(0, 2, "~/") == 0)) {
    name.replace(0, 1, home);
  }
  return name;
}

enum class WavName { Generated, Exact };

SNDFILE *create_wav(std::string &name, int rate, int channels, WavName naming) {
  int fd;
  if (naming == WavName::Generated) {
    name += "-XXXXXX";
    name += wav_suffix;
    fd = mkstemps(name.data(), sizeof(wav_suffix) - 1);
  } else {
    fd = open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
  }
  if (fd < 0) {
    error(name + " - " + std::strerror(errno));
    return nullptr;
  }
  SF_INFO spec{};
  spec.samplerate = rate;
  spec.channels = channels;
  spec.format = SF_FORMAT_WAV | SF_FORMAT_FLOAT;
  SNDFILE *file = sf_open_fd(fd, SFM_WRITE, &spec, SF_TRUE);
  if (!file) {
    close(fd);
    unlink(name.c_str());
    error(sf_strerror(nullptr));
  }
  return file;
}

bool read_frames(int start, int count) {
  if (!timeline.read(start, count, buffer, sf_readf_float)) {
    error("Cannot read source audio");
    return false;
  }
  return true;
}

SoundIo *audio_io() {
  if (!io) {
    io = soundio_create();
  }
  return io;
}

bool ensure_input(int rate) {
  if (input) {
    return true;
  }
  if (selected.name.empty()) {
    error("Choose a recording input with :input <Tab>");
    return false;
  }
  capture::failed = false;
  if (selected.card == Card::Scarlett) {
    input = scarlett::start(audio_io(), rate, selected.first, selected.last);
  }
#ifdef EDIT_OVERWITCH
  if (selected.card == Card::DN2) {
    input = rate == OB_SAMPLE_RATE ? dn2::start(selected.first)
                                  : SDL_SetError("Digitone II requires 48 kHz");
  }
#endif
  if (!input) {
    error(SDL_GetError());
  }
  return input;
}

bool drain_take() {
  auto *queue = capture::pending.load();
  if (!queue) {
    return true;
  }
  int bytes = soundio_ring_buffer_fill_count(queue);
  if (!bytes) {
    return true;
  }
  auto *samples = reinterpret_cast<float *>(soundio_ring_buffer_read_ptr(queue));
  int count = bytes / sizeof(float);
  if (sf_write_float(take, samples, count) != count) {
    return false;
  }
  // Build the live envelope on the UI thread, never in the capture callback.
  int channels = selected.channels();
  for (int i = 0; i < count; i += channels, ++recorded) {
    if (recorded % peak_frames == 0) {
      live.emplace_back();
    }
    for (int ch = 0; ch < channels; ++ch) {
      live.back()[ch].include(samples[i + ch]);
    }
  }
  soundio_ring_buffer_advance_read_ptr(queue, bytes);
  return true;
}

bool close_input() {
  bool ok = true;
  if (selected.card == Card::Scarlett) {
    scarlett::stop();
  }
#ifdef EDIT_OVERWITCH
  if (selected.card == Card::DN2) {
    ok = dn2::stop();
  }
#endif
  input = false;
  monitor::enabled = false;
  monitor::clear();
  ok = ok && !capture::failed;
  if (!take) {
    if (!ok) {
      error("Input interrupted - " + selected.name);
    }
    return ok;
  }
  ok = drain_take() && ok;
  soundio_ring_buffer_destroy(capture::pending.exchange(nullptr));
  ok = sf_close(take) == 0 && ok;
  take = nullptr;
  if (!ok) {
    error("Incomplete take - " + take_path);
  }
  return ok;
}

// Scan in small batches so long files don't delay the first frame.
bool scan() {
  Uint64 deadline = SDL_GetTicks() + scan_budget_ms;
  while (scanned < info.frames && SDL_GetTicks() < deadline) {
    int count = std::min(block, int(info.frames) - scanned);
    if (!read_frames(scanned, count)) {
      return false;
    }
    for (int i = 0; i < count; i += peak_frames) {
      Peak peak;
      int end = std::min(count, i + peak_frames);
      for (int j = i; j < end; ++j) {
        for (int ch = 0; ch < info.channels; ++ch) {
          peak[ch].include(buffer[j * info.channels + ch]);
        }
      }
      peaks.push_back(peak);
    }
    scanned += count;
  }
  return true;
}

// Reuse the visible envelope until scrolling, zooming or decoding changes it.
void update_columns(int left, int span, int width) {
  static int previous_left, previous_span, previous_scan;
  bool detail = span <= int64_t(width) * peak_frames;
  if (!detail) {
    scan();
  }
  if (left == previous_left && span == previous_span &&
      width == int(columns.size()) && (detail || previous_scan == scanned)) {
    return;
  }
  previous_left = left;
  previous_span = span;
  previous_scan = scanned;
  columns.assign(width, {});
  if (detail) {
    int visible = std::min(span, int(info.frames) - left);
    for (int offset = 0; offset < visible;) {
      int count = std::min(block, visible - offset);
      if (!read_frames(left + offset, count)) {
        return;
      }
      for (int i = 0; i < count; ++i) {
        int x = int64_t(offset + i) * width / span;
        for (int ch = 0; ch < info.channels; ++ch) {
          columns[x][ch].include(buffer[i * info.channels + ch]);
        }
      }
      offset += count;
    }
    return;
  }
  for (int i = left / peak_frames;
       i < int(peaks.size()) && i * peak_frames < left + span; ++i) {
    int x = int64_t(std::max(0, i * peak_frames - left)) * width / span;
    for (int ch = 0; ch < info.channels; ++ch) {
      columns[x][ch].include(peaks[i][ch].low);
      columns[x][ch].include(peaks[i][ch].high);
    }
  }
}
} // namespace

extern "C" bool clip_recording() { return take; }
extern "C" bool clip_monitoring() { return monitor::enabled; }
extern "C" void clip_quit() { running = false; }

extern "C" int clip_peak_size() { return peak_frames; }

extern "C" int clip_scan() {
  if (!scan()) {
    return -1;
  }
  return scanned == info.frames ? int(peaks.size()) : 0;
}

extern "C" double clip_peak(int index) {
  if (index < 0 || index >= int(peaks.size())) {
    return 0.;
  }
  const auto &p = peaks[index];
  return std::max({p[0].high, -p[0].low, p[1].high, -p[1].low});
}

static _String copy_string(const std::string &text) {
  _String value{int(text.size()), 0, text.c_str()};
  return string_concat(&value, 1);
}

static std::string command_path(_String name) {
  // A YLC slice already points at its first byte.
  return expand_home(std::string(name.chars, name.size));
}

extern "C" bool clip_open(_String name, Loaded loaded) {
  return load(command_path(name), loaded);
}

extern "C" void clip_directory(_String name) {
  std::error_code ec;
  if (name.size) {
    auto dir = command_path(name);
    std::filesystem::current_path(dir, ec);
    if (ec) {
      error(dir + " - " + ec.message());
      return;
    }
  }
  status = std::filesystem::current_path(ec).string();
  if (ec) {
    error(ec.message());
  }
}

extern "C" void clip_status(_String text) {
  status.assign(text.chars, text.size);
}

extern "C" void clip_error(_String message) {
  error(std::string(message.chars, message.size));
}

extern "C" bool clip_read(int start, _DoubleArray samples) {
  if (!info.frames || !samples.data || samples.size <= 0) {
    return false;
  }
  int count = samples.size / info.channels;
  if (!timeline.read(start, count, samples.data, sf_readf_double)) {
    error("Cannot read source audio");
    return false;
  }
  return true;
}

extern "C" int clip_rec_head() {
  int rate = info.frames ? info.samplerate : record_rate;
  auto length = (recorded * rate + record_rate / 2) / record_rate;
  return std::min<int64_t>(INT_MAX, record_start + length);
}

extern "C" int clip_channels() { return info.channels; }

extern "C" int clip_finish() {
  if (!take || !close_input()) {
    return -1;
  }
  SF_INFO spec{};
  std::error_code ec;
  auto name = std::filesystem::absolute(take_path, ec);
  AudioFile file(ec ? nullptr : sf_open(name.c_str(), SFM_READ, &spec), sf_close);
  if (!file || spec.frames != recorded || spec.channels != selected.channels()) {
    error("Cannot reopen take - " + take_path);
    return -1;
  }
  if (info.frames && spec.samplerate != info.samplerate) {
    file = resample(file.get(), spec, info.samplerate);
  }
  if (!file || !spec.frames || spec.frames > INT_MAX - record_start) {
    error("Cannot place take - " + take_path);
    return -1;
  }
  if (!info.frames) {
    path = name.string();
  }
  invalidate(info.channels == spec.channels ? record_start : 0);
  timeline.add(std::move(file), spec, record_start);
  status = "Saved " + take_path;
  return timeline.layers.back().end;
}

extern "C" void clip_undo() {
  auto &layer = timeline.layers.back();
  invalidate(info.channels == layer.previous.channels ? layer.start : 0);
  timeline.undo();
  status = "Undid recording";
}

extern "C" int clip_input_channels(Card card) {
  if (card == Card::Scarlett) {
    auto *device = scarlett::find(audio_io());
    if (!device) {
      return 0;
    }
    int channels = device->current_layout.channel_count;
    soundio_device_unref(device);
    return channels;
  }
#ifdef EDIT_OVERWITCH
  if (auto *device = dn2::find()) {
    int channels = device->desc.outputs;
    free(device);
    return channels;
  }
#endif
  return 0;
}

extern "C" void clip_input(_String name, Card card, int first, int last) {
  if (take) {
    return;
  }
  if (input) {
    close_input();
  }
  selected = {std::string(name.chars, name.size), card, first, last};
}

extern "C" void clip_mute() {
  monitor::enabled = false;
  monitor::clear();
  if (input && !take) {
    close_input();
  }
}

extern "C" void clip_monitor(int rate) {
  if (monitor::enabled) {
    return;
  }
  if (!monitor::start(rate)) {
    error("Cannot start the engine monitor");
    return;
  }
  monitor::clear();
  monitor::enabled = true;
  if (!ensure_input(rate)) {
    monitor::enabled = false;
  }
}

extern "C" void clip_record(_String prefix, int rate, int start) {
  if (take) {
    return;
  }
  constexpr int queue_seconds = 2;
  int bytes = queue_seconds * rate * selected.channels() * sizeof(float);
  auto *queue = audio_io() ? soundio_ring_buffer_create(io, bytes) : nullptr;
  if (!queue) {
    error("Cannot allocate recording buffer");
    return;
  }
  record_start = start;
  record_rate = rate;
  recorded = 0;
  live.clear();
  capture::pending = queue;
  if (!ensure_input(rate)) {
    capture::pending = nullptr;
    soundio_ring_buffer_destroy(queue);
    return;
  }
  take_path.assign(prefix.chars, prefix.size);
  take = create_wav(take_path, rate, selected.channels(), WavName::Generated);
  if (!take) {
    close_input();
    capture::pending = nullptr;
    soundio_ring_buffer_destroy(queue);
  }
}

enum class Edit { Copy, Gain, FadeIn, FadeOut, Silence, Reverse, Trim, Normalize, Stats };

static bool render_wav(std::string &name, int start, int end, WavName naming,
                       Edit edit = Edit::Copy, double gain = 1.0, int fade = 0) {
  if (start < 0 || start >= end || end > info.frames) {
    status = "Empty range";
    return false;
  }
  SNDFILE *dest = create_wav(name, info.samplerate, info.channels, naming);
  if (!dest) {
    return false;
  }
  int length = end - start;
  int channels = info.channels;
  int written = 0;
  while (written < length) {
    int count = std::min(block, length - written);
    int source = edit == Edit::Reverse ? end - written - count : start + written;
    if (!read_frames(source, count)) {
      break;
    }
    if (edit == Edit::Reverse) {
      // Reverse frames while keeping their channels together.
      for (int i = 0; i < count / 2; ++i) {
        std::swap_ranges(buffer + i * channels, buffer + (i + 1) * channels,
                         buffer + (count - i - 1) * channels);
      }
    }
    if (edit == Edit::Silence) {
      std::fill_n(buffer, count * channels, 0.f);
    }
    if (edit == Edit::Gain || fade) {
      for (int i = 0; i < count; ++i) {
        int frame = written + i;
        int edge = edit == Edit::FadeOut ? length - frame - 1 : frame;
        double scale = fade ? std::min(1.0, double(edge) / std::max(1, fade - 1)) : gain;
        for (int ch = 0; ch < channels; ++ch) {
          buffer[i * channels + ch] *= scale;
        }
      }
      if (!std::all_of(buffer, buffer + count * channels,
                       [](float sample) { return std::isfinite(sample); })) {
        break;
      }
    }
    if (sf_writef_float(dest, buffer, count) != count) {
      break;
    }
    written += count;
  }
  if (sf_close(dest) || written != length) {
    unlink(name.c_str());
    error("Could not render audio");
    return false;
  }
  return true;
}

extern "C" _String clip_export(_String dest_path, int start, int end) {
  auto name = command_path(dest_path);
  return copy_string(render_wav(name, start, end, WavName::Exact) ? name : "");
}

static double measure(int start, int end, Edit edit) {
  double peak = 0, squares = 0;
  int64_t clipped = 0;
  for (int frame = start; frame < end;) {
    int count = std::min(block, end - frame);
    if (!read_frames(frame, count)) {
      return -1;
    }
    for (int i = 0; i < count * info.channels; ++i) {
      double sample = buffer[i];
      if (!std::isfinite(sample)) {
        error("Range contains non-finite audio");
        return -1;
      }
      peak = std::max(peak, std::abs(sample));
      if (edit == Edit::Stats) {
        squares += sample * sample;
        clipped += std::abs(sample) >= 1.0;
      }
    }
    frame += count;
  }
  if (edit == Edit::Stats) {
    double frames = end - start;
    std::ostringstream report;
    report << std::fixed << std::setprecision(3) << frames / info.samplerate
           << " s | Peak " << peak << " | RMS " << std::sqrt(squares / (frames * info.channels))
           << " | Clipped samples " << clipped;
    status = report.str();
    puts(status.c_str());
  }
  return peak;
}

extern "C" bool clip_edit(_String command, _String args, int start, int end) {
  static constexpr std::pair<std::string_view, Edit> commands[] = {
    {"normalize", Edit::Normalize}, {"gain", Edit::Gain}, {"fadein", Edit::FadeIn},
    {"fadeout", Edit::FadeOut}, {"silence", Edit::Silence}, {"reverse", Edit::Reverse},
    {"trim", Edit::Trim}, {"stats", Edit::Stats},
  };
  std::string_view name(command.chars, command.size);
  auto entry = std::find_if(std::begin(commands), std::end(commands),
                            [name](auto item) { return item.first == name; });
  if (entry == std::end(commands)) {
    return false;
  }
  Edit edit = entry->second;
  if (start < 0 || start >= end || end > info.frames) {
    error("Empty range");
    return false;
  }

  double gain = 1.0;
  int fade = 0;
  bool fading = edit == Edit::FadeIn || edit == Edit::FadeOut;
  if (edit == Edit::Gain || fading) {
    std::string text(args.chars, args.size);
    char *tail;
    double value = std::strtod(text.c_str(), &tail);
    if (tail == text.c_str() || !std::isfinite(value) ||
        (fading ? value <= 0 || std::string_view(tail) != "ms" : *tail != '\0')) {
      error(fading ? "Use a positive duration such as 10ms" : "Use :gain dB");
      return false;
    }
    if (fading) {
      constexpr double ms_per_second = 1000;
      fade = int(std::clamp(std::round(value / ms_per_second * info.samplerate),
                            1.0, double(end - start)));
    } else {
      constexpr double amplitude_db = 20;
      gain = std::pow(10.0, value / amplitude_db);
      if (!std::isfinite(gain) || gain == 0) {
        error("Gain out of range");
        return false;
      }
    }
  } else if (args.size) {
    error("Unexpected arguments");
    return false;
  }

  if (edit == Edit::Normalize || edit == Edit::Stats) {
    double peak = measure(start, end, edit);
    if (edit == Edit::Stats || peak < 0) {
      return false;
    }
    if (peak == 0 || peak == 1) {
      status = peak == 0 ? "Range is silent" : "Already normalized";
      return false;
    }
    edit = Edit::Gain;
    gain = 1.0 / peak;
  }

  std::error_code ec;
  auto dir = std::filesystem::temp_directory_path(ec);
  if (ec) {
    error(ec.message());
    return false;
  }
  auto temp = (dir / "edit").string();
  if (!render_wav(temp, start, end, WavName::Generated, edit, gain, fade)) {
    return false;
  }
  SF_INFO spec{};
  AudioFile file(sf_open(temp.c_str(), SFM_READ, &spec), sf_close);
  unlink(temp.c_str());
  if (!file || spec.frames != end - start) {
    error("Cannot reopen edited audio");
    return false;
  }
  if (edit == Edit::Trim) {
    timeline = {};
    path.clear();
    start = 0;
  }
  timeline.add(std::move(file), spec, start);
  invalidate(start);
  status = std::string(name) + " complete";
  return true;
}

extern "C" bool clip_composite() { return path.empty() || timeline.layers.size() > 1; }

extern "C" void *clip_playback() {
  // The engine loads a file once and owns the decoded buffer after this call.
  std::string name = path;
  if (clip_composite()) {
    std::error_code ec;
    name = std::filesystem::temp_directory_path(ec) / "se";
    if (ec || !render_wav(name, 0, info.frames, WavName::Generated)) {
      return nullptr;
    }
  }
  auto *ref = sf_ref_load({int(name.size()), 0, name.c_str()});
  if (clip_composite()) {
    unlink(name.c_str());
  }
  return ref;
}

extern "C" _String clip_quoted_path(int start, int end) {
  std::string name = path;
  if (clip_composite()) {
    std::error_code ec;
    name = std::filesystem::absolute("clip", ec);
    if (ec || !render_wav(name, start, end, WavName::Generated)) {
      return copy_string("");
    }
  }
  std::ostringstream code;
  code << std::quoted(name);
  auto quoted = code.str();
  for (auto i = quoted.find('\n'); i != std::string::npos;
       i = quoted.find('\n', i + 2)) {
    quoted.replace(i, 1, "\\n");
  }
  return copy_string(quoted);
}

extern "C" _String clip_fixed(double value, int precision) {
  std::ostringstream text;
  text << std::fixed << std::setprecision(precision) << value;
  return copy_string(text.str());
}

extern "C" bool clip_copy(_String text) {
  if (!SDL_SetClipboardText(
          std::string(text.chars + text.offset, text.size).c_str())) {
    error(SDL_GetError());
    return false;
  }
  return true;
}

extern "C" char clip_key() {
  if (prompting) {
    return 0;
  }
  if (symbol_key) {
    return symbol_key;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
    return ' ';
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    return 'c';
  }
  for (int digit = 0; digit <= 9; ++digit) {
    if (ImGui::IsKeyPressed(ImGuiKey(ImGuiKey_0 + digit), false) ||
        ImGui::IsKeyPressed(ImGuiKey(ImGuiKey_Keypad0 + digit), false)) {
      return '0' + digit;
    }
  }
  for (int key = ImGuiKey_A; key <= ImGuiKey_Z; ++key) {
    char letter = 'a' + key - ImGuiKey_A;
    if (ImGui::IsKeyPressed(ImGuiKey(key), letter >= 'h' && letter <= 'l')) {
      if (ImGui::GetIO().KeyShift &&
          (letter == 'b' || letter == 'g' || letter == 'y' || letter == 'p' ||
           letter == 'h' || letter == 'l' || letter == 'j' || letter == 'k')) {
        return 'A' + key - ImGuiKey_A;
      }
      return letter;
    }
  }
  return 0;
}

extern "C" void clip_text(_String text) {
  constexpr float hint = .68f;
  auto start = text.chars + text.offset;
  ImGui::TextColored(ImVec4(hint, hint, hint, 1), "%.*s", text.size, start);
}

using HelpRows = std::vector<std::pair<std::string, std::string>>;
static HelpRows help_keys, help_commands;

static void add_help(HelpRows &rows, std::string label, _String description) {
  rows.emplace_back(label, std::string(description.chars, description.size));
  printf("%-16s %s\n", label.c_str(), rows.back().second.c_str());
}

extern "C" void clip_help_key(_String key, _String description) {
  add_help(help_keys, std::string(key.chars, key.size), description);
}

extern "C" void clip_help_command(_String name, _String description) {
  add_help(help_commands, ":" + std::string(name.chars, name.size), description);
}

static void help_column(const char *title, const HelpRows &rows) {
  ImGui::TableNextColumn();
  ImGui::SeparatorText(title);
  float offset = 0;
  for (const auto &row : rows) {
    offset = std::max(offset, ImGui::CalcTextSize(row.first.c_str()).x);
  }
  offset += 2 * ImGui::GetStyle().ItemSpacing.x;
  for (const auto &[label, description] : rows) {
    ImGui::TextColored(ImVec4(.4f, .85f, .78f, 1), "%s", label.c_str());
    if (!description.empty()) {
      ImGui::SameLine(offset);
      ImGui::TextWrapped("%s", description.c_str());
    }
  }
}

static void draw_help() {
  ImGui::TextUnformatted(":?    j/k or wheel to scroll    Esc or Enter to close");
  ImGui::BeginChild("help");
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 1));
  float step = ImGui::GetTextLineHeightWithSpacing();
  if (ImGui::IsKeyPressed(ImGuiKey_J) || ImGui::IsKeyPressed(ImGuiKey_K)) {
    ImGui::SetScrollY(ImGui::GetScrollY() + (ImGui::IsKeyDown(ImGuiKey_J) ? step : -step));
  }
  constexpr int column_chars = 50;
  float width = column_chars * ImGui::CalcTextSize("M").x;
  int columns = ImGui::GetContentRegionAvail().x >= 2 * width ? 2 : 1;
  if (ImGui::BeginTable("commands", columns, ImGuiTableFlags_SizingStretchSame)) {
    help_column("Keys", help_keys);
    help_column("Commands", help_commands);
    ImGui::EndTable();
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Q, false)) {
    running = false;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false)) {
    ImGui::SetScrollY(0);
    help_keys.clear();
    help_commands.clear();
  }
  ImGui::PopStyleVar();
  ImGui::EndChild();
}

static std::vector<std::string> matches;
using Complete = int (*)(void *);

extern "C" _String clip_prompt(void *prompt) {
  return copy_string(static_cast<ImGuiInputTextCallbackData *>(prompt)->Buf);
}

extern "C" void clip_suggest(_String name) {
  matches.emplace_back(name.chars, name.size);
}

enum class MatchKind : int { Paths, Directories };

extern "C" void clip_match_files(_String token, MatchKind kind) {
  std::string arg(token.chars, token.size);
  auto split = arg.rfind('/') + 1;
  auto dir = arg.substr(0, split);
  auto prefix = arg.substr(split);
  std::error_code ec;
  std::filesystem::directory_iterator it(dir.empty() ? "." : expand_home(dir), ec);
  for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    auto name = it->path().filename().string();
    if ((prefix.empty() && name.front() == '.') || name.compare(0, prefix.size(), prefix)) {
      continue;
    }
    std::error_code type_error;
    bool directory = it->is_directory(type_error);
    if (kind == MatchKind::Directories && !directory) {
      continue;
    }
    matches.push_back(dir + name + (directory ? "/" : ""));
  }
  std::sort(matches.begin(), matches.end());
}

static int edit_line(ImGuiInputTextCallbackData *data) {
  bool arrows = data->EventFlag == ImGuiInputTextFlags_CallbackHistory;
  if (arrows || (data->EventFlag == ImGuiInputTextFlags_CallbackAlways && ImGui::GetIO().KeyCtrl)) {
    matches.clear();
    bool older = arrows ? data->EventKey == ImGuiKey_UpArrow : ImGui::IsKeyPressed(ImGuiKey_P);
    auto match = arrows ? history::Match::Prefix : history::Match::Any;
    if (auto entry = history::recall(data->Buf, older ? 1 : -1, match)) {
      data->DeleteChars(0, data->BufTextLen);
      data->InsertChars(0, entry->c_str());
    }
    return 0;
  }

  history::position = -1;
  if (data->EventFlag == ImGuiInputTextFlags_CallbackEdit) {
    matches.clear();
    return 0;
  }

  // Resolve once on Tab, then reuse the results until the next edit.
  static size_t match_index;
  static int start;
  bool backward = ImGui::GetIO().KeyShift;
  if (matches.empty()) {
    start = (*static_cast<Complete *>(data->UserData))(data);
    if (matches.empty()) {
      return 0;
    }
    match_index = backward ? matches.size() - 1 : 0;
  } else if (backward) {
    match_index = match_index ? match_index - 1 : matches.size() - 1;
  } else {
    match_index = (match_index + 1) % matches.size();
  }

  data->DeleteChars(start, data->BufTextLen - start);
  data->InsertChars(start, matches[match_index].c_str());
  if (matches.size() == 1) {
    matches.clear();
  }
  return 0;
}

extern "C" _String clip_message(Complete complete) {
  static std::string line;
  bool opening = !prompting && symbol_key == ':' && !take;
  if (opening) {
    prompting = true;
    line.clear();
    matches.clear();
    history::open_prompt();
  }
  if (!prompting) {
    if (monitor::enabled) {
      ImGui::TextColored(ImVec4(.4f, 1, .6f, 1), "MON   %s", selected.name.c_str());
      ImGui::SameLine();
    }
    ImGui::TextWrapped("%s", status.c_str());
    return {0, 0, nullptr};
  }

  ImGui::TextUnformatted(":");
  ImGui::SameLine();
  if (opening) {
    ImGui::SetKeyboardFocusHere();
  }
  ImGui::SetNextItemWidth(-1);
  // Repeat only within a match list, never through nested directories.
  const auto &io = ImGui::GetIO();
  constexpr float cycle_seconds = 0.125f;
  bool tab = matches.empty() ? ImGui::IsKeyPressed(ImGuiKey_Tab, false)
                             : ImGui::GetKeyPressedAmount(ImGuiKey_Tab, io.KeyRepeatDelay, cycle_seconds) > 0;
  auto flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit |
               ImGuiInputTextFlags_CallbackHistory;
  bool recall = io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_P) || ImGui::IsKeyPressed(ImGuiKey_N));
  if (!io.KeyAlt && !io.KeySuper && ((tab && !io.KeyCtrl) || recall)) {
    flags |= ImGuiInputTextFlags_CallbackAlways;
  }
  if (ImGui::InputTextWithHint("##command", "command [arguments]   Up/Down history   Tab complete   Enter run   Esc cancel",
                               &line, flags, edit_line, &complete)) {
    prompting = false;
    history::remember(line);
    return copy_string(line);
  }
  ImGui::SetItemKeyOwner(ImGuiKey_Tab);
  // ImGui can consume Enter to focus a just-opened prompt.
  bool empty_enter = line.empty() && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                                      ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
  if (empty_enter || ImGui::IsItemDeactivated() || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    prompting = false;
  }
  return {0, 0, nullptr};
}

extern "C" void clip_rec_time() {
  ImGui::TextColored(ImVec4(1, .4f, .35f, 1), "REC   %.2f s   %d ch   %s   %s",
                     double(recorded) / record_rate, selected.channels(),
                     selected.name.c_str(), take_path.c_str());
  ImGui::Text("Recording from frame %d     frame %d", record_start, clip_rec_head());
}

extern "C" void clip_header(int zoom, int head, _String label, _String loop) {
  double rate = info.samplerate;
  ImGui::Text("%s   %d Hz   %d ch   %dx", path.c_str(), info.samplerate,
              info.channels, zoom);
  ImGui::Text("%.*s%.*s   %.6f / %.6f s    frame %d", label.size,
              label.chars + label.offset, loop.size, loop.chars,
              head / rate, info.frames / rate, head);
}

extern "C" void clip_selection(int start, int end) {
  ImGui::SameLine();
  ImGui::Text("   [%d, %d)   %.6f s", start, end,
              double(end - start) / info.samplerate);
}

// Borrow the editor's List of Int for this frame.
struct FrameOffset {
  int32_t frame;
  const FrameOffset *next;
};

enum class LoopEdge { None = -1, Start, End };

extern "C" void clip_waveform(int cursor, int anchor, int selected_end, int head, int left,
                              int span, int loop_first, int loop_last, const FrameOffset *points,
                              int grabbed, void (*press)(int, int, int, int),
                              void (*drag)(int), void (*release)(int, int, double),
                              void (*wheel_zoom)(int, int, int), void (*move_loop)(int, int)) {
  double rate = info.frames ? info.samplerate : record_rate;
  ImVec2 origin = ImGui::GetCursorScreenPos();
  int width = std::max(1, int(ImGui::GetContentRegionAvail().x));
  // Reserve the time range and a command prompt without resizing on ':'.
  float footer = 2 * ImGui::GetTextLineHeightWithSpacing() + ImGui::GetFrameHeight();
  float height = std::max(30.f, ImGui::GetContentRegionAvail().y - footer);

  // Hold the view still while the playhead and selection move.
  static int drag_left, drag_span;
  static LoopEdge loop_drag = LoopEdge::None;
  if (take) {
    ImGui::Dummy(ImVec2(width, height));
  } else {
    ImGui::InvisibleButton("waveform", ImVec2(width, height));
  }
  bool pressed = ImGui::IsItemActivated();
  bool released = ImGui::IsItemDeactivated();
  bool dragging = ImGui::IsItemActive() || released;
  bool hovered = !take && ImGui::IsItemHovered();
  if (pressed) {
    drag_left = left;
    drag_span = span;
  }
  if (dragging) {
    left = drag_left;
    span = drag_span;
  }

  auto x = [&](int f) {
    return origin.x + double(f - left) * (width - 1) / span;
  };
  constexpr int grip = 6;
  constexpr float handle_height = 9;
  double mouse = ImGui::GetMousePos().x;
  double fraction = std::clamp((mouse - origin.x) / std::max(1, width - 1), 0., 1.);
  int frame = left + int(std::round(fraction * span));
  if (hovered && !dragging && !prompting && ImGui::GetIO().MouseWheel != 0) {
    // Accumulate fractional trackpad ticks before changing magnification.
    static float wheel;
    wheel += ImGui::GetIO().MouseWheel;
    int steps = int(wheel);
    if (steps) {
      wheel -= steps;
      wheel_zoom(steps, frame, left);
    }
  }
  double a = std::abs(mouse - x(selected_end));
  double b = std::abs(mouse - x(anchor));
  bool create = ImGui::GetIO().KeyShift;
  bool edge = !create && anchor >= 0 && anchor != selected_end && std::min(a, b) <= grip;
  bool handle = ImGui::GetMousePos().y < origin.y + handle_height;
  float delta = dragging ? ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 1.f).x : 0;
  auto *draw = ImGui::GetWindowDrawList();
  ImVec2 bottom(origin.x + width, origin.y + height);
  double loop_a = std::abs(mouse - x(loop_first));
  double loop_b = std::abs(mouse - x(loop_last));
  bool loop_handle = !create && loop_first >= 0 && loop_last > loop_first &&
      ImGui::GetMousePos().y >= bottom.y - handle_height &&
      std::min(loop_a, loop_b) <= grip;
  draw->PushClipRect(origin, bottom, true);
  draw->AddRectFilled(origin, bottom, IM_COL32(13, 20, 29, 255));
  if (anchor >= 0) {
    draw->AddRectFilled(ImVec2(x(std::min(selected_end, anchor)), origin.y),
                        ImVec2(x(std::max(selected_end, anchor)), bottom.y),
                        IM_COL32(55, 74, 112, 255));
  }
  int bins = std::min(span, width);
  update_columns(left, span, bins);
  int channels = take ? std::max(info.channels, selected.channels()) : info.channels;
  int begin = take && record_start > left ? int(x(record_start) - origin.x) : 0;
  int end = take && recorded ? int(x(head) - origin.x) + 1 : 0;
  // Live peaks use the input rate even when the document rate differs.
  double per_frame = take ? record_rate / (rate * peak_frames) : 0.;
  auto live_peak = [&](int column, int channel) {
    double offset = double(column) * span / width + (left - record_start);
    int first = std::max(0, int(offset * per_frame));
    int last = std::min(int(live.size()), int(std::ceil((offset + double(span) / width) * per_frame)));
    Range result;
    for (int i = first; i < last; ++i) {
      auto &peak = live[i][channel % selected.channels()];
      result.include(peak.low);
      result.include(peak.high);
    }
    return result;
  };
  float lane = height / channels;
  for (int ch = 0; ch < channels; ++ch) {
    float mid = origin.y + lane * (ch + .5f);
    draw->AddLine(ImVec2(origin.x, mid), ImVec2(bottom.x, mid),
                  IM_COL32(80, 95, 106, 255));
    float scale = lane * .47f;
    ImU32 color =
        ch == 0 ? IM_COL32(96, 216, 198, 255) : IM_COL32(129, 177, 255, 255);
    for (int i = 0; i < width; ++i) {
      bool fresh = i >= begin && i < end;
      auto [low, high] = fresh ? live_peak(i, ch) :
          columns[int64_t(i) * bins / width][info.channels == 1 ? 0 : ch];
      draw->AddLine(ImVec2(origin.x + i, mid - std::min(high, 1.f) * scale),
                    ImVec2(origin.x + i, mid - std::max(low, -1.f) * scale),
                    fresh ? IM_COL32(255, 104, 92, 255) : color);
    }
    if (channels == 2) {
      draw->AddText(ImVec2(origin.x + 5, origin.y + lane * ch + 3),
                    IM_COL32_WHITE, ch == 0 ? "L" : "R");
    }
  }
  auto marker = [&](int frame, ImU32 color) {
    draw->AddLine(ImVec2(x(frame), origin.y), ImVec2(x(frame), bottom.y), color,
                  2);
  };
  // Dense chops need at most one line per visible pixel.
  constexpr auto pink = IM_COL32(244, 115, 177, 255);
  int previous_x = -1, previous = -1, nearest = -1, preview = -1;
  double distance = grip;
  for (; points && points->frame < left + span; points = points->next) {
    int point = points->frame;
    int lower = previous + 1;
    previous = point;
    if (point < left) {
      continue;
    }
    if (!create && (hovered || pressed) && (!edge || handle)) {
      double gap = std::abs(mouse - x(point));
      if (gap <= distance) {
        nearest = point;
        distance = gap;
      }
    }
    if (delta != 0 && point == grabbed) {
      int upper = points->next ? points->next->frame : int(info.frames);
      preview = std::clamp(frame, lower, upper - 1);
      point = preview;
    }
    int column = int(x(point));
    if (column == previous_x) {
      continue;
    }
    previous_x = column;
    marker(point, pink);
    float px = x(point);
    draw->AddTriangleFilled(ImVec2(px - grip, origin.y), ImVec2(px + grip, origin.y),
                            ImVec2(px, origin.y + handle_height), pink);
  }
  if (hovered && (edge || nearest >= 0 || loop_handle)) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
  }
  if (pressed) {
    loop_drag = loop_handle ? (loop_a <= loop_b ? LoopEdge::Start : LoopEdge::End)
                            : LoopEdge::None;
    if (loop_drag == LoopEdge::None) {
      int opposite = edge ? (a <= b ? anchor : selected_end) : -1;
      // Plain drag on empty space starts a new selection like Shift+drag.
      int start = create || (opposite < 0 && nearest < 0) ? frame : -1;
      press(start, opposite, nearest, ImGui::GetMouseClickedCount(ImGuiMouseButton_Left));
    }
  } else {
    if (delta != 0 && ImGui::GetIO().MouseDelta.x != 0) {
      if (loop_drag != LoopEdge::None) {
        move_loop(static_cast<int>(loop_drag), frame);
      } else {
        drag(frame);
      }
    }
    if (released) {
      if (loop_drag == LoopEdge::None) {
        release(frame, preview, delta);
      }
      loop_drag = LoopEdge::None;
    }
  }
  constexpr auto loop_color = IM_COL32(255, 132, 48, 255);
  if (loop_first >= 0 && loop_last > loop_first) {
    marker(loop_first, loop_color);
    marker(loop_last, loop_color);
  }
  if (anchor >= 0) {
    constexpr auto selection_color = IM_COL32(255, 195, 86, 255);
    marker(anchor, selection_color);
    marker(selected_end, selection_color);
  }
  marker(cursor, IM_COL32_WHITE);
  if (head != cursor) {
    marker(head, IM_COL32_WHITE);
  }
  // Bottom handles distinguish loops from selection edges and top slice handles.
  if (loop_first >= 0 && loop_last > loop_first) {
    for (int point : {loop_first, loop_last}) {
      float px = x(point);
      draw->AddTriangleFilled(ImVec2(px - grip, bottom.y), ImVec2(px + grip, bottom.y),
                              ImVec2(px, bottom.y - handle_height), loop_color);
    }
  }
  draw->PopClipRect();
  ImGui::Text("%.5f s     -     %.5f s", left / rate, (left + span) / rate);
}

extern "C" void clip_window(_String name, _String title, int width, int height,
                            Loaded loaded, void (*frame)()) {
  const char *cwd = getenv("YLC_AUDIO_CWD");
  if (cwd && chdir(cwd)) {
    error("Cannot return to working directory");
    exit(EXIT_FAILURE);
  }
  if (name.size && !load(std::string(name.chars + name.offset, name.size), loaded)) {
    exit(EXIT_FAILURE);
  }
  SDL_Window *window = nullptr;
  SDL_Renderer *renderer = nullptr;
  if (!SDL_Init(SDL_INIT_VIDEO) ||
      !SDL_CreateWindowAndRenderer(title.chars + title.offset, width, height,
                                   SDL_WINDOW_RESIZABLE, &window, &renderer)) {
    error(SDL_GetError());
    exit(EXIT_FAILURE);
  }
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::GetIO().IniFilename = nullptr;
  ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
  ImGui_ImplSDLRenderer3_Init(renderer);
  running = true;
  while (running) {
    symbol_key = 0;
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      ImGui_ImplSDL3_ProcessEvent(&event);
      // ImGui maps punctuation by physical key. Follow the layout's symbols.
      if (event.type == SDL_EVENT_KEY_DOWN) {
        auto key = event.key.key;
        if (event.key.mod & SDL_KMOD_SHIFT) {
          key = SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, false);
        }
        if (key == SDLK_PLUS || key == SDLK_KP_PLUS) {
          symbol_key = '+';
        } else if (key == SDLK_MINUS || key == SDLK_KP_MINUS) {
          symbol_key = '-';
        } else if (key == SDLK_COLON && !event.key.repeat) {
          symbol_key = ':';
        }
      }
      if (event.type == SDL_EVENT_QUIT ||
          event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        running = false;
      }
    }
#ifdef EDIT_OVERWITCH
    if (input && selected.card == Card::DN2 && !dn2::healthy()) {
      close_input();
    }
#endif
    if (input && (capture::failed || !drain_take())) {
      bool recording = take;
      close_input();
      if (recording) {
        error("Recording interrupted - " + take_path);
      }
    }
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("Editor", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove);
    if (symbol_key == ':') {
      help_keys.clear();
      help_commands.clear();
    }
    if (help_keys.empty()) {
      frame();
      if (!help_keys.empty()) {
        fflush(stdout);
      }
    } else {
      draw_help();
    }
    ImGui::End();
    ImGui::Render();
    SDL_RenderClear(renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
    SDL_RenderPresent(renderer);
    SDL_Delay(frame_delay);
  }
  if (input) {
    close_input();
  }
  timeline = {};
  if (io) {
    soundio_destroy(io);
  }
  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
}
