#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
namespace history {
constexpr int limit = 100;
std::vector<std::string> entries;
std::string draft;
int position = -1;

std::filesystem::path location() {
  const char *state = getenv("XDG_STATE_HOME");
  if (state && *state == '/') {
    return std::filesystem::path(state) / "ylc/audio_edit_history";
  }
  const char *home = getenv("HOME");
  if (home && *home == '/') {
    return std::filesystem::path(home) / ".local/state/ylc/audio_edit_history";
  }
  return {};
}

void open_prompt() {
  position = -1;
  // Pick up commands from other editor windows without delaying startup.
  std::ifstream file(location());
  if (!file) {
    return;
  }
  entries.clear();
  std::string line;
  while (entries.size() < limit && std::getline(file, line)) {
    if (!line.empty()) {
      entries.push_back(line);
    }
  }
}

void remember(const std::string &line) {
  if (line.find_first_not_of(" \t") == std::string::npos ||
      line.find_first_of("\r\n") != std::string::npos) {
    return;
  }
  entries.erase(std::remove(entries.begin(), entries.end(), line), entries.end());
  entries.insert(entries.begin(), line);
  if (entries.size() > limit) {
    entries.pop_back();
  }

  // Replace only after a complete private file has been written.
  auto file = location();
  if (file.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  std::string temp = file.string() + ".XXXXXX";
  int fd = mkstemp(temp.data());
  if (fd < 0) {
    return;
  }
  std::string text;
  for (const auto &entry : entries) {
    text += entry + '\n';
  }
  auto written = write(fd, text.data(), text.size());
  if (close(fd) || written != ssize_t(text.size()) || rename(temp.c_str(), file.c_str())) {
    unlink(temp.c_str());
  }
}

enum class Match { Prefix, Any };

const std::string *recall(const char *line, int step, Match match) {
  if (position == -1) {
    draft = line;
  }
  for (int i = position + step; i >= -1 && i < int(entries.size()); i += step) {
    if (i == -1 || match == Match::Any || entries[i].compare(0, draft.size(), draft) == 0) {
      position = i;
      return i == -1 ? &draft : &entries[i];
    }
  }
  return nullptr;
}
} // namespace history
} // namespace
