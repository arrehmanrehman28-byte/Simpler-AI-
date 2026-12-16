#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <signal.h>
#include <sstream>
#include <string>
#include <thread>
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
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "simpler/config.hpp"
#include "simpler/gguf.hpp"
#include "simpler/hardware.hpp"
#include "simpler/http.hpp"
#include "simpler/optimizer.hpp"
#include "simpler/platform.hpp"
#include "simpler/registry.hpp"
#include "simpler/server.hpp"
#include "simpler/term.hpp"
#include "simpler/util.hpp"

using namespace simpler;

namespace {

std::atomic<bool> g_interrupted{false};

void on_signal(int) {
  g_interrupted.store(true);
}

#ifdef _WIN32
std::atomic<bool> g_serve_active{false};
std::atomic<bool> g_serve_done{false};

// Returns true when Windows spawned a fresh console exclusively for this process
// (e.g. double-clicking simpler.exe in Explorer or Chrome's downloads bar).
bool launched_in_own_console() {
  if (!is_tty(STDIN_FILENO) || !is_tty(STDOUT_FILENO)) return false;
  DWORD pids[4] = {};
  return ::GetConsoleProcessList(pids, 4) == 1;
}

void wait_before_close() {
  std::cout << "\nPress Enter to close this window..." << std::flush;
  std::string dummy;
  std::getline(std::cin, dummy);
}

BOOL WINAPI win32_console_handler(DWORD ctrl_type) {
  switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
      g_interrupted.store(true);
      if (g_serve_active.load()) {
        for (int i = 0; i < 80 && !g_serve_done.load(); ++i) {
          sleep_ms(50);
        }
      }
      return TRUE;
    default:
      return FALSE;
  }
}

void write_crash_log_win32(const char* msg, size_t len) {
  char home[MAX_PATH] = {};
  DWORD n = ::GetEnvironmentVariableA("USERPROFILE", home, MAX_PATH);
  if (n == 0 || n >= MAX_PATH - 32) return;
  char dir[MAX_PATH] = {};
  std::snprintf(dir, sizeof(dir), "%s\\.simpler-ai", home);
  ::CreateDirectoryA(dir, nullptr);
  char path[MAX_PATH] = {};
  std::snprintf(path, sizeof(path), "%s\\crash.log", dir);
  HANDLE h = ::CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    ::WriteFile(h, msg, static_cast<DWORD>(len), &written, nullptr);
    ::CloseHandle(h);
  }
}

LONG WINAPI win32_unhandled_exception(EXCEPTION_POINTERS* ep) {
  unsigned long code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
  void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
  char buf[512];
  int len = std::snprintf(
      buf, sizeof(buf),
      "\n[simpler] Fatal error: unhandled exception 0x%08lX at %p (Simpler AI v%s)\n"
      "[simpler] Crash details saved to %%USERPROFILE%%\\.simpler-ai\\crash.log\n",
      code, addr, kVersion);
  if (len > 0) {
    size_t slen = static_cast<size_t>(std::min<int>(len, static_cast<int>(sizeof(buf) - 1)));
    HANDLE herr = ::GetStdHandle(STD_ERROR_HANDLE);
    if (herr && herr != INVALID_HANDLE_VALUE) {
      DWORD written = 0;
      ::WriteFile(herr, buf, static_cast<DWORD>(slen), &written, nullptr);
    }
    write_crash_log_win32(buf, slen);
  }
  if (launched_in_own_console()) {
    const char prompt[] = "\nPress Enter to close this window...";
    HANDLE hout = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (hout && hout != INVALID_HANDLE_VALUE) {
      DWORD written = 0;
      ::WriteFile(hout, prompt, static_cast<DWORD>(sizeof(prompt) - 1), &written, nullptr);
    }
    HANDLE hin = ::GetStdHandle(STD_INPUT_HANDLE);
    if (hin && hin != INVALID_HANDLE_VALUE) {
      char ch = 0;
      DWORD got = 0;
      ::ReadFile(hin, &ch, 1, &got, nullptr);
    }
  }
  return EXCEPTION_EXECUTE_HANDLER;
}
#endif

std::string client_host(const Config& cfg) {
  return (cfg.host.empty() || cfg.host == "0.0.0.0") ? "127.0.0.1" : cfg.host;
}

bool daemon_alive(const Config& cfg) {
  HttpResponse r = http_request(client_host(cfg), cfg.port, "GET", "/health", "",
                                "application/json", 500);
  return r.error.empty() && r.status == 200 &&
         r.body.find("\"status\"") != std::string::npos;
}

bool ensure_daemon_running(const Config& cfg, std::string& err) {
  if (daemon_alive(cfg)) return true;
  std::string ch = client_host(cfg);
  if (ch != "127.0.0.1" && ch != "localhost") {
    err = "Simpler AI server is not reachable at http://" + ch + ":" + std::to_string(cfg.port);
    return false;
  }

  std::string derr;
  ensure_dir(cfg.home_dir, derr);
  std::string log_path = cfg.home_dir + "/daemon.log";
  std::string self = self_executable_path();

  std::vector<std::string> args = {
      self, "serve",
      "--host", cfg.host,
      "--port", std::to_string(cfg.port),
  };
  if (is_readable_file(cfg.config_path)) {
    args.push_back("--config");
    args.push_back(cfg.config_path);
  }
  if (!cfg.webui) {
    args.push_back("--no-webui");
  }
  if (!cfg.backend_path.empty()) {
    args.push_back("--backend");
    args.push_back(cfg.backend_path);
  }

  std::cerr << "Starting Simpler AI daemon on http://" << cfg.host << ":" << cfg.port << "...\n";
#ifdef _WIN32
  void* nul_in = win32_open_inherit_file("NUL", false, false);
  void* log_h = win32_open_inherit_file(log_path, true, true);
  void* proc_v = nullptr;
  void* thread_v = nullptr;
  unsigned long child_pid = 0, werr = 0;
  unsigned long flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
  bool ok = win32_spawn_process(args, nul_in, log_h, log_h, flags,
                                proc_v, thread_v, child_pid, werr);
  if (nul_in) ::CloseHandle(static_cast<HANDLE>(nul_in));
  if (log_h) ::CloseHandle(static_cast<HANDLE>(log_h));
  if (!ok) {
    err = "failed to launch daemon process (error " + std::to_string(werr) + ")";
    return false;
  }
  ::CloseHandle(static_cast<HANDLE>(thread_v));
  ::CloseHandle(static_cast<HANDLE>(proc_v));
#else
  pid_t pid = ::fork();
  if (pid < 0) {
    err = "failed to fork daemon process";
    return false;
  }
  if (pid == 0) {
    ::setsid();
    int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) { ::dup2(devnull, STDIN_FILENO); ::close(devnull); }
    int logfd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (logfd >= 0) { ::dup2(logfd, STDOUT_FILENO); ::dup2(logfd, STDERR_FILENO); ::close(logfd); }
    std::vector<char*> cargs;
    for (auto& a : args) cargs.push_back(a.data());
    cargs.push_back(nullptr);
    ::execvp(self.c_str(), cargs.data());
    ::_exit(127);
  }
#endif

  for (int i = 0; i < 60; ++i) {
    if (daemon_alive(cfg)) return true;
    sleep_ms(100);
  }
  err = "timed out waiting for daemon to start; check " + log_path;
  return false;
}

void print_usage() {
  std::cout <<
      "Simpler AI v" << kVersion << " — lightweight local LLM runner with strict RAM control\n\n"
      "Usage:\n"
      "  simpler <command> [arguments] [flags]\n\n"
      "Commands:\n"
      "  run <model> [prompt]   Load a model and chat interactively (or run a one-shot prompt)\n"
      "  serve                  Run the OpenAI-compatible API server & Web Studio in foreground\n"
      "  ui                     Start the daemon if needed and open the built-in Web Studio\n"
      "  pull <spec>            Download a GGUF model (alias, hf:<org>/<repo>[:quant], URL, or file)\n"
      "  list                   List locally stored models (alias: ls)\n"
      "  ps                     Show the currently loaded model, RAM usage, and idle timer\n"
      "  stop [model]           Unload the active model (add --daemon to stop the server too)\n"
      "  rm <model>             Delete a locally stored model\n"
      "  plan <model>           Dry-run the RAM/context optimizer without loading the model\n"
      "  logs                   Show recent llama-server backend logs (add --daemon for daemon log)\n"
      "  info                   Show detected CPU, RAM, GPU VRAM, backend, and daemon status\n"
      "  aliases                List curated and custom Hugging Face model aliases\n"
      "  version                Print version\n\n"
      "Common Flags (run / serve / plan):\n"
      "  --max-ram <size>       Cap RAM usage (e.g. 6GB, 4096MB, auto)\n"
      "  --max-vram <size>      Cap GPU VRAM usage (e.g. 8GB, auto)\n"
      "  --ctx <tokens>         Override context window size (default: auto-maximize)\n"
      "  --gpu-layers <n|auto>  GPU layer offload count (0 = CPU only, auto = maximize)\n"
      "  --kv-cache <type>      KV-cache quant for K and V: auto | f16 | q8_0 | q4_0\n"
      "  --kv-cache-k <type>    Override K cache quantization\n"
      "  --kv-cache-v <type>    Override V cache quantization\n"
      "  --flash-attn <mode>    Flash Attention: auto | on | off\n"
      "  --keep-alive <dur>     Idle auto-unload timeout (e.g. 5m, 30s, never; default: 5m)\n"
      "  --threads <n>          CPU inference threads (default: physical cores)\n"
      "  --no-mmap              Disable mmap weight loading\n"
      "  --mlock                Lock model weights in RAM (not recommended on low RAM)\n"
      "  --allow-mmap-overflow  Allow demand-paging via mmap when weights exceed --max-ram\n"
      "  --strict-ram           Refuse loads exceeding --max-ram (default)\n"
      "  --backend <path>       Path to llama-server executable\n"
      "  --host <addr>          Server bind/target host (default: 127.0.0.1)\n"
      "  --port <port>          Server bind/target port (default: 11434)\n"
      "  --no-webui             Disable the built-in Web Studio on `simpler serve`\n"
      "  --config <path>        Path to config.yaml (default: ~/.simpler-ai/config.yaml)\n\n"
      "Examples:\n"
      "  simpler pull llama3.2:3b\n"
      "  simpler run llama3.2:3b --max-ram 6GB\n"
      "  simpler run llama3.2:3b --max-ram 4GB --kv-cache q8_0 \"Explain mmap briefly.\"\n"
      "  simpler plan qwen3:4b --max-ram 4GB\n"
      "  simpler serve --host 127.0.0.1 --port 11434 --keep-alive 5m\n";
}

bool need_arg(int i, int argc, const char* flag) {
  if (i + 1 >= argc) {
    std::cerr << "error: missing value for " << flag << "\n";
    return false;
  }
  return true;
}

// Parse shared config + override flags, returning true if consumed.
bool parse_common_flag(int& i, int argc, char** argv, Config& cfg, LoadOverrides& ov,
                       bool& is_serve_flag, bool& ok) {
  std::string a = argv[i];
  auto check = [&](bool cond, const std::string& msg) {
    if (!cond) { std::cerr << "error: " << msg << "\n"; ok = false; }
  };
  if (a == "--host") {
    if ((ok = need_arg(i, argc, "--host"))) cfg.host = argv[++i];
    return true;
  }
  if (a == "--port") {
    if ((ok = need_arg(i, argc, "--port"))) {
      int p = std::atoi(argv[++i]);
      check(p >= 1 && p <= 65535, "invalid --port");
      cfg.port = static_cast<uint16_t>(p);
    }
    return true;
  }
  if (a == "--backend") {
    if ((ok = need_arg(i, argc, "--backend"))) cfg.backend_path = expand_home(argv[++i]);
    return true;
  }
  if (a == "--config") {
    if ((ok = need_arg(i, argc, "--config"))) ++i; // already pre-parsed
    return true;
  }
  if (a == "--max-ram") {
    if ((ok = need_arg(i, argc, "--max-ram"))) {
      std::string v = argv[++i];
      auto b = parse_bytes(v);
      check(b.has_value(), "invalid --max-ram: " + v);
      if (b) { ov.max_ram_bytes = *b; if (is_serve_flag) cfg.max_ram_bytes = *b; }
    }
    return true;
  }
  if (a == "--max-vram") {
    if ((ok = need_arg(i, argc, "--max-vram"))) {
      std::string v = argv[++i];
      auto b = parse_bytes(v);
      check(b.has_value(), "invalid --max-vram: " + v);
      if (b) { ov.max_vram_bytes = *b; if (is_serve_flag) cfg.max_vram_bytes = *b; }
    }
    return true;
  }
  if (a == "--ctx" || a == "--ctx-size") {
    if ((ok = need_arg(i, argc, a.c_str()))) {
      std::string v = argv[++i];
      int c = (to_lower(v) == "auto") ? 0 : std::atoi(v.c_str());
      check(c >= 0, "invalid --ctx: " + v);
      ov.ctx_size = c;
      if (is_serve_flag) cfg.ctx_size = c;
    }
    return true;
  }
  if (a == "--gpu-layers" || a == "-ngl") {
    if ((ok = need_arg(i, argc, a.c_str()))) {
      std::string v = argv[++i];
      int g = (to_lower(v) == "auto") ? -1 : std::atoi(v.c_str());
      check(g >= -1, "invalid --gpu-layers: " + v);
      ov.gpu_layers = g;
      if (is_serve_flag) cfg.gpu_layers = g;
    }
    return true;
  }
  if (a == "--kv-cache") {
    if ((ok = need_arg(i, argc, "--kv-cache"))) {
      std::string v = to_lower(argv[++i]);
      check(v == "auto" || is_valid_kv_type(v), "invalid --kv-cache: " + v);
      ov.kv_cache_k = v; ov.kv_cache_v = v;
      if (is_serve_flag) { cfg.kv_cache_k = v; cfg.kv_cache_v = v; }
    }
    return true;
  }
  if (a == "--kv-cache-k") {
    if ((ok = need_arg(i, argc, "--kv-cache-k"))) {
      std::string v = to_lower(argv[++i]);
      check(v == "auto" || is_valid_kv_type(v), "invalid --kv-cache-k: " + v);
      ov.kv_cache_k = v;
      if (is_serve_flag) cfg.kv_cache_k = v;
    }
    return true;
  }
  if (a == "--kv-cache-v") {
    if ((ok = need_arg(i, argc, "--kv-cache-v"))) {
      std::string v = to_lower(argv[++i]);
      check(v == "auto" || is_valid_kv_type(v), "invalid --kv-cache-v: " + v);
      ov.kv_cache_v = v;
      if (is_serve_flag) cfg.kv_cache_v = v;
    }
    return true;
  }
  if (a == "--flash-attn") {
    if ((ok = need_arg(i, argc, "--flash-attn"))) {
      std::string v = to_lower(argv[++i]);
      check(v == "auto" || v == "on" || v == "off", "invalid --flash-attn (auto|on|off): " + v);
      ov.flash_attn = v;
      if (is_serve_flag) cfg.flash_attn = v;
    }
    return true;
  }
  if (a == "--keep-alive") {
    if ((ok = need_arg(i, argc, "--keep-alive"))) {
      std::string v = argv[++i];
      auto d = parse_duration_sec(v);
      check(d.has_value(), "invalid --keep-alive: " + v);
      if (d) { ov.keep_alive_sec = *d; if (is_serve_flag) cfg.keep_alive_sec = *d; }
    }
    return true;
  }
  if (a == "--threads") {
    if ((ok = need_arg(i, argc, "--threads"))) {
      int t = std::atoi(argv[++i]);
      check(t >= 0, "invalid --threads");
      ov.threads = t;
      if (is_serve_flag) cfg.threads = t;
    }
    return true;
  }
  if (a == "--parallel") {
    if ((ok = need_arg(i, argc, "--parallel"))) {
      int p = std::atoi(argv[++i]);
      check(p >= 1, "invalid --parallel");
      ov.parallel = p;
      if (is_serve_flag) cfg.parallel = p;
    }
    return true;
  }
  if (a == "--no-webui") { cfg.webui = false; return true; }
  if (a == "--webui") { cfg.webui = true; return true; }
  if (a == "--no-mmap") { ov.use_mmap = false; if (is_serve_flag) cfg.use_mmap = false; return true; }
  if (a == "--mlock") { ov.use_mlock = true; if (is_serve_flag) cfg.use_mlock = true; return true; }
  if (a == "--strict-ram") { ov.strict_ram = true; if (is_serve_flag) cfg.strict_ram = true; return true; }
  if (a == "--allow-mmap-overflow") {
    ov.strict_ram = false;
    if (is_serve_flag) cfg.strict_ram = false;
    return true;
  }
  return false;
}

std::string extract_error(const std::string& body) {
  Json j;
  std::string err;
  if (Json::parse(body, j, err) && j["error"]["message"].is_string()) {
    return j["error"]["message"].as_string();
  }
  return body.empty() ? "unknown error" : body;
}

int run_serve(const Config& cfg, bool open_browser) {
  g_interrupted.store(false);
  ::signal(SIGINT, on_signal);
  ::signal(SIGTERM, on_signal);
#ifdef SIGPIPE
  ::signal(SIGPIPE, SIG_IGN);
#endif
#ifdef _WIN32
  g_serve_done.store(false);
  g_serve_active.store(true);
  ::SetConsoleCtrlHandler(win32_console_handler, TRUE);
#endif

  ApiServer server(cfg);
  std::atomic<bool> done{false};
  std::thread sig_watcher([&]() {
    while (!done.load()) {
      if (g_interrupted.load()) {
        std::cerr << "\n[simpler] Caught signal, shutting down...\n";
        server.stop();
        break;
      }
      sleep_ms(50);
    }
  });

  std::thread browser_thread;
  if (open_browser && cfg.webui) {
    browser_thread = std::thread([cfg, &done]() {
      for (int i = 0; i < 60 && !done.load() && !g_interrupted.load(); ++i) {
        if (daemon_alive(cfg)) {
          std::string url = "http://" + client_host(cfg) + ":" + std::to_string(cfg.port) + "/ui";
          std::cout << "\nOpening Simpler AI Web Studio at " << url << "\n"
                    << "Keep this window open while using Simpler AI. Close it or press Ctrl+C to stop.\n"
                    << std::flush;
#ifdef _WIN32
          ::ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
          return;
        }
        sleep_ms(100);
      }
    });
  }

  std::string err;
  bool ran = server.run(err);
  done.store(true);
  if (browser_thread.joinable()) browser_thread.join();
  sig_watcher.join();
#ifdef _WIN32
  g_serve_done.store(true);
  g_serve_active.store(false);
  ::SetConsoleCtrlHandler(win32_console_handler, FALSE);
#endif
  if (!ran) {
    std::cerr << "error: " << err << "\n";
    if (err.find("10048") != std::string::npos ||
        to_lower(err).find("address already in use") != std::string::npos ||
        to_lower(err).find("bind") != std::string::npos) {
      std::cerr << "Tip: port " << cfg.port
                << " may already be in use (for example by another Simpler AI or Ollama instance).\n"
                << "     Close it or run: simpler serve --port " << (cfg.port + 1) << "\n";
    }
    return 1;
  }
  return 0;
}

int cmd_serve(int argc, char** argv, Config& cfg) {
  LoadOverrides ov;
  bool serve_mode = true, ok = true;
  for (int i = 2; i < argc; ++i) {
    if (!parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok)) {
      std::cerr << "error: unknown flag '" << argv[i] << "'\n";
      return 2;
    }
    if (!ok) return 2;
  }
  return run_serve(cfg, false);
}

int cmd_pull(int argc, char** argv, Config& cfg) {
  std::string spec, custom_name, sha256;
  bool quiet = false;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--name") { if (!need_arg(i, argc, "--name")) return 2; custom_name = argv[++i]; }
    else if (a == "--sha256") { if (!need_arg(i, argc, "--sha256")) return 2; sha256 = argv[++i]; }
    else if (a == "--quiet" || a == "-q") quiet = true;
    else if (a == "--config") { if (!need_arg(i, argc, "--config")) return 2; ++i; }
    else if (starts_with(a, "-")) { std::cerr << "error: unknown flag '" << a << "'\n"; return 2; }
    else if (spec.empty()) spec = a;
    else { std::cerr << "error: unexpected argument '" << a << "'\n"; return 2; }
  }
  if (spec.empty()) {
    std::cerr << "usage: simpler pull <alias|hf:<org>/<repo>[:quant]|url|file.gguf> [--name <name>] [--sha256 <hex>]\n";
    return 2;
  }
  ModelRegistry reg(cfg);
  ModelEntry entry;
  std::string err;
  if (!reg.pull(spec, custom_name, sha256, quiet, entry, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }
  std::cout << "Pulled " << entry.name << " (" << format_bytes(entry.size_bytes)
            << ", " << entry.architecture << "/" << entry.quantization
            << ", sha256:" << entry.sha256.substr(0, 12) << ")\n";
  return 0;
}

int cmd_list(int argc, char** argv, Config& cfg) {
  bool as_json = false;
  for (int i = 2; i < argc; ++i) {
    if (std::string(argv[i]) == "--json") as_json = true;
  }
  ModelRegistry reg(cfg);
  auto models = reg.list();
  if (as_json) {
    Json arr = Json::array();
    for (const auto& m : models) arr.push_back(m.to_json());
    std::cout << arr.dump(2) << "\n";
    return 0;
  }
  if (models.empty()) {
    std::cout << "No models installed in " << reg.models_dir()
              << ".\nRun `simpler aliases` to browse or `simpler pull llama3.2:3b` to download one.\n";
    return 0;
  }
  std::cout << term::dim(pad_right("NAME", 24) + pad_right("ARCH", 12) + pad_right("QUANT", 10) +
                         pad_left("SIZE", 11) + "  " + pad_left("CTX", 8) + "  " +
                         pad_right("TEMPLATE", 10) + "PULLED") << "\n";
  for (const auto& m : models) {
    std::string tpl = m.has_chat_template ? term::green(pad_right("embedded", 10))
                                          : term::dim(pad_right("fallback", 10));
    std::cout << term::bold(pad_right(m.name, 24))
              << pad_right(m.architecture, 12)
              << pad_right(m.quantization, 10)
              << pad_left(format_bytes(m.size_bytes), 11) << "  "
              << pad_left(m.context_length > 0 ? std::to_string(m.context_length) : "-", 8) << "  "
              << tpl
              << term::dim(m.pulled_at) << "\n";
  }
  return 0;
}

int cmd_rm(int argc, char** argv, Config& cfg) {
  std::string name;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--config") { if (!need_arg(i, argc, "--config")) return 2; ++i; }
    else if (!starts_with(a, "-") && name.empty()) name = a;
  }
  if (name.empty()) {
    std::cerr << "usage: simpler rm <model>\n";
    return 2;
  }
  ModelRegistry reg(cfg);
  std::string err;
  if (!reg.remove(name, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }
  std::cout << "Removed " << name << "\n";
  return 0;
}

int cmd_ps(int argc, char** argv, Config& cfg) {
  bool as_json = false;
  LoadOverrides ov;
  bool serve_mode = false, ok = true;
  for (int i = 2; i < argc; ++i) {
    if (std::string(argv[i]) == "--json") as_json = true;
    else if (!parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok) || !ok) return 2;
  }
  HttpResponse resp = http_request(client_host(cfg), cfg.port, "GET", "/api/ps", "",
                                   "application/json", 3000);
  if (!resp.error.empty()) {
    if (as_json) std::cout << "{\"models\":[]}\n";
    else std::cout << "No running models (daemon not active on " << client_host(cfg) << ":" << cfg.port << ").\n";
    return 0;
  }
  if (as_json) {
    std::cout << resp.body << "\n";
    return 0;
  }
  Json j;
  std::string err;
  if (!Json::parse(resp.body, j, err) || j["models"].empty()) {
    std::cout << "No models currently loaded.\n";
    return 0;
  }
  std::cout << term::dim(pad_right("NAME", 20) + pad_left("PID", 8) + "  " +
                         pad_left("RSS", 11) + "  " + pad_left("BUDGET", 11) + "  " +
                         pad_left("CTX", 7) + "  " + pad_right("GPU", 9) +
                         pad_right("KV", 11) + pad_right("IDLE", 9) + "EXPIRES") << "\n";
  for (const auto& m : j["models"].as_array()) {
    const Json& p = m["plan"];
    std::string gpu = std::to_string(p["n_gpu_layers"].as_int()) + "/" +
                      std::to_string(p["n_layers"].as_int());
    std::string kv = p["kv_cache_k"].as_string() == p["kv_cache_v"].as_string()
                         ? p["kv_cache_k"].as_string()
                         : (p["kv_cache_k"].as_string() + "/" + p["kv_cache_v"].as_string());
    int64_t idle_sec = m["idle_sec"].as_int();
    std::string idle_s = (idle_sec <= 0) ? "0s" : format_duration_sec(idle_sec);
    int64_t ka = m["keep_alive_sec"].as_int();
    std::string exp = (ka <= 0) ? "never"
                                : (m["active_requests"].as_int() > 0
                                       ? "active"
                                       : (m["expires_in_sec"].as_int() <= 0
                                              ? "0s"
                                              : format_duration_sec(m["expires_in_sec"].as_int())));
    std::cout << term::bold(pad_right(m["name"].as_string(), 20))
              << pad_left(std::to_string(m["pid"].as_int()), 8) << "  "
              << pad_left(format_bytes(m["rss_bytes"].as_uint()), 11) << "  "
              << pad_left(format_bytes(p["ram_budget_bytes"].as_uint()), 11) << "  "
              << pad_left(std::to_string(p["n_ctx"].as_int()), 7) << "  "
              << pad_right(gpu, 9)
              << pad_right(kv, 11)
              << pad_right(idle_s, 9)
              << (exp == "active" ? term::green(exp) : exp) << "\n";
  }
  return 0;
}

int cmd_stop(int argc, char** argv, Config& cfg) {
  std::string model;
  bool stop_daemon = false;
  LoadOverrides ov;
  bool serve_mode = false, ok = true;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--daemon" || a == "--server") stop_daemon = true;
    else if (a == "--all") model.clear();
    else if (parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok)) { if (!ok) return 2; }
    else if (!starts_with(a, "-") && model.empty()) model = a;
    else { std::cerr << "error: unknown flag '" << a << "'\n"; return 2; }
  }
  if (!daemon_alive(cfg)) {
    std::cout << "Simpler AI daemon is not running.\n";
    return 0;
  }
  if (stop_daemon) {
    HttpResponse r = http_request(client_host(cfg), cfg.port, "POST", "/api/shutdown", "{}",
                                  "application/json", 5000);
    if (!r.error.empty()) { std::cerr << "error: " << r.error << "\n"; return 1; }
    std::cout << "Stopped Simpler AI daemon and unloaded active models.\n";
    return 0;
  }
  Json req = Json::object();
  if (!model.empty()) req["model"] = model;
  req["force"] = true;
  HttpResponse r = http_request(client_host(cfg), cfg.port, "POST", "/api/stop", req.dump(),
                                "application/json", 10000);
  if (!r.error.empty()) { std::cerr << "error: " << r.error << "\n"; return 1; }
  Json j;
  std::string err;
  if (Json::parse(r.body, j, err) && !j["unloaded"].as_string().empty()) {
    std::cout << "Unloaded " << j["unloaded"].as_string() << "\n";
  } else {
    std::cout << "No matching model was loaded.\n";
  }
  return 0;
}

int cmd_plan(int argc, char** argv, Config& cfg) {
  std::string spec;
  bool as_json = false;
  LoadOverrides ov;
  bool serve_mode = false, ok = true;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--json") as_json = true;
    else if (parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok)) { if (!ok) return 2; }
    else if (!starts_with(a, "-") && spec.empty()) spec = a;
    else { std::cerr << "error: unknown flag '" << a << "'\n"; return 2; }
  }
  if (spec.empty()) {
    std::cerr << "usage: simpler plan <model> [--max-ram 6GB] [--kv-cache q8_0] [--ctx 8192] [--json]\n";
    return 2;
  }
  ModelRegistry reg(cfg);
  std::string name, path;
  if (!reg.resolve_local(spec, name, path)) {
    std::cerr << "error: model '" << spec << "' not found locally. Pass a pulled model or .gguf path.\n";
    return 1;
  }
  GgufInfo gguf;
  std::string err;
  if (!read_gguf_info(path, gguf, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }
  HardwareInfo hw = detect_hardware();
  LoadPlan plan = compute_load_plan(gguf, name, hw, cfg, ov);
  if (as_json) {
    Json out = Json::object();
    out["model"] = name;
    out["path"] = path;
    out["gguf"] = gguf.to_json();
    out["hardware"] = hw.to_json();
    out["plan"] = plan.to_json();
    std::cout << out.dump(2) << "\n";
    return plan.ok ? 0 : 1;
  }
  std::cout << term::dim("Model:        ") << term::bold(name)
            << " (" << gguf.architecture << ", " << gguf.quantization
            << ", " << format_bytes(gguf.file_size) << ")\n"
            << term::dim("Hardware:     ") << hw.cpu_cores << " physical cores | RAM "
            << format_bytes(hw.ram_available) << " avail / " << format_bytes(hw.ram_total)
            << (hw.cgroup_limited ? " (cgroup)" : "") << "\n";
  if (!hw.gpus.empty()) {
    std::cout << term::dim("GPU VRAM:     ") << format_bytes(hw.free_vram()) << " free / "
              << format_bytes(hw.total_vram())
              << (hw.has_unified_memory() ? " (unified)" : "") << "\n";
  }
  if (!plan.ok) {
    std::cout << term::dim("Status:       ") << term::red("CANNOT FIT") << "\n"
              << term::dim("Reason:       ") << plan.error << "\n";
    return 1;
  }
  std::cout << term::dim("Status:       ")
            << (plan.mmap_oversubscribed ? term::yellow("OK (mmap overflow)") : term::green("OK")) << "\n"
            << term::dim("RAM Budget:   ") << term::meter(plan.est_ram_bytes, plan.ram_budget, 20) << "  "
            << format_bytes(plan.est_ram_bytes) << " est / "
            << format_bytes(plan.ram_budget) << " cap\n";
  if (plan.vram_budget > 0) {
    std::cout << term::dim("VRAM Budget:  ") << term::meter(plan.est_vram_bytes, plan.vram_budget, 20) << "  "
              << format_bytes(plan.est_vram_bytes) << " est / "
              << format_bytes(plan.vram_budget) << " cap\n";
  }
  std::cout << term::dim("Context:      ") << term::bold(std::to_string(plan.n_ctx))
            << " tokens (trained max: " << plan.n_ctx_train << ")\n"
            << term::dim("GPU Layers:   ") << plan.n_gpu_layers << " / " << plan.n_layers
            << (plan.n_gpu_layers > plan.n_layers ? " (full + output head)" : "") << "\n"
            << term::dim("KV Cache:     ") << "K=" << plan.kv_cache_k << " V=" << plan.kv_cache_v
            << " (" << format_bytes(plan.kv_cache_bytes) << ") | Flash Attn: " << plan.flash_attn << "\n"
            << term::dim("Buffers:      ") << "compute " << format_bytes(plan.compute_buffer_bytes)
            << " + overhead " << format_bytes(plan.runtime_overhead_bytes) << "\n"
            << term::dim("Memory Flags: ") << "mmap=" << (plan.use_mmap ? "on" : "off")
            << " mlock=" << (plan.use_mlock ? "on" : "off")
            << " strict=" << (plan.strict_ram ? "on" : "off")
            << " keep-alive=" << format_duration_sec(plan.keep_alive_sec) << "\n"
            << term::dim("Template:     ") << (plan.use_jinja ? "embedded (--jinja)"
                                                    : (plan.chat_template.empty() ? "default" : plan.chat_template)) << "\n"
            << term::dim("Sampling:     ") << plan.sampling.family
            << " (temp=" << plan.sampling.temperature
            << ", top_p=" << plan.sampling.top_p
            << ", top_k=" << plan.sampling.top_k
            << ", min_p=" << plan.sampling.min_p << ")\n";
  for (const auto& w : plan.warnings) std::cout << term::yellow("Warning:      ") << w << "\n";
  return 0;
}

int cmd_info(int argc, char** argv, Config& cfg) {
  bool as_json = false;
  LoadOverrides ov;
  bool serve_mode = false, ok = true;
  for (int i = 2; i < argc; ++i) {
    if (std::string(argv[i]) == "--json") as_json = true;
    else if (!parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok) || !ok) return 2;
  }
  HardwareInfo hw = detect_hardware();
  std::string backend = cfg.resolve_backend();
  bool alive = daemon_alive(cfg);
  if (as_json) {
    Json j = Json::object();
    j["version"] = kVersion;
    j["hardware"] = hw.to_json();
    j["config"] = cfg.to_json();
    j["daemon_running"] = alive;
    std::cout << j.dump(2) << "\n";
    return 0;
  }
  std::string url = "http://" + client_host(cfg) + ":" + std::to_string(cfg.port);
  std::cout << term::bold("Simpler AI") << "    v" << kVersion << "\n"
            << term::dim("Daemon:       ") << (alive ? term::green("● running") : term::dim("○ stopped"))
            << " (" << url << ")\n"
            << term::dim("Web Studio:   ") << (cfg.webui ? (url + "/ui") : "disabled (--no-webui)") << "\n"
            << term::dim("Backend:      ") << (backend.empty()
#ifdef _WIN32
                                                   ? term::yellow("NOT FOUND (run .\\install-backend.ps1)")
#else
                                                   ? term::yellow("NOT FOUND (run ./scripts/install-backend.sh)")
#endif
                                                   : backend) << "\n"
            << term::dim("Config:       ") << cfg.config_path << "\n"
            << term::dim("Models dir:   ") << cfg.models_dir << "\n"
            << term::dim("CPU cores:    ") << hw.cpu_cores << " physical\n"
            << term::dim("RAM:          ")
            << term::meter(hw.ram_total > hw.ram_available ? hw.ram_total - hw.ram_available : 0,
                           hw.ram_total, 20) << "  "
            << format_bytes(hw.ram_available) << " available / "
            << format_bytes(hw.ram_total) << " total"
            << (hw.cgroup_limited ? " (cgroup limit)" : "") << "\n";
  if (hw.gpus.empty()) {
    std::cout << term::dim("GPUs:         ") << "none detected (CPU inference)\n";
  } else {
    for (const auto& g : hw.gpus) {
      std::cout << term::dim("GPU:          ") << g.name << " [" << g.vendor << "] — "
                << format_bytes(g.free_vram) << " free / " << format_bytes(g.total_vram)
                << (g.unified ? " (unified)" : "") << "\n";
    }
  }
  return 0;
}

int cmd_ui(int argc, char** argv, Config& cfg) {
  bool no_open = false;
  LoadOverrides ov;
  bool serve_mode = false, ok = true;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--no-open") no_open = true;
    else if (!parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok) || !ok) return 2;
  }
  if (!cfg.webui) {
    std::cerr << "error: Web Studio is disabled in config/env (set server.webui: true)\n";
    return 1;
  }
  std::string err;
  if (!ensure_daemon_running(cfg, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }
  std::string url = "http://" + client_host(cfg) + ":" + std::to_string(cfg.port) + "/ui";
  std::cout << "Simpler AI Web Studio: " << term::cyan(url) << "\n";
  if (!no_open) {
#ifdef _WIN32
    ::ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    std::string opener = find_executable("open");
    if (opener.empty()) opener = find_executable("xdg-open");
    if (!opener.empty()) {
      pid_t pid = ::fork();
      if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
          ::dup2(devnull, STDIN_FILENO);
          ::dup2(devnull, STDOUT_FILENO);
          ::dup2(devnull, STDERR_FILENO);
          ::close(devnull);
        }
        ::execl(opener.c_str(), opener.c_str(), url.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
      }
    }
#endif
  }
  return 0;
}

int cmd_logs(int argc, char** argv, Config& cfg) {
  int lines = 80;
  bool daemon_log = false;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-n" || a == "--lines") {
      if (!need_arg(i, argc, a.c_str())) return 2;
      lines = std::max(1, std::atoi(argv[++i]));
    } else if (a == "--daemon") {
      daemon_log = true;
    } else if (a == "--config") {
      if (!need_arg(i, argc, "--config")) return 2;
      ++i;
    } else {
      std::cerr << "error: unknown flag '" << a << "'\n";
      return 2;
    }
  }
  std::string path = cfg.home_dir + (daemon_log ? "/daemon.log" : "/llama-server.log");
  std::string content = tail_file(path, static_cast<size_t>(lines));
  if (content.empty()) {
    std::cout << "No log entries yet (" << path << ").\n";
    return 0;
  }
  std::cout << content << "\n";
  return 0;
}

int cmd_aliases(const Config& cfg) {
  ModelRegistry reg(cfg);
  std::cout << pad_right("ALIAS", 18) << pad_left("SIZE", 9) << "  "
            << pad_right("DESCRIPTION", 38) << "REPOSITORY\n";
  for (const auto& a : reg.all_aliases()) {
    std::cout << pad_right(a.name, 18) << pad_left(a.approx_size, 9) << "  "
              << pad_right(a.description, 38) << a.repo << "\n";
  }
  std::cout << "\nYou can also pull any GGUF with `hf:<org>/<repo>[:quant]` or a direct Hugging Face URL.\n";
  return 0;
}

bool stream_chat_turn(const Config& cfg, const std::string& model, const Json& messages,
                      std::optional<double> temp, std::optional<double> top_p,
                      std::string& assistant_out) {
  assistant_out.clear();
  Json req = Json::object();
  req["model"] = model;
  req["messages"] = messages;
  req["stream"] = true;
  if (temp) req["temperature"] = *temp;
  if (top_p) req["top_p"] = *top_p;

  bool is_tty = simpler::is_tty(STDOUT_FILENO);
  bool in_thinking = false;
  int http_status = 0;
  std::string line_buf;
  std::string err_body;

  int64_t t0_ms = monotonic_ms();
  int64_t completion_tokens = 0;

  auto flush_line = [&](std::string line) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!starts_with(line, "data:")) return;
    std::string payload = trim(line.substr(5));
    if (payload.empty() || payload == "[DONE]") return;
    Json ev;
    std::string jerr;
    if (!Json::parse(payload, ev, jerr)) return;
    const Json& delta = ev["choices"].at(0)["delta"];
    if (ev["usage"]["completion_tokens"].is_number()) {
      completion_tokens = ev["usage"]["completion_tokens"].as_int();
    }
    std::string reasoning = delta["reasoning_content"].as_string();
    std::string content = delta["content"].as_string();
    if (!reasoning.empty()) {
      if (!in_thinking) {
        in_thinking = true;
        if (is_tty) std::cout << "\033[2m<think>\n";
        else std::cout << "<think>\n";
      }
      std::cout << reasoning << std::flush;
    }
    if (!content.empty()) {
      if (in_thinking) {
        in_thinking = false;
        if (is_tty) std::cout << "\n</think>\033[0m\n";
        else std::cout << "\n</think>\n";
      }
      assistant_out += content;
      std::cout << content << std::flush;
    }
  };

  std::string serr = http_post_stream(
      client_host(cfg), cfg.port, "/v1/chat/completions", req.dump(),
      [&](int st, const std::map<std::string, std::string>&) {
        http_status = st;
        return true;
      },
      [&](const char* data, size_t len) {
        if (g_interrupted.load()) return false;
        if (http_status != 200) {
          err_body.append(data, len);
          return true;
        }
        line_buf.append(data, len);
        size_t pos = 0;
        while (true) {
          size_t nl = line_buf.find('\n', pos);
          if (nl == std::string::npos) break;
          flush_line(line_buf.substr(pos, nl - pos));
          pos = nl + 1;
        }
        line_buf.erase(0, pos);
        return true;
      },
      5000, &g_interrupted);

  if (in_thinking) {
    if (is_tty) std::cout << "\n</think>\033[0m";
    else std::cout << "\n</think>";
  }
  if (!line_buf.empty() && http_status == 200) flush_line(line_buf);
  std::cout << "\n" << std::flush;

  if (!serr.empty()) {
    std::cerr << "error: " << serr << "\n";
    return false;
  }
  if (http_status != 200) {
    std::cerr << "error (" << http_status << "): " << extract_error(err_body) << "\n";
    return false;
  }
  if (is_tty) {
    double sec = static_cast<double>(std::max<int64_t>(1, monotonic_ms() - t0_ms)) / 1000.0;
    char buf[96];
    if (completion_tokens > 0) {
      std::snprintf(buf, sizeof(buf), "%.2fs · %lld tok · %.1f tok/s",
                    sec, static_cast<long long>(completion_tokens),
                    static_cast<double>(completion_tokens) / sec);
    } else {
      std::snprintf(buf, sizeof(buf), "%.2fs · %zu chars", sec, assistant_out.size());
    }
    std::cerr << term::dim(buf, STDERR_FILENO) << "\n";
  }
  return true;
}

int cmd_run(int argc, char** argv, Config& cfg) {
  std::string spec, prompt, system_prompt;
  std::optional<double> temp, top_p;
  bool no_pull = false;
  LoadOverrides ov;
  bool serve_mode = false, ok = true;

  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--system" || a == "-s") {
      if (!need_arg(i, argc, a.c_str())) return 2;
      system_prompt = argv[++i];
    } else if (a == "--temp" || a == "--temperature") {
      if (!need_arg(i, argc, a.c_str())) return 2;
      temp = std::atof(argv[++i]);
    } else if (a == "--top-p") {
      if (!need_arg(i, argc, "--top-p")) return 2;
      top_p = std::atof(argv[++i]);
    } else if (a == "--no-pull") {
      no_pull = true;
    } else if (parse_common_flag(i, argc, argv, cfg, ov, serve_mode, ok)) {
      if (!ok) return 2;
    } else if (starts_with(a, "-")) {
      std::cerr << "error: unknown flag '" << a << "'\n";
      return 2;
    } else if (spec.empty()) {
      spec = a;
    } else {
      if (!prompt.empty()) prompt += " ";
      prompt += a;
    }
  }
  if (spec.empty()) {
    std::cerr << "usage: simpler run <model> [prompt] [--max-ram 6GB] [--kv-cache q8_0]\n";
    return 2;
  }

  ModelRegistry reg(cfg);
  std::string name, path;
  if (!reg.resolve_local(spec, name, path)) {
    if (!no_pull && reg.is_pullable_spec(spec)) {
      std::cerr << "Model '" << spec << "' is not installed locally; pulling now...\n";
      ModelEntry entry;
      std::string perr;
      if (!reg.pull(spec, "", "", false, entry, perr)) {
        std::cerr << "error: " << perr << "\n";
        return 1;
      }
      name = entry.name;
      path = entry.path;
    } else {
      std::cerr << "error: model '" << spec << "' not found locally. Run `simpler pull "
                << spec << "` first.\n";
      return 1;
    }
  }

  std::string err;
  if (!ensure_daemon_running(cfg, err)) {
    std::cerr << "error: " << err << "\n";
    return 1;
  }

  // Explicitly load the model via /api/load so user gets immediate optimization feedback.
  Json load_req = Json::object();
  load_req["model"] = path;
  if (auto found = reg.find(spec)) load_req["model"] = found->name;
  load_req["options"] = ov.to_json();
  std::cerr << "Loading " << name << "...\n";
  HttpResponse lr = http_request(client_host(cfg), cfg.port, "POST", "/api/load", load_req.dump(),
                                 "application/json", 130000);
  if (!lr.error.empty()) { std::cerr << "error: " << lr.error << "\n"; return 1; }
  if (lr.status != 200) {
    std::cerr << "error: " << extract_error(lr.body) << "\n";
    return 1;
  }
  Json lres;
  if (Json::parse(lr.body, lres, err)) {
    const Json& m = lres["model"];
    const Json& p = m["plan"];
    std::string kv = p["kv_cache_k"].as_string() == p["kv_cache_v"].as_string()
                         ? p["kv_cache_k"].as_string()
                         : (p["kv_cache_k"].as_string() + "/" + p["kv_cache_v"].as_string());
    std::cerr << "Ready: " << m["name"].as_string()
              << " | ctx " << p["n_ctx"].as_int()
              << " | gpu " << p["n_gpu_layers"].as_int() << "/" << p["n_layers"].as_int()
              << " | kv " << kv
              << " | fa " << p["flash_attn"].as_string()
              << " | est RAM " << format_bytes(p["est_ram_bytes"].as_uint())
              << " / " << format_bytes(p["ram_budget_bytes"].as_uint())
              << " | keep-alive " << format_duration_sec(m["keep_alive_sec"].as_int()) << "\n";
    for (const auto& w : p["warnings"].as_array()) {
      std::cerr << "  note: " << w.as_string() << "\n";
    }
    name = m["name"].as_string();
  }

  Json messages = Json::array();
  if (!system_prompt.empty()) {
    Json sys = Json::object();
    sys["role"] = "system";
    sys["content"] = system_prompt;
    messages.push_back(std::move(sys));
  }

  // Read piped stdin as one-shot prompt when stdin is not a terminal.
  if (prompt.empty() && !simpler::is_tty(STDIN_FILENO)) {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    prompt = trim(ss.str());
    if (prompt.empty()) return 0;
  }

  ::signal(SIGINT, on_signal);
#ifdef SIGPIPE
  ::signal(SIGPIPE, SIG_IGN);
#endif

  if (!prompt.empty()) {
    Json um = Json::object();
    um["role"] = "user";
    um["content"] = prompt;
    messages.push_back(std::move(um));
    std::string reply;
    return stream_chat_turn(cfg, load_req["model"].as_string(), messages, temp, top_p, reply) ? 0 : 1;
  }

  // Interactive REPL.
  std::cerr << "Type a message, or /help for commands (/bye to exit).\n\n";
  std::string line;
  while (true) {
    g_interrupted.store(false);
    std::cout << (term::color_enabled() ? term::cyan("› ") : ">>> ") << std::flush;
    if (!std::getline(std::cin, line)) {
      if (g_interrupted.load()) {
        std::cin.clear();
        std::cout << "\n";
        continue;
      }
      break;
    }
    std::string trimmed = trim(line);
    if (trimmed.empty()) continue;
    if (trimmed == "/bye" || trimmed == "/exit" || trimmed == "/quit") break;
    if (trimmed == "/help") {
      std::cout << "  /clear            Clear conversation history\n"
                << "  /system <text>    Set system prompt\n"
                << "  /set temp <val>   Override sampling temperature\n"
                << "  /set top-p <val>  Override top-p\n"
                << "  /status           Show active model memory status\n"
                << "  /bye              Exit (model stays warm until keep-alive expires)\n";
      continue;
    }
    if (trimmed == "/clear") {
      messages = Json::array();
      if (!system_prompt.empty()) {
        Json sys = Json::object();
        sys["role"] = "system";
        sys["content"] = system_prompt;
        messages.push_back(std::move(sys));
      }
      std::cout << "Conversation cleared.\n";
      continue;
    }
    if (starts_with(trimmed, "/system ")) {
      system_prompt = trim(trimmed.substr(8));
      Json next = Json::array();
      Json sys = Json::object();
      sys["role"] = "system";
      sys["content"] = system_prompt;
      next.push_back(std::move(sys));
      for (const auto& m : messages.as_array()) {
        if (m["role"].as_string() != "system") next.push_back(m);
      }
      messages = std::move(next);
      std::cout << "System prompt updated.\n";
      continue;
    }
    if (starts_with(trimmed, "/set temp ")) {
      temp = std::atof(trimmed.substr(10).c_str());
      std::cout << "temperature = " << *temp << "\n";
      continue;
    }
    if (starts_with(trimmed, "/set top-p ")) {
      top_p = std::atof(trimmed.substr(11).c_str());
      std::cout << "top_p = " << *top_p << "\n";
      continue;
    }
    if (trimmed == "/status") {
      char* fake[] = {argv[0], const_cast<char*>("ps")};
      cmd_ps(2, fake, cfg);
      continue;
    }

    Json um = Json::object();
    um["role"] = "user";
    um["content"] = line;
    messages.push_back(std::move(um));
    std::string reply;
    if (stream_chat_turn(cfg, load_req["model"].as_string(), messages, temp, top_p, reply) &&
        !reply.empty()) {
      Json am = Json::object();
      am["role"] = "assistant";
      am["content"] = reply;
      messages.push_back(std::move(am));
    }
  }
  return 0;
}

int run_main(int argc, char** argv, bool own_console) {
  if (argc < 2) {
#ifdef _WIN32
    if (own_console) {
      std::string title = std::string("Simpler AI v") + kVersion;
      ::SetConsoleTitleA(title.c_str());
      Config cfg;
      std::string err;
      if (!Config::load("", cfg, err)) {
        std::cerr << "error: " << err << "\n";
        return 2;
      }
      std::string url = "http://" + client_host(cfg) + ":" + std::to_string(cfg.port) + "/ui";
      if (daemon_alive(cfg)) {
        std::cout << "Simpler AI v" << kVersion << " is already running at " << url << "\n"
                  << "Opening it in your browser...\n" << std::flush;
        ::ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        wait_before_close();
        return 0;
      }
      std::cout << "Starting Simpler AI v" << kVersion << "...\n";
      if (cfg.resolve_backend().empty()) {
        std::cout << "Note: llama-server.exe was not found yet. You can still open Web Studio now;\n"
                  << "      to run local models, run .\\install-backend.ps1 in PowerShell\n"
                  << "      (or place llama-server.exe in the same folder as simpler.exe).\n\n";
      }
      return run_serve(cfg, true);
    }
#else
    (void)own_console;
#endif
    print_usage();
    return 0;
  }
  (void)own_console;
  std::string cmd = argv[1];
  if (cmd == "help" || cmd == "-h" || cmd == "--help") {
    print_usage();
    return 0;
  }
  if (cmd == "version" || cmd == "-v" || cmd == "--version") {
    std::cout << "simpler " << kVersion << "\n";
    return 0;
  }

  // Pre-scan for --config before loading defaults/YAML/env.
  std::string explicit_cfg;
  for (int i = 2; i < argc - 1; ++i) {
    if (std::string(argv[i]) == "--config") {
      explicit_cfg = argv[i + 1];
      break;
    }
  }

  Config cfg;
  std::string err;
  if (!Config::load(explicit_cfg, cfg, err)) {
    std::cerr << "error: " << err << "\n";
    return 2;
  }

  if (cmd == "serve") return cmd_serve(argc, argv, cfg);
  if (cmd == "ui") return cmd_ui(argc, argv, cfg);
  if (cmd == "run") return cmd_run(argc, argv, cfg);
  if (cmd == "pull") return cmd_pull(argc, argv, cfg);
  if (cmd == "list" || cmd == "ls") return cmd_list(argc, argv, cfg);
  if (cmd == "rm" || cmd == "remove") return cmd_rm(argc, argv, cfg);
  if (cmd == "ps") return cmd_ps(argc, argv, cfg);
  if (cmd == "stop") return cmd_stop(argc, argv, cfg);
  if (cmd == "plan") return cmd_plan(argc, argv, cfg);
  if (cmd == "logs") return cmd_logs(argc, argv, cfg);
  if (cmd == "info") return cmd_info(argc, argv, cfg);
  if (cmd == "aliases") return cmd_aliases(cfg);

  std::cerr << "error: unknown command '" << cmd << "'. Run `simpler --help`.\n";
  return 2;
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  ::SetUnhandledExceptionFilter(win32_unhandled_exception);
  bool own_console = launched_in_own_console();
#else
  bool own_console = false;
#endif
  int rc = 0;
  try {
    init_platform();
    rc = run_main(argc, argv, own_console);
  } catch (const std::exception& e) {
    std::string msg = std::string("\n[simpler] Fatal error: ") + e.what() + "\n";
    std::cerr << msg;
#ifdef _WIN32
    write_crash_log_win32(msg.data(), msg.size());
    std::cerr << "[simpler] Crash details saved to %USERPROFILE%\\.simpler-ai\\crash.log\n";
#endif
    rc = 1;
  } catch (...) {
    const char msg[] = "\n[simpler] Fatal error: unknown unhandled exception\n";
    std::cerr << msg;
#ifdef _WIN32
    write_crash_log_win32(msg, sizeof(msg) - 1);
    std::cerr << "[simpler] Crash details saved to %USERPROFILE%\\.simpler-ai\\crash.log\n";
#endif
    rc = 1;
  }
#ifdef _WIN32
  if (own_console && rc != 0) {
    wait_before_close();
  }
#endif
  return rc;
}
