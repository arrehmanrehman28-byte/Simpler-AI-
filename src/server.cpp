#include "simpler/server.hpp"
#include "simpler/gguf.hpp"
#include "simpler/hardware.hpp"
#include "simpler/platform.hpp"
#include "simpler/util.hpp"
#include "simpler/web_assets.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>

namespace fs = std::filesystem;

namespace simpler {

ApiServer::ApiServer(const Config& cfg)
    : cfg_(cfg), registry_(cfg), engine_(cfg), pid_file_(cfg.home_dir + "/simpler.pid") {}

ApiServer::~ApiServer() {
  stop();
  if (pull_thread_.joinable()) pull_thread_.join();
}

void ApiServer::send_error(HttpWriter& w, int status, const std::string& msg,
                           const std::string& type) {
  Json err = Json::object();
  err["message"] = msg;
  err["type"] = type;
  err["code"] = status;
  Json env = Json::object();
  env["error"] = std::move(err);
  w.send_json(status, env.dump());
}

bool ApiServer::run(std::string& err) {
  if (!ensure_dir(cfg_.home_dir, err) || !ensure_dir(cfg_.models_dir, err)) return false;
  if (!http_.listen(cfg_.host, cfg_.port, err)) return false;

  std::string perr;
  write_file_atomic(pid_file_, std::to_string(current_pid()) + "\n", perr);
  engine_.start_watchdog();

  std::cerr << "[simpler] Simpler AI v" << kVersion
            << " listening on http://" << cfg_.host << ":" << http_.bound_port() << "\n";
  if (cfg_.webui) {
    std::cerr << "[simpler] Web Studio:      http://" << cfg_.host << ":" << http_.bound_port()
              << "/ui\n";
  }
  std::cerr << "[simpler] OpenAI endpoint: http://" << cfg_.host << ":" << http_.bound_port()
            << "/v1/chat/completions\n"
            << "[simpler] Models dir: " << cfg_.models_dir
            << " | keep-alive: " << format_duration_sec(cfg_.keep_alive_sec)
            << " | max-ram: "
            << (cfg_.max_ram_bytes > 0 ? format_bytes(cfg_.max_ram_bytes) : "auto") << "\n";

  http_.serve([this](const HttpRequest& req, HttpWriter& w) { route(req, w); });

  engine_.shutdown();
  remove_file_quiet(pid_file_);
  return true;
}

void ApiServer::stop() {
  bool expected = false;
  if (stopped_.compare_exchange_strong(expected, true)) {
    http_.stop();
  }
}

void ApiServer::route(const HttpRequest& req, HttpWriter& w) {
  if (req.method == "GET" && req.path == "/") {
    auto it = req.headers.find("accept");
    bool wants_html = (it != req.headers.end() &&
                       to_lower(it->second).find("text/html") != std::string::npos);
    WebAsset asset;
    if (cfg_.webui && wants_html && lookup_web_asset("/", asset)) {
      w.send_bytes(200, asset.content_type, asset.data, asset.size);
      return;
    }
    handle_health(w);
    return;
  }
  if (req.method == "GET" && cfg_.webui) {
    WebAsset asset;
    if (lookup_web_asset(req.path, asset)) {
      w.send_bytes(200, asset.content_type, asset.data, asset.size);
      return;
    }
  }

  if (req.method == "GET" && req.path == "/health") {
    handle_health(w);
  } else if (req.method == "GET" && req.path == "/v1/models") {
    handle_models_openai(w);
  } else if (req.method == "GET" && (req.path == "/api/models" || req.path == "/api/tags")) {
    handle_models_local(w);
  } else if (req.method == "GET" && req.path == "/api/aliases") {
    handle_aliases(w);
  } else if (req.method == "GET" && req.path == "/api/ps") {
    handle_ps(w);
  } else if (req.method == "GET" && req.path == "/api/system") {
    handle_system(w);
  } else if (req.method == "POST" && req.path == "/api/plan") {
    handle_plan(req, w);
  } else if (req.method == "POST" && req.path == "/api/pull") {
    handle_pull_start(req, w);
  } else if (req.method == "GET" && req.path == "/api/pull") {
    handle_pull_status(w);
  } else if (req.method == "POST" && req.path == "/api/rm") {
    handle_rm(req, w);
  } else if (req.method == "DELETE" && starts_with(req.path, "/api/models/")) {
    handle_rm(req, w, url_decode(req.path.substr(12)));
  } else if (req.method == "GET" && req.path == "/api/logs") {
    handle_logs(req, w);
  } else if (req.method == "POST" && req.path == "/api/load") {
    handle_load(req, w);
  } else if (req.method == "POST" && req.path == "/api/stop") {
    handle_stop(req, w);
  } else if (req.method == "POST" && req.path == "/api/shutdown") {
    handle_shutdown(w);
  } else if (req.method == "POST" && req.path == "/v1/chat/completions") {
    handle_completions(req, w, "/v1/chat/completions");
  } else if (req.method == "POST" && req.path == "/v1/completions") {
    handle_completions(req, w, "/v1/completions");
  } else {
    send_error(w, 404, "route not found: " + req.method + " " + req.path, "not_found_error");
  }
}

void ApiServer::handle_health(HttpWriter& w) {
  Json j = Json::object();
  j["status"] = "ok";
  j["version"] = kVersion;
  j["pid"] = static_cast<int64_t>(current_pid());
  if (auto st = engine_.status()) j["model"] = st->name;
  w.send_json(200, j.dump());
}

void ApiServer::handle_models_openai(HttpWriter& w) {
  Json data = Json::array();
  for (const auto& m : registry_.list()) {
    Json item = Json::object();
    item["id"] = m.name;
    item["object"] = "model";
    item["created"] = unix_now_sec();
    item["owned_by"] = "simpler-ai";
    item["size_bytes"] = static_cast<int64_t>(m.size_bytes);
    item["architecture"] = m.architecture;
    item["quantization"] = m.quantization;
    data.push_back(std::move(item));
  }
  Json out = Json::object();
  out["object"] = "list";
  out["data"] = std::move(data);
  w.send_json(200, out.dump());
}

void ApiServer::handle_models_local(HttpWriter& w) {
  Json arr = Json::array();
  for (const auto& m : registry_.list()) arr.push_back(m.to_json());
  Json out = Json::object();
  out["models"] = std::move(arr);
  w.send_json(200, out.dump());
}

void ApiServer::handle_ps(HttpWriter& w) {
  Json arr = Json::array();
  if (auto st = engine_.status()) arr.push_back(st->to_json());
  Json out = Json::object();
  out["models"] = std::move(arr);
  w.send_json(200, out.dump());
}

void ApiServer::handle_system(HttpWriter& w) {
  Json out = Json::object();
  out["version"] = kVersion;
  out["hardware"] = detect_hardware().to_json();
  out["config"] = cfg_.to_json();
  w.send_json(200, out.dump());
}

void ApiServer::handle_aliases(HttpWriter& w) {
  Json arr = Json::array();
  for (const auto& a : registry_.all_aliases()) {
    Json item = Json::object();
    item["name"] = a.name;
    item["repo"] = a.repo;
    item["filename"] = a.filename;
    item["approx_size"] = a.approx_size;
    item["description"] = a.description;
    arr.push_back(std::move(item));
  }
  Json out = Json::object();
  out["aliases"] = std::move(arr);
  w.send_json(200, out.dump());
}

void ApiServer::handle_plan(const HttpRequest& req, HttpWriter& w) {
  Json body;
  std::string err;
  if (!Json::parse(req.body, body, err) || !body.is_object()) {
    send_error(w, 400, "invalid JSON body: " + err);
    return;
  }
  std::string spec = body["model"].as_string();
  if (spec.empty()) {
    send_error(w, 400, "missing required 'model' field");
    return;
  }
  std::string name, path;
  if (!registry_.resolve_local(spec, name, path)) {
    send_error(w, 404, "model '" + spec + "' not found locally", "model_not_found");
    return;
  }
  GgufInfo gguf;
  if (!read_gguf_info(path, gguf, err)) {
    send_error(w, 400, err);
    return;
  }
  LoadOverrides ov;
  const Json& ov_src = body.contains("options") && body["options"].is_object() ? body["options"] : body;
  if (!LoadOverrides::from_json(ov_src, ov, err)) {
    send_error(w, 400, err);
    return;
  }
  HardwareInfo hw = detect_hardware();
  // Credit currently loaded model's RSS back since Engine swaps it out before loading a new one.
  if (auto st = engine_.status(); st && st->rss_bytes > 0) {
    hw.ram_available = std::min(hw.ram_total, hw.ram_available + st->rss_bytes);
  }
  LoadPlan plan = compute_load_plan(gguf, name, hw, cfg_, ov);
  Json out = Json::object();
  out["model"] = name;
  out["gguf"] = gguf.to_json();
  out["hardware"] = hw.to_json();
  out["plan"] = plan.to_json();
  w.send_json(200, out.dump());
}

void ApiServer::handle_pull_start(const HttpRequest& req, HttpWriter& w) {
  Json body;
  std::string err;
  if (!Json::parse(req.body, body, err) || !body.is_object()) {
    send_error(w, 400, "invalid JSON body: " + err);
    return;
  }
  const Json& cbody = body;
  std::string spec = trim(cbody["spec"].as_string());
  if (spec.empty()) spec = trim(cbody["model"].as_string());
  std::string custom_name = trim(cbody["name"].as_string());
  std::string sha256 = trim(cbody["sha256"].as_string());
  if (spec.empty()) {
    send_error(w, 400, "missing required 'spec' field");
    return;
  }

  std::unique_lock<std::mutex> lk(pull_mu_);
  if (pull_.status == "pulling") {
    send_error(w, 409, "another model pull is already in progress (" + pull_.spec + ")", "conflict");
    return;
  }
  if (pull_thread_.joinable()) pull_thread_.join();

  pull_ = PullState{};
  pull_.status = "pulling";
  pull_.spec = spec;
  pull_.name = custom_name.empty() ? spec : custom_name;
  pull_.message = "Resolving model source…";
  pull_.started_at = unix_now_sec();

  Config cfg_copy = cfg_;
  pull_thread_ = std::thread([this, cfg_copy, spec, custom_name, sha256]() {
    ModelRegistry reg(cfg_copy);
    std::string rname, rfile, rsrc, rerr;
    bool is_local = false;
    if (reg.resolve_source(spec, custom_name, rname, rfile, rsrc, is_local, rerr)) {
      std::lock_guard<std::mutex> glk(pull_mu_);
      pull_.name = rname;
      pull_.dest_part = reg.models_dir() + "/" + rfile + ".part";
      pull_.message = is_local ? ("Importing " + rfile + "…") : ("Downloading " + rfile + "…");
    }
    ModelEntry entry;
    std::string perr;
    bool ok = reg.pull(spec, custom_name, sha256, true, entry, perr);
    std::lock_guard<std::mutex> glk(pull_mu_);
    pull_.finished_at = unix_now_sec();
    if (ok) {
      pull_.status = "done";
      pull_.name = entry.name;
      pull_.final_bytes = entry.size_bytes;
      pull_.message = "Verified " + entry.architecture + "/" + entry.quantization +
                      " (sha256:" + entry.sha256.substr(0, 12) + ")";
    } else {
      pull_.status = "error";
      pull_.message = perr.empty() ? rerr : perr;
    }
  });
  lk.unlock();

  Json out = Json::object();
  out["status"] = "pulling";
  out["spec"] = spec;
  w.send_json(202, out.dump());
}

void ApiServer::handle_pull_status(HttpWriter& w) {
  std::lock_guard<std::mutex> lk(pull_mu_);
  uint64_t bytes = pull_.final_bytes;
  if (pull_.status == "pulling" && !pull_.dest_part.empty()) {
    std::error_code ec;
    if (fs::is_regular_file(pull_.dest_part, ec)) {
      bytes = fs::file_size(pull_.dest_part, ec);
    }
  }
  int64_t end_t = (pull_.status == "pulling") ? unix_now_sec() : pull_.finished_at;
  Json out = Json::object();
  out["status"] = pull_.status;
  out["spec"] = pull_.spec;
  out["name"] = pull_.name;
  out["message"] = pull_.message;
  out["bytes_downloaded"] = static_cast<int64_t>(bytes);
  if (pull_.started_at > 0) {
    out["elapsed_sec"] = std::max<int64_t>(0, end_t - pull_.started_at);
  }
  w.send_json(200, out.dump());
}

void ApiServer::handle_rm(const HttpRequest& req, HttpWriter& w, const std::string& path_model) {
  std::string name = path_model;
  if (name.empty()) {
    Json body;
    std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err);
      return;
    }
    const Json& cbody = body;
    name = cbody["model"].as_string();
    if (name.empty()) name = cbody["name"].as_string();
  }
  if (name.empty()) {
    send_error(w, 400, "missing model name");
    return;
  }
  engine_.stop_model(name, true);
  std::string err;
  if (!registry_.remove(name, err)) {
    send_error(w, 404, err, "model_not_found");
    return;
  }
  Json out = Json::object();
  out["status"] = "removed";
  out["model"] = name;
  w.send_json(200, out.dump());
}

void ApiServer::handle_logs(const HttpRequest& req, HttpWriter& w) {
  int lines = 100;
  std::string lp = parse_query_param(req.query, "lines");
  if (!lp.empty()) lines = std::clamp(std::atoi(lp.c_str()), 1, 500);
  std::string log_path = cfg_.home_dir + "/llama-server.log";
  Json out = Json::object();
  out["path"] = log_path;
  out["logs"] = tail_file(log_path, static_cast<size_t>(lines));
  w.send_json(200, out.dump());
}

void ApiServer::handle_load(const HttpRequest& req, HttpWriter& w) {
  Json body;
  std::string err;
  if (!Json::parse(req.body, body, err) || !body.is_object()) {
    send_error(w, 400, "invalid JSON body: " + err);
    return;
  }
  std::string spec = body["model"].as_string();
  if (spec.empty()) {
    send_error(w, 400, "missing required 'model' field");
    return;
  }
  std::string name, path;
  if (!registry_.resolve_local(spec, name, path)) {
    send_error(w, 404, "model '" + spec + "' not found locally. Run `simpler pull " + spec + "` first.",
               "model_not_found");
    return;
  }
  LoadOverrides ov;
  const Json& ov_src = body.contains("options") && body["options"].is_object() ? body["options"] : body;
  if (!LoadOverrides::from_json(ov_src, ov, err)) {
    send_error(w, 400, err);
    return;
  }
  bool force_reload = body["force_reload"].as_bool(false);

  RunningModel info;
  int status = 200;
  if (!engine_.load(name, path, ov, force_reload, info, status, err)) {
    send_error(w, status, err, status >= 500 ? "server_error" : "invalid_request_error");
    return;
  }
  Json out = Json::object();
  out["status"] = "loaded";
  out["model"] = info.to_json();
  w.send_json(200, out.dump());
}

void ApiServer::handle_stop(const HttpRequest& req, HttpWriter& w) {
  std::string filter;
  bool force = true;
  if (!trim(req.body).empty()) {
    Json body;
    std::string err;
    if (Json::parse(req.body, body, err) && body.is_object()) {
      filter = body["model"].as_string();
      force = body["force"].as_bool(true);
    }
  }
  std::string unloaded = engine_.stop_model(filter, force);
  Json out = Json::object();
  out["status"] = unloaded.empty() ? "idle" : "stopped";
  out["unloaded"] = unloaded;
  w.send_json(200, out.dump());
}

void ApiServer::handle_shutdown(HttpWriter& w) {
  w.send_json(200, R"({"status":"shutting_down"})");
  std::thread([this]() {
    sleep_ms(50);
    stop();
  }).detach();
}

void ApiServer::handle_completions(const HttpRequest& req, HttpWriter& w,
                                   const std::string& upstream_path) {
  Json body;
  std::string err;
  if (!Json::parse(req.body, body, err) || !body.is_object()) {
    send_error(w, 400, "invalid JSON request body: " + err);
    return;
  }
  if (upstream_path == "/v1/chat/completions" && !body["messages"].is_array()) {
    send_error(w, 400, "missing required 'messages' array");
    return;
  }

  std::string spec = body["model"].as_string();
  std::string name, path;
  if (spec.empty()) {
    if (auto st = engine_.status()) {
      name = st->name;
      path = st->model_path;
    } else {
      send_error(w, 400, "missing 'model' field and no model is currently loaded");
      return;
    }
  } else if (!registry_.resolve_local(spec, name, path)) {
    send_error(w, 404, "model '" + spec + "' not found locally. Run `simpler pull " + spec + "` first.",
               "model_not_found");
    return;
  }

  // Extract optional per-request Simpler overrides before forwarding to llama-server.
  LoadOverrides ov;
  const Json& ov_src = body.contains("simpler") && body["simpler"].is_object() ? body["simpler"] : body;
  if (!LoadOverrides::from_json(ov_src, ov, err)) {
    send_error(w, 400, err);
    return;
  }
  for (const char* k : {"simpler", "keep_alive", "keep_alive_sec", "max_ram", "max_ram_bytes",
                        "max_vram", "max_vram_bytes", "ctx_size", "gpu_layers",
                        "kv_cache", "kv_cache_k", "kv_cache_v", "flash_attn", "strict_ram"}) {
    body.erase(k);
  }

  ModelLease lease;
  int status = 200;
  if (!engine_.acquire(name, path, ov, false, lease, status, err)) {
    send_error(w, status, err, status >= 500 ? "server_error" : "invalid_request_error");
    return;
  }

  // Apply optimal model-family sampling defaults only where the caller did not specify them.
  const SamplingProfile& sp = lease.plan().sampling;
  if (!body.contains("temperature")) body["temperature"] = sp.temperature;
  if (!body.contains("top_p")) body["top_p"] = sp.top_p;
  if (!body.contains("top_k")) body["top_k"] = sp.top_k;
  if (!body.contains("min_p")) body["min_p"] = sp.min_p;
  if (!body.contains("repeat_penalty") && sp.repeat_penalty != 1.0) {
    body["repeat_penalty"] = sp.repeat_penalty;
  }
  if (!body.contains("presence_penalty") && sp.presence_penalty != 0.0) {
    body["presence_penalty"] = sp.presence_penalty;
  }
  body["model"] = lease.name();

  bool stream = body["stream"].as_bool(false);
  std::string payload = body.dump();

  if (!stream) {
    HttpResponse resp = http_request("127.0.0.1", lease.port(), "POST", upstream_path,
                                     payload, "application/json", 600000);
    if (!resp.error.empty()) {
      send_error(w, 502, "inference backend error: " + resp.error, "server_error");
      return;
    }
    w.send_json(resp.status > 0 ? resp.status : 502, resp.body);
    return;
  }

  bool started = false;
  std::string serr = http_post_stream(
      "127.0.0.1", lease.port(), upstream_path, payload,
      [&](int st, const std::map<std::string, std::string>& hdrs) {
        std::string ct = (st == 200) ? "text/event-stream; charset=utf-8" : "application/json";
        auto it = hdrs.find("content-type");
        if (it != hdrs.end() && !it->second.empty()) ct = it->second;
        started = w.begin_stream(st > 0 ? st : 200, ct);
        return started;
      },
      [&](const char* data, size_t len) { return w.write_chunk(data, len); },
      5000);

  if (!started) {
    send_error(w, 502, "streaming backend error: " + (serr.empty() ? "no response" : serr),
               "server_error");
    return;
  }
  w.end_stream();
}

} // namespace simpler
