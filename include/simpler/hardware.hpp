#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "simpler/json.hpp"

namespace simpler {

struct GpuInfo {
  std::string name;
  std::string vendor; // "nvidia", "amd", "apple"
  uint64_t total_vram = 0;
  uint64_t free_vram = 0;
  bool unified = false;
};

struct HardwareInfo {
  uint64_t ram_total = 0;
  uint64_t ram_available = 0;
  uint64_t swap_total = 0;
  uint64_t swap_free = 0;
  bool cgroup_limited = false;
  int cpu_cores = 1; // physical cores where detectable
  std::vector<GpuInfo> gpus;

  uint64_t total_vram() const;
  uint64_t free_vram() const;
  bool has_unified_memory() const;
  Json to_json() const;
};

// Probe host CPU, RAM (respecting Linux cgroup v1/v2 caps), and GPU VRAM.
HardwareInfo detect_hardware();

} // namespace simpler
