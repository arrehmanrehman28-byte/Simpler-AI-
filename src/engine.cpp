#include "simpler/engine.hpp"
#include "simpler/gguf.hpp"
#include "simpler/hardware.hpp"
#include "simpler/http.hpp"
#include "simpler/util.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>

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
#include <psapi.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace simpler {

Json RunningModel::to_json() const {
  int64_t now = unix_now_sec();
  int64_t idle = std::max<int64_t>(0, now - last_used_unix);
  int64_t expires_in = 0;
  if (keep_alive_sec > 0) {
    expires_in = (active_requests > 0) ? keep_alive_sec
                                       : std::max<int64_t>(0, keep_alive_sec - idle);
  }
  Json j = Json::object();
  j["name"] = name;
  j["model_path"] = model_path;
  j["pid"] = static_cast<int64_t>(pid);
  j["port"] = static_cast<int>(port);
  j["loaded_at"] = loaded_at_unix;
  j["last_used"] = last_used_unix;
  j["idle_sec"] = idle;
  j["keep_alive_sec"] = keep_alive_sec;
  j["expires_in_sec"] = expires_in;
  j["rss_bytes"] = static_cast<int64_t>(rss_bytes);
  j["active_requests"] = active_requests;
  j["log_path"] = log_path;
  j["plan"] = plan.to_json();
  return j;
}

ModelLease::ModelLease(Engine* engine, ProcessId pid, uint16_t port, LoadPlan plan, std::string name)
    : engine_(engine), pid_(pid), port_(port), plan_(std::move(plan)), name_(std::move(name)) {}

ModelLease::~ModelLease() {
  release();
}

ModelLease::ModelLease(ModelLease&& other) noexcept
    : engine_(other.engine_), pid_(other.pid_), port_(other.port_),
      plan_(std::move(other.plan_)), name_(std::move(other.name_)) {
  other.engine_ = nullptr;
}

ModelLease& ModelLease::operator=(ModelLease&& other) noexcept {
  if (this != &other) {
    release();
    engine_ = other.engine_;
    pid_ = other.pid_;
    port_ = other.port_;
    plan_ = std::move(other.plan_);
    name_ = std::move(other.name_);
    other.engine_ = nullptr;
  }
  return *this;
}

void ModelLease::release() {
  if (engine_) {
    engine_->release_lease(pid_);
    engine_ = nullptr;
  }
}

uint64_t Engine::read_process_rss(ProcessId pid) {
  if (pid <= 0) return 0;
#ifdef _WIN32
  HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE,
                           static_cast<DWORD>(pid));
  if (!h) {
    h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  }
  if (!h) return 0;
  PROCESS_MEMORY_COUNTERS pmc{};
  pmc.cb = sizeof(pmc);
  uint64_t rss = 0;
  if (::GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) {
    rss = static_cast<uint64_t>(pmc.WorkingSetSize);
  }
  ::CloseHandle(h);
  return rss;
#elif defined(__APPLE__)
  std::string out;
  if (run_command_capture({"ps", "-o", "rss=", "-p", std::to_string(pid)}, out, 500) == 0) {
    unsigned long long kb = std::strtoull(trim(out).c_str(), nullptr, 10);
    return static_cast<uint64_t>(kb) * kKiB;
  }
  return 0;
#else
  std::ifstream f("/proc/" + std::to_string(pid) + "/status");
  std::string line;
  while (std::getline(f, line)) {
    if (starts_with(line, "VmRSS:")) {
      unsigned long long kb = std::strtoull(trim(line.substr(6)).c_str(), nullptr, 10);
      return static_cast<uint64_t>(kb) * kKiB;
    }
  }
  return 0;
#endif
}

Engine::Engine(const Config& cfg) : cfg_(cfg) {}

Engine::~Engine() {
  shutdown();
}

void Engine::start_watchdog() {
  std::lock_guard<std::mutex> lk(mu_);
  if (watchdog_.joinable()) return;
  stopping_ = false;
  watchdog_ = std::thread(&Engine::watchdog_loop, this);
}

void Engine::shutdown() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stopping_) return;
    stopping_ = true;
    cv_.notify_all();
  }
  if (watchdog_.joinable()) watchdog_.join();
  std::lock_guard<std::mutex> lk(mu_);
  stop_locked();
}

void Engine::release_lease(ProcessId pid) {
  std::lock_guard<std::mutex> lk(mu_);
  if (running_ && running_->pid == pid) {
    if (running_->active_requests > 0) --running_->active_requests;
    running_->last_used_unix = unix_now_sec();
    if (running_->active_requests == 0) cv_.notify_all();
  }
}

bool Engine::is_running_exited_locked() const {
  if (!running_) return true;
#ifdef _WIN32
  if (!win_proc_) return true;
  return ::WaitForSingleObject(static_cast<HANDLE>(win_proc_), 0) == WAIT_OBJECT_0;
#else
  int st = 0;
  return ::waitpid(static_cast<pid_t>(running_->pid), &st, WNOHANG) ==
         static_cast<pid_t>(running_->pid);
#endif
}

std::string Engine::stop_locked() {
  over_budget_strikes_ = 0;
  if (!running_) return "";
  std::string name = running_->name;
  ProcessId pid = running_->pid;
  running_.reset();
#ifdef _WIN32
  HANDLE job = static_cast<HANDLE>(win_job_);
  HANDLE proc = static_cast<HANDLE>(win_proc_);
  win_job_ = nullptr;
  win_proc_ = nullptr;
  // Terminate the entire Job Object so llama-server and any child processes free RAM/VRAM immediately.
  if (job) {
    ::TerminateJobObject(job, 0);
    ::CloseHandle(job);
  } else if (proc) {
    ::TerminateProcess(proc, 0);
  }
  if (proc) {
    ::WaitForSingleObject(proc, 5000);
    ::CloseHandle(proc);
  }
  (void)pid;
  return name;
#else
  if (pid <= 0) return name;
  pid_t ppid = static_cast<pid_t>(pid);

  // Kill the entire process group so llama-server returns 100% of RAM & VRAM immediately.
  ::kill(-ppid, SIGTERM);
  bool exited = false;
  for (int i = 0; i < 50; ++i) {
    int st = 0;
    pid_t r = ::waitpid(ppid, &st, WNOHANG);
    if (r == ppid || (r < 0 && errno == ECHILD)) {
      exited = true;
      break;
    }
    sleep_ms(100);
  }
  if (!exited) {
    ::kill(-ppid, SIGKILL);
    int st = 0;
    while (::waitpid(ppid, &st, 0) < 0 && errno == EINTR) {}
  }
  return name;
#endif
}

std::string Engine::stop_model(const std::string& model_filter, bool force) {
  std::unique_lock<std::mutex> lk(mu_);
  cv_.wait(lk, [&] { return !loading_ || stopping_; });
  if (!running_) return "";
  if (!model_filter.empty() && to_lower(running_->name) != to_lower(model_filter)) {
    return "";
  }
  if (!force && running_->active_requests > 0) {
    return "";
  }
  std::string unloaded = stop_locked();
  if (!unloaded.empty()) {
    std::cerr << "[simpler] Unloaded model '" << unloaded << "'\n";
  }
  cv_.notify_all();
  return unloaded;
}

std::optional<RunningModel> Engine::status() const {
  std::lock_guard<std::mutex> lk(mu_);
  if (!running_) return std::nullopt;
  RunningModel snap = *running_;
  snap.rss_bytes = read_process_rss(snap.pid);
  return snap;
}

bool Engine::spawn_and_wait(const std::string& name,
                            const std::string& model_path,
                            const LoadPlan& plan,
                            RunningModel& out_running,
#ifdef _WIN32
                            void*& out_proc,
                            void*& out_job,
#endif
                            std::string& out_err) {
  std::string backend = cfg_.resolve_backend();
  if (backend.empty()) {
#ifdef _WIN32
    out_err = "llama-server.exe backend not found. Run .\\scripts\\install-backend.ps1, "
              "place llama-server.exe next to simpler.exe or in %USERPROFILE%\\.simpler-ai\\bin, "
              "or set SIMPLER_BACKEND / inference.backend_path.";
#else
    out_err = "llama-server backend not found. Install llama.cpp (e.g. `brew install llama.cpp` "
              "or `./scripts/install-backend.sh`) or set SIMPLER_BACKEND / inference.backend_path.";
#endif
    return false;
  }

  uint16_t port = pick_free_loopback_port();
  if (port == 0) {
    out_err = "failed to allocate ephemeral loopback port for llama-server";
    return false;
  }

  std::string derr;
  ensure_dir(cfg_.home_dir, derr);
  std::string log_path = cfg_.home_dir + "/llama-server.log";
  std::vector<std::string> args =
      plan.to_llama_args(model_path, "127.0.0.1", port, name, cfg_.extra_args);

#ifdef _WIN32
  out_proc = nullptr;
  out_job = nullptr;
  std::vector<std::string> argv;
  argv.reserve(args.size() + 1);
  argv.push_back(backend);
  argv.insert(argv.end(), args.begin(), args.end());

  HANDLE nul_in = static_cast<HANDLE>(win32_open_inherit_file("NUL", false, false));
  HANDLE log_h = static_cast<HANDLE>(win32_open_inherit_file(log_path, true, false));

  HANDLE job = ::CreateJobObjectA(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
  }

  void* proc_v = nullptr;
  void* thread_v = nullptr;
  unsigned long child_pid = 0, werr = 0;
  bool ok = win32_spawn_process(argv, nul_in, log_h, log_h,
                                CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                proc_v, thread_v, child_pid, werr);
  if (nul_in) ::CloseHandle(nul_in);
  if (log_h) ::CloseHandle(log_h);
  if (!ok) {
    if (job) ::CloseHandle(job);
    out_err = "CreateProcess failed while starting llama-server (error " +
              std::to_string(werr) + ")";
    return false;
  }
  HANDLE h_proc = static_cast<HANDLE>(proc_v);
  HANDLE h_thread = static_cast<HANDLE>(thread_v);
  if (job) ::AssignProcessToJobObject(job, h_proc);
  ::ResumeThread(h_thread);
  ::CloseHandle(h_thread);

  auto kill_child = [&]() {
    if (job) { ::TerminateJobObject(job, 1); ::CloseHandle(job); job = nullptr; }
    else { ::TerminateProcess(h_proc, 1); }
    ::WaitForSingleObject(h_proc, 3000);
    ::CloseHandle(h_proc);
  };

  ProcessId pid = static_cast<ProcessId>(child_pid);
  const int64_t deadline = monotonic_ms() + 120000;
  while (monotonic_ms() < deadline) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (stopping_) {
        kill_child();
        out_err = "server is shutting down";
        return false;
      }
    }
    if (::WaitForSingleObject(h_proc, 0) == WAIT_OBJECT_0) {
      DWORD code = 0;
      ::GetExitCodeProcess(h_proc, &code);
      if (job) ::CloseHandle(job);
      ::CloseHandle(h_proc);
      std::string tail = tail_file(log_path, 12);
      out_err = "llama-server exited prematurely (code " + std::to_string(code) + ")";
      if (!tail.empty()) out_err += ":\n" + tail;
      return false;
    }

    HttpResponse resp = http_request("127.0.0.1", port, "GET", "/health", "", "application/json", 500);
    if (resp.error.empty() && resp.status == 200) {
      out_running.name = name;
      out_running.model_path = model_path;
      out_running.pid = pid;
      out_running.port = port;
      out_running.plan = plan;
      out_running.loaded_at_unix = unix_now_sec();
      out_running.last_used_unix = out_running.loaded_at_unix;
      out_running.keep_alive_sec = plan.keep_alive_sec;
      out_running.rss_bytes = read_process_rss(pid);
      out_running.active_requests = 0;
      out_running.log_path = log_path;
      out_proc = static_cast<void*>(h_proc);
      out_job = static_cast<void*>(job);
      return true;
    }
    sleep_ms(100);
  }

  kill_child();
  out_err = "timed out waiting for llama-server to become ready; see " + log_path;
  return false;
#else
  pid_t pid = ::fork();
  if (pid < 0) {
    out_err = "fork() failed while starting llama-server: " + std::string(std::strerror(errno));
    return false;
  }
  if (pid == 0) {
    ::setsid();
    int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    int logfd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (logfd >= 0) {
      ::dup2(logfd, STDOUT_FILENO);
      ::dup2(logfd, STDERR_FILENO);
      ::close(logfd);
    }
    std::vector<char*> cargs;
    cargs.reserve(args.size() + 2);
    cargs.push_back(backend.data());
    for (auto& a : args) cargs.push_back(a.data());
    cargs.push_back(nullptr);
    ::execvp(backend.c_str(), cargs.data());
    std::perror("execvp(llama-server)");
    ::_exit(127);
  }

  // Wait up to 120 seconds for llama-server /health to return HTTP 200.
  const int64_t deadline = monotonic_ms() + 120000;
  while (monotonic_ms() < deadline) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (stopping_) {
        ::kill(-pid, SIGKILL);
        int st = 0;
        ::waitpid(pid, &st, 0);
        out_err = "server is shutting down";
        return false;
      }
    }
    int st = 0;
    pid_t r = ::waitpid(pid, &st, WNOHANG);
    if (r == pid) {
      std::string tail = tail_file(log_path, 12);
      out_err = "llama-server exited prematurely";
      if (WIFEXITED(st)) out_err += " (code " + std::to_string(WEXITSTATUS(st)) + ")";
      else if (WIFSIGNALED(st)) out_err += " (signal " + std::to_string(WTERMSIG(st)) + ")";
      if (!tail.empty()) out_err += ":\n" + tail;
      return false;
    }

    HttpResponse resp = http_request("127.0.0.1", port, "GET", "/health", "", "application/json", 500);
    if (resp.error.empty() && resp.status == 200) {
      out_running.name = name;
      out_running.model_path = model_path;
      out_running.pid = static_cast<ProcessId>(pid);
      out_running.port = port;
      out_running.plan = plan;
      out_running.loaded_at_unix = unix_now_sec();
      out_running.last_used_unix = out_running.loaded_at_unix;
      out_running.keep_alive_sec = plan.keep_alive_sec;
      out_running.rss_bytes = read_process_rss(static_cast<ProcessId>(pid));
      out_running.active_requests = 0;
      out_running.log_path = log_path;
      return true;
    }
    sleep_ms(100);
  }

  ::kill(-pid, SIGKILL);
  int st = 0;
  ::waitpid(pid, &st, 0);
  out_err = "timed out waiting for llama-server to become ready; see " + log_path;
  return false;
#endif
}

bool Engine::acquire(const std::string& name,
                     const std::string& model_path,
                     const LoadOverrides& overrides,
                     bool force_reload,
                     ModelLease& out_lease,
                     int& out_http_status,
                     std::string& out_err) {
  std::unique_lock<std::mutex> lk(mu_);
  cv_.wait(lk, [&] { return !loading_ || stopping_; });
  if (stopping_) {
    out_http_status = 503;
    out_err = "server is shutting down";
    return false;
  }

  // Reap if child died unexpectedly (do not kill an already-reaped PID).
  if (running_ && is_running_exited_locked()) {
    std::cerr << "[simpler] Detected exited backend for '" << running_->name << "'\n";
#ifdef _WIN32
    if (win_job_) { ::TerminateJobObject(static_cast<HANDLE>(win_job_), 0); ::CloseHandle(static_cast<HANDLE>(win_job_)); win_job_ = nullptr; }
    if (win_proc_) { ::CloseHandle(static_cast<HANDLE>(win_proc_)); win_proc_ = nullptr; }
#endif
    running_.reset();
    over_budget_strikes_ = 0;
  }

  if (running_ && running_->model_path == model_path &&
      !force_reload && !overrides.has_runtime_change()) {
    if (overrides.keep_alive_sec) running_->keep_alive_sec = *overrides.keep_alive_sec;
    running_->active_requests += 1;
    running_->last_used_unix = unix_now_sec();
    out_lease = ModelLease(this, running_->pid, running_->port, running_->plan, running_->name);
    out_http_status = 200;
    return true;
  }

  // Acquire exclusive loading gate and wait for any active requests on the old model.
  loading_ = true;
  auto finish_loading = [&] {
    loading_ = false;
    cv_.notify_all();
  };

  if (running_ && running_->active_requests > 0) {
    cv_.wait(lk, [&] { return !running_ || running_->active_requests == 0 || stopping_; });
    if (stopping_) {
      finish_loading();
      out_http_status = 503;
      out_err = "server is shutting down";
      return false;
    }
  }

  // Avoid pointless reload if the same model is already running with an equivalent effective plan.
  if (running_ && running_->model_path == model_path && !force_reload) {
    uint64_t cur_rss = read_process_rss(running_->pid);
    LoadPlan cur_plan = running_->plan;
    lk.unlock();
    GgufInfo probe_gguf;
    std::string perr;
    bool same = false;
    if (read_gguf_info(model_path, probe_gguf, perr)) {
      HardwareInfo hw = detect_hardware();
      hw.ram_available = std::min(hw.ram_total, hw.ram_available + cur_rss);
      LoadPlan next = compute_load_plan(probe_gguf, name, hw, cfg_, overrides);
      uint64_t bud_diff = (next.ram_budget > cur_plan.ram_budget)
                              ? (next.ram_budget - cur_plan.ram_budget)
                              : (cur_plan.ram_budget - next.ram_budget);
      same = next.ok &&
             next.n_ctx == cur_plan.n_ctx &&
             next.n_gpu_layers == cur_plan.n_gpu_layers &&
             next.kv_cache_k == cur_plan.kv_cache_k &&
             next.kv_cache_v == cur_plan.kv_cache_v &&
             next.flash_attn == cur_plan.flash_attn &&
             next.threads == cur_plan.threads &&
             next.parallel == cur_plan.parallel &&
             next.use_mmap == cur_plan.use_mmap &&
             next.use_mlock == cur_plan.use_mlock &&
             next.strict_ram == cur_plan.strict_ram &&
             bud_diff <= 64 * kMiB;
    }
    lk.lock();
    if (same && !stopping_ && running_ && running_->model_path == model_path) {
      if (overrides.keep_alive_sec) running_->keep_alive_sec = *overrides.keep_alive_sec;
      running_->active_requests += 1;
      running_->last_used_unix = unix_now_sec();
      out_lease = ModelLease(this, running_->pid, running_->port, running_->plan, running_->name);
      out_http_status = 200;
      finish_loading();
      return true;
    }
  }

  // Unload old model BEFORE probing free RAM/VRAM so the new model gets the full reclaimed budget.
  if (running_) {
    std::string prev = stop_locked();
    std::cerr << "[simpler] Unloaded '" << prev << "' before loading '" << name << "'\n";
  }
  lk.unlock();

  GgufInfo gguf;
  if (!read_gguf_info(model_path, gguf, out_err)) {
    lk.lock();
    finish_loading();
    out_http_status = 400;
    return false;
  }
  HardwareInfo hw = detect_hardware();
  LoadPlan plan = compute_load_plan(gguf, name, hw, cfg_, overrides);
  if (!plan.ok) {
    lk.lock();
    finish_loading();
    out_http_status = 400;
    out_err = plan.error;
    return false;
  }

  std::cerr << "[simpler] Loading '" << name << "' | ctx=" << plan.n_ctx
            << " | ngl=" << plan.n_gpu_layers << "/" << plan.n_layers
            << " | kv=" << plan.kv_cache_k << "/" << plan.kv_cache_v
            << " | fa=" << plan.flash_attn
            << " | est_ram=" << format_bytes(plan.est_ram_bytes)
            << "/" << format_bytes(plan.ram_budget)
            << " | keep_alive=" << format_duration_sec(plan.keep_alive_sec) << "\n";
  for (const auto& w : plan.warnings) {
    std::cerr << "[simpler] warning: " << w << "\n";
  }

  RunningModel started;
#ifdef _WIN32
  void* started_proc = nullptr;
  void* started_job = nullptr;
  bool ok = spawn_and_wait(name, model_path, plan, started, started_proc, started_job, out_err);
#else
  bool ok = spawn_and_wait(name, model_path, plan, started, out_err);
#endif

  lk.lock();
  if (!ok || stopping_) {
    if (ok && started.pid > 0) {
#ifdef _WIN32
      if (started_job) { ::TerminateJobObject(static_cast<HANDLE>(started_job), 1); ::CloseHandle(static_cast<HANDLE>(started_job)); }
      else if (started_proc) { ::TerminateProcess(static_cast<HANDLE>(started_proc), 1); }
      if (started_proc) { ::WaitForSingleObject(static_cast<HANDLE>(started_proc), 3000); ::CloseHandle(static_cast<HANDLE>(started_proc)); }
#else
      pid_t ppid = static_cast<pid_t>(started.pid);
      ::kill(-ppid, SIGKILL);
      int st = 0;
      ::waitpid(ppid, &st, 0);
#endif
      out_err = "server is shutting down";
    }
    finish_loading();
    out_http_status = 500;
    return false;
  }

  started.active_requests = 1;
  running_ = std::move(started);
#ifdef _WIN32
  win_proc_ = started_proc;
  win_job_ = started_job;
#endif
  over_budget_strikes_ = 0;
  out_lease = ModelLease(this, running_->pid, running_->port, running_->plan, running_->name);
  out_http_status = 200;
  finish_loading();
  return true;
}

bool Engine::load(const std::string& name,
                  const std::string& model_path,
                  const LoadOverrides& overrides,
                  bool force_reload,
                  RunningModel& out_info,
                  int& out_http_status,
                  std::string& out_err) {
  ModelLease lease;
  if (!acquire(name, model_path, overrides, force_reload, lease, out_http_status, out_err)) {
    return false;
  }
  lease.release();
  if (auto st = status()) out_info = *st;
  return true;
}

void Engine::watchdog_loop() {
  std::unique_lock<std::mutex> lk(mu_);
  while (!stopping_) {
    cv_.wait_for(lk, std::chrono::seconds(1), [&] { return stopping_; });
    if (stopping_) break;
    if (!running_ || loading_) continue;

    if (is_running_exited_locked()) {
      std::cerr << "[simpler] Backend process for '" << running_->name << "' exited unexpectedly\n";
#ifdef _WIN32
      if (win_job_) { ::TerminateJobObject(static_cast<HANDLE>(win_job_), 0); ::CloseHandle(static_cast<HANDLE>(win_job_)); win_job_ = nullptr; }
      if (win_proc_) { ::CloseHandle(static_cast<HANDLE>(win_proc_)); win_proc_ = nullptr; }
#endif
      running_.reset();
      over_budget_strikes_ = 0;
      continue;
    }

    int64_t now = unix_now_sec();
    if (running_->active_requests == 0 && running_->keep_alive_sec > 0 &&
        (now - running_->last_used_unix) >= running_->keep_alive_sec) {
      std::string name = running_->name;
      int64_t idle = now - running_->last_used_unix;
      stop_locked();
      std::cerr << "[simpler] Auto-unloaded idle model '" << name
                << "' after " << format_duration_sec(idle) << "\n";
      continue;
    }

    // Live RSS watchdog (without setting RLIMIT_AS, which breaks mmap of large GGUF files).
    uint64_t rss = read_process_rss(running_->pid);
    running_->rss_bytes = rss;
    if (running_->plan.strict_ram && running_->plan.ram_budget > 0 && rss > 0) {
      uint64_t soft_cap = (running_->plan.ram_budget * 108) / 100;
      uint64_t hard_cap = (running_->plan.ram_budget * 120) / 100;
      if (rss > hard_cap) {
        std::string name = running_->name;
        uint64_t bud = running_->plan.ram_budget;
        stop_locked();
        std::cerr << "[simpler] RSS watchdog unloaded '" << name << "' ("
                  << format_bytes(rss) << " exceeded 120% of " << format_bytes(bud) << " limit)\n";
      } else if (rss > soft_cap) {
        ++over_budget_strikes_;
        if (over_budget_strikes_ >= 5 && running_->active_requests == 0) {
          std::string name = running_->name;
          uint64_t bud = running_->plan.ram_budget;
          stop_locked();
          std::cerr << "[simpler] RSS watchdog unloaded idle '" << name << "' ("
                    << format_bytes(rss) << " stayed above " << format_bytes(bud) << " limit)\n";
        }
      } else {
        over_budget_strikes_ = 0;
      }
    }
  }
}

} // namespace simpler
