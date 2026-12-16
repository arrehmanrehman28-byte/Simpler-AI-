#include "simpler/registry.hpp"
#include "simpler/gguf.hpp"
#include "simpler/util.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace simpler {

Json ModelEntry::to_json() const {
  Json j = Json::object();
  j["name"] = name;
  j["filename"] = filename;
  j["path"] = path;
  j["size_bytes"] = static_cast<int64_t>(size_bytes);
  j["sha256"] = sha256;
  j["source"] = source;
  j["pulled_at"] = pulled_at;
  j["architecture"] = architecture;
  j["quantization"] = quantization;
  j["context_length"] = context_length;
  j["layers"] = layers;
  j["has_chat_template"] = has_chat_template;
  return j;
}

ModelEntry ModelEntry::from_json(const Json& j) {
  ModelEntry e;
  e.name = j["name"].as_string();
  e.filename = j["filename"].as_string();
  e.path = j["path"].as_string();
  e.size_bytes = j["size_bytes"].as_uint();
  e.sha256 = j["sha256"].as_string();
  e.source = j["source"].as_string();
  e.pulled_at = j["pulled_at"].as_string();
  e.architecture = j["architecture"].as_string();
  e.quantization = j["quantization"].as_string();
  e.context_length = static_cast<uint32_t>(j["context_length"].as_uint());
  e.layers = static_cast<uint32_t>(j["layers"].as_uint());
  e.has_chat_template = j["has_chat_template"].as_bool();
  return e;
}

const std::vector<ModelAlias>& builtin_aliases() {
  static const std::vector<ModelAlias> kAliases = {
      {"smollm2:360m",    "bartowski/SmolLM2-360M-Instruct-GGUF",            "SmolLM2-360M-Instruct-Q4_K_M.gguf",            "0.27 GB", "Tiny ultra-fast model (1 GB+ RAM)"},
      {"smollm2:1.7b",    "bartowski/SmolLM2-1.7B-Instruct-GGUF",            "SmolLM2-1.7B-Instruct-Q4_K_M.gguf",            "1.06 GB", "Compact general assistant (2 GB+ RAM)"},
      {"llama3.2:1b",     "bartowski/Llama-3.2-1B-Instruct-GGUF",            "Llama-3.2-1B-Instruct-Q4_K_M.gguf",            "0.81 GB", "Meta Llama 3.2 1B Instruct"},
      {"llama3.2:3b",     "bartowski/Llama-3.2-3B-Instruct-GGUF",            "Llama-3.2-3B-Instruct-Q4_K_M.gguf",            "2.02 GB", "Meta Llama 3.2 3B Instruct"},
      {"llama3.1:8b",     "bartowski/Meta-Llama-3.1-8B-Instruct-GGUF",       "Meta-Llama-3.1-8B-Instruct-Q4_K_M.gguf",       "4.92 GB", "Meta Llama 3.1 8B Instruct"},
      {"qwen2.5:3b",      "bartowski/Qwen2.5-3B-Instruct-GGUF",              "Qwen2.5-3B-Instruct-Q4_K_M.gguf",              "1.93 GB", "Qwen 2.5 3B Instruct"},
      {"qwen2.5:7b",      "bartowski/Qwen2.5-7B-Instruct-GGUF",              "Qwen2.5-7B-Instruct-Q4_K_M.gguf",              "4.68 GB", "Qwen 2.5 7B Instruct"},
      {"qwen2.5-coder:7b","bartowski/Qwen2.5-Coder-7B-Instruct-GGUF",        "Qwen2.5-Coder-7B-Instruct-Q4_K_M.gguf",        "4.68 GB", "Qwen 2.5 Coder 7B Instruct"},
      {"qwen3:4b",        "bartowski/Qwen_Qwen3-4B-GGUF",                    "Qwen_Qwen3-4B-Q4_K_M.gguf",                    "2.50 GB", "Qwen3 4B (hybrid thinking)"},
      {"qwen3:8b",        "bartowski/Qwen_Qwen3-8B-GGUF",                    "Qwen_Qwen3-8B-Q4_K_M.gguf",                    "5.03 GB", "Qwen3 8B (hybrid thinking)"},
      {"phi4-mini",       "bartowski/microsoft_Phi-4-mini-instruct-GGUF",    "microsoft_Phi-4-mini-instruct-Q4_K_M.gguf",    "2.49 GB", "Microsoft Phi-4 Mini Instruct"},
      {"gemma3:4b",       "bartowski/google_gemma-3-4b-it-GGUF",             "google_gemma-3-4b-it-Q4_K_M.gguf",             "2.49 GB", "Google Gemma 3 4B Instruct (text)"},
      {"mistral:7b",      "bartowski/Mistral-7B-Instruct-v0.3-GGUF",         "Mistral-7B-Instruct-v0.3-Q4_K_M.gguf",         "4.37 GB", "Mistral 7B Instruct v0.3"},
      {"deepseek-r1:1.5b","bartowski/DeepSeek-R1-Distill-Qwen-1.5B-GGUF",    "DeepSeek-R1-Distill-Qwen-1.5B-Q4_K_M.gguf",    "1.12 GB", "DeepSeek-R1 Distill Qwen 1.5B"},
      {"deepseek-r1:7b",  "bartowski/DeepSeek-R1-Distill-Qwen-7B-GGUF",      "DeepSeek-R1-Distill-Qwen-7B-Q4_K_M.gguf",      "4.68 GB", "DeepSeek-R1 Distill Qwen 7B"},
  };
  return kAliases;
}

static std::string expand_default_tag(const std::string& spec) {
  std::string l = to_lower(spec);
  if (l == "smollm2") return "smollm2:1.7b";
  if (l == "llama3.2") return "llama3.2:3b";
  if (l == "llama3.1") return "llama3.1:8b";
  if (l == "qwen2.5") return "qwen2.5:7b";
  if (l == "qwen2.5-coder") return "qwen2.5-coder:7b";
  if (l == "qwen3") return "qwen3:4b";
  if (l == "gemma3") return "gemma3:4b";
  if (l == "mistral") return "mistral:7b";
  if (l == "deepseek-r1") return "deepseek-r1:7b";
  return spec;
}

std::string normalize_hf_url(const std::string& url) {
  if (url.find("huggingface.co/") != std::string::npos) {
    size_t pos = url.find("/blob/");
    if (pos != std::string::npos) {
      return url.substr(0, pos) + "/resolve/" + url.substr(pos + 6);
    }
  }
  return url;
}

static std::string derive_name_from_filename(const std::string& fn) {
  std::string base = fs::path(fn).filename().string();
  if (ends_with(to_lower(base), ".gguf")) base.resize(base.size() - 5);
  return to_lower(base);
}

static std::string url_basename(const std::string& url) {
  std::string clean = url;
  size_t q = clean.find_first_of("?#");
  if (q != std::string::npos) clean.resize(q);
  size_t slash = clean.rfind('/');
  if (slash != std::string::npos) clean = clean.substr(slash + 1);
  if (!ends_with(to_lower(clean), ".gguf")) clean += ".gguf";
  return sanitize_filename(clean);
}

ModelRegistry::ModelRegistry(const Config& cfg)
    : models_dir_(cfg.models_dir), custom_aliases_(cfg.custom_aliases) {}

std::string ModelRegistry::manifest_path() const {
  return models_dir_ + "/manifest.json";
}

std::vector<ModelEntry> ModelRegistry::list() const {
  std::vector<ModelEntry> out;
  std::string text;
  if (!read_file_text(manifest_path(), text)) return out;
  Json root;
  std::string err;
  if (!Json::parse(text, root, err) || !root["models"].is_array()) return out;
  for (const auto& item : root["models"].as_array()) {
    if (item.is_object()) out.push_back(ModelEntry::from_json(item));
  }
  return out;
}

std::optional<ModelEntry> ModelRegistry::find(const std::string& name) const {
  std::string target = to_lower(expand_default_tag(name));
  std::string raw_l = to_lower(name);
  for (const auto& e : list()) {
    std::string el = to_lower(e.name);
    if (el == raw_l || el == target || to_lower(e.filename) == raw_l) return e;
  }
  return std::nullopt;
}

bool ModelRegistry::resolve_local(const std::string& spec, std::string& out_name,
                                  std::string& out_path) const {
  if (auto entry = find(spec)) {
    std::error_code ec;
    if (fs::is_regular_file(entry->path, ec)) {
      out_name = entry->name;
      out_path = entry->path;
      return true;
    }
  }
  std::string expanded = expand_home(spec);
  std::error_code ec;
  if (fs::is_regular_file(expanded, ec) &&
      (ends_with(to_lower(expanded), ".gguf") || is_gguf_file(expanded))) {
    out_path = fs::weakly_canonical(expanded, ec).string();
    if (out_path.empty()) out_path = expanded;
    out_name = derive_name_from_filename(out_path);
    return true;
  }
  return false;
}

bool ModelRegistry::is_pullable_spec(const std::string& spec) const {
  std::string s = expand_default_tag(spec);
  std::string l = to_lower(s);
  if (starts_with(l, "http://") || starts_with(l, "https://") ||
      starts_with(l, "hf:") || starts_with(l, "hf.co/")) {
    return true;
  }
  if (custom_aliases_.count(spec) || custom_aliases_.count(s)) return true;
  for (const auto& a : builtin_aliases()) {
    if (to_lower(a.name) == l) return true;
  }
  return false;
}

bool ModelRegistry::query_hf_repo_gguf(const std::string& repo, const std::string& quant_hint,
                                       std::string& out_filename, std::string& err) const {
  if (find_executable("curl").empty()) {
    err = "curl is required to query Hugging Face repositories";
    return false;
  }
  std::string api_url = "https://huggingface.co/api/models/" + repo + "/tree/main";
  std::string body;
  std::vector<std::string> argv = {"curl", "-fsSL", "--connect-timeout", "15", "--", api_url};
  int rc = run_command_capture(argv, body, 15000);
  if (rc != 0) {
    err = "failed to query Hugging Face repo '" + repo + "' (HTTP error or offline)";
    return false;
  }
  Json arr;
  std::string jerr;
  if (!Json::parse(body, arr, jerr) || !arr.is_array()) {
    err = "unexpected Hugging Face API response for '" + repo + "'";
    return false;
  }

  std::vector<std::string> files;
  for (const auto& item : arr.as_array()) {
    if (item["type"].as_string() != "file") continue;
    std::string p = item["path"].as_string();
    if (ends_with(to_lower(p), ".gguf") && p.find("-00001-of-") == std::string::npos &&
        to_lower(p).find("mmproj") == std::string::npos) {
      files.push_back(p);
    }
  }
  if (files.empty()) {
    err = "no single-file .gguf weights found in '" + repo + "'";
    return false;
  }
  std::string q = to_lower(quant_hint.empty() ? "q4_k_m" : quant_hint);
  for (const auto& f : files) {
    if (to_lower(f).find(q) != std::string::npos) {
      out_filename = f;
      return true;
    }
  }
  if (!quant_hint.empty()) {
    err = "no GGUF matching quantization '" + quant_hint + "' in '" + repo + "'";
    return false;
  }
  // Fallback preference order.
  for (const char* pref : {"q4_k_m", "q4_k_s", "q5_k_m", "q8_0", "q4_0"}) {
    for (const auto& f : files) {
      if (to_lower(f).find(pref) != std::string::npos) {
        out_filename = f;
        return true;
      }
    }
  }
  out_filename = files.front();
  return true;
}

bool ModelRegistry::resolve_source(const std::string& spec,
                                   const std::string& custom_name,
                                   std::string& out_name,
                                   std::string& out_filename,
                                   std::string& out_url_or_path,
                                   bool& out_is_local,
                                   std::string& err) const {
  // Check custom aliases (one hop, guarded against cycles via set of depth 4).
  std::string cur = spec;
  for (int hop = 0; hop < 4; ++hop) {
    auto it = custom_aliases_.find(cur);
    if (it == custom_aliases_.end()) break;
    cur = it->second;
  }
  cur = expand_default_tag(cur);
  std::string lower = to_lower(cur);

  // Local file import.
  std::string expanded = expand_home(cur);
  std::error_code ec;
  if (fs::is_regular_file(expanded, ec)) {
    out_is_local = true;
    out_url_or_path = fs::weakly_canonical(expanded, ec).string();
    out_filename = sanitize_filename(fs::path(out_url_or_path).filename().string());
    out_name = custom_name.empty() ? derive_name_from_filename(out_filename) : custom_name;
    return true;
  }

  out_is_local = false;

  // Built-in aliases.
  for (const auto& a : builtin_aliases()) {
    if (to_lower(a.name) == lower) {
      out_name = custom_name.empty() ? a.name : custom_name;
      out_filename = sanitize_filename(a.filename);
      out_url_or_path = "https://huggingface.co/" + a.repo + "/resolve/main/" + a.filename;
      return true;
    }
  }

  // hf:<org>/<repo>[/<file.gguf>|:<quant>] or hf.co/...
  if (starts_with(lower, "hf:") || starts_with(lower, "hf.co/")) {
    std::string rest = starts_with(lower, "hf:") ? cur.substr(3) : cur.substr(6);
    std::string quant;
    size_t colon = rest.rfind(':');
    if (colon != std::string::npos && rest.find('/', colon) == std::string::npos) {
      quant = rest.substr(colon + 1);
      rest.resize(colon);
    }
    auto parts = split(rest, '/');
    if (parts.size() < 2 || parts[0].empty() || parts[1].empty()) {
      err = "invalid Hugging Face reference '" + spec +
            "' (expected hf:<org>/<repo>[:quant] or hf:<org>/<repo>/<file.gguf>)";
      return false;
    }
    std::string repo = parts[0] + "/" + parts[1];
    std::string file;
    if (parts.size() >= 3) {
      for (size_t i = 2; i < parts.size(); ++i) {
        if (i > 2) file += "/";
        file += parts[i];
      }
    } else {
      if (!query_hf_repo_gguf(repo, quant, file, err)) return false;
    }
    out_filename = sanitize_filename(fs::path(file).filename().string());
    out_url_or_path = "https://huggingface.co/" + repo + "/resolve/main/" + file;
    if (!custom_name.empty()) {
      out_name = custom_name;
    } else {
      out_name = derive_name_from_filename(out_filename);
    }
    return true;
  }

  // Direct HTTP(S) URL.
  if (starts_with(lower, "http://") || starts_with(lower, "https://")) {
    out_url_or_path = normalize_hf_url(cur);
    out_filename = url_basename(out_url_or_path);
    out_name = custom_name.empty() ? derive_name_from_filename(out_filename) : custom_name;
    return true;
  }

  err = "unknown model '" + spec + "'. Use a built-in alias (`simpler aliases`), "
        "hf:<org>/<repo>[:quant], a direct GGUF URL, or a local .gguf path.";
  return false;
}

bool ModelRegistry::download_url(const std::string& url, const std::string& dest_part,
                                 bool quiet, std::string& err) const {
  std::string curl_bin = find_executable("curl");
  if (curl_bin.empty()) {
    err = "curl was not found on PATH; please install curl to pull models";
    return false;
  }
  std::string lower = to_lower(url);
  if (!starts_with(lower, "http://") && !starts_with(lower, "https://")) {
    err = "unsupported URL scheme (only http:// and https:// allowed)";
    return false;
  }

  const char* hf_token = std::getenv("HF_TOKEN");
  bool use_token = (hf_token && *hf_token && lower.find("huggingface.co") != std::string::npos);

  std::string cfg_line;
  if (use_token) {
    std::string safe_tok;
    for (const char* p = hf_token; *p; ++p) {
      if (*p != '"' && *p != '\\' && *p != '\r' && *p != '\n') safe_tok.push_back(*p);
    }
    cfg_line = "header = \"Authorization: Bearer " + safe_tok + "\"\n";
  }

  std::vector<std::string> argv = {
      curl_bin, "-f", "-L", "-C", "-",
      "--connect-timeout", "15",
      "--retry", "3",
      "--retry-delay", "2",
      "-o", dest_part,
  };
  if (quiet) {
    argv.push_back("-sS");
  } else {
    argv.push_back("--progress-bar");
  }
  if (use_token) {
    // Read auth header from stdin so HF_TOKEN is never exposed in argv / process listings.
    argv.push_back("-K");
    argv.push_back("-");
  }
  argv.push_back("--");
  argv.push_back(url);

#ifdef _WIN32
  HANDLE rd = nullptr, wr = nullptr;
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  if (use_token) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!::CreatePipe(&rd, &wr, &sa, 0)) {
      err = "failed to create pipe for HF_TOKEN";
      return false;
    }
    ::SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd;
    si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
  }
  PROCESS_INFORMATION pi{};
  std::string cmd = win32_build_command_line(argv);
  DWORD flags = quiet ? CREATE_NO_WINDOW : 0;
  BOOL ok = ::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, use_token ? TRUE : FALSE,
                             flags, nullptr, nullptr, &si, &pi);
  if (rd) ::CloseHandle(rd);
  if (!ok) {
    if (wr) ::CloseHandle(wr);
    err = "CreateProcess failed while launching curl (error " + std::to_string(::GetLastError()) + ")";
    return false;
  }
  ::CloseHandle(pi.hThread);
  if (wr) {
    DWORD written = 0;
    ::WriteFile(wr, cfg_line.data(), static_cast<DWORD>(cfg_line.size()), &written, nullptr);
    ::CloseHandle(wr);
  }
  ::WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  ::GetExitCodeProcess(pi.hProcess, &code);
  ::CloseHandle(pi.hProcess);
  if (code != 0) {
    err = "curl download failed (exit code " + std::to_string(code) + ") for " + url +
          " — partial file kept at " + dest_part + " for resume.";
    return false;
  }
  return true;
#else
  int cfg_pipe[2] = {-1, -1};
  if (use_token && ::pipe(cfg_pipe) != 0) {
    err = "failed to create pipe for HF_TOKEN";
    return false;
  }

  std::vector<char*> cargs;
  cargs.reserve(argv.size() + 1);
  for (auto& a : argv) cargs.push_back(a.data());
  cargs.push_back(nullptr);

  pid_t pid = ::fork();
  if (pid < 0) {
    if (use_token) { ::close(cfg_pipe[0]); ::close(cfg_pipe[1]); }
    err = "fork failed while launching curl";
    return false;
  }
  if (pid == 0) {
    if (use_token) {
      ::close(cfg_pipe[1]);
      ::dup2(cfg_pipe[0], STDIN_FILENO);
      ::close(cfg_pipe[0]);
    }
    ::execvp(curl_bin.c_str(), cargs.data());
    ::_exit(127);
  }

  if (use_token) {
    ::close(cfg_pipe[0]);
    ssize_t ignored = ::write(cfg_pipe[1], cfg_line.data(), cfg_line.size());
    (void)ignored;
    ::close(cfg_pipe[1]);
  }

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) continue;
    err = "waitpid failed for curl";
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    err = "curl download failed (exit code " + std::to_string(code) + ") for " + url +
          " — partial file kept at " + dest_part + " for resume.";
    return false;
  }
  return true;
#endif
}

bool ModelRegistry::save_manifest(const std::vector<ModelEntry>& entries, std::string& err) const {
  if (!ensure_dir(models_dir_, err)) return false;
  Json root = Json::object();
  root["version"] = 1;
  Json arr = Json::array();
  for (const auto& e : entries) arr.push_back(e.to_json());
  root["models"] = std::move(arr);
  return write_file_atomic(manifest_path(), root.dump(2) + "\n", err);
}

bool ModelRegistry::pull(const std::string& spec,
                         const std::string& custom_name,
                         const std::string& expected_sha256,
                         bool quiet,
                         ModelEntry& out_entry,
                         std::string& err) {
  if (!ensure_dir(models_dir_, err)) return false;

  std::string name, filename, src;
  bool is_local = false;
  if (!resolve_source(spec, custom_name, name, filename, src, is_local, err)) return false;

  std::string dest = models_dir_ + "/" + filename;
  std::string part = dest + ".part";

  if (is_local) {
    std::error_code ec;
    if (!quiet) std::cerr << "Importing " << src << " -> " << dest << "\n";
    fs::copy_file(src, part, fs::copy_options::overwrite_existing, ec);
    if (ec) {
      err = "failed to copy model file: " + ec.message();
      return false;
    }
  } else {
    if (!quiet) {
      std::cerr << "Pulling " << name << "\n  from: " << src << "\n  to:   " << dest << "\n";
    }
    if (!download_url(src, part, quiet, err)) return false;
  }

  GgufInfo info;
  std::string gerr;
  if (!read_gguf_info(part, info, gerr)) {
    remove_file_quiet(part);
    err = "downloaded file is not a valid GGUF model (" + gerr + ")";
    return false;
  }

  std::string digest;
  if (!quiet) std::cerr << "Verifying SHA-256...\n";
  if (!sha256_file(part, digest, err)) {
    remove_file_quiet(part);
    return false;
  }
  if (!expected_sha256.empty() && to_lower(digest) != to_lower(expected_sha256)) {
    remove_file_quiet(part);
    err = "SHA-256 mismatch: expected " + to_lower(expected_sha256) + ", got " + digest;
    return false;
  }

  if (!replace_file_atomic(part, dest, err)) {
    err = "failed to finalize model file: " + err;
    remove_file_quiet(part);
    return false;
  }

  ModelEntry entry;
  entry.name = name;
  entry.filename = filename;
  entry.path = dest;
  entry.size_bytes = info.file_size;
  entry.sha256 = digest;
  entry.source = src;
  entry.pulled_at = iso8601_now_utc();
  entry.architecture = info.architecture.empty() ? "unknown" : info.architecture;
  entry.quantization = info.quantization.empty() ? "unknown" : info.quantization;
  entry.context_length = info.context_length;
  entry.layers = info.block_count;
  entry.has_chat_template = info.has_chat_template;

  auto entries = list();
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](const ModelEntry& e) {
                                 return to_lower(e.name) == to_lower(entry.name);
                               }),
                entries.end());
  entries.push_back(entry);
  if (!save_manifest(entries, err)) return false;

  out_entry = entry;
  return true;
}

bool ModelRegistry::remove(const std::string& name, std::string& err) {
  auto entries = list();
  std::string target = to_lower(expand_default_tag(name));
  std::string raw_l = to_lower(name);
  auto it = std::find_if(entries.begin(), entries.end(), [&](const ModelEntry& e) {
    return to_lower(e.name) == raw_l || to_lower(e.name) == target;
  });
  if (it == entries.end()) {
    err = "model not found: " + name;
    return false;
  }
  std::string path = it->path;
  entries.erase(it);

  // Only delete the underlying file if no other manifest entry references it.
  bool shared = std::any_of(entries.begin(), entries.end(),
                            [&](const ModelEntry& e) { return e.path == path; });
  if (!shared && starts_with(path, models_dir_ + "/")) {
    std::error_code ec;
    fs::remove(path, ec);
  }
  return save_manifest(entries, err);
}

std::vector<ModelAlias> ModelRegistry::all_aliases() const {
  auto out = builtin_aliases();
  for (const auto& [k, v] : custom_aliases_) {
    ModelAlias a;
    a.name = k;
    a.repo = "(custom)";
    a.filename = v;
    a.approx_size = "-";
    a.description = "Custom alias -> " + v;
    out.push_back(std::move(a));
  }
  return out;
}

} // namespace simpler
