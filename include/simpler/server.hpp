#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "simpler/config.hpp"
#include "simpler/engine.hpp"
#include "simpler/http.hpp"
#include "simpler/registry.hpp"

namespace simpler {

// OpenAI-compatible + control REST API server wrapping Engine and ModelRegistry.
class ApiServer {
public:
  explicit ApiServer(const Config& cfg);
  ~ApiServer();

  // Start HTTP server and watchdog; blocks until stop() is invoked.
  bool run(std::string& err);
  void stop();

private:
  Config cfg_;
  ModelRegistry registry_;
  Engine engine_;
  HttpServer http_;
  std::string pid_file_;
  std::atomic<bool> stopped_{false};

  struct PullState {
    std::string status = "idle"; // idle | pulling | done | error
    std::string spec;
    std::string name;
    std::string dest_part;
    std::string message;
    int64_t started_at = 0;
    int64_t finished_at = 0;
    uint64_t final_bytes = 0;
  };
  mutable std::mutex pull_mu_;
  PullState pull_;
  std::thread pull_thread_;

  void route(const HttpRequest& req, HttpWriter& w);
  void handle_health(HttpWriter& w);
  void handle_models_openai(HttpWriter& w);
  void handle_models_local(HttpWriter& w);
  void handle_aliases(HttpWriter& w);
  void handle_ps(HttpWriter& w);
  void handle_system(HttpWriter& w);
  void handle_plan(const HttpRequest& req, HttpWriter& w);
  void handle_pull_start(const HttpRequest& req, HttpWriter& w);
  void handle_pull_status(HttpWriter& w);
  void handle_rm(const HttpRequest& req, HttpWriter& w, const std::string& path_model = "");
  void handle_logs(const HttpRequest& req, HttpWriter& w);
  void handle_load(const HttpRequest& req, HttpWriter& w);
  void handle_stop(const HttpRequest& req, HttpWriter& w);
  void handle_shutdown(HttpWriter& w);
  void handle_completions(const HttpRequest& req, HttpWriter& w, const std::string& upstream_path);

  static void send_error(HttpWriter& w, int status, const std::string& msg,
                         const std::string& type = "invalid_request_error");
};

} // namespace simpler
