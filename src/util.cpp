#include "simpler/util.hpp"
#include "simpler/platform.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace fs = std::filesystem;

namespace simpler {

std::string trim(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

std::string to_lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

bool starts_with(const std::string& s, const std::string& prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<std::string> split(const std::string& s, char delim) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    size_t pos = s.find(delim, start);
    if (pos == std::string::npos) {
      parts.push_back(s.substr(start));
      break;
    }
    parts.push_back(s.substr(start, pos - start));
    start = pos + 1;
  }
  return parts;
}

std::string pad_right(const std::string& s, size_t width) {
  if (s.size() >= width) return s;
  return s + std::string(width - s.size(), ' ');
}

std::string pad_left(const std::string& s, size_t width) {
  if (s.size() >= width) return s;
  return std::string(width - s.size(), ' ') + s;
}

std::optional<uint64_t> parse_bytes(const std::string& raw) {
  std::string s = to_lower(trim(raw));
  if (s.empty()) return std::nullopt;
  if (s == "auto") return uint64_t{0};
  if (s[0] == '-' || s[0] == '+') return std::nullopt;

  size_t idx = 0;
  bool seen_dot = false;
  while (idx < s.size()) {
    char c = s[idx];
    if (std::isdigit(static_cast<unsigned char>(c))) {
      ++idx;
    } else if (c == '.' && !seen_dot) {
      seen_dot = true;
      ++idx;
    } else {
      break;
    }
  }
  if (idx == 0) return std::nullopt;
  std::string num_str = s.substr(0, idx);
  if (num_str == ".") return std::nullopt;
  std::string unit = trim(s.substr(idx));

  long double mult = 1.0L;
  if (unit.empty() || unit == "b" || unit == "bytes") mult = 1.0L;
  else if (unit == "k" || unit == "kb" || unit == "kib") mult = static_cast<long double>(kKiB);
  else if (unit == "m" || unit == "mb" || unit == "mib") mult = static_cast<long double>(kMiB);
  else if (unit == "g" || unit == "gb" || unit == "gib") mult = static_cast<long double>(kGiB);
  else if (unit == "t" || unit == "tb" || unit == "tib") mult = static_cast<long double>(kTiB);
  else return std::nullopt;

  errno = 0;
  char* end = nullptr;
  long double val = std::strtold(num_str.c_str(), &end);
  if (errno == ERANGE || !end || *end != '\0' || !std::isfinite(val) || val < 0.0L) {
    return std::nullopt;
  }
  long double total = val * mult;
  if (total > static_cast<long double>(std::numeric_limits<uint64_t>::max())) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(total + 0.5L);
}

std::string format_bytes(uint64_t bytes) {
  char buf[64];
  if (bytes >= kTiB) {
    std::snprintf(buf, sizeof(buf), "%.2f TiB", static_cast<double>(bytes) / kTiB);
  } else if (bytes >= kGiB) {
    std::snprintf(buf, sizeof(buf), "%.2f GiB", static_cast<double>(bytes) / kGiB);
  } else if (bytes >= kMiB) {
    std::snprintf(buf, sizeof(buf), "%.1f MiB", static_cast<double>(bytes) / kMiB);
  } else if (bytes >= kKiB) {
    std::snprintf(buf, sizeof(buf), "%.0f KiB", static_cast<double>(bytes) / kKiB);
  } else {
    std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
  }
  return buf;
}

std::optional<int64_t> parse_duration_sec(const std::string& raw) {
  std::string s = to_lower(trim(raw));
  if (s.empty()) return std::nullopt;
  if (s == "never" || s == "off" || s == "none" || s == "0" || s == "-1") return int64_t{0};

  // Bare integer seconds.
  bool all_digits = std::all_of(s.begin(), s.end(),
                                [](unsigned char c) { return std::isdigit(c) != 0; });
  if (all_digits) {
    errno = 0;
    long long v = std::strtoll(s.c_str(), nullptr, 10);
    if (errno == ERANGE || v < 0) return std::nullopt;
    return static_cast<int64_t>(v);
  }

  size_t i = 0;
  int64_t total = 0;
  while (i < s.size()) {
    if (std::isspace(static_cast<unsigned char>(s[i]))) {
      ++i;
      continue;
    }
    size_t nstart = i;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
    if (i == nstart) return std::nullopt;
    errno = 0;
    long long val = std::strtoll(s.substr(nstart, i - nstart).c_str(), nullptr, 10);
    if (errno == ERANGE || val < 0) return std::nullopt;

    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    size_t ustart = i;
    while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) ++i;
    std::string u = s.substr(ustart, i - ustart);
    int64_t mult = 0;
    if (u == "s" || u == "sec" || u == "secs") mult = 1;
    else if (u == "m" || u == "min" || u == "mins") mult = 60;
    else if (u == "h" || u == "hr" || u == "hrs") mult = 3600;
    else if (u == "d" || u == "day" || u == "days") mult = 86400;
    else return std::nullopt;

    if (val > (std::numeric_limits<int64_t>::max() - total) / mult) return std::nullopt;
    total += val * mult;
  }
  return total;
}

std::string format_duration_sec(int64_t sec) {
  if (sec <= 0) return "never";
  int64_t d = sec / 86400;
  int64_t h = (sec % 86400) / 3600;
  int64_t m = (sec % 3600) / 60;
  int64_t s = sec % 60;
  std::ostringstream os;
  if (d > 0) os << d << "d";
  if (h > 0) {
    if (os.tellp() > 0) os << " ";
    os << h << "h";
  }
  if (m > 0) {
    if (os.tellp() > 0) os << " ";
    os << m << "m";
  }
  if (s > 0 && d == 0) {
    if (os.tellp() > 0) os << " ";
    os << s << "s";
  }
  return os.str();
}

void ensure_sockets_init() {
#ifdef _WIN32
  static std::once_flag once;
  std::call_once(once, []() {
    WSADATA wsa{};
    ::WSAStartup(MAKEWORD(2, 2), &wsa);
  });
#endif
}

void init_platform() {
  ensure_sockets_init();
#ifdef _WIN32
  ::SetConsoleOutputCP(CP_UTF8);
  ::SetConsoleCP(CP_UTF8);
  auto enable_vt = [](DWORD std_handle) {
    HANDLE h = ::GetStdHandle(std_handle);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (::GetConsoleMode(h, &mode)) {
      ::SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
  };
  enable_vt(STD_OUTPUT_HANDLE);
  enable_vt(STD_ERROR_HANDLE);
#endif
}

static std::string user_home_dir_impl() {
#ifdef _WIN32
  if (const char* h = std::getenv("USERPROFILE"); h && *h) return h;
  const char* drv = std::getenv("HOMEDRIVE");
  const char* hp = std::getenv("HOMEPATH");
  if (drv && *drv && hp && *hp) return std::string(drv) + hp;
  if (const char* h = std::getenv("HOME"); h && *h) return h;
  return ".";
#else
  if (const char* h = std::getenv("HOME"); h && *h) return h;
  if (struct passwd* pw = ::getpwuid(::getuid())) {
    if (pw->pw_dir && *pw->pw_dir) return pw->pw_dir;
  }
  return ".";
#endif
}

std::string default_home_dir() {
  if (const char* env = std::getenv("SIMPLER_HOME"); env && *env) {
    return expand_home(env);
  }
  return user_home_dir() + "/.simpler-ai";
}

std::string expand_home(const std::string& path) {
  if (path == "~") return user_home_dir();
  if (starts_with(path, "~/") || starts_with(path, "~\\")) {
    return user_home_dir() + path.substr(1);
  }
  return path;
}

bool ensure_dir(const std::string& path, std::string& err) {
  std::error_code ec;
  if (fs::exists(path, ec) && fs::is_directory(path, ec)) return true;
  if (!fs::create_directories(path, ec) && ec) {
    err = "failed to create directory '" + path + "': " + ec.message();
    return false;
  }
  return true;
}

bool is_readable_file(const std::string& path) {
  if (path.empty()) return false;
  std::error_code ec;
  return fs::is_regular_file(path, ec);
}

void remove_file_quiet(const std::string& path) {
  std::error_code ec;
  fs::remove(path, ec);
}

bool replace_file_atomic(const std::string& src, const std::string& dst, std::string& err) {
#ifdef _WIN32
  if (!::MoveFileExA(src.c_str(), dst.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    err = "MoveFileEx failed (error " + std::to_string(::GetLastError()) + ")";
    return false;
  }
  return true;
#else
  if (::rename(src.c_str(), dst.c_str()) != 0) {
    err = "rename failed: " + std::string(std::strerror(errno));
    return false;
  }
  return true;
#endif
}

bool read_file_text(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::in | std::ios::binary);
  if (!f.is_open()) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

bool write_file_atomic(const std::string& path, const std::string& content, std::string& err) {
  std::error_code ec;
  fs::path p(path);
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
    if (ec) {
      err = "failed to create parent directory: " + ec.message();
      return false;
    }
  }
  std::string tmp = path + ".tmp." + std::to_string(current_pid());
#ifdef _WIN32
  HANDLE h = ::CreateFileA(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    err = "failed to open temp file '" + tmp + "' (error " + std::to_string(::GetLastError()) + ")";
    return false;
  }
  size_t written = 0;
  while (written < content.size()) {
    DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - written, 16 * 1024 * 1024));
    DWORD n = 0;
    if (!::WriteFile(h, content.data() + written, chunk, &n, nullptr)) {
      err = "write failed (error " + std::to_string(::GetLastError()) + ")";
      ::CloseHandle(h);
      remove_file_quiet(tmp);
      return false;
    }
    written += static_cast<size_t>(n);
  }
  ::FlushFileBuffers(h);
  ::CloseHandle(h);
#else
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    err = "failed to open temp file '" + tmp + "': " + std::strerror(errno);
    return false;
  }
  size_t written = 0;
  while (written < content.size()) {
    ssize_t n = ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      err = "write failed: " + std::string(std::strerror(errno));
      ::close(fd);
      ::unlink(tmp.c_str());
      return false;
    }
    written += static_cast<size_t>(n);
  }
  ::fsync(fd);
  ::close(fd);
#endif
  if (!replace_file_atomic(tmp, path, err)) {
    remove_file_quiet(tmp);
    return false;
  }
  return true;
}

std::string tail_file(const std::string& path, size_t max_lines) {
  std::ifstream f(path);
  if (!f.is_open()) return "";
  std::deque<std::string> lines;
  std::string line;
  while (std::getline(f, line)) {
    lines.push_back(line);
    if (lines.size() > max_lines) lines.pop_front();
  }
  std::ostringstream os;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) os << '\n';
    os << lines[i];
  }
  return os.str();
}

std::string sanitize_filename(const std::string& name) {
  std::string base = fs::path(name).filename().string();
  std::string out;
  out.reserve(base.size());
  for (unsigned char c : base) {
    if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('_');
    }
  }
  while (!out.empty() && out.front() == '.') out.erase(out.begin());
  if (out.empty()) out = "model.gguf";
  return out;
}

std::string sanitize_id(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if (std::isalnum(c) || c == '-' || c == '_') {
      out.push_back(static_cast<char>(std::tolower(c)));
    } else if (c == ' ' || c == '.') {
      if (!out.empty() && out.back() != '-') out.push_back('-');
    }
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  if (out.size() > 48) out.resize(48);
  return out;
}

std::string user_home_dir() {
  return user_home_dir_impl();
}

std::string unique_temp_token() {
  static std::atomic<uint64_t> seq{0};
  uint64_t n = ++seq;
  uint64_t t = static_cast<uint64_t>(unix_now_sec());
  uint64_t m = static_cast<uint64_t>(monotonic_ms());
  uint64_t p = static_cast<uint64_t>(current_pid());
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%llx-%llx-%llx-%llx",
                static_cast<unsigned long long>(p),
                static_cast<unsigned long long>(t),
                static_cast<unsigned long long>(m),
                static_cast<unsigned long long>(n));
  return buf;
}

bool constant_time_equals(const std::string& a, const std::string& b) {
  const size_t max_len = std::max(a.size(), b.size());
  volatile unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
  for (size_t i = 0; i < max_len; ++i) {
    unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff = static_cast<unsigned char>(diff | (ca ^ cb));
  }
  return diff == 0;
}

std::string mask_secret(const std::string& secret) {
  if (secret.empty()) return "";
  if (secret.size() <= 6) return "••••";
  if (secret.size() <= 10) return secret.substr(0, 2) + "••••" + secret.substr(secret.size() - 2);
  return secret.substr(0, 4) + "••••" + secret.substr(secret.size() - 4);
}

bool is_safe_http_url(const std::string& url) {
  if (url.size() < 10 || url.size() > 2048) return false;
  std::string low = to_lower(url);
  if (!starts_with(low, "http://") && !starts_with(low, "https://")) return false;
  for (unsigned char c : url) {
    if (c <= 0x20 || c == 0x7F || c == '"' || c == '\'' || c == '<' || c == '>' || c == '`') {
      return false;
    }
  }
  size_t host_start = starts_with(low, "https://") ? 8 : 7;
  if (host_start >= url.size() || url[host_start] == '/' || url[host_start] == ':') return false;
  return true;
}

int64_t unix_now_sec() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::string iso8601_now_utc() {
  std::time_t t = std::time(nullptr);
  std::tm tm_utc{};
#ifdef _WIN32
  ::gmtime_s(&tm_utc, &t);
#else
  ::gmtime_r(&t, &tm_utc);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
  return buf;
}

namespace {

// Minimal FIPS 180-4 SHA-256 context (zero external crypto dependencies).
class Sha256 {
public:
  Sha256() { reset(); }

  void reset() {
    h_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
          0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    buf_len_ = 0;
    total_bits_ = 0;
  }

  void update(const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
      buf_[buf_len_++] = data[i];
      if (buf_len_ == 64) {
        transform(buf_.data());
        total_bits_ += 512;
        buf_len_ = 0;
      }
    }
  }

  std::string final_hex() {
    total_bits_ += static_cast<uint64_t>(buf_len_) * 8;
    buf_[buf_len_++] = 0x80;
    if (buf_len_ > 56) {
      while (buf_len_ < 64) buf_[buf_len_++] = 0x00;
      transform(buf_.data());
      buf_len_ = 0;
    }
    while (buf_len_ < 56) buf_[buf_len_++] = 0x00;
    for (int i = 7; i >= 0; --i) {
      buf_[buf_len_++] = static_cast<uint8_t>((total_bits_ >> (i * 8)) & 0xFF);
    }
    transform(buf_.data());

    static const char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (uint32_t w : h_) {
      for (int i = 7; i >= 0; --i) {
        hex.push_back(kHex[(w >> (i * 4)) & 0xF]);
      }
    }
    return hex;
  }

private:
  std::array<uint32_t, 8> h_{};
  std::array<uint8_t, 64> buf_{};
  size_t buf_len_ = 0;
  uint64_t total_bits_ = 0;

  static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

  void transform(const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
             (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
             static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
    uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = h + s1 + ch + k[i] + w[i];
      uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = s0 + maj;
      h = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
    h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
};

} // namespace

std::string sha256_bytes(const uint8_t* data, size_t len) {
  Sha256 ctx;
  ctx.update(data, len);
  return ctx.final_hex();
}

std::string sha256_string(const std::string& s) {
  return sha256_bytes(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

bool sha256_file(const std::string& path, std::string& hex_out, std::string& err) {
  std::ifstream f(path, std::ios::binary);
  if (!f.is_open()) {
    err = "cannot open file for SHA-256: " + path;
    return false;
  }
  Sha256 ctx;
  std::vector<char> buf(256 * 1024);
  while (f.good()) {
    f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    std::streamsize n = f.gcount();
    if (n > 0) ctx.update(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(n));
  }
  if (f.bad()) {
    err = "read error while hashing: " + path;
    return false;
  }
  hex_out = ctx.final_hex();
  return true;
}

#ifdef _WIN32
std::string win32_quote_cmdline(const std::vector<std::string>& argv) {
  std::string out;
  for (size_t i = 0; i < argv.size(); ++i) {
    if (i > 0) out.push_back(' ');
    const std::string& arg = argv[i];
    bool needs_quote = arg.empty() || arg.find_first_of(" \t\n\v\"") != std::string::npos;
    if (!needs_quote) {
      out += arg;
      continue;
    }
    out.push_back('"');
    size_t bs = 0;
    for (char c : arg) {
      if (c == '\\') {
        ++bs;
      } else if (c == '"') {
        out.append(bs * 2 + 1, '\\');
        out.push_back('"');
        bs = 0;
      } else {
        out.append(bs, '\\');
        out.push_back(c);
        bs = 0;
      }
    }
    out.append(bs * 2, '\\');
    out.push_back('"');
  }
  return out;
}

std::string win32_build_command_line(const std::vector<std::string>& argv) {
  if (argv.empty()) return "";
  std::string low = to_lower(argv[0]);
  if (ends_with(low, ".cmd") || ends_with(low, ".bat")) {
    // cmd.exe /d /s /c " <quoted> " strips the outer quotes and executes the script safely.
    return "cmd.exe /d /s /c \"" + win32_quote_cmdline(argv) + "\"";
  }
  return win32_quote_cmdline(argv);
}

void* win32_open_inherit_file(const std::string& path, bool write, bool append) {
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  DWORD access = write ? (append ? FILE_APPEND_DATA : GENERIC_WRITE) : GENERIC_READ;
  DWORD disp = write ? (append ? OPEN_ALWAYS : CREATE_ALWAYS) : OPEN_EXISTING;
  DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  HANDLE h = ::CreateFileA(path.c_str(), access, share, &sa, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
  return h == INVALID_HANDLE_VALUE ? nullptr : static_cast<void*>(h);
}

bool win32_spawn_process(const std::vector<std::string>& argv,
                         void* h_in, void* h_out, void* h_err,
                         unsigned long creation_flags,
                         void*& out_process, void*& out_thread,
                         unsigned long& out_pid, unsigned long& out_err) {
  out_process = nullptr;
  out_thread = nullptr;
  out_pid = 0;
  out_err = 0;
  std::string cmd = win32_build_command_line(argv);
  if (cmd.empty()) {
    out_err = ERROR_INVALID_PARAMETER;
    return false;
  }

  std::vector<HANDLE> inherit;
  auto add_unique = [&](void* p) {
    HANDLE h = static_cast<HANDLE>(p);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    if (std::find(inherit.begin(), inherit.end(), h) == inherit.end()) inherit.push_back(h);
  };
  add_unique(h_in);
  add_unique(h_out);
  add_unique(h_err);

  STARTUPINFOEXA six{};
  six.StartupInfo.cb = sizeof(six);
  six.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  six.StartupInfo.hStdInput = static_cast<HANDLE>(h_in);
  six.StartupInfo.hStdOutput = static_cast<HANDLE>(h_out);
  six.StartupInfo.hStdError = static_cast<HANDLE>(h_err);

  std::vector<uint8_t> attr_buf;
  bool has_attr = false;
  if (!inherit.empty()) {
    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    if (attr_size > 0) {
      attr_buf.resize(attr_size);
      six.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
      if (::InitializeProcThreadAttributeList(six.lpAttributeList, 1, 0, &attr_size)) {
        has_attr = true;
        ::UpdateProcThreadAttribute(six.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                    inherit.data(), inherit.size() * sizeof(HANDLE),
                                    nullptr, nullptr);
      } else {
        six.lpAttributeList = nullptr;
      }
    }
  }

  PROCESS_INFORMATION pi{};
  DWORD flags = static_cast<DWORD>(creation_flags) |
                (has_attr ? EXTENDED_STARTUPINFO_PRESENT : 0);
  BOOL ok = ::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr,
                             inherit.empty() ? FALSE : TRUE, flags, nullptr, nullptr,
                             &six.StartupInfo, &pi);
  if (!ok) out_err = ::GetLastError();
  if (has_attr) ::DeleteProcThreadAttributeList(six.lpAttributeList);
  if (!ok) return false;
  out_process = static_cast<void*>(pi.hProcess);
  out_thread = static_cast<void*>(pi.hThread);
  out_pid = pi.dwProcessId;
  return true;
}
#endif

int run_command_io(const std::vector<std::string>& argv,
                   const std::string* stdin_data,
                   std::string* stdout_out,
                   bool merge_stderr,
                   int timeout_ms,
                   size_t max_bytes,
                   const OutputChunkCallback& on_chunk,
                   bool* timed_out_out) {
  if (stdout_out) stdout_out->clear();
  if (timed_out_out) *timed_out_out = false;
  if (argv.empty()) return -1;

  auto emit = [&](const char* data, size_t len) -> bool {
    if (stdout_out && stdout_out->size() < max_bytes) {
      size_t take = std::min(len, max_bytes - stdout_out->size());
      stdout_out->append(data, take);
    }
    if (on_chunk) return on_chunk(data, len);
    return true;
  };

#ifdef _WIN32
  std::string exe = find_executable(argv[0]);
  if (exe.empty()) return -1;
  std::vector<std::string> resolved = argv;
  resolved[0] = exe;

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE rd = nullptr, wr = nullptr;
  if (!::CreatePipe(&rd, &wr, &sa, 0)) return -1;
  ::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

  HANDLE in_rd = nullptr, in_wr = nullptr;
  HANDLE nul_in = nullptr;
  if (stdin_data != nullptr) {
    if (!::CreatePipe(&in_rd, &in_wr, &sa, 0)) {
      ::CloseHandle(rd);
      ::CloseHandle(wr);
      return -1;
    }
    ::SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
  } else {
    nul_in = static_cast<HANDLE>(win32_open_inherit_file("NUL", false, false));
  }
  HANDLE nul_err = merge_stderr ? nullptr
                                : static_cast<HANDLE>(win32_open_inherit_file("NUL", true, false));

  void* proc_v = nullptr;
  void* thread_v = nullptr;
  unsigned long child_pid = 0, werr = 0;
  bool ok = win32_spawn_process(resolved, in_rd ? in_rd : nul_in, wr,
                                merge_stderr ? wr : nul_err, CREATE_NO_WINDOW,
                                proc_v, thread_v, child_pid, werr);
  ::CloseHandle(wr);
  if (in_rd) ::CloseHandle(in_rd);
  if (nul_in) ::CloseHandle(nul_in);
  if (nul_err) ::CloseHandle(nul_err);
  if (!ok) {
    ::CloseHandle(rd);
    if (in_wr) ::CloseHandle(in_wr);
    return -1;
  }
  HANDLE h_proc = static_cast<HANDLE>(proc_v);
  ::CloseHandle(static_cast<HANDLE>(thread_v));

  std::thread stdin_writer;
  if (in_wr) {
    stdin_writer = std::thread([in_wr, stdin_data]() {
      const char* p = stdin_data->data();
      size_t rem = stdin_data->size();
      while (rem > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 16384));
        DWORD wrote = 0;
        if (!::WriteFile(in_wr, p, chunk, &wrote, nullptr) || wrote == 0) break;
        p += wrote;
        rem -= wrote;
      }
      ::CloseHandle(in_wr);
    });
  }

  const bool has_deadline = timeout_ms > 0;
  const int64_t deadline = has_deadline ? (monotonic_ms() + timeout_ms) : 0;
  bool timed_out = false;
  bool aborted = false;
  char buf[4096];

  while (true) {
    DWORD avail = 0;
    if (::PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      DWORD want = static_cast<DWORD>(std::min<size_t>(avail, sizeof(buf)));
      DWORD got = 0;
      if (::ReadFile(rd, buf, want, &got, nullptr) && got > 0) {
        if (!emit(buf, static_cast<size_t>(got))) {
          aborted = true;
          break;
        }
        continue;
      }
      break;
    }
    if (::WaitForSingleObject(h_proc, 0) == WAIT_OBJECT_0) {
      while (::PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        DWORD got = 0;
        if (!::ReadFile(rd, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        if (!emit(buf, static_cast<size_t>(got))) {
          aborted = true;
          break;
        }
      }
      break;
    }
    if (has_deadline && monotonic_ms() >= deadline) {
      timed_out = true;
      break;
    }
    sleep_ms(5);
  }
  ::CloseHandle(rd);

  if (timed_out || aborted) {
    ::TerminateProcess(h_proc, 1);
    ::WaitForSingleObject(h_proc, 2000);
  }
  if (stdin_writer.joinable()) stdin_writer.join();
  if (timed_out || aborted) {
    if (timed_out_out) *timed_out_out = timed_out;
    ::CloseHandle(h_proc);
    return -1;
  }
  DWORD code = 1;
  ::GetExitCodeProcess(h_proc, &code);
  ::CloseHandle(h_proc);
  return static_cast<int>(code);
#else
#ifdef SIGPIPE
  static std::once_flag sigpipe_once;
  std::call_once(sigpipe_once, []() { ::signal(SIGPIPE, SIG_IGN); });
#endif
  std::vector<char*> cargs;
  cargs.reserve(argv.size() + 1);
  for (const auto& a : argv) cargs.push_back(const_cast<char*>(a.c_str()));
  cargs.push_back(nullptr);

  int out_pipe[2] = {-1, -1};
  int in_pipe[2] = {-1, -1};
  if (::pipe(out_pipe) != 0) return -1;
  if (stdin_data != nullptr && ::pipe(in_pipe) != 0) {
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    return -1;
  }

  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    if (in_pipe[0] >= 0) { ::close(in_pipe[0]); ::close(in_pipe[1]); }
    return -1;
  }
  if (pid == 0) {
    ::setsid();
    ::close(out_pipe[0]);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    if (merge_stderr) ::dup2(out_pipe[1], STDERR_FILENO);
    ::close(out_pipe[1]);
    if (in_pipe[0] >= 0) {
      ::close(in_pipe[1]);
      ::dup2(in_pipe[0], STDIN_FILENO);
      ::close(in_pipe[0]);
    }
    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      if (in_pipe[0] < 0) ::dup2(devnull, STDIN_FILENO);
      if (!merge_stderr) ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::execvp(cargs[0], cargs.data());
    ::_exit(127);
  }

  ::close(out_pipe[1]);
  if (in_pipe[0] >= 0) ::close(in_pipe[0]);

  auto set_nb = [](int fd) {
    int f = ::fcntl(fd, F_GETFL, 0);
    if (f >= 0) ::fcntl(fd, F_SETFL, f | O_NONBLOCK);
  };
  set_nb(out_pipe[0]);
  size_t stdin_pos = 0;
  if (in_pipe[1] >= 0) {
    if (stdin_data->empty()) {
      ::close(in_pipe[1]);
      in_pipe[1] = -1;
    } else {
      set_nb(in_pipe[1]);
    }
  }

  const bool has_deadline = timeout_ms > 0;
  const int64_t deadline = has_deadline ? (monotonic_ms() + timeout_ms) : 0;
  bool timed_out = false;
  bool aborted = false;
  char buf[4096];

  while (true) {
    int wait_ms = 200;
    if (has_deadline) {
      int rem = static_cast<int>(deadline - monotonic_ms());
      if (rem <= 0) {
        timed_out = true;
        break;
      }
      wait_ms = std::min(wait_ms, rem);
    }
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    pfds[nfds++] = {out_pipe[0], POLLIN, 0};
    int in_idx = -1;
    if (in_pipe[1] >= 0) {
      in_idx = static_cast<int>(nfds);
      pfds[nfds++] = {in_pipe[1], POLLOUT, 0};
    }
    int rc = ::poll(pfds, nfds, wait_ms);
    if (rc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (rc == 0) continue;

    if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
      size_t rem = stdin_data->size() - stdin_pos;
      ssize_t wn = ::write(in_pipe[1], stdin_data->data() + stdin_pos, rem);
      if (wn > 0) {
        stdin_pos += static_cast<size_t>(wn);
        if (stdin_pos >= stdin_data->size()) {
          ::close(in_pipe[1]);
          in_pipe[1] = -1;
        }
      } else if (wn < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        // retry on next poll
      } else {
        ::close(in_pipe[1]);
        in_pipe[1] = -1;
      }
    }

    if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
      if (n > 0) {
        if (!emit(buf, static_cast<size_t>(n))) {
          aborted = true;
          break;
        }
      } else if (n == 0) {
        break;
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        break;
      }
    }
  }
  ::close(out_pipe[0]);
  if (in_pipe[1] >= 0) ::close(in_pipe[1]);

  if (timed_out || aborted) {
    ::kill(-pid, SIGKILL);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (timed_out_out) *timed_out_out = timed_out;
  if (timed_out || aborted) return -1;
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  return -1;
#endif
}

int run_command_capture(const std::vector<std::string>& argv,
                        std::string& stdout_out,
                        int timeout_ms) {
  return run_command_io(argv, nullptr, &stdout_out, false, timeout_ms, 4 * kMiB, nullptr, nullptr);
}

std::string find_executable(const std::string& name) {
  if (name.empty()) return "";
#ifdef _WIN32
  auto is_file = [](const std::string& p) {
    DWORD a = ::GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
  };
  auto check_exts = [&](const std::string& base) -> std::string {
    if (is_file(base)) return base;
    std::string low = to_lower(base);
    if (!ends_with(low, ".exe") && !ends_with(low, ".cmd") && !ends_with(low, ".bat")) {
      for (const char* ext : {".exe", ".cmd", ".bat"}) {
        std::string c = base + ext;
        if (is_file(c)) return c;
      }
    }
    return "";
  };
  if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
    return check_exts(name);
  }
  const char* path_env = std::getenv("PATH");
  if (!path_env) return "";
  for (std::string dir : split(path_env, ';')) {
    dir = trim(dir);
    if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
      dir = dir.substr(1, dir.size() - 2);
    }
    if (dir.empty()) continue;
    char last = dir.back();
    std::string base = (last == '\\' || last == '/') ? (dir + name) : (dir + "\\" + name);
    std::string found = check_exts(base);
    if (!found.empty()) return found;
  }
  return "";
#else
  if (name.find('/') != std::string::npos) {
    return ::access(name.c_str(), X_OK) == 0 ? name : "";
  }
  const char* path_env = std::getenv("PATH");
  if (!path_env) return "";
  for (const auto& dir : split(path_env, ':')) {
    if (dir.empty()) continue;
    std::string candidate = dir + "/" + name;
    if (::access(candidate.c_str(), X_OK) == 0) return candidate;
  }
  return "";
#endif
}

uint16_t pick_free_loopback_port() {
  ensure_sockets_init();
#ifdef _WIN32
  SOCKET fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd == INVALID_SOCKET) return 0;
#else
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  uint16_t port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
      port = ntohs(addr.sin_port);
    }
  }
#ifdef _WIN32
  ::closesocket(fd);
#else
  ::close(fd);
#endif
  return port;
}

std::string self_executable_path() {
#ifdef _WIN32
  char buf[4096];
  DWORD n = ::GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf) - 1));
  if (n > 0 && n < sizeof(buf) - 1) {
    buf[n] = '\0';
    return std::string(buf);
  }
  return "simpler.exe";
#elif defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) == 0) {
    buf.resize(std::strlen(buf.c_str()));
    return buf;
  }
  return "simpler";
#else
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    return std::string(buf);
  }
  return "simpler";
#endif
}

} // namespace simpler
