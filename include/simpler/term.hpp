#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "simpler/platform.hpp"

namespace simpler {
namespace term {

// Respect NO_COLOR (https://no-color.org), TERM=dumb, and non-TTY redirection.
inline bool color_enabled(int fd = STDOUT_FILENO) {
  if (!is_tty(fd)) return false;
  if (const char* nc = std::getenv("NO_COLOR"); nc && *nc) return false;
  if (const char* t = std::getenv("TERM"); t && std::strcmp(t, "dumb") == 0) return false;
  return true;
}

inline std::string wrap(const std::string& text, const char* code, int fd = STDOUT_FILENO) {
  if (!color_enabled(fd)) return text;
  return std::string("\033[") + code + "m" + text + "\033[0m";
}

inline std::string bold(const std::string& s, int fd = STDOUT_FILENO)   { return wrap(s, "1", fd); }
inline std::string dim(const std::string& s, int fd = STDOUT_FILENO)    { return wrap(s, "2", fd); }
inline std::string green(const std::string& s, int fd = STDOUT_FILENO)  { return wrap(s, "32", fd); }
inline std::string yellow(const std::string& s, int fd = STDOUT_FILENO) { return wrap(s, "33", fd); }
inline std::string red(const std::string& s, int fd = STDOUT_FILENO)    { return wrap(s, "31", fd); }
inline std::string cyan(const std::string& s, int fd = STDOUT_FILENO)   { return wrap(s, "36", fd); }

// Compact proportional bar for RAM/VRAM usage (falls back to ASCII when not a TTY).
inline std::string meter(uint64_t used, uint64_t total, int width = 20, int fd = STDOUT_FILENO) {
  double ratio = (total > 0) ? std::clamp(static_cast<double>(used) / static_cast<double>(total), 0.0, 1.0)
                             : 0.0;
  int filled = static_cast<int>(ratio * width + 0.5);
  bool tty = color_enabled(fd);
  std::string full_s, empty_s;
  for (int i = 0; i < filled; ++i) full_s += tty ? "\xe2\x96\x88" : "#";
  for (int i = filled; i < width; ++i) empty_s += tty ? "\xe2\x96\x91" : "-";
  if (!tty) return "[" + full_s + empty_s + "]";
  const char* col = (ratio >= 0.90) ? "31" : (ratio >= 0.72 ? "33" : "32");
  return wrap(full_s, col, fd) + wrap(empty_s, "2", fd);
}

} // namespace term
} // namespace simpler
