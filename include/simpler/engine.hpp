#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "simpler/config.hpp"
#include "simpler/optimizer.hpp"
#include "simpler/platform.hpp"

namespace simpler {

struct RunningModel {
  std::string name;
  std::string model_path;
  ProcessId pid = -1;
  uint16_t port = 0;
  LoadPlan plan;
  int64_t loaded_at_unix = 0;
  int64_t last_used_unix = 0;
  int64_t keep_alive_sec = 300;
  uint64_t rss_bytes = 0;
  int active_requests = 0;
  std::string log_path;

  Json to_json() const;
};

class Engine;

// RAII lease keeping a running model alive while an inference request executes.
class ModelLease {
public:
  ModelLease() = default;
  ModelLease(Engine* engine, ProcessId pid, uint16_t port, LoadPlan plan, std::string name);
  ~ModelLease();

  ModelLease(ModelLease&& other) noexcept;
  ModelLease& operator=(ModelLease&& other) noexcept;
  ModelLease(const ModelLease&) = delete;
  ModelLease& operator=(const ModelLease&) = delete;

  bool valid() const { return engine_ != nullptr; }
  uint16_t port() const { return port_; }
  const LoadPlan& plan() const { return plan_; }
  const std::string& name() const { return name_; }
  void release();

private:
  Engine* engine_ = nullptr;
  ProcessId pid_ = -1;
  uint16_t port_ = 0;
  LoadPlan plan_;
  std::string name_;
};

// Supervises a single active `llama-server` child process with idle auto-unload
// and a live RSS watchdog for strict RAM enforcement.
class Engine {
public:
  explicit Engine(const Config& cfg);
  ~Engine();

  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  // Start / stop the background idle-reaper & RSS watchdog thread.
  void start_watchdog();
  void shutdown();

  // Ensure the requested model is loaded (reloading if different or overrides specify changes)
  // and return a lease that prevents unloading while the request is active.
  bool acquire(const std::string& name,
               const std::string& model_path,
               const LoadOverrides& overrides,
               bool force_reload,
               ModelLease& out_lease,
               int& out_http_status,
               std::string& out_err);

  // Explicit load without holding an active request lease.
  bool load(const std::string& name,
            const std::string& model_path,
            const LoadOverrides& overrides,
            bool force_reload,
            RunningModel& out_info,
            int& out_http_status,
            std::string& out_err);

  // Unload the active model. If model_filter is non-empty, only unload if it matches.
  // Returns the unloaded model name, or empty string if nothing was unloaded.
  std::string stop_model(const std::string& model_filter = "", bool force = true);

  // Snapshot of the currently running model (with freshly sampled RSS).
  std::optional<RunningModel> status() const;

  // Update default runtime configuration for subsequent model loads.
  void update_config(const Config& cfg) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [&]() { return !loading_; });
    cfg_ = cfg;
  }

  static uint64_t read_process_rss(ProcessId pid);

private:
  friend class ModelLease;

  Config cfg_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::optional<RunningModel> running_;
#ifdef _WIN32
  void* win_proc_ = nullptr;
  void* win_job_ = nullptr;
#endif
  bool loading_ = false;
  bool stopping_ = false;
  int over_budget_strikes_ = 0;
  std::thread watchdog_;

  void release_lease(ProcessId pid);
  std::string stop_locked();
  bool is_running_exited_locked() const;
  bool spawn_and_wait(const std::string& name,
                      const std::string& model_path,
                      const LoadPlan& plan,
                      RunningModel& out_running,
#ifdef _WIN32
                      void*& out_proc,
                      void*& out_job,
#endif
                      std::string& out_err);
  void watchdog_loop();
};

} // namespace simpler
