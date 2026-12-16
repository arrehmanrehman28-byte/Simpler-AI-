#include "simpler/optimizer.hpp"
#include "simpler/util.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace simpler {

Json SamplingProfile::to_json() const {
  Json j = Json::object();
  j["family"] = family;
  j["temperature"] = temperature;
  j["top_p"] = top_p;
  j["top_k"] = top_k;
  j["min_p"] = min_p;
  j["repeat_penalty"] = repeat_penalty;
  j["presence_penalty"] = presence_penalty;
  j["fallback_chat_template"] = fallback_chat_template;
  j["notes"] = notes;
  return j;
}

bool LoadOverrides::from_json(const Json& j, LoadOverrides& out, std::string& err) {
  out = LoadOverrides{};
  if (!j.is_object()) return true;

  auto read_bytes = [&](const char* key, std::optional<uint64_t>& dst) -> bool {
    if (!j.contains(key) || j[key].is_null()) return true;
    const Json& v = j[key];
    if (v.is_string()) {
      auto b = parse_bytes(v.as_string());
      if (!b) { err = std::string("invalid ") + key + ": " + v.as_string(); return false; }
      dst = *b;
    } else if (v.is_number()) {
      dst = v.as_uint();
    } else {
      err = std::string("invalid type for ") + key;
      return false;
    }
    return true;
  };

  if (!read_bytes("max_ram", out.max_ram_bytes)) return false;
  if (!read_bytes("max_ram_bytes", out.max_ram_bytes)) return false;
  if (!read_bytes("max_vram", out.max_vram_bytes)) return false;
  if (!read_bytes("max_vram_bytes", out.max_vram_bytes)) return false;

  if (j.contains("ctx_size") && !j["ctx_size"].is_null()) {
    int c = static_cast<int>(j["ctx_size"].as_int(-1));
    if (c < 0) { err = "ctx_size must be >= 0"; return false; }
    out.ctx_size = c;
  }
  if (j.contains("gpu_layers") && !j["gpu_layers"].is_null()) {
    if (j["gpu_layers"].is_string() && to_lower(j["gpu_layers"].as_string()) == "auto") {
      out.gpu_layers = -1;
    } else {
      int g = static_cast<int>(j["gpu_layers"].as_int(-2));
      if (g < -1) { err = "gpu_layers must be >= -1"; return false; }
      out.gpu_layers = g;
    }
  }
  if (j.contains("kv_cache") && j["kv_cache"].is_string()) {
    std::string kv = to_lower(j["kv_cache"].as_string());
    if (kv != "auto" && !is_valid_kv_type(kv)) { err = "invalid kv_cache: " + kv; return false; }
    out.kv_cache_k = kv;
    out.kv_cache_v = kv;
  }
  if (j.contains("kv_cache_k") && j["kv_cache_k"].is_string()) {
    std::string kv = to_lower(j["kv_cache_k"].as_string());
    if (kv != "auto" && !is_valid_kv_type(kv)) { err = "invalid kv_cache_k: " + kv; return false; }
    out.kv_cache_k = kv;
  }
  if (j.contains("kv_cache_v") && j["kv_cache_v"].is_string()) {
    std::string kv = to_lower(j["kv_cache_v"].as_string());
    if (kv != "auto" && !is_valid_kv_type(kv)) { err = "invalid kv_cache_v: " + kv; return false; }
    out.kv_cache_v = kv;
  }
  if (j.contains("flash_attn") && j["flash_attn"].is_string()) {
    std::string fa = to_lower(j["flash_attn"].as_string());
    if (fa != "auto" && fa != "on" && fa != "off") {
      err = "invalid flash_attn: " + fa; return false;
    }
    out.flash_attn = fa;
  }
  if (j.contains("keep_alive") && !j["keep_alive"].is_null()) {
    if (j["keep_alive"].is_string()) {
      auto d = parse_duration_sec(j["keep_alive"].as_string());
      if (!d) { err = "invalid keep_alive: " + j["keep_alive"].as_string(); return false; }
      out.keep_alive_sec = *d;
    } else if (j["keep_alive"].is_number()) {
      out.keep_alive_sec = std::max<int64_t>(0, j["keep_alive"].as_int());
    }
  }
  if (j.contains("keep_alive_sec") && j["keep_alive_sec"].is_number()) {
    out.keep_alive_sec = std::max<int64_t>(0, j["keep_alive_sec"].as_int());
  }
  if (j.contains("threads") && j["threads"].is_number()) {
    out.threads = std::max(0, static_cast<int>(j["threads"].as_int()));
  }
  if (j.contains("parallel") && j["parallel"].is_number()) {
    out.parallel = std::max(1, static_cast<int>(j["parallel"].as_int()));
  }
  if (j.contains("mmap") && j["mmap"].is_bool()) out.use_mmap = j["mmap"].as_bool();
  if (j.contains("mlock") && j["mlock"].is_bool()) out.use_mlock = j["mlock"].as_bool();
  if (j.contains("strict_ram") && j["strict_ram"].is_bool()) out.strict_ram = j["strict_ram"].as_bool();
  return true;
}

Json LoadOverrides::to_json() const {
  Json j = Json::object();
  if (max_ram_bytes) j["max_ram_bytes"] = static_cast<int64_t>(*max_ram_bytes);
  if (max_vram_bytes) j["max_vram_bytes"] = static_cast<int64_t>(*max_vram_bytes);
  if (ctx_size) j["ctx_size"] = *ctx_size;
  if (gpu_layers) j["gpu_layers"] = *gpu_layers;
  if (kv_cache_k) j["kv_cache_k"] = *kv_cache_k;
  if (kv_cache_v) j["kv_cache_v"] = *kv_cache_v;
  if (flash_attn) j["flash_attn"] = *flash_attn;
  if (keep_alive_sec) j["keep_alive_sec"] = *keep_alive_sec;
  if (threads) j["threads"] = *threads;
  if (parallel) j["parallel"] = *parallel;
  if (use_mmap) j["mmap"] = *use_mmap;
  if (use_mlock) j["mlock"] = *use_mlock;
  if (strict_ram) j["strict_ram"] = *strict_ram;
  return j;
}

bool LoadOverrides::has_runtime_change() const {
  return max_ram_bytes || max_vram_bytes || ctx_size || gpu_layers ||
         kv_cache_k || kv_cache_v || flash_attn || threads || parallel ||
         use_mmap || use_mlock || strict_ram;
}

std::vector<std::string> LoadPlan::to_llama_args(
    const std::string& model_path,
    const std::string& host,
    uint16_t port,
    const std::string& alias,
    const std::vector<std::string>& extra_args) const {
  std::vector<std::string> args = {
      "--model", model_path,
      "--host", host,
      "--port", std::to_string(port),
      "--alias", alias,
      "--ctx-size", std::to_string(n_ctx),
      "--n-gpu-layers", std::to_string(n_gpu_layers),
      "--parallel", std::to_string(parallel),
      "--batch-size", std::to_string(batch_size),
      "--ubatch-size", std::to_string(ubatch_size),
      "--threads", std::to_string(threads),
      "--flash-attn", flash_attn,
      "--no-webui",
  };
  if (kv_cache_k != "f16") {
    args.push_back("--cache-type-k");
    args.push_back(kv_cache_k);
  }
  if (kv_cache_v != "f16") {
    args.push_back("--cache-type-v");
    args.push_back(kv_cache_v);
  }
  if (!use_mmap) args.push_back("--no-mmap");
  if (use_mlock) args.push_back("--mlock");
  if (use_jinja) {
    args.push_back("--jinja");
  } else if (!chat_template.empty()) {
    args.push_back("--chat-template");
    args.push_back(chat_template);
  }
  for (const auto& a : extra_args) args.push_back(a);
  return args;
}

Json LoadPlan::to_json() const {
  Json j = Json::object();
  j["ok"] = ok;
  if (!error.empty()) j["error"] = error;
  Json w = Json::array();
  for (const auto& s : warnings) w.push_back(s);
  j["warnings"] = std::move(w);
  j["ram_budget_bytes"] = static_cast<int64_t>(ram_budget);
  j["vram_budget_bytes"] = static_cast<int64_t>(vram_budget);
  j["unified_memory"] = unified_memory;
  j["strict_ram"] = strict_ram;
  j["mmap_oversubscribed"] = mmap_oversubscribed;
  j["weight_bytes"] = static_cast<int64_t>(weight_bytes);
  j["kv_cache_bytes"] = static_cast<int64_t>(kv_cache_bytes);
  j["compute_buffer_bytes"] = static_cast<int64_t>(compute_buffer_bytes);
  j["runtime_overhead_bytes"] = static_cast<int64_t>(runtime_overhead_bytes);
  j["est_ram_bytes"] = static_cast<int64_t>(est_ram_bytes);
  j["est_vram_bytes"] = static_cast<int64_t>(est_vram_bytes);
  j["n_layers"] = n_layers;
  j["n_gpu_layers"] = n_gpu_layers;
  j["n_cpu_layers"] = n_cpu_layers;
  j["n_ctx"] = n_ctx;
  j["n_ctx_train"] = n_ctx_train;
  j["batch_size"] = batch_size;
  j["ubatch_size"] = ubatch_size;
  j["threads"] = threads;
  j["parallel"] = parallel;
  j["keep_alive_sec"] = keep_alive_sec;
  j["kv_cache_k"] = kv_cache_k;
  j["kv_cache_v"] = kv_cache_v;
  j["flash_attn"] = flash_attn;
  j["mmap"] = use_mmap;
  j["mlock"] = use_mlock;
  j["jinja"] = use_jinja;
  j["chat_template"] = chat_template;
  j["sampling"] = sampling.to_json();
  return j;
}

SamplingProfile select_sampling_profile(const GgufInfo& info, const std::string& model_name) {
  std::string hint = to_lower(info.name + " " + model_name + " " + info.architecture);
  SamplingProfile p;

  if (hint.find("deepseek-r1") != std::string::npos || hint.find("r1-distill") != std::string::npos) {
    p.family = "deepseek-r1";
    p.temperature = 0.6;
    p.top_p = 0.95;
    p.top_k = 40;
    p.min_p = 0.0;
    p.repeat_penalty = 1.0;
    p.fallback_chat_template = "deepseek3";
    p.notes = "DeepSeek-R1 reasoning preset (avoids greedy loops, keeps CoT coherent)";
  } else if (hint.find("qwen3") != std::string::npos || info.architecture == "qwen3") {
    p.family = "qwen3";
    p.temperature = 0.6;
    p.top_p = 0.95;
    p.top_k = 20;
    p.min_p = 0.0;
    p.repeat_penalty = 1.0;
    p.presence_penalty = 1.0; // official Qwen3 quantized recommendation against repetition
    p.fallback_chat_template = "chatml";
    p.notes = "Qwen3 preset (model-card non-greedy sampling + presence_penalty)";
  } else if (hint.find("qwen2") != std::string::npos || info.architecture == "qwen2") {
    p.family = "qwen2.5";
    p.temperature = 0.7;
    p.top_p = 0.8;
    p.top_k = 20;
    p.min_p = 0.0;
    p.repeat_penalty = 1.05;
    p.fallback_chat_template = "chatml";
    p.notes = "Qwen2.5 preset (temp 0.7, top_p 0.8, top_k 20)";
  } else if (hint.find("llama-3") != std::string::npos || hint.find("llama3") != std::string::npos) {
    p.family = "llama3";
    p.temperature = 0.6;
    p.top_p = 0.9;
    p.top_k = 40;
    p.min_p = 0.05;
    p.repeat_penalty = 1.05;
    p.fallback_chat_template = "llama3";
    p.notes = "Llama 3 preset (temp 0.6, top_p 0.9)";
  } else if (hint.find("gemma") != std::string::npos || starts_with(info.architecture, "gemma")) {
    p.family = "gemma";
    p.temperature = 1.0;
    p.top_p = 0.95;
    p.top_k = 64;
    p.min_p = 0.0;
    p.repeat_penalty = 1.0;
    p.fallback_chat_template = "gemma";
    p.notes = "Gemma preset (temp 1.0, top_p 0.95, top_k 64)";
  } else if (hint.find("phi-4") != std::string::npos || hint.find("phi4") != std::string::npos ||
             hint.find("phi3") != std::string::npos || info.architecture == "phi3") {
    p.family = "phi";
    p.temperature = 0.7;
    p.top_p = 0.95;
    p.top_k = 40;
    p.min_p = 0.05;
    p.repeat_penalty = 1.05;
    p.fallback_chat_template = "phi4";
    p.notes = "Phi-3/4 preset";
  } else if (hint.find("mistral") != std::string::npos || hint.find("mixtral") != std::string::npos) {
    p.family = "mistral";
    p.temperature = 0.7;
    p.top_p = 0.95;
    p.top_k = 40;
    p.min_p = 0.05;
    p.repeat_penalty = 1.05;
    p.fallback_chat_template = "mistral-v3";
    p.notes = "Mistral preset";
  } else if (hint.find("smollm") != std::string::npos) {
    p.family = "smollm2";
    p.temperature = 0.6;
    p.top_p = 0.9;
    p.top_k = 40;
    p.min_p = 0.05;
    p.repeat_penalty = 1.1;
    p.fallback_chat_template = "chatml";
    p.notes = "SmolLM2 compact-model preset";
  } else {
    p.notes = "Balanced default preset (temp 0.7, top_p 0.9, min_p 0.05)";
  }
  return p;
}

namespace {

// Estimate ggml scratchpad / compute graph buffer size for a given context and batch.
uint64_t estimate_compute_buffer(uint32_t embd, int batch, int n_ctx, bool fa_on) {
  uint64_t d = embd > 0 ? embd : 2048;
  uint64_t act = static_cast<uint64_t>(batch) * d * 16ULL;
  // Flash Attention keeps attention score memory O(1) instead of O(n_ctx) per batch tile.
  uint64_t attn = static_cast<uint64_t>(n_ctx) * (fa_on ? 3072ULL : 12288ULL);
  uint64_t total = 64 * kMiB + act + attn;
  return std::clamp<uint64_t>(total, 64 * kMiB, 1536 * kMiB);
}

std::vector<int> build_ctx_candidates(int min_ctx, int max_ctx) {
  std::set<int, std::greater<int>> s;
  s.insert(min_ctx);
  s.insert(max_ctx);
  const int powers[] = {512, 1024, 1536, 2048, 3072, 4096, 6144, 8192,
                        12288, 16384, 24576, 32768, 49152, 65536, 98304, 131072, 262144};
  for (int p : powers) {
    if (p >= min_ctx && p <= max_ctx) s.insert(p);
  }
  for (int c = min_ctx; c <= max_ctx;) {
    s.insert(c);
    if (c < 4096) c += 256;
    else if (c < 16384) c += 512;
    else if (c < 65536) c += 1024;
    else c += 4096;
  }
  return std::vector<int>(s.begin(), s.end());
}

struct Placement {
  bool fits = false;
  int n_ctx = 0;
  int n_gpu_layers = 0;
  uint64_t kv_bytes = 0;
  uint64_t compute_bytes = 0;
  uint64_t est_ram = 0;
  uint64_t est_vram = 0;
};

struct CandidateResult {
  std::string kv_k;
  std::string kv_v;
  std::string flash_attn;
  Placement best;
};

} // namespace

LoadPlan compute_load_plan(const GgufInfo& info,
                           const std::string& model_name,
                           const HardwareInfo& hw,
                           const Config& cfg,
                           const LoadOverrides& ov) {
  LoadPlan plan;
  plan.weight_bytes = info.file_size;
  plan.n_layers = info.block_count > 0 ? static_cast<int>(info.block_count) : 32;
  plan.n_ctx_train = info.context_length > 0 ? static_cast<int>(info.context_length) : 8192;
  plan.sampling = select_sampling_profile(info, model_name);
  plan.use_jinja = info.has_chat_template;
  if (!plan.use_jinja) plan.chat_template = plan.sampling.fallback_chat_template;

  plan.use_mmap = ov.use_mmap.value_or(cfg.use_mmap);
  plan.use_mlock = ov.use_mlock.value_or(cfg.use_mlock);
  plan.strict_ram = ov.strict_ram.value_or(cfg.strict_ram);
  plan.parallel = std::max(1, ov.parallel.value_or(cfg.parallel));
  plan.keep_alive_sec = ov.keep_alive_sec.value_or(cfg.keep_alive_sec);
  plan.threads = ov.threads.value_or(cfg.threads);
  if (plan.threads <= 0) plan.threads = std::max(1, hw.cpu_cores);

  const uint64_t req_max_ram = ov.max_ram_bytes.value_or(cfg.max_ram_bytes);
  const uint64_t req_max_vram = ov.max_vram_bytes.value_or(cfg.max_vram_bytes);
  const int req_ctx = ov.ctx_size.value_or(cfg.ctx_size);
  const int req_ngl = ov.gpu_layers.value_or(cfg.gpu_layers);
  const std::string req_kv_k = to_lower(ov.kv_cache_k.value_or(cfg.kv_cache_k));
  const std::string req_kv_v = to_lower(ov.kv_cache_v.value_or(cfg.kv_cache_v));
  const std::string req_fa = to_lower(ov.flash_attn.value_or(cfg.flash_attn));

  // 1. Validate explicit KV/Flash-Attention compatibility.
  if (req_kv_v != "auto" && is_quantized_kv_type(req_kv_v) && req_fa == "off") {
    plan.error = "kv_cache_v=" + req_kv_v +
                 " requires Flash Attention in llama.cpp. Remove --flash-attn off or use --kv-cache-v f16.";
    return plan;
  }

  // 2. Compute safe host RAM budget.
  if (req_max_ram > 0) {
    plan.ram_budget = req_max_ram;
    if (hw.ram_available > 0) {
      uint64_t floor_guard = std::min<uint64_t>(256 * kMiB, hw.ram_available / 10);
      uint64_t host_safe = hw.ram_available - floor_guard;
      if (plan.ram_budget > host_safe) {
        plan.warnings.push_back("Requested max RAM (" + format_bytes(req_max_ram) +
                                ") exceeds currently available host RAM (" +
                                format_bytes(hw.ram_available) + "); clamping budget to " +
                                format_bytes(host_safe) + " to prevent OOM.");
        plan.ram_budget = host_safe;
      }
    }
  } else {
    uint64_t reserve = cfg.os_reserve_bytes;
    if (hw.ram_total > 0) {
      uint64_t cap_reserve = std::max<uint64_t>(256 * kMiB, hw.ram_total / 5);
      reserve = std::min(reserve, cap_reserve);
    }
    plan.ram_budget = (hw.ram_available > reserve) ? (hw.ram_available - reserve)
                                                 : (hw.ram_available / 2);
  }

  // 3. Compute VRAM budget (unified memory shares the RAM budget — never double-count).
  plan.unified_memory = hw.has_unified_memory();
  const uint64_t free_vram = hw.free_vram();
  if (req_ngl == 0 || hw.gpus.empty()) {
    plan.vram_budget = 0;
  } else if (plan.unified_memory) {
    uint64_t metal_cap = free_vram > 0 ? free_vram : plan.ram_budget;
    uint64_t v = (req_max_vram > 0) ? std::min(req_max_vram, metal_cap) : metal_cap;
    plan.vram_budget = std::min(v, plan.ram_budget);
  } else {
    if (req_max_vram > 0) {
      plan.vram_budget = (free_vram > 0) ? std::min(req_max_vram, free_vram) : req_max_vram;
    } else {
      uint64_t vres = std::min(cfg.vram_reserve_bytes, free_vram / 5);
      plan.vram_budget = (free_vram > vres) ? (free_vram - vres) : 0;
    }
  }

  // 4. Weight partitioning (embeddings + lm_head vs. transformer blocks).
  double non_layer_frac = (plan.weight_bytes < 1536 * kMiB) ? 0.12 : 0.08;
  plan.non_layer_bytes = static_cast<uint64_t>(static_cast<double>(plan.weight_bytes) * non_layer_frac);
  uint64_t layer_total = plan.weight_bytes - plan.non_layer_bytes;
  plan.per_layer_bytes = (plan.n_layers > 0) ? (layer_total / static_cast<uint64_t>(plan.n_layers)) : layer_total;
  plan.runtime_overhead_bytes = (plan.weight_bytes < 1 * kGiB) ? (96 * kMiB) : (128 * kMiB);

  // Choose batch size according to hardware and available RAM.
  if (cfg.batch_size > 0) {
    plan.batch_size = cfg.batch_size;
  } else if (plan.vram_budget >= 4 * kGiB) {
    plan.batch_size = 2048;
  } else if (plan.ram_budget < 2 * kGiB) {
    plan.batch_size = 256;
  } else {
    plan.batch_size = 512;
  }
  plan.ubatch_size = std::min(plan.batch_size, 512);

  // 5. Context search bounds.
  int cap_ctx = req_ctx > 0 ? req_ctx : std::min(plan.n_ctx_train, cfg.max_auto_ctx);
  int floor_ctx = req_ctx > 0 ? req_ctx : std::min({cfg.min_ctx, cap_ctx, plan.n_ctx_train});
  floor_ctx = std::max(256, floor_ctx);
  if (cap_ctx < floor_ctx) cap_ctx = floor_ctx;
  if (req_ctx > 0 && info.context_length > 0 && req_ctx > static_cast<int>(info.context_length)) {
    plan.warnings.push_back("Requested ctx_size (" + std::to_string(req_ctx) +
                            ") exceeds model's native context_length (" +
                            std::to_string(info.context_length) +
                            "); quality may degrade without YaRN RoPE scaling.");
  }
  const int comfort_ctx = (req_ctx > 0) ? req_ctx : std::min(cap_ctx, 8192);
  const std::vector<int> ctx_list =
      (req_ctx > 0) ? std::vector<int>{req_ctx} : build_ctx_candidates(floor_ctx, cap_ctx);

  // 6. Build KV-cache candidate pairs ordered from highest quality to smallest footprint.
  std::vector<std::pair<std::string, std::string>> kv_pairs;
  if (req_kv_k != "auto" && req_kv_v != "auto") {
    kv_pairs.emplace_back(req_kv_k, req_kv_v);
  } else if (req_kv_k == "auto" && req_kv_v == "auto") {
    kv_pairs.emplace_back("f16", "f16");
    if (req_fa != "off") {
      kv_pairs.emplace_back("q8_0", "q8_0");
      kv_pairs.emplace_back("q4_0", "q4_0");
    } else {
      // Quantizing only K is still allowed without Flash Attention.
      kv_pairs.emplace_back("q8_0", "f16");
      kv_pairs.emplace_back("q4_0", "f16");
    }
  } else if (req_kv_k == "auto") {
    kv_pairs.emplace_back("f16", req_kv_v);
    kv_pairs.emplace_back("q8_0", req_kv_v);
    kv_pairs.emplace_back("q4_0", req_kv_v);
  } else {
    kv_pairs.emplace_back(req_kv_k, "f16");
    if (req_fa != "off") {
      kv_pairs.emplace_back(req_kv_k, "q8_0");
      kv_pairs.emplace_back(req_kv_k, "q4_0");
    }
  }

  const int full_ngl = plan.n_layers + 1; // offloads output head as well as all layers
  const int min_ngl = (req_ngl >= 0) ? std::min(req_ngl, full_ngl) : 0;
  const int max_ngl = (req_ngl >= 0) ? std::min(req_ngl, full_ngl)
                                     : (plan.vram_budget > 0 ? full_ngl : 0);

  auto eval = [&](int ngl, int n_ctx, const std::string& kv_k, const std::string& kv_v,
                  bool fa_on) -> Placement {
    Placement pl;
    pl.n_ctx = n_ctx;
    pl.n_gpu_layers = ngl;
    double kv_bpt = info.kv_bytes_per_token(kv_k, kv_v);
    pl.kv_bytes = static_cast<uint64_t>(
        std::ceil(kv_bpt * static_cast<double>(n_ctx) * static_cast<double>(plan.parallel)));
    pl.compute_bytes = estimate_compute_buffer(info.embedding_length, plan.batch_size, n_ctx, fa_on);

    if (plan.vram_budget == 0 || ngl == 0) {
      pl.est_vram = 0;
      pl.est_ram = plan.weight_bytes + pl.kv_bytes + pl.compute_bytes + plan.runtime_overhead_bytes;
      pl.fits = (pl.est_ram <= plan.ram_budget);
      return pl;
    }

    if (plan.unified_memory) {
      // Single shared memory pool on Apple Silicon: avoid double counting.
      uint64_t gpu_blocks = static_cast<uint64_t>(std::min(ngl, plan.n_layers));
      uint64_t gpu_w = gpu_blocks * plan.per_layer_bytes +
                       (ngl > plan.n_layers ? plan.non_layer_bytes : 0);
      double frac = plan.n_layers > 0 ? static_cast<double>(gpu_blocks) / plan.n_layers : 1.0;
      uint64_t gpu_kv = static_cast<uint64_t>(static_cast<double>(pl.kv_bytes) * frac);
      uint64_t total = plan.weight_bytes + pl.kv_bytes + pl.compute_bytes + plan.runtime_overhead_bytes;
      pl.est_vram = gpu_w + gpu_kv + pl.compute_bytes;
      pl.est_ram = total;
      pl.fits = (total <= plan.ram_budget) && (pl.est_vram <= plan.vram_budget);
      return pl;
    }

    // Discrete GPU: offloaded layers and their KV slices move from RAM into VRAM.
    int gpu_blocks = std::min(ngl, plan.n_layers);
    int cpu_blocks = plan.n_layers - gpu_blocks;
    bool full = (ngl > plan.n_layers);
    uint64_t gpu_w = static_cast<uint64_t>(gpu_blocks) * plan.per_layer_bytes +
                     (full ? plan.non_layer_bytes : 0);
    uint64_t cpu_w = static_cast<uint64_t>(cpu_blocks) * plan.per_layer_bytes +
                     (full ? 0 : plan.non_layer_bytes);
    double frac = plan.n_layers > 0 ? static_cast<double>(gpu_blocks) / plan.n_layers : 0.0;
    uint64_t gpu_kv = static_cast<uint64_t>(static_cast<double>(pl.kv_bytes) * frac);
    uint64_t cpu_kv = pl.kv_bytes - gpu_kv;
    uint64_t gpu_comp = full ? pl.compute_bytes : (pl.compute_bytes * 7) / 10;
    uint64_t cpu_comp = full ? 0 : (pl.compute_bytes - gpu_comp);
    // Keep a small staging buffer in RAM even on full discrete GPU offload.
    uint64_t ram_staging = full ? std::min<uint64_t>(plan.non_layer_bytes, 256 * kMiB) : 0;

    pl.est_vram = gpu_w + gpu_kv + gpu_comp;
    pl.est_ram = cpu_w + cpu_kv + cpu_comp + plan.runtime_overhead_bytes + ram_staging;
    pl.fits = (pl.est_vram <= plan.vram_budget) && (pl.est_ram <= plan.ram_budget);
    return pl;
  };

  auto max_ngl_for_ctx = [&](int n_ctx, const std::string& kv_k, const std::string& kv_v,
                             bool fa_on, Placement& out_pl) -> bool {
    // Search from highest offload down to preserve speed; on tight VRAM, fewer GPU layers may fit.
    for (int ngl = max_ngl; ngl >= min_ngl; --ngl) {
      Placement pl = eval(ngl, n_ctx, kv_k, kv_v, fa_on);
      if (pl.fits) {
        out_pl = pl;
        return true;
      }
    }
    return false;
  };

  std::vector<CandidateResult> results;
  for (const auto& [kv_k, kv_v] : kv_pairs) {
    CandidateResult cr;
    cr.kv_k = kv_k;
    cr.kv_v = kv_v;
    bool need_fa = is_quantized_kv_type(kv_v);
    cr.flash_attn = need_fa ? "on" : req_fa;
    bool fa_on = (cr.flash_attn != "off");

    if (plan.vram_budget > 0 && !plan.unified_memory && req_ctx == 0) {
      // Discrete GPU rule: lock in the best GPU offload achievable at baseline context (up to 4096)
      // so we don't sacrifice 5-10x GPU throughput just to spill layers onto CPU for huge context.
      int baseline = std::min(cap_ctx, std::max(floor_ctx, 4096));
      Placement base_pl;
      if (max_ngl_for_ctx(baseline, kv_k, kv_v, fa_on, base_pl)) {
        int target_ngl = base_pl.n_gpu_layers;
        for (int c : ctx_list) {
          if (c < baseline) break;
          Placement pl = eval(target_ngl, c, kv_k, kv_v, fa_on);
          if (pl.fits) {
            cr.best = pl;
            break;
          }
        }
      }
    }

    if (!cr.best.fits) {
      // CPU-only, unified memory, explicit ctx, or tight discrete GPU: pick largest fitting ctx.
      for (int c : ctx_list) {
        Placement pl;
        if (max_ngl_for_ctx(c, kv_k, kv_v, fa_on, pl)) {
          cr.best = pl;
          break;
        }
      }
    }
    results.push_back(std::move(cr));
  }

  // 7. Pick best candidate across KV-cache types:
  //    Prefer highest precision (f16 > q8_0 > q4_0) that meets comfort_ctx at max achievable GPU offload.
  int best_idx = -1;
  int peak_ngl_at_comfort = -1;
  for (const auto& r : results) {
    if (r.best.fits && r.best.n_ctx >= comfort_ctx && r.best.n_gpu_layers > peak_ngl_at_comfort) {
      peak_ngl_at_comfort = r.best.n_gpu_layers;
    }
  }
  for (size_t i = 0; i < results.size(); ++i) {
    const auto& r = results[i];
    if (r.best.fits && r.best.n_ctx >= comfort_ctx && r.best.n_gpu_layers == peak_ngl_at_comfort) {
      best_idx = static_cast<int>(i);
      break;
    }
  }
  if (best_idx < 0) {
    // None hit comfort_ctx: prefer the one reaching >= 4096 (or floor_ctx) with highest ctx/offload.
    int best_score_ctx = -1;
    for (size_t i = 0; i < results.size(); ++i) {
      const auto& r = results[i];
      if (!r.best.fits) continue;
      if (best_idx < 0 || r.best.n_ctx > best_score_ctx) {
        best_idx = static_cast<int>(i);
        best_score_ctx = r.best.n_ctx;
      }
    }
  }

  if (best_idx < 0) {
    // 8. Nothing fit within hard budgets — evaluate minimum requirement and mmap overflow fallback.
    const auto& smallest = results.back();
    int min_c = (req_ctx > 0) ? req_ctx : std::min(floor_ctx, 512);
    Placement probe = eval(min_ngl, min_c, smallest.kv_k, smallest.kv_v, smallest.flash_attn != "off");

    // Non-evictable working set: KV cache + compute buffers + runtime overhead + hot weight slice.
    uint64_t working_set = probe.kv_bytes + probe.compute_bytes + plan.runtime_overhead_bytes +
                           std::min<uint64_t>(plan.weight_bytes / 4, plan.weight_bytes);

    if (plan.use_mmap && !plan.use_mlock && !plan.strict_ram && working_set <= plan.ram_budget &&
        (probe.est_vram <= plan.vram_budget)) {
      plan.ok = true;
      plan.mmap_oversubscribed = true;
      plan.kv_cache_k = smallest.kv_k;
      plan.kv_cache_v = smallest.kv_v;
      plan.flash_attn = smallest.flash_attn;
      plan.n_ctx = min_c;
      plan.n_gpu_layers = min_ngl;
      plan.n_cpu_layers = std::max(0, plan.n_layers - std::min(min_ngl, plan.n_layers));
      plan.kv_cache_bytes = probe.kv_bytes;
      plan.compute_buffer_bytes = probe.compute_bytes;
      plan.est_ram_bytes = working_set;
      plan.est_vram_bytes = probe.est_vram;
      plan.warnings.push_back("Model footprint (" + format_bytes(probe.est_ram) +
                              ") exceeds RAM budget (" + format_bytes(plan.ram_budget) +
                              "). Running with mmap demand-paging (strict_ram=false); inference will be slower.");
      return plan;
    }

    plan.error = "Model '" + model_name + "' requires at least " + format_bytes(probe.est_ram) +
                 " RAM (weights " + format_bytes(plan.weight_bytes) + ", KV " +
                 format_bytes(probe.kv_bytes) + " @ ctx " + std::to_string(min_c) + " " +
                 smallest.kv_k + "/" + smallest.kv_v + ", buffers+overhead " +
                 format_bytes(probe.compute_bytes + plan.runtime_overhead_bytes) +
                 "), which exceeds your " + format_bytes(plan.ram_budget) + " RAM limit. "
                 "Raise --max-ram, pick a smaller quantization, lower --ctx, or pass "
                 "--allow-mmap-overflow to stream weights from disk via mmap.";
    return plan;
  }

  const auto& chosen = results[static_cast<size_t>(best_idx)];
  plan.ok = true;
  plan.kv_cache_k = chosen.kv_k;
  plan.kv_cache_v = chosen.kv_v;
  plan.flash_attn = chosen.flash_attn;
  plan.n_ctx = chosen.best.n_ctx;
  plan.n_gpu_layers = chosen.best.n_gpu_layers;
  plan.n_cpu_layers = std::max(0, plan.n_layers - std::min(plan.n_gpu_layers, plan.n_layers));
  plan.kv_cache_bytes = chosen.best.kv_bytes;
  plan.compute_buffer_bytes = chosen.best.compute_bytes;
  plan.est_ram_bytes = chosen.best.est_ram;
  plan.est_vram_bytes = chosen.best.est_vram;

  if (req_kv_k == "auto" && plan.kv_cache_k != "f16") {
    plan.warnings.push_back("Auto-enabled KV-cache quantization (" + plan.kv_cache_k + "/" +
                            plan.kv_cache_v + ", flash-attn=" + plan.flash_attn +
                            ") to maximize context window inside " +
                            format_bytes(plan.ram_budget) + ".");
  }
  if (plan.use_mlock && plan.est_ram_bytes > (hw.ram_available * 85) / 100 && hw.ram_available > 0) {
    plan.warnings.push_back("mlock is enabled and uses >85% of available RAM; this risks system stalls.");
  }
  return plan;
}

} // namespace simpler
