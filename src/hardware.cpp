#include "simpler/hardware.hpp"
#include "simpler/util.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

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
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif
#endif

namespace fs = std::filesystem;

namespace simpler {

uint64_t HardwareInfo::total_vram() const {
  uint64_t sum = 0;
  for (const auto& g : gpus) sum += g.total_vram;
  return sum;
}

uint64_t HardwareInfo::free_vram() const {
  uint64_t sum = 0;
  for (const auto& g : gpus) sum += g.free_vram;
  return sum;
}

bool HardwareInfo::has_unified_memory() const {
  for (const auto& g : gpus) {
    if (g.unified) return true;
  }
  return false;
}

Json HardwareInfo::to_json() const {
  Json j = Json::object();
  j["ram_total_bytes"] = static_cast<int64_t>(ram_total);
  j["ram_available_bytes"] = static_cast<int64_t>(ram_available);
  j["ram_total"] = format_bytes(ram_total);
  j["ram_available"] = format_bytes(ram_available);
  j["swap_total_bytes"] = static_cast<int64_t>(swap_total);
  j["swap_free_bytes"] = static_cast<int64_t>(swap_free);
  j["cgroup_limited"] = cgroup_limited;
  j["cpu_cores"] = cpu_cores;
  Json g_arr = Json::array();
  for (const auto& g : gpus) {
    Json gj = Json::object();
    gj["name"] = g.name;
    gj["vendor"] = g.vendor;
    gj["total_vram_bytes"] = static_cast<int64_t>(g.total_vram);
    gj["free_vram_bytes"] = static_cast<int64_t>(g.free_vram);
    gj["total_vram"] = format_bytes(g.total_vram);
    gj["free_vram"] = format_bytes(g.free_vram);
    gj["unified"] = g.unified;
    g_arr.push_back(std::move(gj));
  }
  j["gpus"] = std::move(g_arr);
  return j;
}

namespace {

void detect_nvidia(std::vector<GpuInfo>& gpus) {
  std::string out;
  int rc = run_command_capture(
      {"nvidia-smi", "--query-gpu=name,memory.total,memory.free", "--format=csv,noheader,nounits"},
      out, 2000);
  if (rc != 0 || out.empty()) return;
  std::istringstream ss(out);
  std::string line;
  while (std::getline(ss, line)) {
    auto parts = split(line, ',');
    if (parts.size() < 3) continue;
    uint64_t tot_mb = std::strtoull(trim(parts[1]).c_str(), nullptr, 10);
    uint64_t free_mb = std::strtoull(trim(parts[2]).c_str(), nullptr, 10);
    if (tot_mb == 0) continue;
    GpuInfo g;
    g.name = trim(parts[0]);
    g.vendor = "nvidia";
    g.total_vram = tot_mb * kMiB;
    g.free_vram = free_mb * kMiB;
    gpus.push_back(std::move(g));
  }
}

#if !defined(__APPLE__) && !defined(_WIN32)
bool read_uint64_file(const std::string& path, uint64_t& out) {
  std::string s;
  if (!read_file_text(path, s)) return false;
  s = trim(s);
  if (s.empty() || s == "max") return false;
  char* end = nullptr;
  unsigned long long v = std::strtoull(s.c_str(), &end, 10);
  if (!end || *end != '\0') return false;
  out = static_cast<uint64_t>(v);
  return true;
}

void detect_linux_ram_and_cpu(HardwareInfo& hw) {
  uint64_t mem_free = 0, buffers = 0, cached = 0;
  bool has_avail = false;
  std::ifstream f("/proc/meminfo");
  std::string line;
  while (std::getline(f, line)) {
    auto parts = split(line, ':');
    if (parts.size() < 2) continue;
    std::string key = trim(parts[0]);
    uint64_t kb = std::strtoull(trim(parts[1]).c_str(), nullptr, 10);
    uint64_t bytes = kb * kKiB;
    if (key == "MemTotal") hw.ram_total = bytes;
    else if (key == "MemAvailable") { hw.ram_available = bytes; has_avail = true; }
    else if (key == "MemFree") mem_free = bytes;
    else if (key == "Buffers") buffers = bytes;
    else if (key == "Cached") cached = bytes;
    else if (key == "SwapTotal") hw.swap_total = bytes;
    else if (key == "SwapFree") hw.swap_free = bytes;
  }
  if (!has_avail) hw.ram_available = mem_free + buffers + cached;

  // Respect Linux cgroup v2 or v1 container memory limits so we never OOM inside Docker/VMs.
  auto apply_limit = [&](uint64_t limit, uint64_t usage) {
    if (limit > 0 && limit < hw.ram_total) {
      hw.ram_total = limit;
      uint64_t cg_avail = (usage < limit) ? (limit - usage) : 0;
      hw.ram_available = std::min(hw.ram_available, cg_avail);
      hw.cgroup_limited = true;
    }
  };
  uint64_t lim = 0, cur = 0;
  if (read_uint64_file("/sys/fs/cgroup/memory.max", lim) &&
      read_uint64_file("/sys/fs/cgroup/memory.current", cur)) {
    apply_limit(lim, cur);
  } else if (read_uint64_file("/sys/fs/cgroup/memory/memory.limit_in_bytes", lim) &&
             read_uint64_file("/sys/fs/cgroup/memory/memory.usage_in_bytes", cur)) {
    apply_limit(lim, cur);
  }

  // Count physical CPU cores (llama.cpp CPU throughput peaks on physical cores, not SMT).
  std::set<std::pair<int, int>> cores;
  std::error_code ec;
  if (fs::exists("/sys/devices/system/cpu", ec)) {
    for (const auto& entry : fs::directory_iterator("/sys/devices/system/cpu", ec)) {
      std::string name = entry.path().filename().string();
      if (!starts_with(name, "cpu") || name.size() <= 3 ||
          !std::isdigit(static_cast<unsigned char>(name[3]))) {
        continue;
      }
      std::string cid_s, pid_s;
      if (read_file_text(entry.path().string() + "/topology/core_id", cid_s)) {
        int pkg = 0;
        if (read_file_text(entry.path().string() + "/topology/physical_package_id", pid_s)) {
          pkg = std::atoi(trim(pid_s).c_str());
        }
        cores.emplace(pkg, std::atoi(trim(cid_s).c_str()));
      }
    }
  }
  if (!cores.empty()) {
    hw.cpu_cores = static_cast<int>(cores.size());
  } else {
    unsigned hc = std::thread::hardware_concurrency();
    hw.cpu_cores = hc > 0 ? static_cast<int>(hc) : 1;
  }
}

void detect_amd_sysfs(std::vector<GpuInfo>& gpus) {
  std::error_code ec;
  if (!fs::exists("/sys/class/drm", ec)) return;
  for (const auto& entry : fs::directory_iterator("/sys/class/drm", ec)) {
    std::string name = entry.path().filename().string();
    if (!starts_with(name, "card") || name.find('-') != std::string::npos) continue;
    std::string dev = entry.path().string() + "/device";
    std::string vendor;
    if (!read_file_text(dev + "/vendor", vendor)) continue;
    if (to_lower(trim(vendor)) != "0x1002") continue; // AMD PCI vendor ID
    uint64_t total = 0, used = 0;
    if (!read_uint64_file(dev + "/mem_info_vram_total", total) || total == 0) continue;
    read_uint64_file(dev + "/mem_info_vram_used", used);
    std::string prod;
    read_file_text(dev + "/product_name", prod);
    GpuInfo g;
    g.name = trim(prod).empty() ? ("AMD GPU (" + name + ")") : trim(prod);
    g.vendor = "amd";
    g.total_vram = total;
    g.free_vram = (used < total) ? (total - used) : 0;
    gpus.push_back(std::move(g));
  }
}
#endif

} // namespace

HardwareInfo detect_hardware() {
  HardwareInfo hw;
#ifdef _WIN32
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof(ms);
  if (::GlobalMemoryStatusEx(&ms)) {
    hw.ram_total = static_cast<uint64_t>(ms.ullTotalPhys);
    hw.ram_available = static_cast<uint64_t>(ms.ullAvailPhys);
    if (ms.ullTotalPageFile > ms.ullTotalPhys) {
      hw.swap_total = static_cast<uint64_t>(ms.ullTotalPageFile - ms.ullTotalPhys);
    }
    if (ms.ullAvailPageFile > ms.ullAvailPhys) {
      hw.swap_free = static_cast<uint64_t>(ms.ullAvailPageFile - ms.ullAvailPhys);
    }
  }
  DWORD len = 0;
  ::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
  if (len > 0) {
    std::vector<uint8_t> buf(len);
    if (::GetLogicalProcessorInformationEx(
            RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
      int cores = 0;
      DWORD off = 0;
      while (off < len) {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (info->Relationship == RelationProcessorCore) ++cores;
        if (info->Size == 0) break;
        off += info->Size;
      }
      if (cores > 0) hw.cpu_cores = cores;
    }
  }
  if (hw.cpu_cores <= 0) {
    hw.cpu_cores = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  }
  detect_nvidia(hw.gpus);
#elif defined(__APPLE__)
  uint64_t memsize = 0;
  size_t len = sizeof(memsize);
  if (::sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0) == 0) {
    hw.ram_total = memsize;
  }
  vm_size_t page_size = 4096;
  ::host_page_size(::mach_host_self(), &page_size);
  vm_statistics64_data_t vm_stat{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (::host_statistics64(::mach_host_self(), HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm_stat), &count) == KERN_SUCCESS) {
    uint64_t avail_pages = vm_stat.free_count + vm_stat.inactive_count + vm_stat.speculative_count;
    hw.ram_available = avail_pages * static_cast<uint64_t>(page_size);
    if (hw.ram_available > hw.ram_total) hw.ram_available = hw.ram_total;
  } else {
    hw.ram_available = hw.ram_total / 2;
  }
  int pcpu = 0;
  len = sizeof(pcpu);
  if (::sysctlbyname("hw.physicalcpu", &pcpu, &len, nullptr, 0) == 0 && pcpu > 0) {
    hw.cpu_cores = pcpu;
  } else {
    hw.cpu_cores = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  }
#if defined(__aarch64__) || defined(__arm64__)
  // Apple Silicon exposes unified RAM to Metal (~75% default recommended working set).
  char brand[256] = {};
  size_t blen = sizeof(brand) - 1;
  ::sysctlbyname("machdep.cpu.brand_string", brand, &blen, nullptr, 0);
  GpuInfo g;
  g.name = brand[0] ? std::string(brand) + " GPU" : "Apple Silicon GPU";
  g.vendor = "apple";
  g.unified = true;
  g.total_vram = (hw.ram_total * 3) / 4;
  g.free_vram = std::min(hw.ram_available, g.total_vram);
  hw.gpus.push_back(std::move(g));
#endif
#else
  detect_linux_ram_and_cpu(hw);
  detect_nvidia(hw.gpus);
  detect_amd_sysfs(hw.gpus);
#endif
#ifndef _WIN32
  if (hw.ram_total == 0) {
    long pages = ::sysconf(_SC_PHYS_PAGES);
    long psize = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && psize > 0) {
      hw.ram_total = static_cast<uint64_t>(pages) * static_cast<uint64_t>(psize);
      hw.ram_available = hw.ram_total / 2;
    }
  }
#endif
  return hw;
}

} // namespace simpler
