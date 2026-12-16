#include "simpler/config.hpp"
#include "simpler/gguf.hpp"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <sstream>

namespace fs = std::filesystem;

namespace simpler {
namespace {

std::string strip_yaml_comment(const std::string& line) {
  bool in_single = false;
  bool in_double = false;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (c == '\\' && in_double && i + 1 < line.size()) {
      ++i;
      continue;
    }
    if (c == '\'' && !in_double) in_single = !in_single;
    else if (c == '"' && !in_single) in_double = !in_double;
    else if (c == '#' && !in_single && !in_double &&
             (i == 0 || std::isspace(static_cast<unsigned char>(line[i - 1])))) {
      return line.substr(0, i);
    }
  }
  return line;
}

std::string unquote_yaml(const std::string& raw) {
  std::string s = trim(raw);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '\\' && i + 2 < s.size()) {
        char n = s[++i];
        if (n == 'n') out.push_back('\n');
        else if (n == 't') out.push_back('\t');
        else out.push_back(n);
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }
  if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
    return s.substr(1, s.size() - 2);
  }
  if (s == "~" || to_lower(s) == "null") return "";
  return s;
}

bool parse_bool(const std::string& raw, bool& out) {
  std::string s = to_lower(unquote_yaml(raw));
  if (s == "true" || s == "yes" || s == "on" || s == "1") {
    out = true;
    return true;
  }
  if (s == "false" || s == "no" || s == "off" || s == "0") {
    out = false;
    return true;
  }
  return false;
}

bool parse_int(const std::string& raw, int& out) {
  std::string s = unquote_yaml(raw);
  if (s.empty()) return false;
  char* end = nullptr;
  long v = std::strtol(s.c_str(), &end, 10);
  if (!end || *end != '\0') return false;
  out = static_cast<int>(v);
  return true;
}

std::vector<std::string> parse_inline_list(const std::string& raw) {
  std::vector<std::string> out;
  std::string s = trim(raw);
  if (s.size() < 2 || s.front() != '[' || s.back() != ']') return out;
  s = trim(s.substr(1, s.size() - 2));
  if (s.empty()) return out;
  std::string cur;
  bool in_s = false, in_d = false;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '\'' && !in_d) in_s = !in_s;
    else if (c == '"' && !in_s) in_d = !in_d;
    if (c == ',' && !in_s && !in_d) {
      out.push_back(unquote_yaml(cur));
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!trim(cur).empty()) out.push_back(unquote_yaml(cur));
  return out;
}

bool set_key(Config& cfg, const std::string& section, const std::string& key,
             const std::string& val_raw, std::string& err) {
  std::string val = unquote_yaml(val_raw);
  if (section == "aliases") {
    if (!key.empty() && !val.empty()) cfg.custom_aliases[key] = val;
    return true;
  }
  std::string k = to_lower(key);
  if (k == "host") {
    if (!val.empty()) cfg.host = val;
  } else if (k == "port") {
    int p = 0;
    if (!parse_int(val, p) || p < 1 || p > 65535) {
      err = "invalid port: " + val;
      return false;
    }
    cfg.port = static_cast<uint16_t>(p);
  } else if (k == "webui") {
    if (!parse_bool(val, cfg.webui)) { err = "invalid webui: " + val; return false; }
  } else if (k == "api_key") {
    cfg.api_key = val;
  } else if (k == "pc_control") {
    if (!parse_bool(val, cfg.pc_control)) { err = "invalid pc_control: " + val; return false; }
  } else if (k == "max_ram") {
    auto b = parse_bytes(val);
    if (!b) { err = "invalid max_ram: " + val; return false; }
    cfg.max_ram_bytes = *b;
  } else if (k == "max_vram") {
    auto b = parse_bytes(val);
    if (!b) { err = "invalid max_vram: " + val; return false; }
    cfg.max_vram_bytes = *b;
  } else if (k == "os_reserve") {
    auto b = parse_bytes(val);
    if (!b) { err = "invalid os_reserve: " + val; return false; }
    cfg.os_reserve_bytes = *b;
  } else if (k == "vram_reserve") {
    auto b = parse_bytes(val);
    if (!b) { err = "invalid vram_reserve: " + val; return false; }
    cfg.vram_reserve_bytes = *b;
  } else if (k == "keep_alive") {
    auto d = parse_duration_sec(val);
    if (!d) { err = "invalid keep_alive: " + val; return false; }
    cfg.keep_alive_sec = *d;
  } else if (k == "strict_ram") {
    if (!parse_bool(val, cfg.strict_ram)) { err = "invalid strict_ram: " + val; return false; }
  } else if (k == "mmap" || k == "use_mmap") {
    if (!parse_bool(val, cfg.use_mmap)) { err = "invalid mmap: " + val; return false; }
  } else if (k == "mlock" || k == "use_mlock") {
    if (!parse_bool(val, cfg.use_mlock)) { err = "invalid mlock: " + val; return false; }
  } else if (k == "backend_path" || k == "backend") {
    cfg.backend_path = val.empty() ? "" : expand_home(val);
  } else if (k == "ctx_size") {
    if (to_lower(val) == "auto") cfg.ctx_size = 0;
    else if (!parse_int(val, cfg.ctx_size) || cfg.ctx_size < 0) {
      err = "invalid ctx_size: " + val; return false;
    }
  } else if (k == "max_auto_ctx") {
    if (!parse_int(val, cfg.max_auto_ctx) || cfg.max_auto_ctx < 256) {
      err = "invalid max_auto_ctx: " + val; return false;
    }
  } else if (k == "min_ctx") {
    if (!parse_int(val, cfg.min_ctx) || cfg.min_ctx < 256) {
      err = "invalid min_ctx: " + val; return false;
    }
  } else if (k == "kv_cache") {
    std::string lv = to_lower(val);
    if (lv != "auto" && !is_valid_kv_type(lv)) {
      err = "invalid kv_cache: " + val; return false;
    }
    cfg.kv_cache_k = lv;
    cfg.kv_cache_v = lv;
  } else if (k == "kv_cache_k") {
    std::string lv = to_lower(val);
    if (lv != "auto" && !is_valid_kv_type(lv)) {
      err = "invalid kv_cache_k: " + val; return false;
    }
    cfg.kv_cache_k = lv;
  } else if (k == "kv_cache_v") {
    std::string lv = to_lower(val);
    if (lv != "auto" && !is_valid_kv_type(lv)) {
      err = "invalid kv_cache_v: " + val; return false;
    }
    cfg.kv_cache_v = lv;
  } else if (k == "flash_attn") {
    std::string lv = to_lower(val);
    if (lv == "true") lv = "on";
    if (lv == "false") lv = "off";
    if (lv != "auto" && lv != "on" && lv != "off") {
      err = "invalid flash_attn (expected auto|on|off): " + val; return false;
    }
    cfg.flash_attn = lv;
  } else if (k == "gpu_layers") {
    if (to_lower(val) == "auto") cfg.gpu_layers = -1;
    else if (!parse_int(val, cfg.gpu_layers) || cfg.gpu_layers < -1) {
      err = "invalid gpu_layers: " + val; return false;
    }
  } else if (k == "threads") {
    if (to_lower(val) == "auto") cfg.threads = 0;
    else if (!parse_int(val, cfg.threads) || cfg.threads < 0) {
      err = "invalid threads: " + val; return false;
    }
  } else if (k == "parallel") {
    if (!parse_int(val, cfg.parallel) || cfg.parallel < 1) {
      err = "invalid parallel: " + val; return false;
    }
  } else if (k == "batch_size") {
    if (to_lower(val) == "auto") cfg.batch_size = 0;
    else if (!parse_int(val, cfg.batch_size) || cfg.batch_size < 0) {
      err = "invalid batch_size: " + val; return false;
    }
  } else if (k == "dir" || k == "models_dir") {
    if (!val.empty()) cfg.models_dir = expand_home(val);
  } else if (k == "extra_args") {
    cfg.extra_args = parse_inline_list(val_raw);
  }
  return true;
}

} // namespace

Config Config::defaults() {
  Config c;
  c.home_dir = default_home_dir();
  c.models_dir = c.home_dir + "/models";
  c.config_path = c.home_dir + "/config.yaml";
  c.providers_path = c.home_dir + "/providers.json";
  c.screenshots_dir = c.home_dir + "/screenshots";
  return c;
}

bool Config::apply_yaml(const std::string& yaml_text, std::string& err) {
  std::istringstream ss(yaml_text);
  std::string line;
  std::string section;
  std::string list_key;
  int line_no = 0;

  while (std::getline(ss, line)) {
    ++line_no;
    std::string cleaned = strip_yaml_comment(line);
    if (trim(cleaned).empty()) continue;

    size_t indent = 0;
    while (indent < cleaned.size() && cleaned[indent] == ' ') ++indent;
    std::string body = trim(cleaned);

    if (indent == 0 && !starts_with(body, "- ")) {
      section.clear();
      list_key.clear();
    }

    if (starts_with(body, "- ") && list_key == "extra_args") {
      std::string item = unquote_yaml(body.substr(2));
      if (!item.empty()) extra_args.push_back(item);
      continue;
    }

    size_t colon = body.find(':');
    if (colon == std::string::npos) {
      err = "config.yaml line " + std::to_string(line_no) + ": expected 'key: value'";
      return false;
    }
    std::string key = trim(body.substr(0, colon));
    std::string val = trim(body.substr(colon + 1));

    if (indent == 0 && val.empty()) {
      section = to_lower(key);
      list_key.clear();
      continue;
    }
    if (to_lower(key) == "extra_args" && val.empty()) {
      extra_args.clear();
      list_key = "extra_args";
      continue;
    }
    list_key.clear();
    std::string kerr;
    if (!set_key(*this, section, key, val, kerr)) {
      err = "config.yaml line " + std::to_string(line_no) + ": " + kerr;
      return false;
    }
  }
  return true;
}

bool Config::apply_env(std::string& err) {
  const std::pair<const char*, const char*> env_map[] = {
      {"SIMPLER_HOST", "host"},
      {"SIMPLER_PORT", "port"},
      {"SIMPLER_WEBUI", "webui"},
      {"SIMPLER_API_KEY", "api_key"},
      {"SIMPLER_PC_CONTROL", "pc_control"},
      {"SIMPLER_MAX_RAM", "max_ram"},
      {"SIMPLER_MAX_VRAM", "max_vram"},
      {"SIMPLER_OS_RESERVE", "os_reserve"},
      {"SIMPLER_VRAM_RESERVE", "vram_reserve"},
      {"SIMPLER_KEEP_ALIVE", "keep_alive"},
      {"SIMPLER_STRICT_RAM", "strict_ram"},
      {"SIMPLER_MMAP", "mmap"},
      {"SIMPLER_MLOCK", "mlock"},
      {"SIMPLER_BACKEND", "backend_path"},
      {"SIMPLER_CTX_SIZE", "ctx_size"},
      {"SIMPLER_MAX_AUTO_CTX", "max_auto_ctx"},
      {"SIMPLER_MIN_CTX", "min_ctx"},
      {"SIMPLER_KV_CACHE", "kv_cache"},
      {"SIMPLER_KV_CACHE_K", "kv_cache_k"},
      {"SIMPLER_KV_CACHE_V", "kv_cache_v"},
      {"SIMPLER_FLASH_ATTN", "flash_attn"},
      {"SIMPLER_GPU_LAYERS", "gpu_layers"},
      {"SIMPLER_THREADS", "threads"},
      {"SIMPLER_PARALLEL", "parallel"},
      {"SIMPLER_BATCH_SIZE", "batch_size"},
      {"SIMPLER_MODELS_DIR", "models_dir"},
  };
  for (const auto& [env_name, key] : env_map) {
    if (const char* v = std::getenv(env_name); v && *v) {
      std::string kerr;
      if (!set_key(*this, "", key, v, kerr)) {
        err = std::string(env_name) + ": " + kerr;
        return false;
      }
    }
  }
  return true;
}

bool Config::load(const std::string& explicit_config_path, Config& out, std::string& err) {
  out = Config::defaults();
  std::string cfg_path = explicit_config_path;
  bool must_exist = !explicit_config_path.empty();
  if (cfg_path.empty()) {
    if (const char* env = std::getenv("SIMPLER_CONFIG"); env && *env) {
      cfg_path = expand_home(env);
      must_exist = true;
    } else {
      cfg_path = out.config_path;
    }
  } else {
    cfg_path = expand_home(cfg_path);
  }
  out.config_path = cfg_path;

  std::string text;
  if (read_file_text(cfg_path, text)) {
    if (!out.apply_yaml(text, err)) return false;
  } else if (must_exist) {
    err = "config file not found: " + cfg_path;
    return false;
  }

  if (!out.apply_env(err)) return false;
  if (out.max_auto_ctx < out.min_ctx) out.max_auto_ctx = out.min_ctx;
  return true;
}

namespace {
std::string yaml_quote(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\\' || c == '"') { out.push_back('\\'); out.push_back(c); }
    else if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else if (c != '\r') out.push_back(c);
  }
  out.push_back('"');
  return out;
}
} // namespace

bool Config::save_yaml(std::string& err) const {
  if (!ensure_dir(home_dir, err)) return false;
  std::ostringstream os;
  os << "# Simpler AI configuration (saved by Simpler AI v" << kVersion << ")\n\n"
     << "server:\n"
     << "  host: " << yaml_quote(host) << "\n"
     << "  port: " << port << "\n"
     << "  webui: " << (webui ? "true" : "false") << "\n"
     << "  pc_control: " << (pc_control ? "true" : "false") << "\n";
  if (!api_key.empty()) {
    os << "  api_key: " << yaml_quote(api_key) << "\n";
  }
  os << "\nmemory:\n"
     << "  max_ram: " << (max_ram_bytes > 0 ? yaml_quote(std::to_string(max_ram_bytes / kMiB) + "MB") : "\"auto\"") << "\n"
     << "  max_vram: " << (max_vram_bytes > 0 ? yaml_quote(std::to_string(max_vram_bytes / kMiB) + "MB") : "\"auto\"") << "\n"
     << "  os_reserve: " << yaml_quote(std::to_string(os_reserve_bytes / kMiB) + "MB") << "\n"
     << "  vram_reserve: " << yaml_quote(std::to_string(vram_reserve_bytes / kMiB) + "MB") << "\n"
     << "  keep_alive: " << (keep_alive_sec > 0 ? yaml_quote(std::to_string(keep_alive_sec) + "s") : "\"never\"") << "\n"
     << "  strict_ram: " << (strict_ram ? "true" : "false") << "\n"
     << "  mmap: " << (use_mmap ? "true" : "false") << "\n"
     << "  mlock: " << (use_mlock ? "true" : "false") << "\n"
     << "\ninference:\n"
     << "  backend_path: " << yaml_quote(backend_path) << "\n"
     << "  ctx_size: " << ctx_size << "\n"
     << "  max_auto_ctx: " << max_auto_ctx << "\n"
     << "  min_ctx: " << min_ctx << "\n"
     << "  kv_cache_k: " << yaml_quote(kv_cache_k) << "\n"
     << "  kv_cache_v: " << yaml_quote(kv_cache_v) << "\n"
     << "  flash_attn: " << yaml_quote(flash_attn) << "\n"
     << "  gpu_layers: " << gpu_layers << "\n"
     << "  threads: " << threads << "\n"
     << "  parallel: " << parallel << "\n"
     << "  batch_size: " << batch_size << "\n"
     << "\nmodels:\n"
     << "  dir: " << yaml_quote(models_dir) << "\n";
  if (!custom_aliases.empty()) {
    os << "\naliases:\n";
    for (const auto& [k, v] : custom_aliases) {
      os << "  " << k << ": " << yaml_quote(v) << "\n";
    }
  }
  return write_file_atomic(config_path, os.str(), err);
}

std::string Config::resolve_backend() const {
  if (!backend_path.empty()) {
    return find_executable(backend_path);
  }
  std::vector<std::string> candidates;
  std::string self = self_executable_path();
  fs::path self_dir = fs::path(self).parent_path();
#ifdef _WIN32
  if (!self_dir.empty()) candidates.push_back((self_dir / "llama-server.exe").string());
  candidates.push_back(home_dir + "/bin/llama-server.exe");
  candidates.push_back(".\\llama-server.exe");
  candidates.push_back("llama-server.exe");
#else
  if (!self_dir.empty()) candidates.push_back((self_dir / "llama-server").string());
  candidates.push_back(home_dir + "/bin/llama-server");
  candidates.push_back("./llama-server");
  candidates.push_back("llama-server");
  candidates.push_back("/opt/homebrew/bin/llama-server");
  candidates.push_back("/usr/local/bin/llama-server");
  candidates.push_back("/usr/bin/llama-server");
#endif
  for (const auto& c : candidates) {
    std::string found = find_executable(c);
    if (!found.empty()) return found;
  }
  return "";
}

Json Config::to_json() const {
  Json j = Json::object();
  j["home_dir"] = home_dir;
  j["models_dir"] = models_dir;
  j["config_path"] = config_path;
  j["host"] = host;
  j["port"] = static_cast<int>(port);
  j["webui"] = webui;
  j["has_api_key"] = !api_key.empty();
  j["api_key_masked"] = mask_secret(api_key);
  j["pc_control"] = pc_control;
  j["max_ram_bytes"] = static_cast<int64_t>(max_ram_bytes);
  j["max_vram_bytes"] = static_cast<int64_t>(max_vram_bytes);
  j["os_reserve_bytes"] = static_cast<int64_t>(os_reserve_bytes);
  j["vram_reserve_bytes"] = static_cast<int64_t>(vram_reserve_bytes);
  j["keep_alive_sec"] = keep_alive_sec;
  j["strict_ram"] = strict_ram;
  j["mmap"] = use_mmap;
  j["mlock"] = use_mlock;
  j["backend_path"] = resolve_backend();
  j["ctx_size"] = ctx_size;
  j["max_auto_ctx"] = max_auto_ctx;
  j["min_ctx"] = min_ctx;
  j["kv_cache_k"] = kv_cache_k;
  j["kv_cache_v"] = kv_cache_v;
  j["flash_attn"] = flash_attn;
  j["gpu_layers"] = gpu_layers;
  j["threads"] = threads;
  j["parallel"] = parallel;
  j["batch_size"] = batch_size;
  return j;
}

} // namespace simpler
