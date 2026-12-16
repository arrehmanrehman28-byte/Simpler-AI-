#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "simpler/config.hpp"
#include "simpler/engine.hpp"
#include "simpler/http.hpp"
#include "simpler/registry.hpp"

namespace simpler {

struct ApiProvider {
  std::string id;
  std::string name;
  std::string base_url;
  std::string api_key;
  std::string default_model;
  std::vector<std::string> models;
  bool enabled = true;

  // Safe representation for API responses (masks api_key).
  Json to_public_json() const;
  // Full representation written to local providers.json only.
  Json to_storage_json() const;
};

// OpenAI-compatible + control + PC-controller REST API server wrapping Engine and ModelRegistry.
class ApiServer {
public:
  explicit ApiServer(const Config& cfg);
  ~ApiServer();

  // Start HTTP server and watchdog; blocks until stop() is invoked.
  bool run(std::string& err);
  void stop();

private:
  mutable std::mutex cfg_mu_;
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

  struct InstallState {
    std::string status = "idle"; // idle | installing | done | error
    std::string message;
    std::string backend_path;
    int64_t started_at = 0;
    int64_t finished_at = 0;
  };
  mutable std::mutex install_mu_;
  InstallState install_;
  std::thread install_thread_;

  mutable std::mutex providers_mu_;
  std::vector<ApiProvider> providers_;
  std::string latest_screenshot_path_;
  mutable std::mutex screenshot_mu_;

  Config config_snapshot() const;
  bool check_auth(const HttpRequest& req, HttpWriter& w) const;
  bool require_loopback(const HttpRequest& req, HttpWriter& w) const;
  bool require_pc_control(const HttpRequest& req, HttpWriter& w) const;

  void load_providers();
  bool save_providers_locked(std::string& err) const;

  void route(const HttpRequest& req, HttpWriter& w);
  void handle_health(HttpWriter& w);
  void handle_models_openai(HttpWriter& w);
  void handle_model_get_openai(HttpWriter& w, const std::string& id);
  void handle_models_local(HttpWriter& w);
  void handle_aliases(HttpWriter& w);
  void handle_ps(HttpWriter& w);
  void handle_system(HttpWriter& w);
  void handle_config_get(HttpWriter& w);
  void handle_config_set(const HttpRequest& req, HttpWriter& w);
  void handle_plan(const HttpRequest& req, HttpWriter& w);
  void handle_pull_start(const HttpRequest& req, HttpWriter& w);
  void handle_pull_status(HttpWriter& w);
  void handle_backend_install_start(const HttpRequest& req, HttpWriter& w);
  void handle_backend_install_status(HttpWriter& w);
  void handle_rm(const HttpRequest& req, HttpWriter& w, const std::string& path_model = "");
  void handle_logs(const HttpRequest& req, HttpWriter& w);
  void handle_load(const HttpRequest& req, HttpWriter& w);
  void handle_stop(const HttpRequest& req, HttpWriter& w);
  void handle_shutdown(HttpWriter& w);
  void handle_completions(const HttpRequest& req, HttpWriter& w, const std::string& upstream_path);
  void proxy_external_provider(const std::string& provider_id, const std::string& remote_model,
                               Json& body, const std::string& upstream_path, HttpWriter& w);

  // External OpenAI-compatible API providers.
  void handle_providers_list(HttpWriter& w);
  void handle_providers_upsert(const HttpRequest& req, HttpWriter& w);
  void handle_providers_delete(const std::string& id, HttpWriter& w);
  void handle_providers_test(const std::string& id, HttpWriter& w);

  // Loopback-only PC controller routes.
  void handle_pc_route(const HttpRequest& req, HttpWriter& w);

  static void send_error(HttpWriter& w, int status, const std::string& msg,
                         const std::string& type = "invalid_request_error");
};

} // namespace simpler
