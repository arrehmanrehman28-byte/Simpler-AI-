#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "simpler/json.hpp"
#include "simpler/util.hpp"

namespace simpler {

struct Config {
  // Locations.
  std::string home_dir;
  std::string models_dir;
  std::string config_path;
  std::string providers_path;
  std::string screenshots_dir;

  // HTTP server.
  std::string host = "127.0.0.1";
  uint16_t port = 11434;
  bool webui = true;       // serve built-in embedded Web Studio on / and /ui
  std::string api_key;     // optional Bearer / X-API-Key protecting /v1/* and /api/*
  bool pc_control = true;  // allow loopback-only /api/pc/* desktop control endpoints

  // Memory limits and unloading.
  uint64_t max_ram_bytes = 0;           // 0 = auto (available RAM - os_reserve)
  uint64_t max_vram_bytes = 0;          // 0 = auto (free VRAM - vram_reserve)
  uint64_t os_reserve_bytes = 1 * kGiB; // headroom kept for OS
  uint64_t vram_reserve_bytes = 384 * kMiB;
  int64_t keep_alive_sec = 300;         // 5 minutes; 0 = never unload
  bool strict_ram = true;               // refuse exceeding max_ram & enforce RSS watchdog
  bool use_mmap = true;                 // instant load, OS-reclaimable weight pages
  bool use_mlock = false;               // do not pin weights by default

  // Inference defaults.
  std::string backend_path;             // empty = auto-detect llama-server
  int ctx_size = 0;                     // 0 = auto-maximize within budget
  int max_auto_ctx = 32768;             // ceiling for auto ctx sizing
  int min_ctx = 2048;                   // floor before rejecting load
  std::string kv_cache_k = "auto";      // auto | f16 | q8_0 | q4_0 | ...
  std::string kv_cache_v = "auto";
  std::string flash_attn = "auto";      // auto | on | off
  int gpu_layers = -1;                  // -1 = auto, 0 = CPU only, >0 = explicit
  int threads = 0;                      // 0 = physical CPU cores
  int parallel = 1;                     // 1 slot so full n_ctx goes to user
  int batch_size = 0;                   // 0 = auto
  std::vector<std::string> extra_args;

  // Custom model aliases from config.yaml `aliases:` map.
  std::map<std::string, std::string> custom_aliases;

  static Config defaults();
  // Load defaults -> YAML file (if present) -> SIMPLER_* environment variables.
  static bool load(const std::string& explicit_config_path, Config& out, std::string& err);
  // Apply YAML document text on top of current config.
  bool apply_yaml(const std::string& yaml_text, std::string& err);
  // Apply SIMPLER_* environment variable overrides.
  bool apply_env(std::string& err);
  // Persist current editable settings to config_path as clean YAML.
  bool save_yaml(std::string& err) const;

  // Locate llama-server binary using backend_path, home/bin, PATH, and common dirs.
  std::string resolve_backend() const;

  Json to_json() const;
};

} // namespace simpler
