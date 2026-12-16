#include "simpler/pc_control.hpp"
#include "simpler/hardware.hpp"
#include "simpler/platform.hpp"
#include "simpler/util.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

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
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/utsname.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#endif
#endif

namespace fs = std::filesystem;

namespace simpler {
namespace pc {
namespace {

struct ShortcutDef {
  const char* id;
  const char* label;
  const char* category;
};

constexpr ShortcutDef kShortcuts[] = {
    {"browser",    "Browser",       "app"},
    {"files",      "Files",         "app"},
    {"notepad",    "Text Editor",   "app"},
    {"calculator", "Calculator",    "app"},
    {"terminal",   "Terminal",      "app"},
    {"taskmgr",    "Task Manager",  "app"},
    {"settings",   "Settings",      "app"},
    {"paint",      "Paint / Draw",  "app"},
    {"vscode",     "VS Code",       "app"},
    {"chrome",     "Chrome",        "app"},
    {"edge",       "Edge",          "app"},
    {"home",       "Home Folder",   "folder"},
    {"desktop",    "Desktop",       "folder"},
    {"downloads",  "Downloads",     "folder"},
    {"documents",  "Documents",     "folder"},
    {"models",     "Models Folder", "folder"},
};

bool has_control_chars(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7F) return true;
  }
  return false;
}

std::string get_hostname_str() {
#ifdef _WIN32
  char buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
  DWORD len = sizeof(buf);
  if (::GetComputerNameA(buf, &len) && len > 0) return std::string(buf, len);
  if (const char* env = std::getenv("COMPUTERNAME"); env && *env) return env;
  return "Windows-PC";
#else
  char buf[256] = {};
  if (::gethostname(buf, sizeof(buf) - 1) == 0 && buf[0]) return std::string(buf);
  return "localhost";
#endif
}

std::string get_username_str() {
#ifdef _WIN32
  if (const char* u = std::getenv("USERNAME"); u && *u) return u;
  return "user";
#else
  if (const char* u = std::getenv("USER"); u && *u) return u;
  if (const char* u = std::getenv("LOGNAME"); u && *u) return u;
  return "user";
#endif
}

std::string get_os_name() {
#ifdef _WIN32
  return "Windows";
#elif defined(__APPLE__)
  return "macOS";
#else
  struct utsname un{};
  if (::uname(&un) == 0 && un.sysname[0]) return std::string(un.sysname);
  return "Linux";
#endif
}

int64_t get_uptime_sec() {
#ifdef _WIN32
  return static_cast<int64_t>(::GetTickCount64() / 1000ULL);
#elif defined(__APPLE__)
  struct timeval bt{};
  size_t sz = sizeof(bt);
  int mib[2] = {CTL_KERN, KERN_BOOTTIME};
  if (::sysctl(mib, 2, &bt, &sz, nullptr, 0) == 0 && bt.tv_sec > 0) {
    int64_t now = unix_now_sec();
    return std::max<int64_t>(0, now - static_cast<int64_t>(bt.tv_sec));
  }
  return 0;
#else
  std::ifstream f("/proc/uptime");
  double up = 0.0;
  if (f >> up && up > 0.0) return static_cast<int64_t>(up);
  return 0;
#endif
}

bool read_cpu_ticks(uint64_t& idle_out, uint64_t& total_out) {
#ifdef _WIN32
  FILETIME idle_ft{}, kernel_ft{}, user_ft{};
  if (!::GetSystemTimes(&idle_ft, &kernel_ft, &user_ft)) return false;
  auto to_u64 = [](const FILETIME& ft) -> uint64_t {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  };
  uint64_t idle = to_u64(idle_ft);
  uint64_t kernel = to_u64(kernel_ft);
  uint64_t user = to_u64(user_ft);
  idle_out = idle;
  total_out = kernel + user;
  return true;
#elif defined(__APPLE__)
  host_cpu_load_info_data_t info{};
  mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
  if (::host_statistics(::mach_host_self(), HOST_CPU_LOAD_INFO,
                        reinterpret_cast<host_info_t>(&info), &count) != KERN_SUCCESS) {
    return false;
  }
  idle_out = info.cpu_ticks[CPU_STATE_IDLE];
  total_out = static_cast<uint64_t>(info.cpu_ticks[CPU_STATE_USER]) +
              info.cpu_ticks[CPU_STATE_SYSTEM] +
              info.cpu_ticks[CPU_STATE_IDLE] +
              info.cpu_ticks[CPU_STATE_NICE];
  return true;
#else
  std::ifstream f("/proc/stat");
  std::string tag;
  uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
  if (!(f >> tag >> user >> nice >> sys >> idle)) return false;
  f >> iowait >> irq >> softirq >> steal;
  idle_out = idle + iowait;
  total_out = user + nice + sys + idle + iowait + irq + softirq + steal;
  return true;
#endif
}

double sample_cpu_percent() {
  static std::mutex mu;
  static bool has_prev = false;
  static uint64_t prev_idle = 0;
  static uint64_t prev_total = 0;
  static double last_pct = 0.0;

  std::lock_guard<std::mutex> lk(mu);
  uint64_t i1 = 0, t1 = 0;
  if (!read_cpu_ticks(i1, t1)) return last_pct;
  if (!has_prev) {
    prev_idle = i1;
    prev_total = t1;
    has_prev = true;
    sleep_ms(40);
    if (!read_cpu_ticks(i1, t1)) return 0.0;
  }
  uint64_t dt = (t1 > prev_total) ? (t1 - prev_total) : 0;
  uint64_t di = (i1 > prev_idle) ? (i1 - prev_idle) : 0;
  prev_idle = i1;
  prev_total = t1;
  if (dt == 0) return last_pct;
  double busy = dt > di ? static_cast<double>(dt - di) : 0.0;
  last_pct = std::clamp(std::round((busy * 1000.0) / static_cast<double>(dt)) / 10.0, 0.0, 100.0);
  return last_pct;
}

Json read_disks() {
  Json arr = Json::array();
  auto add_path = [&](const std::string& label, const std::string& p) {
    std::error_code ec;
    auto sp = fs::space(p, ec);
    if (ec || sp.capacity == 0) return;
    Json d = Json::object();
    d["mount"] = label;
    d["total_bytes"] = static_cast<int64_t>(sp.capacity);
    d["free_bytes"] = static_cast<int64_t>(sp.available);
    d["used_bytes"] = static_cast<int64_t>(sp.capacity > sp.available ? sp.capacity - sp.available : 0);
    d["total"] = format_bytes(sp.capacity);
    d["free"] = format_bytes(sp.available);
    d["used"] = format_bytes(sp.capacity > sp.available ? sp.capacity - sp.available : 0);
    arr.push_back(std::move(d));
  };
#ifdef _WIN32
  DWORD mask = ::GetLogicalDrives();
  for (int i = 0; i < 26; ++i) {
    if (!(mask & (1U << i))) continue;
    std::string root = std::string(1, static_cast<char>('A' + i)) + ":\\";
    UINT dt = ::GetDriveTypeA(root.c_str());
    if (dt == DRIVE_FIXED || dt == DRIVE_REMOVABLE) {
      add_path(root.substr(0, 2), root);
    }
  }
#else
  add_path("/", "/");
  std::string home = user_home_dir();
  if (!home.empty() && home != "/") {
    std::error_code ec1, ec2;
    auto s1 = fs::space("/", ec1);
    auto s2 = fs::space(home, ec2);
    if (!ec1 && !ec2 && s2.capacity > 0 &&
        (s2.capacity != s1.capacity || s2.free != s1.free)) {
      add_path(home, home);
    }
  }
#endif
  return arr;
}

Json read_battery() {
  Json b = Json::object();
  b["present"] = false;
  b["percent"] = -1;
  b["charging"] = false;
#ifdef _WIN32
  SYSTEM_POWER_STATUS sps{};
  if (::GetSystemPowerStatus(&sps) && sps.BatteryLifePercent <= 100 &&
      !(sps.BatteryFlag & 128)) {
    b["present"] = true;
    b["percent"] = static_cast<int>(sps.BatteryLifePercent);
    b["charging"] = (sps.ACLineStatus == 1) || ((sps.BatteryFlag & 8) != 0);
  }
#elif defined(__APPLE__)
  std::string out;
  if (run_command_capture({"pmset", "-g", "batt"}, out, 1500) == 0) {
    size_t pct_pos = out.find('%');
    if (pct_pos != std::string::npos) {
      size_t start = pct_pos;
      while (start > 0 && std::isdigit(static_cast<unsigned char>(out[start - 1]))) --start;
      if (start < pct_pos) {
        std::string num = out.substr(start, pct_pos - start);
        b["present"] = true;
        b["percent"] = std::clamp(std::atoi(num.c_str()), 0, 100);
        b["charging"] = (out.find("AC Power") != std::string::npos) ||
                        (out.find("charging") != std::string::npos &&
                         out.find("discharging") == std::string::npos);
      }
    }
  }
#else
  std::error_code ec;
  fs::path base("/sys/class/power_supply");
  if (fs::exists(base, ec)) {
    for (const auto& entry : fs::directory_iterator(base, fs::directory_options::skip_permission_denied, ec)) {
      std::string name = entry.path().filename().string();
      if (!starts_with(name, "BAT")) continue;
      std::string cap_s, st_s;
      if (read_file_text((entry.path() / "capacity").string(), cap_s)) {
        std::string trimmed = trim(cap_s);
        b["present"] = true;
        b["percent"] = std::clamp(std::atoi(trimmed.c_str()), 0, 100);
        read_file_text((entry.path() / "status").string(), st_s);
        std::string stl = to_lower(trim(st_s));
        b["charging"] = (stl == "charging" || stl == "full");
        break;
      }
    }
  }
#endif
  return b;
}

#ifdef _WIN32
bool shell_open_win(const std::string& target, std::string& err) {
  HINSTANCE h = ::ShellExecuteA(nullptr, "open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if (reinterpret_cast<intptr_t>(h) <= 32) {
    err = "Windows could not open '" + target + "'";
    return false;
  }
  return true;
}

void tap_vk(BYTE vk) {
  ::keybd_event(vk, 0, 0, 0);
  ::keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
}
#else
bool spawn_detached_posix(const std::vector<std::string>& argv, std::string& err) {
  if (argv.empty()) { err = "empty command"; return false; }
  std::string exe = find_executable(argv[0]);
  if (exe.empty()) {
    err = "executable not found: " + argv[0];
    return false;
  }
  std::vector<char*> cargs;
  cargs.reserve(argv.size() + 1);
  cargs.push_back(const_cast<char*>(exe.c_str()));
  for (size_t i = 1; i < argv.size(); ++i) cargs.push_back(const_cast<char*>(argv[i].c_str()));
  cargs.push_back(nullptr);

  pid_t pid = ::fork();
  if (pid < 0) {
    err = "fork failed";
    return false;
  }
  if (pid == 0) {
    ::setsid();
    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::execv(cargs[0], cargs.data());
    ::_exit(127);
  }
  return true;
}
#endif

std::string resolve_folder_shortcut(const std::string& key, const std::string& models_dir) {
  std::string home = user_home_dir();
  if (key == "home") return home;
  if (key == "desktop") return (fs::path(home) / "Desktop").string();
  if (key == "downloads") return (fs::path(home) / "Downloads").string();
  if (key == "documents") return (fs::path(home) / "Documents").string();
  if (key == "models") return models_dir.empty() ? (fs::path(default_home_dir()) / "models").string() : models_dir;
  return "";
}

} // namespace

bool is_known_shortcut(const std::string& name) {
  std::string k = to_lower(trim(name));
  if (k == "explorer" || k == "calc" || k == "cmd" || k == "code") return true;
  for (const auto& s : kShortcuts) {
    if (k == s.id) return true;
  }
  return false;
}

Json list_shortcuts() {
  Json arr = Json::array();
  for (const auto& s : kShortcuts) {
    Json item = Json::object();
    item["id"] = s.id;
    item["label"] = s.label;
    item["category"] = s.category;
    arr.push_back(std::move(item));
  }
  return arr;
}

Json get_status() {
  HardwareInfo hw = detect_hardware();
  Json j = Json::object();
  j["os"] = get_os_name();
  j["hostname"] = get_hostname_str();
  j["username"] = get_username_str();
  j["uptime_sec"] = get_uptime_sec();
  j["uptime"] = format_duration_sec(get_uptime_sec());
  j["cpu_cores"] = hw.cpu_cores;
  j["cpu_percent"] = sample_cpu_percent();
  j["ram_total_bytes"] = static_cast<int64_t>(hw.ram_total);
  j["ram_available_bytes"] = static_cast<int64_t>(hw.ram_available);
  uint64_t used = hw.ram_total > hw.ram_available ? (hw.ram_total - hw.ram_available) : 0;
  j["ram_used_bytes"] = static_cast<int64_t>(used);
  j["ram_total"] = format_bytes(hw.ram_total);
  j["ram_available"] = format_bytes(hw.ram_available);
  j["ram_used"] = format_bytes(used);
  j["ram_percent"] = hw.ram_total > 0
                         ? std::round((static_cast<double>(used) * 1000.0) /
                                      static_cast<double>(hw.ram_total)) / 10.0
                         : 0.0;
  j["disks"] = read_disks();
  j["battery"] = read_battery();
  j["server_pid"] = static_cast<int64_t>(current_pid());
  return j;
}

bool open_target(const std::string& target_raw, const std::string& models_dir, std::string& err) {
  std::string target = trim(target_raw);
  if (target.empty() || target.size() > 2048 || has_control_chars(target)) {
    err = "invalid target";
    return false;
  }

  std::string low = to_lower(target);
  if (starts_with(low, "http://") || starts_with(low, "https://")) {
    if (!is_safe_http_url(target)) {
      err = "invalid or unsafe URL";
      return false;
    }
#ifdef _WIN32
    return shell_open_win(target, err);
#elif defined(__APPLE__)
    return spawn_detached_posix({"open", target}, err);
#else
    return spawn_detached_posix({"xdg-open", target}, err);
#endif
  }

  // Standard folder shortcuts.
  std::string folder = resolve_folder_shortcut(low, models_dir);
  if (!folder.empty()) {
    std::error_code ec;
    if (!fs::exists(folder, ec)) fs::create_directories(folder, ec);
#ifdef _WIN32
    return shell_open_win(folder, err);
#elif defined(__APPLE__)
    return spawn_detached_posix({"open", folder}, err);
#else
    return spawn_detached_posix({"xdg-open", folder}, err);
#endif
  }

  // Friendly app shortcuts.
#ifdef _WIN32
  std::string mapped;
  if (low == "browser") mapped = "https://www.google.com";
  else if (low == "notepad") mapped = "notepad.exe";
  else if (low == "calculator" || low == "calc") mapped = "calc.exe";
  else if (low == "files" || low == "explorer") mapped = "explorer.exe";
  else if (low == "terminal" || low == "cmd") mapped = "cmd.exe";
  else if (low == "taskmgr") mapped = "taskmgr.exe";
  else if (low == "settings") mapped = "ms-settings:";
  else if (low == "paint") mapped = "mspaint.exe";
  else if (low == "vscode" || low == "code") mapped = "code";
  else if (low == "chrome") mapped = "chrome";
  else if (low == "edge") mapped = "msedge";
  if (!mapped.empty()) return shell_open_win(mapped, err);

  std::string expanded = expand_home(target);
  return shell_open_win(expanded, err);
#elif defined(__APPLE__)
  auto open_app = [&](const std::string& app) {
    return spawn_detached_posix({"open", "-a", app}, err);
  };
  if (low == "browser") return spawn_detached_posix({"open", "https://www.google.com"}, err);
  if (low == "notepad") return open_app("TextEdit");
  if (low == "calculator" || low == "calc") return open_app("Calculator");
  if (low == "files" || low == "explorer") return open_app("Finder");
  if (low == "terminal" || low == "cmd") return open_app("Terminal");
  if (low == "taskmgr") return open_app("Activity Monitor");
  if (low == "settings") return open_app("System Settings");
  if (low == "paint") return open_app("Preview");
  if (low == "vscode" || low == "code") return open_app("Visual Studio Code");
  if (low == "chrome") return open_app("Google Chrome");
  if (low == "edge") return open_app("Microsoft Edge");

  std::string expanded = expand_home(target);
  std::error_code ec;
  if (fs::exists(expanded, ec)) return spawn_detached_posix({"open", expanded}, err);
  return open_app(target);
#else
  auto try_any = [&](std::initializer_list<const char*> names) {
    for (const char* n : names) {
      if (!find_executable(n).empty()) return spawn_detached_posix({n}, err);
    }
    err = "no supported app found for '" + target + "'";
    return false;
  };
  if (low == "browser") return spawn_detached_posix({"xdg-open", "https://www.google.com"}, err);
  if (low == "notepad") return try_any({"gnome-text-editor", "gedit", "kate", "mousepad", "xed"});
  if (low == "calculator" || low == "calc") return try_any({"gnome-calculator", "kcalc", "galculator", "xcalc"});
  if (low == "files" || low == "explorer") return spawn_detached_posix({"xdg-open", user_home_dir()}, err);
  if (low == "terminal" || low == "cmd") return try_any({"x-terminal-emulator", "gnome-terminal", "konsole", "xfce4-terminal", "alacritty", "kitty", "xterm"});
  if (low == "taskmgr") return try_any({"gnome-system-monitor", "plasma-systemmonitor", "ksysguard", "xfce4-taskmanager"});
  if (low == "settings") return try_any({"gnome-control-center", "systemsettings", "xfce4-settings-manager"});
  if (low == "paint") return try_any({"pinta", "kolourpaint", "gimp", "krita"});
  if (low == "vscode" || low == "code") return try_any({"code", "codium"});
  if (low == "chrome") return try_any({"google-chrome", "chromium", "chromium-browser"});
  if (low == "edge") return try_any({"microsoft-edge", "microsoft-edge-stable"});

  std::string expanded = expand_home(target);
  std::error_code ec;
  if (fs::exists(expanded, ec)) return spawn_detached_posix({"xdg-open", expanded}, err);
  if (!find_executable(target).empty()) return spawn_detached_posix({target}, err);
  err = "file or application not found: " + target;
  return false;
#endif
}

bool control_volume(const std::string& action_raw, int level, std::string& message_out, std::string& err) {
  std::string action = to_lower(trim(action_raw));
  if (action != "up" && action != "down" && action != "mute" && action != "set" &&
      action != "play_pause" && action != "next" && action != "prev") {
    err = "unsupported action (use up, down, mute, set, play_pause, next, prev)";
    return false;
  }
#ifdef _WIN32
  if (action == "up") {
    tap_vk(VK_VOLUME_UP);
    tap_vk(VK_VOLUME_UP);
    message_out = "Volume increased";
  } else if (action == "down") {
    tap_vk(VK_VOLUME_DOWN);
    tap_vk(VK_VOLUME_DOWN);
    message_out = "Volume decreased";
  } else if (action == "mute") {
    tap_vk(VK_VOLUME_MUTE);
    message_out = "Mute toggled";
  } else if (action == "set") {
    int pct = std::clamp(level, 0, 100);
    for (int i = 0; i < 50; ++i) tap_vk(VK_VOLUME_DOWN);
    int steps = (pct + 1) / 2;
    for (int i = 0; i < steps; ++i) tap_vk(VK_VOLUME_UP);
    message_out = "Volume set to ~" + std::to_string(pct) + "%";
  } else if (action == "play_pause") {
    tap_vk(VK_MEDIA_PLAY_PAUSE);
    message_out = "Play / Pause toggled";
  } else if (action == "next") {
    tap_vk(VK_MEDIA_NEXT_TRACK);
    message_out = "Next track";
  } else if (action == "prev") {
    tap_vk(VK_MEDIA_PREV_TRACK);
    message_out = "Previous track";
  }
  return true;
#elif defined(__APPLE__)
  std::string out, script;
  if (action == "up") script = "set volume output volume ((output volume of (get volume settings)) + 6)";
  else if (action == "down") script = "set volume output volume ((output volume of (get volume settings)) - 6)";
  else if (action == "mute") script = "set volume output muted (not (output muted of (get volume settings)))";
  else if (action == "set") script = "set volume output volume " + std::to_string(std::clamp(level, 0, 100));
  else if (action == "play_pause") script = "tell application \"Music\" to playpause";
  else if (action == "next") script = "tell application \"Music\" to next track";
  else if (action == "prev") script = "tell application \"Music\" to previous track";
  if (run_command_capture({"osascript", "-e", script}, out, 2500) != 0) {
    err = "macOS osascript failed";
    return false;
  }
  message_out = "Executed " + action;
  return true;
#else
  std::string out;
  if (action == "play_pause" || action == "next" || action == "prev") {
    if (find_executable("playerctl").empty()) {
      err = "playerctl is not installed on this Linux system";
      return false;
    }
    const char* sub = action == "play_pause" ? "play-pause" : (action == "next" ? "next" : "previous");
    if (run_command_capture({"playerctl", sub}, out, 2000) != 0) {
      err = "playerctl failed (no active media player?)";
      return false;
    }
    message_out = "Media: " + action;
    return true;
  }
  if (!find_executable("pactl").empty()) {
    std::vector<std::string> cmd;
    if (action == "up") cmd = {"pactl", "set-sink-volume", "@DEFAULT_SINK@", "+5%"};
    else if (action == "down") cmd = {"pactl", "set-sink-volume", "@DEFAULT_SINK@", "-5%"};
    else if (action == "mute") cmd = {"pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle"};
    else cmd = {"pactl", "set-sink-volume", "@DEFAULT_SINK@", std::to_string(std::clamp(level, 0, 100)) + "%"};
    if (run_command_capture(cmd, out, 2000) == 0) {
      message_out = "Volume: " + action;
      return true;
    }
  }
  if (!find_executable("amixer").empty()) {
    std::vector<std::string> cmd;
    if (action == "up") cmd = {"amixer", "-q", "sset", "Master", "5%+"};
    else if (action == "down") cmd = {"amixer", "-q", "sset", "Master", "5%-"};
    else if (action == "mute") cmd = {"amixer", "-q", "sset", "Master", "toggle"};
    else cmd = {"amixer", "-q", "sset", "Master", std::to_string(std::clamp(level, 0, 100)) + "%"};
    if (run_command_capture(cmd, out, 2000) == 0) {
      message_out = "Volume: " + action;
      return true;
    }
  }
  err = "no audio control utility available (install pactl or amixer)";
  return false;
#endif
}

bool power_action(const std::string& action_raw, std::string& message_out, std::string& err) {
  std::string action = to_lower(trim(action_raw));
  if (action != "lock" && action != "sleep" && action != "restart" &&
      action != "shutdown" && action != "cancel") {
    err = "unsupported power action (use lock, sleep, restart, shutdown, cancel)";
    return false;
  }
#ifdef _WIN32
  std::string out;
  if (action == "lock") {
    if (!::LockWorkStation()) { err = "LockWorkStation failed"; return false; }
    message_out = "PC locked";
    return true;
  }
  if (action == "sleep") {
    int rc = run_command_capture({"rundll32.exe", "powrprof.dll,SetSuspendState", "0,1,0"}, out, 4000);
    if (rc != 0) { err = "failed to enter sleep mode"; return false; }
    message_out = "Entering sleep mode";
    return true;
  }
  if (action == "restart") {
    if (run_command_capture({"shutdown.exe", "/r", "/t", "5", "/c", "Restart requested by Simpler AI"}, out, 3000) != 0) {
      err = "failed to schedule restart";
      return false;
    }
    message_out = "Restarting in 5 seconds (click Cancel to abort)";
    return true;
  }
  if (action == "shutdown") {
    if (run_command_capture({"shutdown.exe", "/s", "/t", "5", "/c", "Shutdown requested by Simpler AI"}, out, 3000) != 0) {
      err = "failed to schedule shutdown";
      return false;
    }
    message_out = "Shutting down in 5 seconds (click Cancel to abort)";
    return true;
  }
  if (run_command_capture({"shutdown.exe", "/a"}, out, 3000) != 0) {
    err = "no pending shutdown to cancel";
    return false;
  }
  message_out = "Scheduled shutdown/restart cancelled";
  return true;
#elif defined(__APPLE__)
  std::string out;
  if (action == "lock") {
    run_command_capture({"pmset", "displaysleepnow"}, out, 2500);
    message_out = "Display locked/slept";
    return true;
  }
  if (action == "sleep") {
    run_command_capture({"pmset", "sleepnow"}, out, 2500);
    message_out = "Entering sleep mode";
    return true;
  }
  if (action == "restart") {
    if (run_command_capture({"osascript", "-e", "tell application \"System Events\" to restart"}, out, 3000) != 0) {
      err = "failed to trigger restart"; return false;
    }
    message_out = "Restart requested";
    return true;
  }
  if (action == "shutdown") {
    if (run_command_capture({"osascript", "-e", "tell application \"System Events\" to shut down"}, out, 3000) != 0) {
      err = "failed to trigger shutdown"; return false;
    }
    message_out = "Shutdown requested";
    return true;
  }
  err = "cancel is not supported on macOS";
  return false;
#else
  std::string out;
  if (action == "lock") {
    if (run_command_capture({"loginctl", "lock-session"}, out, 2500) != 0) {
      err = "could not lock session (loginctl unavailable)"; return false;
    }
    message_out = "Session locked";
    return true;
  }
  if (action == "sleep") {
    if (run_command_capture({"systemctl", "suspend"}, out, 2500) != 0) {
      err = "could not suspend (systemctl unavailable)"; return false;
    }
    message_out = "Suspending system";
    return true;
  }
  if (action == "restart") {
    if (run_command_capture({"systemctl", "reboot"}, out, 2500) != 0) {
      err = "could not reboot (systemctl unavailable)"; return false;
    }
    message_out = "Reboot requested";
    return true;
  }
  if (action == "shutdown") {
    if (run_command_capture({"systemctl", "poweroff"}, out, 2500) != 0) {
      err = "could not power off (systemctl unavailable)"; return false;
    }
    message_out = "Poweroff requested";
    return true;
  }
  if (run_command_capture({"shutdown", "-c"}, out, 2000) != 0) {
    err = "no pending shutdown to cancel"; return false;
  }
  message_out = "Scheduled shutdown cancelled";
  return true;
#endif
}

Json list_processes(int limit) {
  limit = std::clamp(limit, 1, 100);
  struct ProcItem {
    int64_t pid = 0;
    std::string name;
    uint64_t rss = 0;
  };
  std::vector<ProcItem> items;

#ifdef _WIN32
  HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap != INVALID_HANDLE_VALUE) {
    PROCESSENTRY32 pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32First(snap, &pe)) {
      do {
        if (pe.th32ProcessID == 0) continue;
        ProcItem p;
        p.pid = static_cast<int64_t>(pe.th32ProcessID);
        p.name = pe.szExeFile;
        HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
                                  FALSE, pe.th32ProcessID);
        if (hp) {
          PROCESS_MEMORY_COUNTERS pmc{};
          if (::GetProcessMemoryInfo(hp, &pmc, sizeof(pmc))) {
            p.rss = static_cast<uint64_t>(pmc.WorkingSetSize);
          }
          ::CloseHandle(hp);
        }
        items.push_back(std::move(p));
      } while (::Process32Next(snap, &pe));
    }
    ::CloseHandle(snap);
  }
#else
  std::string out;
#ifdef __APPLE__
  std::vector<std::string> cmd = {"ps", "-eco", "pid=,rss=,comm=", "-m"};
#else
  std::vector<std::string> cmd = {"ps", "-eo", "pid=,rss=,comm=", "--sort=-rss"};
#endif
  if (run_command_capture(cmd, out, 3000) == 0) {
    std::istringstream ss(out);
    std::string line;
    while (std::getline(ss, line)) {
      std::string t = trim(line);
      if (t.empty()) continue;
      std::istringstream ls(t);
      int64_t pid = 0;
      uint64_t rss_kb = 0;
      if (!(ls >> pid >> rss_kb)) continue;
      std::string rest;
      std::getline(ls, rest);
      rest = trim(rest);
      if (pid <= 0 || rest.empty()) continue;
      items.push_back({pid, fs::path(rest).filename().string(), rss_kb * kKiB});
    }
  }
#endif

  std::sort(items.begin(), items.end(), [](const ProcItem& a, const ProcItem& b) {
    if (a.rss != b.rss) return a.rss > b.rss;
    return a.pid < b.pid;
  });

  if (static_cast<int>(items.size()) > limit) items.resize(static_cast<size_t>(limit));
  const int64_t self_pid = static_cast<int64_t>(current_pid());
  Json arr = Json::array();
  for (const auto& p : items) {
    Json o = Json::object();
    o["pid"] = p.pid;
    o["name"] = p.name;
    o["rss_bytes"] = static_cast<int64_t>(p.rss);
    o["rss"] = format_bytes(p.rss);
    o["is_self"] = (p.pid == self_pid);
    arr.push_back(std::move(o));
  }
  return arr;
}

bool kill_process(int64_t pid, std::string& err) {
  if (pid <= 4) {
    err = "refusing to terminate protected system process (PID <= 4)";
    return false;
  }
  if (pid == static_cast<int64_t>(current_pid())) {
    err = "refusing to terminate the Simpler AI server process";
    return false;
  }
#ifdef _WIN32
  HANDLE hp = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
  if (!hp) {
    err = "cannot open process " + std::to_string(pid) + " (access denied or already exited)";
    return false;
  }
  BOOL ok = ::TerminateProcess(hp, 1);
  ::CloseHandle(hp);
  if (!ok) {
    err = "failed to terminate process " + std::to_string(pid);
    return false;
  }
  return true;
#else
  if (::kill(static_cast<pid_t>(pid), SIGTERM) != 0) {
    err = "failed to signal process " + std::to_string(pid);
    return false;
  }
  return true;
#endif
}

bool list_directory(const std::string& requested_path, const std::string& models_dir,
                    Json& out, std::string& err) {
  std::string raw = trim(requested_path);
  if (raw.empty() || raw == "~") raw = user_home_dir();
  else {
    std::string folder = resolve_folder_shortcut(to_lower(raw), models_dir);
    if (!folder.empty()) raw = folder;
    else raw = expand_home(raw);
  }
  if (has_control_chars(raw)) {
    err = "invalid directory path";
    return false;
  }

  std::error_code ec;
  fs::path dir = fs::weakly_canonical(fs::path(raw), ec);
  if (ec) dir = fs::path(raw);
  if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
    err = "directory not found: " + raw;
    return false;
  }

  struct Entry {
    std::string name;
    std::string path;
    bool is_dir = false;
    uint64_t size = 0;
  };
  std::vector<Entry> entries;
  bool truncated = false;
  constexpr size_t kMaxEntries = 250;

  for (const auto& de : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
    std::error_code e2;
    bool is_d = de.is_directory(e2);
    uint64_t sz = 0;
    if (!is_d && de.is_regular_file(e2)) sz = de.file_size(e2);
    if (e2) continue;
    entries.push_back({de.path().filename().string(), de.path().string(), is_d, sz});
    if (entries.size() >= kMaxEntries * 2) {
      truncated = true;
      break;
    }
  }

  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
    return to_lower(a.name) < to_lower(b.name);
  });
  if (entries.size() > kMaxEntries) {
    entries.resize(kMaxEntries);
    truncated = true;
  }

  Json arr = Json::array();
  for (const auto& e : entries) {
    Json o = Json::object();
    o["name"] = e.name;
    o["path"] = e.path;
    o["is_dir"] = e.is_dir;
    o["size_bytes"] = static_cast<int64_t>(e.size);
    o["size"] = e.is_dir ? "" : format_bytes(e.size);
    arr.push_back(std::move(o));
  }

  out = Json::object();
  out["path"] = dir.string();
  out["parent"] = dir.has_parent_path() ? dir.parent_path().string() : dir.string();
  out["truncated"] = truncated;
  out["entries"] = std::move(arr);
  return true;
}

bool read_text_preview(const std::string& requested_path, size_t max_bytes,
                       Json& out, std::string& err) {
  std::string raw = expand_home(trim(requested_path));
  if (raw.empty() || has_control_chars(raw)) {
    err = "invalid file path";
    return false;
  }
  std::error_code ec;
  fs::path p(raw);
  if (!fs::exists(p, ec) || !fs::is_regular_file(p, ec)) {
    err = "file not found: " + raw;
    return false;
  }
  uint64_t total = fs::file_size(p, ec);
  std::ifstream f(p, std::ios::binary);
  if (!f.is_open()) {
    err = "unable to open file (permission denied)";
    return false;
  }
  size_t cap = std::clamp<size_t>(max_bytes, 1024, 128 * kKiB);
  std::string data(cap, '\0');
  f.read(data.data(), static_cast<std::streamsize>(cap));
  size_t got = static_cast<size_t>(f.gcount());
  data.resize(got);

  size_t probe = std::min<size_t>(got, 512);
  for (size_t i = 0; i < probe; ++i) {
    if (data[i] == '\0') {
      err = "binary file cannot be previewed as text";
      return false;
    }
  }

  out = Json::object();
  out["path"] = p.string();
  out["name"] = p.filename().string();
  out["size_bytes"] = static_cast<int64_t>(total);
  out["truncated"] = total > got;
  out["content"] = std::move(data);
  return true;
}

bool get_clipboard(std::string& text_out, std::string& err) {
  text_out.clear();
#ifdef _WIN32
  if (!::OpenClipboard(nullptr)) {
    err = "clipboard is busy";
    return false;
  }
  HANDLE h = ::GetClipboardData(CF_UNICODETEXT);
  if (h) {
    const wchar_t* ws = static_cast<const wchar_t*>(::GlobalLock(h));
    if (ws) {
      int need = ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
      if (need > 1) {
        text_out.resize(static_cast<size_t>(need - 1));
        ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, text_out.data(), need, nullptr, nullptr);
      }
      ::GlobalUnlock(h);
    }
  }
  ::CloseClipboard();
  return true;
#elif defined(__APPLE__)
  if (run_command_capture({"pbpaste"}, text_out, 2000) != 0) {
    err = "pbpaste failed";
    return false;
  }
  return true;
#else
  if (!find_executable("wl-paste").empty() &&
      run_command_capture({"wl-paste", "--no-newline"}, text_out, 1500) == 0) return true;
  if (!find_executable("xclip").empty() &&
      run_command_capture({"xclip", "-o", "-selection", "clipboard"}, text_out, 1500) == 0) return true;
  if (!find_executable("xsel").empty() &&
      run_command_capture({"xsel", "-ob"}, text_out, 1500) == 0) return true;
  err = "no clipboard tool available (install wl-clipboard, xclip, or xsel)";
  return false;
#endif
}

bool set_clipboard(const std::string& text, std::string& err) {
  if (text.size() > 1 * kMiB) {
    err = "clipboard text exceeds 1 MiB limit";
    return false;
  }
#ifdef _WIN32
  int need = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
  if (need <= 0) { err = "UTF-8 conversion failed"; return false; }
  HGLOBAL hg = ::GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(need) * sizeof(wchar_t));
  if (!hg) { err = "out of memory"; return false; }
  wchar_t* dst = static_cast<wchar_t*>(::GlobalLock(hg));
  if (!dst) { ::GlobalFree(hg); err = "GlobalLock failed"; return false; }
  ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, dst, need);
  ::GlobalUnlock(hg);
  if (!::OpenClipboard(nullptr)) {
    ::GlobalFree(hg);
    err = "clipboard is busy";
    return false;
  }
  ::EmptyClipboard();
  if (!::SetClipboardData(CF_UNICODETEXT, hg)) {
    ::CloseClipboard();
    ::GlobalFree(hg);
    err = "SetClipboardData failed";
    return false;
  }
  ::CloseClipboard();
  return true;
#elif defined(__APPLE__)
  std::string out;
  if (run_command_io({"pbcopy"}, &text, &out, false, 2000) != 0) {
    err = "pbcopy failed";
    return false;
  }
  return true;
#else
  std::string out;
  if (!find_executable("wl-copy").empty() &&
      run_command_io({"wl-copy"}, &text, &out, false, 1500) == 0) return true;
  if (!find_executable("xclip").empty() &&
      run_command_io({"xclip", "-i", "-selection", "clipboard"}, &text, &out, false, 1500) == 0) return true;
  if (!find_executable("xsel").empty() &&
      run_command_io({"xsel", "-ib"}, &text, &out, false, 1500) == 0) return true;
  err = "no clipboard tool available (install wl-clipboard, xclip, or xsel)";
  return false;
#endif
}

bool take_screenshot(const std::string& out_path, std::string& err) {
  fs::path p(out_path);
  if (p.has_parent_path() && !ensure_dir(p.parent_path().string(), err)) return false;
  remove_file_quiet(out_path);

  std::string out;
#ifdef _WIN32
  std::string escaped;
  for (char c : out_path) {
    if (c == '\'') escaped += "''";
    else if (c != '\r' && c != '\n') escaped.push_back(c);
  }
  std::string ps =
      "Add-Type -AssemblyName System.Windows.Forms,System.Drawing; "
      "$b = [System.Windows.Forms.SystemInformation]::VirtualScreen; "
      "$bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height; "
      "$g = [System.Drawing.Graphics]::FromImage($bmp); "
      "$g.CopyFromScreen($b.Left, $b.Top, 0, 0, $bmp.Size); "
      "$bmp.Save('" + escaped + "', [System.Drawing.Imaging.ImageFormat]::Png); "
      "$g.Dispose(); $bmp.Dispose()";
  int rc = run_command_io({"powershell.exe", "-NoProfile", "-NonInteractive",
                           "-ExecutionPolicy", "Bypass", "-Command", ps},
                          nullptr, &out, true, 12000);
  if (rc != 0 || !is_readable_file(out_path)) {
    err = "screenshot failed" + (trim(out).empty() ? "" : ": " + trim(out));
    return false;
  }
  return true;
#elif defined(__APPLE__)
  if (run_command_io({"screencapture", "-x", out_path}, nullptr, &out, true, 6000) == 0 &&
      is_readable_file(out_path)) {
    return true;
  }
  err = "screencapture failed (grant Screen Recording permission in macOS Settings)";
  return false;
#else
  if (!find_executable("grim").empty() &&
      run_command_io({"grim", out_path}, nullptr, &out, true, 6000) == 0 &&
      is_readable_file(out_path)) return true;
  if (!find_executable("scrot").empty() &&
      run_command_io({"scrot", "-o", out_path}, nullptr, &out, true, 6000) == 0 &&
      is_readable_file(out_path)) return true;
  if (!find_executable("import").empty() &&
      run_command_io({"import", "-window", "root", out_path}, nullptr, &out, true, 6000) == 0 &&
      is_readable_file(out_path)) return true;
  err = "no screenshot tool available (install grim, scrot, or imagemagick)";
  return false;
#endif
}

Json exec_command(const std::string& command, const std::string& shell, int timeout_ms) {
  Json res = Json::object();
  std::string cmd = trim(command);
  if (cmd.empty() || cmd.size() > 4096) {
    res["ok"] = false;
    res["exit_code"] = -1;
    res["timed_out"] = false;
    res["duration_ms"] = 0;
    res["output"] = "command must be 1..4096 characters";
    res["truncated"] = false;
    return res;
  }

  timeout_ms = std::clamp(timeout_ms, 500, 30000);
  std::vector<std::string> argv;
#ifdef _WIN32
  if (to_lower(trim(shell)) == "powershell") {
    argv = {"powershell.exe", "-NoProfile", "-NonInteractive", "-Command", cmd};
  } else {
    argv = {"cmd.exe", "/d", "/c", cmd};
  }
#else
  (void)shell;
  argv = {"/bin/sh", "-c", cmd};
#endif

  constexpr size_t kCap = 64 * kKiB;
  std::string out;
  bool timed_out = false;
  int64_t t0 = monotonic_ms();
  int rc = run_command_io(argv, nullptr, &out, true, timeout_ms, kCap + 1, nullptr, &timed_out);
  int64_t elapsed = monotonic_ms() - t0;
  bool truncated = out.size() > kCap;
  if (truncated) out.resize(kCap);

  res["ok"] = (!timed_out && rc == 0);
  res["exit_code"] = rc;
  res["timed_out"] = timed_out;
  res["duration_ms"] = elapsed;
  res["output"] = std::move(out);
  res["truncated"] = truncated;
  return res;
}

} // namespace pc
} // namespace simpler
