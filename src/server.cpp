#include "simpler/server.hpp"
#include "simpler/gguf.hpp"
#include "simpler/hardware.hpp"
#include "simpler/pc_control.hpp"
#include "simpler/platform.hpp"
#include "simpler/util.hpp"
#include "simpler/web_assets.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace simpler {
namespace {

struct TempFileGuard {
  std::string path;
  ~TempFileGuard() {
    if (!path.empty()) remove_file_quiet(path);
  }
};

std::string strip_trailing_slash(std::string s) {
  while (!s.empty() && s.back() == '/') s.pop_back();
  return s;
}

std::string curl_escape_quoted(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '\r' || c == '\n' || c < 0x20) continue;
    if (c == '\\' || c == '"') out.push_back('\\');
    out.push_back(static_cast<char>(c));
  }
  return out;
}

std::string build_curl_auth_config(const std::string& api_key) {
  if (api_key.empty()) return "";
  return "header = \"Authorization: Bearer " + curl_escape_quoted(api_key) + "\"\n";
}

int parse_last_http_status(const std::string& headers_text) {
  int code = 0;
  size_t pos = 0;
  while (pos < headers_text.size()) {
    size_t nl = headers_text.find('\n', pos);
    std::string line = (nl == std::string::npos) ? headers_text.substr(pos)
                                                 : headers_text.substr(pos, nl - pos);
    if (starts_with(line, "HTTP/")) {
      size_t sp = line.find(' ');
      if (sp != std::string::npos) {
        std::string tail = trim(line.substr(sp + 1));
        int c = std::atoi(tail.c_str());
        if (c >= 100 && c <= 599) code = c;
      }
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return code;
}

std::string parse_header_value(const std::string& block, const std::string& want_lower) {
  size_t pos = 0;
  while (pos < block.size()) {
    size_t nl = block.find('\n', pos);
    std::string line = (nl == std::string::npos) ? block.substr(pos)
                                                 : block.substr(pos, nl - pos);
    size_t col = line.find(':');
    if (col != std::string::npos && to_lower(trim(line.substr(0, col))) == want_lower) {
      return trim(line.substr(col + 1));
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return "";
}

bool split_external_model(const std::string& spec, std::string& provider_id,
                          std::string& remote_model) {
  if (!starts_with(spec, "api:")) return false;
  std::string rest = spec.substr(4);
  size_t slash = rest.find('/');
  if (slash == std::string::npos || slash == 0) {
    provider_id = rest;
    remote_model.clear();
  } else {
    provider_id = rest.substr(0, slash);
    remote_model = rest.substr(slash + 1);
  }
  return !provider_id.empty();
}

} // namespace

Json ApiProvider::to_public_json() const {
  Json j = Json::object();
  j["id"] = id;
  j["name"] = name;
  j["base_url"] = base_url;
  j["default_model"] = default_model;
  Json arr = Json::array();
  for (const auto& m : models) arr.push_back(m);
  j["models"] = std::move(arr);
  j["enabled"] = enabled;
  j["has_key"] = !api_key.empty();
  j["key_masked"] = mask_secret(api_key);
  return j;
}

Json ApiProvider::to_storage_json() const {
  Json j = Json::object();
  j["id"] = id;
  j["name"] = name;
  j["base_url"] = base_url;
  j["api_key"] = api_key;
  j["default_model"] = default_model;
  Json arr = Json::array();
  for (const auto& m : models) arr.push_back(m);
  j["models"] = std::move(arr);
  j["enabled"] = enabled;
  return j;
}

ApiServer::ApiServer(const Config& cfg)
    : cfg_(cfg), registry_(cfg), engine_(cfg), pid_file_(cfg.home_dir + "/simpler.pid") {
  load_providers();
}

ApiServer::~ApiServer() {
  stop();
  if (pull_thread_.joinable()) pull_thread_.join();
  if (install_thread_.joinable()) install_thread_.join();
}

Config ApiServer::config_snapshot() const {
  std::lock_guard<std::mutex> lk(cfg_mu_);
  return cfg_;
}

bool ApiServer::check_auth(const HttpRequest& req, HttpWriter& w) const {
  std::string key;
  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    key = cfg_.api_key;
  }
  if (key.empty()) return true;

  auto ait = req.headers.find("authorization");
  if (ait != req.headers.end()) {
    std::string val = trim(ait->second);
    if (starts_with(to_lower(val), "bearer ")) {
      std::string tok = trim(val.substr(7));
      if (constant_time_equals(tok, key)) return true;
    }
  }
  auto xit = req.headers.find("x-api-key");
  if (xit != req.headers.end() && constant_time_equals(trim(xit->second), key)) {
    return true;
  }
  send_error(w, 401, "missing or invalid API key (send Authorization: Bearer <key> or X-API-Key)",
             "authentication_error");
  return false;
}

bool ApiServer::require_loopback(const HttpRequest& req, HttpWriter& w) const {
  const std::string& addr = req.remote_addr;
  if (addr == "127.0.0.1" || addr == "::1" || addr == "::ffff:127.0.0.1") return true;
  send_error(w, 403, "this action is only permitted from localhost (127.0.0.1)", "forbidden");
  return false;
}

bool ApiServer::require_pc_control(const HttpRequest& req, HttpWriter& w) const {
  if (!require_loopback(req, w)) return false;
  if (!config_snapshot().pc_control) {
    send_error(w, 403, "PC control is disabled in server configuration", "forbidden");
    return false;
  }
  return true;
}

void ApiServer::load_providers() {
  std::lock_guard<std::mutex> lk(providers_mu_);
  providers_.clear();
  std::string path = config_snapshot().providers_path;
  if (path.empty()) return;
  std::string raw;
  if (!read_file_text(path, raw) || trim(raw).empty()) return;
  Json root;
  std::string err;
  if (!Json::parse(raw, root, err) || !root.is_object()) return;
  if (!root.contains("providers") || !root["providers"].is_array()) return;
  const Json& arr = root["providers"];
  for (size_t i = 0; i < arr.size(); ++i) {
    const Json& item = arr.at(i);
    if (!item.is_object()) continue;
    ApiProvider p;
    p.id = sanitize_id(item["id"].as_string());
    p.name = trim(item["name"].as_string());
    p.base_url = strip_trailing_slash(trim(item["base_url"].as_string()));
    p.api_key = item["api_key"].as_string();
    p.default_model = trim(item["default_model"].as_string());
    p.enabled = item.contains("enabled") ? item["enabled"].as_bool(true) : true;
    if (item.contains("models") && item["models"].is_array()) {
      const Json& ma = item["models"];
      for (size_t j = 0; j < ma.size(); ++j) {
        std::string mid = trim(ma.at(j).as_string());
        if (!mid.empty()) p.models.push_back(std::move(mid));
      }
    }
    if (!p.id.empty() && !p.base_url.empty()) {
      if (p.name.empty()) p.name = p.id;
      providers_.push_back(std::move(p));
    }
  }
}

bool ApiServer::save_providers_locked(std::string& err) const {
  Config c = config_snapshot();
  if (!ensure_dir(c.home_dir, err)) return false;
  Json arr = Json::array();
  for (const auto& p : providers_) arr.push_back(p.to_storage_json());
  Json root = Json::object();
  root["version"] = 1;
  root["providers"] = std::move(arr);
  return write_file_atomic(c.providers_path, root.dump(2) + "\n", err);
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
            << (cfg_.max_ram_bytes > 0 ? format_bytes(cfg_.max_ram_bytes) : "auto")
            << " | pc-control: " << (cfg_.pc_control ? "on" : "off")
            << " | auth: " << (cfg_.api_key.empty() ? "open" : "bearer") << "\n";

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
    return;
  }

  // Require optional API key on all /v1/* and /api/* routes (Web Studio UI stays accessible).
  if ((starts_with(req.path, "/v1/") || starts_with(req.path, "/api/")) && !check_auth(req, w)) {
    return;
  }

  if (req.method == "GET" && req.path == "/api/version") {
    Json j = Json::object();
    j["version"] = kVersion;
    w.send_json(200, j.dump());
  } else if (req.method == "GET" && req.path == "/v1/models") {
    handle_models_openai(w);
  } else if (req.method == "GET" && starts_with(req.path, "/v1/models/")) {
    handle_model_get_openai(w, url_decode(req.path.substr(11)));
  } else if (req.method == "GET" && (req.path == "/api/models" || req.path == "/api/tags")) {
    handle_models_local(w);
  } else if (req.method == "GET" && req.path == "/api/aliases") {
    handle_aliases(w);
  } else if (req.method == "GET" && req.path == "/api/ps") {
    handle_ps(w);
  } else if (req.method == "GET" && req.path == "/api/system") {
    handle_system(w);
  } else if (req.method == "GET" && req.path == "/api/config") {
    handle_config_get(w);
  } else if (req.method == "POST" && req.path == "/api/config") {
    handle_config_set(req, w);
  } else if (req.method == "POST" && req.path == "/api/plan") {
    handle_plan(req, w);
  } else if (req.method == "POST" && req.path == "/api/pull") {
    handle_pull_start(req, w);
  } else if (req.method == "GET" && req.path == "/api/pull") {
    handle_pull_status(w);
  } else if (req.method == "POST" && req.path == "/api/backend/install") {
    handle_backend_install_start(req, w);
  } else if (req.method == "GET" && req.path == "/api/backend/install") {
    handle_backend_install_status(w);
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
  } else if (req.method == "GET" && req.path == "/api/providers") {
    if (require_loopback(req, w)) handle_providers_list(w);
  } else if (req.method == "POST" && req.path == "/api/providers") {
    if (require_loopback(req, w)) handle_providers_upsert(req, w);
  } else if (req.method == "DELETE" && starts_with(req.path, "/api/providers/")) {
    if (require_loopback(req, w)) handle_providers_delete(url_decode(req.path.substr(15)), w);
  } else if (req.method == "POST" && starts_with(req.path, "/api/providers/") &&
             ends_with(req.path, "/test") && req.path.size() > 20) {
    if (require_loopback(req, w)) {
      std::string id = url_decode(req.path.substr(15, req.path.size() - 20));
      handle_providers_test(id, w);
    }
  } else if (starts_with(req.path, "/api/pc/")) {
    handle_pc_route(req, w);
  } else if (req.method == "POST" && req.path == "/v1/chat/completions") {
    handle_completions(req, w, "/v1/chat/completions");
  } else if (req.method == "POST" && req.path == "/v1/completions") {
    handle_completions(req, w, "/v1/completions");
  } else if (req.method == "POST" && req.path == "/v1/embeddings") {
    handle_completions(req, w, "/v1/embeddings");
  } else {
    send_error(w, 404, "route not found: " + req.method + " " + req.path, "not_found_error");
  }
}

void ApiServer::handle_health(HttpWriter& w) {
  Config c = config_snapshot();
  Json j = Json::object();
  j["status"] = "ok";
  j["version"] = kVersion;
  j["pid"] = static_cast<int64_t>(current_pid());
  j["auth_required"] = !c.api_key.empty();
  j["pc_control"] = c.pc_control;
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
  {
    std::lock_guard<std::mutex> lk(providers_mu_);
    for (const auto& p : providers_) {
      if (!p.enabled) continue;
      std::set<std::string> seen;
      auto emit = [&](const std::string& mid) {
        if (mid.empty() || !seen.insert(mid).second) return;
        Json item = Json::object();
        item["id"] = "api:" + p.id + "/" + mid;
        item["object"] = "model";
        item["created"] = unix_now_sec();
        item["owned_by"] = p.name;
        item["provider"] = p.id;
        data.push_back(std::move(item));
      };
      emit(p.default_model);
      for (const auto& mid : p.models) emit(mid);
    }
  }
  Json out = Json::object();
  out["object"] = "list";
  out["data"] = std::move(data);
  w.send_json(200, out.dump());
}

void ApiServer::handle_model_get_openai(HttpWriter& w, const std::string& id) {
  for (const auto& m : registry_.list()) {
    if (m.name == id) {
      Json item = Json::object();
      item["id"] = m.name;
      item["object"] = "model";
      item["created"] = unix_now_sec();
      item["owned_by"] = "simpler-ai";
      item["size_bytes"] = static_cast<int64_t>(m.size_bytes);
      item["architecture"] = m.architecture;
      item["quantization"] = m.quantization;
      w.send_json(200, item.dump());
      return;
    }
  }
  std::string pid, rmod;
  if (split_external_model(id, pid, rmod)) {
    std::lock_guard<std::mutex> lk(providers_mu_);
    for (const auto& p : providers_) {
      if (p.id == pid) {
        Json item = Json::object();
        item["id"] = id;
        item["object"] = "model";
        item["created"] = unix_now_sec();
        item["owned_by"] = p.name;
        item["provider"] = p.id;
        w.send_json(200, item.dump());
        return;
      }
    }
  }
  send_error(w, 404, "model '" + id + "' not found", "model_not_found");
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
  out["config"] = config_snapshot().to_json();
  out["pc"] = pc::get_status();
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
  LoadPlan plan = compute_load_plan(gguf, name, hw, config_snapshot(), ov);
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

  Config cfg_copy = config_snapshot();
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
  std::string source = to_lower(trim(parse_query_param(req.query, "source")));
  if (source != "daemon") source = "backend";
  std::string log_path = config_snapshot().home_dir +
                         (source == "daemon" ? "/daemon.log" : "/llama-server.log");
  Json out = Json::object();
  out["source"] = source;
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
  if (upstream_path == "/v1/embeddings" && !body.contains("input")) {
    send_error(w, 400, "missing required 'input' field");
    return;
  }

  std::string spec = body["model"].as_string();

  // Route `api:<provider_id>/<model>` requests directly to the configured external API provider.
  std::string ext_provider, ext_model;
  if (split_external_model(spec, ext_provider, ext_model)) {
    proxy_external_provider(ext_provider, ext_model, body, upstream_path, w);
    return;
  }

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

  // Apply optimal model-family sampling defaults only for generation endpoints.
  if (upstream_path != "/v1/embeddings") {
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
  }
  body["model"] = lease.name();

  bool stream = (upstream_path != "/v1/embeddings") && body["stream"].as_bool(false);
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

void ApiServer::proxy_external_provider(const std::string& provider_id,
                                        const std::string& remote_model,
                                        Json& body,
                                        const std::string& upstream_path,
                                        HttpWriter& w) {
  ApiProvider provider;
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(providers_mu_);
    for (const auto& p : providers_) {
      if (p.id == provider_id) {
        provider = p;
        found = true;
        break;
      }
    }
  }
  if (!found || !provider.enabled) {
    send_error(w, 404, "API provider '" + provider_id + "' not found or disabled", "model_not_found");
    return;
  }
  if (!is_safe_http_url(provider.base_url)) {
    send_error(w, 400, "provider base_url is invalid");
    return;
  }

  std::string model = remote_model.empty() ? provider.default_model : remote_model;
  if (model.empty()) {
    send_error(w, 400, "no model specified for provider '" + provider.name + "'");
    return;
  }

  for (const char* k : {"simpler", "keep_alive", "keep_alive_sec", "max_ram", "max_ram_bytes",
                        "max_vram", "max_vram_bytes", "ctx_size", "gpu_layers",
                        "kv_cache", "kv_cache_k", "kv_cache_v", "flash_attn", "strict_ram"}) {
    body.erase(k);
  }
  body["model"] = model;

  std::string curl_bin = find_executable("curl");
  if (curl_bin.empty()) {
    send_error(w, 500, "curl executable not found (required for external API requests)", "server_error");
    return;
  }

  Config cfg = config_snapshot();
  std::string err;
  if (!ensure_dir(cfg.home_dir, err)) {
    send_error(w, 500, err, "server_error");
    return;
  }

  std::string tok = unique_temp_token();
  TempFileGuard body_tmp{cfg.home_dir + "/tmp-req-" + tok + ".json"};
  if (!write_file_atomic(body_tmp.path, body.dump(), err)) {
    send_error(w, 500, "failed to stage request body: " + err, "server_error");
    return;
  }

  std::string url = strip_trailing_slash(provider.base_url) + upstream_path;
  std::string auth_cfg = build_curl_auth_config(provider.api_key);
  bool stream = (upstream_path != "/v1/embeddings") && body["stream"].as_bool(false);

  if (!stream) {
    TempFileGuard hdr_tmp{cfg.home_dir + "/tmp-hdr-" + tok + ".txt"};
    std::vector<std::string> argv = {
        curl_bin, "-sS", "-K", "-", "-D", hdr_tmp.path,
        "-X", "POST",
        "-H", "Content-Type: application/json",
        "--data-binary", "@" + body_tmp.path,
        "--connect-timeout", "15",
        "--max-time", "300",
        url,
    };
    std::string resp_body;
    bool timed_out = false;
    int rc = run_command_io(argv, &auth_cfg, &resp_body, true, 305000, 16 * kMiB, nullptr, &timed_out);
    std::string hdrs;
    read_file_text(hdr_tmp.path, hdrs);
    int code = parse_last_http_status(hdrs);
    if (code == 0 || timed_out) {
      std::string msg = timed_out ? "external API request timed out"
                                  : ("external API error (curl rc=" + std::to_string(rc) + "): " + trim(resp_body));
      send_error(w, 502, msg, "server_error");
      return;
    }
    w.send_json(code, resp_body);
    return;
  }

  // Streaming SSE proxy via curl -i -N --no-buffer; parses response headers before streaming body.
  std::vector<std::string> argv = {
      curl_bin, "-sS", "-N", "--no-buffer", "-K", "-", "-i",
      "-X", "POST",
      "-H", "Content-Type: application/json",
      "-H", "Accept: text/event-stream",
      "-H", "Expect:",
      "--data-binary", "@" + body_tmp.path,
      "--connect-timeout", "15",
      "--max-time", "600",
      url,
  };

  bool headers_done = false;
  bool stream_started = false;
  std::string hdr_buf;
  std::string err_tail;

  auto on_chunk = [&](const char* data, size_t len) -> bool {
    if (headers_done) {
      return stream_started ? w.write_chunk(data, len) : false;
    }
    hdr_buf.append(data, len);
    while (!headers_done) {
      size_t sep = hdr_buf.find("\r\n\r\n");
      size_t sep_len = 4;
      if (sep == std::string::npos) {
        sep = hdr_buf.find("\n\n");
        sep_len = 2;
      }
      if (sep == std::string::npos) {
        if (hdr_buf.size() > 65536) return false;
        return true;
      }
      std::string block = hdr_buf.substr(0, sep);
      hdr_buf.erase(0, sep + sep_len);
      int code = parse_last_http_status(block);
      if (code >= 100 && code < 200) continue; // skip 100 Continue
      if (code == 200 && to_lower(block).find("connection established") != std::string::npos) continue;
      if (code == 0) code = 502;
      std::string ct = parse_header_value(block, "content-type");
      if (ct.empty()) ct = (code == 200) ? "text/event-stream; charset=utf-8" : "application/json";
      headers_done = true;
      stream_started = w.begin_stream(code, ct);
      if (!stream_started) return false;
      if (!hdr_buf.empty()) {
        bool ok = w.write_chunk(hdr_buf.data(), hdr_buf.size());
        hdr_buf.clear();
        if (!ok) return false;
      }
    }
    return true;
  };

  bool timed_out = false;
  int rc = run_command_io(argv, &auth_cfg, &err_tail, true, 605000, 8192, on_chunk, &timed_out);
  if (!stream_started) {
    std::string detail = trim(hdr_buf.empty() ? err_tail : hdr_buf);
    if (detail.size() > 400) detail.resize(400);
    std::string msg = timed_out ? "external API stream timed out"
                                : ("external API streaming error (rc=" + std::to_string(rc) + ")" +
                                   (detail.empty() ? "" : ": " + detail));
    send_error(w, 502, msg, "server_error");
    return;
  }
  w.end_stream();
}

void ApiServer::handle_config_get(HttpWriter& w) {
  w.send_json(200, config_snapshot().to_json().dump());
}

void ApiServer::handle_config_set(const HttpRequest& req, HttpWriter& w) {
  if (!require_loopback(req, w)) return;
  Json body;
  std::string err;
  if (!Json::parse(req.body, body, err) || !body.is_object()) {
    send_error(w, 400, "invalid JSON body: " + err);
    return;
  }
  const Json& cb = body;
  Config next = config_snapshot();

  if (cb.contains("max_ram")) {
    std::string s = trim(cb["max_ram"].as_string());
    if (s.empty() || to_lower(s) == "auto") {
      next.max_ram_bytes = 0;
    } else {
      auto b = parse_bytes(s);
      if (!b) { send_error(w, 400, "invalid max_ram: " + s); return; }
      next.max_ram_bytes = *b;
    }
  }
  if (cb.contains("max_vram")) {
    std::string s = trim(cb["max_vram"].as_string());
    if (s.empty() || to_lower(s) == "auto") {
      next.max_vram_bytes = 0;
    } else {
      auto b = parse_bytes(s);
      if (!b) { send_error(w, 400, "invalid max_vram: " + s); return; }
      next.max_vram_bytes = *b;
    }
  }
  if (cb.contains("keep_alive")) {
    std::string s = trim(cb["keep_alive"].as_string());
    auto d = parse_duration_sec(s);
    if (!d) { send_error(w, 400, "invalid keep_alive: " + s); return; }
    next.keep_alive_sec = *d;
  }
  if (cb.contains("strict_ram")) next.strict_ram = cb["strict_ram"].as_bool(next.strict_ram);
  if (cb.contains("mmap")) next.use_mmap = cb["mmap"].as_bool(next.use_mmap);
  if (cb.contains("pc_control")) next.pc_control = cb["pc_control"].as_bool(next.pc_control);
  if (cb.contains("kv_cache")) {
    std::string kv = to_lower(trim(cb["kv_cache"].as_string()));
    if (kv != "auto" && !is_valid_kv_type(kv)) {
      send_error(w, 400, "invalid kv_cache: " + kv); return;
    }
    next.kv_cache_k = kv;
    next.kv_cache_v = kv;
  }
  if (cb.contains("flash_attn")) {
    std::string fa = to_lower(trim(cb["flash_attn"].as_string()));
    if (fa != "auto" && fa != "on" && fa != "off") {
      send_error(w, 400, "invalid flash_attn: " + fa); return;
    }
    next.flash_attn = fa;
  }
  if (cb.contains("api_key")) {
    std::string k = trim(cb["api_key"].as_string());
    for (unsigned char ch : k) {
      if (ch < 0x20 || ch == 0x7F) {
        send_error(w, 400, "api_key contains invalid control characters"); return;
      }
    }
    next.api_key = k;
  }
  if (cb.contains("backend_path")) {
    std::string bp = trim(cb["backend_path"].as_string());
    next.backend_path = bp.empty() ? "" : expand_home(bp);
  }

  bool persist = cb.contains("persist") ? cb["persist"].as_bool(true) : true;
  if (persist && !next.save_yaml(err)) {
    send_error(w, 500, "failed to save config.yaml: " + err, "server_error");
    return;
  }
  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    cfg_ = next;
  }
  engine_.update_config(next);
  w.send_json(200, next.to_json().dump());
}

void ApiServer::handle_providers_list(HttpWriter& w) {
  std::lock_guard<std::mutex> lk(providers_mu_);
  Json arr = Json::array();
  for (const auto& p : providers_) arr.push_back(p.to_public_json());
  Json out = Json::object();
  out["providers"] = std::move(arr);
  w.send_json(200, out.dump());
}

void ApiServer::handle_providers_upsert(const HttpRequest& req, HttpWriter& w) {
  Json body;
  std::string err;
  if (!Json::parse(req.body, body, err) || !body.is_object()) {
    send_error(w, 400, "invalid JSON body: " + err);
    return;
  }
  const Json& cb = body;
  std::string name = trim(cb["name"].as_string());
  std::string raw_id = trim(cb["id"].as_string());
  std::string id = sanitize_id(raw_id.empty() ? name : raw_id);
  std::string base_url = strip_trailing_slash(trim(cb["base_url"].as_string()));
  std::string default_model = trim(cb["default_model"].as_string());
  bool has_key_field = cb.contains("api_key");
  std::string api_key = has_key_field ? trim(cb["api_key"].as_string()) : "";
  bool clear_key = cb.contains("clear_key") && cb["clear_key"].as_bool(false);
  bool enabled = cb.contains("enabled") ? cb["enabled"].as_bool(true) : true;

  if (id.empty()) { send_error(w, 400, "missing provider 'name' or 'id'"); return; }
  if (!is_safe_http_url(base_url)) {
    send_error(w, 400, "base_url must be a valid http:// or https:// URL"); return;
  }
  if (name.empty()) name = id;
  if (name.size() > 80) name.resize(80);
  if (default_model.size() > 160) default_model.resize(160);

  std::lock_guard<std::mutex> lk(providers_mu_);
  ApiProvider* existing = nullptr;
  for (auto& p : providers_) {
    if (p.id == id) { existing = &p; break; }
  }
  if (existing) {
    existing->name = name;
    existing->base_url = base_url;
    existing->default_model = default_model;
    existing->enabled = enabled;
    if (clear_key) existing->api_key.clear();
    else if (has_key_field && !api_key.empty()) existing->api_key = api_key;
    if (cb.contains("models") && cb["models"].is_array()) {
      existing->models.clear();
      const Json& ma = cb["models"];
      for (size_t i = 0; i < ma.size() && i < 200; ++i) {
        std::string mid = trim(ma.at(i).as_string());
        if (!mid.empty()) existing->models.push_back(std::move(mid));
      }
    }
  } else {
    ApiProvider p;
    p.id = id;
    p.name = name;
    p.base_url = base_url;
    p.api_key = clear_key ? "" : api_key;
    p.default_model = default_model;
    p.enabled = enabled;
    if (cb.contains("models") && cb["models"].is_array()) {
      const Json& ma = cb["models"];
      for (size_t i = 0; i < ma.size() && i < 200; ++i) {
        std::string mid = trim(ma.at(i).as_string());
        if (!mid.empty()) p.models.push_back(std::move(mid));
      }
    }
    providers_.push_back(std::move(p));
    existing = &providers_.back();
  }

  if (!save_providers_locked(err)) {
    send_error(w, 500, "failed to save providers: " + err, "server_error");
    return;
  }
  Json out = Json::object();
  out["provider"] = existing->to_public_json();
  w.send_json(200, out.dump());
}

void ApiServer::handle_providers_delete(const std::string& id, HttpWriter& w) {
  std::lock_guard<std::mutex> lk(providers_mu_);
  auto it = std::find_if(providers_.begin(), providers_.end(),
                         [&](const ApiProvider& p) { return p.id == id; });
  if (it == providers_.end()) {
    send_error(w, 404, "provider '" + id + "' not found", "not_found_error");
    return;
  }
  providers_.erase(it);
  std::string err;
  if (!save_providers_locked(err)) {
    send_error(w, 500, "failed to save providers: " + err, "server_error");
    return;
  }
  Json out = Json::object();
  out["status"] = "removed";
  out["id"] = id;
  w.send_json(200, out.dump());
}

void ApiServer::handle_providers_test(const std::string& id, HttpWriter& w) {
  ApiProvider provider;
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(providers_mu_);
    for (const auto& p : providers_) {
      if (p.id == id) { provider = p; found = true; break; }
    }
  }
  if (!found) {
    send_error(w, 404, "provider '" + id + "' not found", "not_found_error");
    return;
  }
  std::string curl_bin = find_executable("curl");
  if (curl_bin.empty()) {
    send_error(w, 500, "curl executable not found", "server_error");
    return;
  }
  Config cfg = config_snapshot();
  TempFileGuard hdr_tmp{cfg.home_dir + "/tmp-thdr-" + unique_temp_token() + ".txt"};
  std::string url = strip_trailing_slash(provider.base_url) + "/models";
  std::string auth_cfg = build_curl_auth_config(provider.api_key);
  std::string resp;
  int64_t t0 = monotonic_ms();
  int rc = run_command_io({curl_bin, "-sS", "-K", "-", "-D", hdr_tmp.path,
                           "--connect-timeout", "10", "--max-time", "20", url},
                          &auth_cfg, &resp, true, 22000, 4 * kMiB);
  int64_t ms = monotonic_ms() - t0;
  std::string hdrs;
  read_file_text(hdr_tmp.path, hdrs);
  int code = parse_last_http_status(hdrs);

  if (code < 200 || code >= 300) {
    std::string detail = trim(resp);
    if (detail.size() > 300) detail.resize(300);
    Json out = Json::object();
    out["ok"] = false;
    out["status"] = code;
    out["latency_ms"] = ms;
    out["message"] = code > 0 ? ("HTTP " + std::to_string(code) + (detail.empty() ? "" : ": " + detail))
                              : ("connection failed (rc=" + std::to_string(rc) + ")" + (detail.empty() ? "" : ": " + detail));
    w.send_json(200, out.dump());
    return;
  }

  std::vector<std::string> models;
  Json parsed;
  std::string perr;
  if (Json::parse(resp, parsed, perr) && parsed.is_object() &&
      parsed.contains("data") && parsed["data"].is_array()) {
    const Json& arr = parsed["data"];
    for (size_t i = 0; i < arr.size() && models.size() < 200; ++i) {
      std::string mid = trim(arr.at(i)["id"].as_string());
      if (!mid.empty()) models.push_back(std::move(mid));
    }
    std::sort(models.begin(), models.end());
  }

  ApiProvider updated;
  {
    std::lock_guard<std::mutex> lk(providers_mu_);
    for (auto& p : providers_) {
      if (p.id == id) {
        p.models = models;
        if (p.default_model.empty() && !models.empty()) p.default_model = models.front();
        std::string serr;
        save_providers_locked(serr);
        updated = p;
        break;
      }
    }
  }

  Json out = Json::object();
  out["ok"] = true;
  out["status"] = code;
  out["latency_ms"] = ms;
  out["count"] = static_cast<int>(models.size());
  out["provider"] = updated.to_public_json();
  w.send_json(200, out.dump());
}

void ApiServer::handle_backend_install_start(const HttpRequest& req, HttpWriter& w) {
  if (!require_loopback(req, w)) return;
  bool vulkan = false;
  if (!trim(req.body).empty()) {
    Json body;
    std::string err;
    if (Json::parse(req.body, body, err) && body.is_object()) {
      vulkan = body["vulkan"].as_bool(false) ||
               to_lower(body["gpu"].as_string()) == "vulkan";
    }
  }

  std::lock_guard<std::mutex> lk(install_mu_);
  if (install_.status == "installing") {
    send_error(w, 409, "backend installation is already in progress", "conflict");
    return;
  }
  if (install_thread_.joinable()) install_thread_.join();

  Config cfg = config_snapshot();
  if (!cfg.resolve_backend().empty()) {
    install_ = InstallState{};
    install_.status = "done";
    install_.backend_path = cfg.resolve_backend();
    install_.message = "llama-server is already installed at " + install_.backend_path;
    install_.finished_at = unix_now_sec();
    Json out = Json::object();
    out["status"] = "done";
    out["backend_path"] = install_.backend_path;
    out["message"] = install_.message;
    w.send_json(200, out.dump());
    return;
  }

  install_ = InstallState{};
  install_.status = "installing";
  install_.started_at = unix_now_sec();
  install_.message = "Downloading latest llama-server from ggml-org/llama.cpp…";

  install_thread_ = std::thread([this, cfg, vulkan]() {
    std::string bin_dir = cfg.home_dir + "/bin";
    std::string derr;
    ensure_dir(bin_dir, derr);
    std::string out;
    int rc = -1;
#ifdef _WIN32
    std::string esc_dir;
    for (char c : bin_dir) {
      if (c == '\'') esc_dir += "''";
      else if (c != '\r' && c != '\n') esc_dir.push_back(c);
    }
    std::string pat = vulkan ? "bin-win-vulkan-x64\\.zip$" : "bin-win-cpu-x64\\.zip$";
    std::string ps =
        "$ErrorActionPreference='Stop'; "
        "$BinDir='" + esc_dir + "'; "
        "New-Item -ItemType Directory -Force -Path $BinDir | Out-Null; "
        "$Rel=Invoke-RestMethod -Uri 'https://api.github.com/repos/ggml-org/llama.cpp/releases/latest' -Headers @{'User-Agent'='Simpler-AI'}; "
        "$Asset=$Rel.assets | Where-Object { $_.name -match '" + pat + "' } | Select-Object -First 1; "
        "if (-not $Asset) { $Asset=$Rel.assets | Where-Object { $_.name -match 'bin-win-(cpu|avx2)-x64\\.zip$' } | Select-Object -First 1 }; "
        "if (-not $Asset) { throw 'No matching Windows x64 llama.cpp release asset found.' }; "
        "$Zip=Join-Path $env:TEMP ('llama-' + $Asset.name); "
        "$Tmp=Join-Path $env:TEMP ('llama-ext-' + [Guid]::NewGuid().ToString('N')); "
        "try { "
        "  Invoke-WebRequest -Uri $Asset.browser_download_url -OutFile $Zip -UseBasicParsing; "
        "  Expand-Archive -Path $Zip -DestinationPath $Tmp -Force; "
        "  $Srv=Get-ChildItem -Path $Tmp -Recurse -Filter 'llama-server.exe' | Select-Object -First 1; "
        "  if (-not $Srv) { throw 'llama-server.exe missing from archive' }; "
        "  Copy-Item -Path $Srv.FullName -Destination $BinDir -Force; "
        "  Get-ChildItem -Path $Srv.DirectoryName -Filter '*.dll' | Copy-Item -Destination $BinDir -Force; "
        "  Write-Output ('Installed ' + $Rel.tag_name + ' (' + $Asset.name + ')'); "
        "} finally { "
        "  Remove-Item -Force -ErrorAction SilentlyContinue $Zip; "
        "  Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $Tmp; "
        "}";
    rc = run_command_io({"powershell.exe", "-NoProfile", "-NonInteractive",
                         "-ExecutionPolicy", "Bypass", "-Command", ps},
                        nullptr, &out, true, 300000);
#elif defined(__APPLE__)
    (void)vulkan;
    if (!find_executable("brew").empty()) {
      rc = run_command_io({"brew", "install", "llama.cpp"}, nullptr, &out, true, 300000);
    } else {
      out = "Homebrew not found. Run `brew install llama.cpp` or place llama-server in " + bin_dir;
    }
#else
    std::string esc_dir;
    for (char c : bin_dir) {
      if (c == '\'') esc_dir += "'\\''";
      else esc_dir.push_back(c);
    }
    std::string pat = vulkan ? "ubuntu-vulkan-x64" : "ubuntu-x64";
    std::string sh =
        "set -eu; DEST='" + esc_dir + "'; mkdir -p \"$DEST\"; "
        "TAG=$(curl -fsSL https://api.github.com/repos/ggml-org/llama.cpp/releases/latest "
        "| sed -n 's/.*\"tag_name\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p' | head -n1); "
        "URL=$(curl -fsSL \"https://api.github.com/repos/ggml-org/llama.cpp/releases/tags/$TAG\" "
        "| sed -n 's/.*\"browser_download_url\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p' "
        "| grep -E '" + pat + ".*\\.(tar\\.gz|zip)$' | head -n1); "
        "test -n \"$URL\"; TMP=$(mktemp -d); trap 'rm -rf \"$TMP\"' EXIT; "
        "curl -fsSL \"$URL\" -o \"$TMP/pkg\"; "
        "case \"$URL\" in *.tar.gz) tar -xzf \"$TMP/pkg\" -C \"$TMP\";; *) unzip -q \"$TMP/pkg\" -d \"$TMP\";; esac; "
        "BIN=$(find \"$TMP\" -type f -name llama-server | head -n1); test -n \"$BIN\"; "
        "cp -a \"$(dirname \"$BIN\")\"/* \"$DEST/\"; chmod +x \"$DEST/llama-server\"; "
        "echo \"Installed $TAG\"";
    rc = run_command_io({"/bin/sh", "-c", sh}, nullptr, &out, true, 300000);
#endif
    std::string resolved = config_snapshot().resolve_backend();
    std::lock_guard<std::mutex> glk(install_mu_);
    install_.finished_at = unix_now_sec();
    if (rc == 0 && !resolved.empty()) {
      install_.status = "done";
      install_.backend_path = resolved;
      std::string summary = trim(out);
      if (summary.size() > 240) summary = summary.substr(summary.size() - 240);
      install_.message = summary.empty() ? ("Installed at " + resolved) : summary;
    } else {
      install_.status = "error";
      std::string detail = trim(out);
      if (detail.size() > 400) detail = detail.substr(detail.size() - 400);
      install_.message = detail.empty() ? "Auto-install failed. Install llama.cpp manually." : detail;
    }
  });

  Json out = Json::object();
  out["status"] = "installing";
  out["message"] = install_.message;
  w.send_json(202, out.dump());
}

void ApiServer::handle_backend_install_status(HttpWriter& w) {
  std::lock_guard<std::mutex> lk(install_mu_);
  Json out = Json::object();
  out["status"] = install_.status;
  out["message"] = install_.message;
  out["backend_path"] = install_.backend_path;
  out["started_at"] = install_.started_at;
  out["finished_at"] = install_.finished_at;
  w.send_json(200, out.dump());
}

void ApiServer::handle_pc_route(const HttpRequest& req, HttpWriter& w) {
  if (!require_pc_control(req, w)) return;
  Config cfg = config_snapshot();
  const std::string& p = req.path;

  if (req.method == "GET" && p == "/api/pc/status") {
    w.send_json(200, pc::get_status().dump());
    return;
  }
  if (req.method == "GET" && p == "/api/pc/shortcuts") {
    Json out = Json::object();
    out["shortcuts"] = pc::list_shortcuts();
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "POST" && p == "/api/pc/open") {
    Json body; std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err); return;
    }
    const Json& cb = body;
    std::string target = trim(cb["target"].as_string());
    if (target.empty()) target = trim(cb["url"].as_string());
    if (target.empty()) target = trim(cb["path"].as_string());
    if (target.empty()) { send_error(w, 400, "missing 'target' field"); return; }
    if (!pc::open_target(target, cfg.models_dir, err)) {
      send_error(w, 400, err); return;
    }
    Json out = Json::object();
    out["ok"] = true;
    out["target"] = target;
    out["message"] = "Opened " + target;
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "POST" && p == "/api/pc/volume") {
    Json body; std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err); return;
    }
    const Json& cb = body;
    std::string action = trim(cb["action"].as_string());
    int level = static_cast<int>(cb["level"].as_int(50));
    std::string msg;
    if (!pc::control_volume(action, level, msg, err)) {
      send_error(w, 400, err); return;
    }
    Json out = Json::object();
    out["ok"] = true;
    out["message"] = msg;
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "POST" && p == "/api/pc/power") {
    Json body; std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err); return;
    }
    const Json& cb = body;
    std::string action = to_lower(trim(cb["action"].as_string()));
    bool confirm = cb["confirm"].as_bool(false);
    if (action != "cancel" && !confirm) {
      send_error(w, 400, "power actions require {\"confirm\": true}"); return;
    }
    std::string msg;
    if (!pc::power_action(action, msg, err)) {
      send_error(w, 400, err); return;
    }
    Json out = Json::object();
    out["ok"] = true;
    out["message"] = msg;
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "GET" && p == "/api/pc/processes") {
    int limit = 30;
    std::string lp = parse_query_param(req.query, "limit");
    if (!lp.empty()) limit = std::clamp(std::atoi(lp.c_str()), 1, 100);
    Json out = Json::object();
    out["processes"] = pc::list_processes(limit);
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "POST" && p == "/api/pc/kill") {
    Json body; std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err); return;
    }
    const Json& cb = body;
    if (!cb["confirm"].as_bool(false)) {
      send_error(w, 400, "ending a process requires {\"confirm\": true}"); return;
    }
    int64_t pid = cb["pid"].as_int(0);
    if (!pc::kill_process(pid, err)) {
      send_error(w, 400, err); return;
    }
    Json out = Json::object();
    out["ok"] = true;
    out["pid"] = pid;
    out["message"] = "Terminated PID " + std::to_string(pid);
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "GET" && p == "/api/pc/files") {
    std::string dir = url_decode(parse_query_param(req.query, "path"));
    Json out; std::string err;
    if (!pc::list_directory(dir, cfg.models_dir, out, err)) {
      send_error(w, 400, err); return;
    }
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "GET" && p == "/api/pc/read") {
    std::string fpath = url_decode(parse_query_param(req.query, "path"));
    Json out; std::string err;
    if (!pc::read_text_preview(fpath, 64 * kKiB, out, err)) {
      send_error(w, 400, err); return;
    }
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "GET" && p == "/api/pc/clipboard") {
    std::string text, err;
    if (!pc::get_clipboard(text, err)) {
      send_error(w, 400, err); return;
    }
    Json out = Json::object();
    out["text"] = text;
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "POST" && p == "/api/pc/clipboard") {
    Json body; std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err); return;
    }
    const Json& cb = body;
    std::string text = cb["text"].as_string();
    if (!pc::set_clipboard(text, err)) {
      send_error(w, 400, err); return;
    }
    Json out = Json::object();
    out["ok"] = true;
    out["length"] = static_cast<int64_t>(text.size());
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "POST" && p == "/api/pc/screenshot") {
    std::string fname = "shot-" + std::to_string(unix_now_sec()) + ".png";
    std::string spath = cfg.screenshots_dir + "/" + fname;
    std::string err;
    if (!pc::take_screenshot(spath, err)) {
      send_error(w, 400, err); return;
    }
    {
      std::lock_guard<std::mutex> lk(screenshot_mu_);
      latest_screenshot_path_ = spath;
    }
    std::error_code ec;
    uint64_t sz = fs::file_size(spath, ec);
    Json out = Json::object();
    out["ok"] = true;
    out["path"] = spath;
    out["filename"] = fname;
    out["size_bytes"] = static_cast<int64_t>(sz);
    out["url"] = "/api/pc/screenshot/latest?t=" + std::to_string(monotonic_ms());
    w.send_json(200, out.dump());
    return;
  }
  if (req.method == "GET" && p == "/api/pc/screenshot/latest") {
    std::string spath;
    {
      std::lock_guard<std::mutex> lk(screenshot_mu_);
      spath = latest_screenshot_path_;
    }
    if (spath.empty() || !is_readable_file(spath)) {
      send_error(w, 404, "no screenshot captured yet", "not_found_error"); return;
    }
    std::ifstream f(spath, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    w.send_bytes(200, "image/png", bytes.data(), bytes.size(), "no-store");
    return;
  }
  if (req.method == "POST" && p == "/api/pc/exec") {
    Json body; std::string err;
    if (!Json::parse(req.body, body, err) || !body.is_object()) {
      send_error(w, 400, "invalid JSON body: " + err); return;
    }
    const Json& cb = body;
    if (!cb["confirm"].as_bool(false)) {
      send_error(w, 400, "running a command requires {\"confirm\": true}"); return;
    }
    std::string cmd = cb["command"].as_string();
    std::string shell = cb["shell"].as_string();
    int timeout_ms = static_cast<int>(cb["timeout_ms"].as_int(15000));
    Json res = pc::exec_command(cmd, shell, timeout_ms);
    w.send_json(200, res.dump());
    return;
  }

  send_error(w, 404, "PC control route not found: " + req.method + " " + p, "not_found_error");
}

} // namespace simpler
