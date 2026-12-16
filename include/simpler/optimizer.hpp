#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "simpler/config.hpp"
#include "simpler/gguf.hpp"
#include "simpler/hardware.hpp"
#include "simpler/json.hpp"

namespace simpler {

struct SamplingProfile {
  std::string family = "default";
  double temperature = 0.7;
  double top_p = 0.9;
  int top_k = 40;
  double min_p = 0.05;
  double repeat_penalty = 1.05;
  double presence_penalty = 0.0;
  std::string fallback_chat_template; // used only when GGUF has no embedded template
  std::string notes;

  Json to_json() const;
};

struct LoadOverrides {
  std::optional<uint64_t> max_ram_bytes;
  std::optional<uint64_t> max_vram_bytes;
  std::optional<int> ctx_size;
  std::optional<int> gpu_layers;
  std::optional<std::string> kv_cache_k;
  std::optional<std::string> kv_cache_v;
  std::optional<std::string> flash_attn;
  std::optional<int64_t> keep_alive_sec;
  std::optional<int> threads;
  std::optional<int> parallel;
  std::optional<bool> use_mmap;
  std::optional<bool> use_mlock;
  std::optional<bool> strict_ram;

  // Parse override fields from a JSON object (CLI -> /api/load or request body).
  static bool from_json(const Json& j, LoadOverrides& out, std::string& err);
  Json to_json() const;
  bool has_runtime_change() const;
};

struct LoadPlan {
  bool ok = false;
  std::string error;
  std::vector<std::string> warnings;

  uint64_t ram_budget = 0;
  uint64_t vram_budget = 0;
  bool unified_memory = false;
  bool strict_ram = true;
  bool mmap_oversubscribed = false;

  uint64_t weight_bytes = 0;
  uint64_t non_layer_bytes = 0;
  uint64_t per_layer_bytes = 0;
  uint64_t kv_cache_bytes = 0;
  uint64_t compute_buffer_bytes = 0;
  uint64_t runtime_overhead_bytes = 0;
  uint64_t est_ram_bytes = 0;
  uint64_t est_vram_bytes = 0;

  int n_layers = 0;
  int n_gpu_layers = 0; // n_layers + 1 indicates full offload including output head
  int n_cpu_layers = 0;
  int n_ctx = 0;
  int n_ctx_train = 0;
  int batch_size = 512;
  int ubatch_size = 512;
  int threads = 1;
  int parallel = 1;
  int64_t keep_alive_sec = 300;

  std::string kv_cache_k = "f16";
  std::string kv_cache_v = "f16";
  std::string flash_attn = "auto";
  bool use_mmap = true;
  bool use_mlock = false;
  bool use_jinja = false;
  std::string chat_template;

  SamplingProfile sampling;

  // Build exact argv passed to `llama-server` (excluding argv[0] binary path).
  std::vector<std::string> to_llama_args(const std::string& model_path,
                                         const std::string& host,
                                         uint16_t port,
                                         const std::string& alias,
                                         const std::vector<std::string>& extra_args = {}) const;

  Json to_json() const;
};

// Choose recommended sampling parameters and fallback chat template for a model.
SamplingProfile select_sampling_profile(const GgufInfo& info, const std::string& model_name);

// Solve for the optimal (n_ctx, n_gpu_layers, kv_cache_k, kv_cache_v, flash_attn)
// that maximizes model intelligence while staying within the RAM/VRAM budgets.
LoadPlan compute_load_plan(const GgufInfo& info,
                           const std::string& model_name,
                           const HardwareInfo& hw,
                           const Config& cfg,
                           const LoadOverrides& ov = {});

} // namespace simpler
