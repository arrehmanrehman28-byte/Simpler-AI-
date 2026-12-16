#include "simpler/gguf.hpp"
#include "simpler/util.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unordered_map>

namespace fs = std::filesystem;

namespace simpler {

double kv_type_bytes_per_elem(const std::string& type) {
  std::string t = to_lower(type);
  // Exact ggml block sizes: e.g. q8_0 = 34 B / 32 elems, q4_0 = 18 B / 32 elems.
  if (t == "f32") return 4.0;
  if (t == "f16" || t == "bf16") return 2.0;
  if (t == "q8_0") return 34.0 / 32.0;
  if (t == "q5_1") return 24.0 / 32.0;
  if (t == "q5_0") return 22.0 / 32.0;
  if (t == "q4_1") return 20.0 / 32.0;
  if (t == "q4_0" || t == "iq4_nl") return 18.0 / 32.0;
  return 0.0;
}

bool is_valid_kv_type(const std::string& type) {
  return kv_type_bytes_per_elem(type) > 0.0;
}

bool is_quantized_kv_type(const std::string& type) {
  std::string t = to_lower(type);
  return is_valid_kv_type(t) && t != "f32" && t != "f16" && t != "bf16";
}

double GgufInfo::kv_bytes_per_token(const std::string& k_type, const std::string& v_type) const {
  double bk = kv_type_bytes_per_elem(k_type);
  double bv = kv_type_bytes_per_elem(v_type);
  if (bk <= 0.0) bk = 2.0;
  if (bv <= 0.0) bv = 2.0;

  uint64_t kv_heads_sum = total_kv_heads;
  if (kv_heads_sum == 0 && block_count > 0 && head_count_kv > 0) {
    kv_heads_sum = static_cast<uint64_t>(block_count) * head_count_kv;
  }
  uint32_t dk = key_length;
  if (dk == 0 && head_count > 0 && embedding_length > 0) dk = embedding_length / head_count;
  uint32_t dv = value_length > 0 ? value_length : dk;

  if (kv_heads_sum > 0 && dk > 0) {
    return static_cast<double>(kv_heads_sum) * (static_cast<double>(dk) * bk +
                                                static_cast<double>(dv) * bv);
  }
  // Fallback heuristic when a GGUF file omits attention metadata (~128 KiB/tok at f16 for ~7B).
  double gb = static_cast<double>(file_size) / static_cast<double>(kGiB);
  double est_f16 = std::max(16384.0, gb * 32768.0);
  return est_f16 * ((bk + bv) / 4.0);
}

Json GgufInfo::to_json() const {
  Json j = Json::object();
  j["file_size_bytes"] = static_cast<int64_t>(file_size);
  j["version"] = version;
  j["tensor_count"] = static_cast<int64_t>(tensor_count);
  j["architecture"] = architecture;
  j["name"] = name;
  j["quantization"] = quantization;
  j["block_count"] = block_count;
  j["context_length"] = context_length;
  j["embedding_length"] = embedding_length;
  j["head_count"] = head_count;
  j["head_count_kv"] = head_count_kv;
  j["total_kv_heads"] = static_cast<int64_t>(total_kv_heads);
  j["key_length"] = key_length;
  j["value_length"] = value_length;
  j["sliding_window"] = sliding_window;
  j["has_chat_template"] = has_chat_template;
  return j;
}

namespace {

enum GgufType : uint32_t {
  GGUF_UINT8 = 0,
  GGUF_INT8 = 1,
  GGUF_UINT16 = 2,
  GGUF_INT16 = 3,
  GGUF_UINT32 = 4,
  GGUF_INT32 = 5,
  GGUF_FLOAT32 = 6,
  GGUF_BOOL = 7,
  GGUF_STRING = 8,
  GGUF_ARRAY = 9,
  GGUF_UINT64 = 10,
  GGUF_INT64 = 11,
  GGUF_FLOAT64 = 12,
};

size_t scalar_size(uint32_t t) {
  switch (t) {
    case GGUF_UINT8: case GGUF_INT8: case GGUF_BOOL: return 1;
    case GGUF_UINT16: case GGUF_INT16: return 2;
    case GGUF_UINT32: case GGUF_INT32: case GGUF_FLOAT32: return 4;
    case GGUF_UINT64: case GGUF_INT64: case GGUF_FLOAT64: return 8;
    default: return 0;
  }
}

std::string file_type_name(uint32_t ft) {
  switch (ft) {
    case 0: return "F32";
    case 1: return "F16";
    case 2: return "Q4_0";
    case 3: return "Q4_1";
    case 7: return "Q8_0";
    case 8: return "Q5_0";
    case 9: return "Q5_1";
    case 10: return "Q2_K";
    case 11: return "Q3_K_S";
    case 12: return "Q3_K_M";
    case 13: return "Q3_K_L";
    case 14: return "Q4_K_S";
    case 15: return "Q4_K_M";
    case 16: return "Q5_K_S";
    case 17: return "Q5_K_M";
    case 18: return "Q6_K";
    case 19: return "IQ2_XXS";
    case 20: return "IQ2_XS";
    case 22: return "IQ3_XXS";
    case 23: return "IQ1_S";
    case 24: return "IQ4_NL";
    case 25: return "IQ3_S";
    case 26: return "IQ3_M";
    case 27: return "IQ2_S";
    case 28: return "IQ2_M";
    case 29: return "IQ4_XS";
    case 30: return "IQ1_M";
    case 31: return "BF16";
    default: return "F" + std::to_string(ft);
  }
}

template <typename T>
bool read_le(std::FILE* f, T& out) {
  return std::fread(&out, sizeof(T), 1, f) == 1;
}

bool skip_bytes(std::FILE* f, uint64_t n) {
  if (n == 0) return true;
#ifdef _WIN32
  return ::_fseeki64(f, static_cast<long long>(n), SEEK_CUR) == 0;
#else
  return ::fseeko(f, static_cast<off_t>(n), SEEK_CUR) == 0;
#endif
}

bool read_string(std::FILE* f, std::string& out, uint64_t max_len = 256 * 1024) {
  uint64_t len = 0;
  if (!read_le(f, len)) return false;
  if (len > max_len) return false;
  out.resize(static_cast<size_t>(len));
  if (len > 0 && std::fread(out.data(), 1, static_cast<size_t>(len), f) != len) return false;
  return true;
}

bool skip_value(std::FILE* f, uint32_t type, int depth) {
  if (depth > 8) return false;
  if (type == GGUF_STRING) {
    uint64_t len = 0;
    if (!read_le(f, len)) return false;
    return skip_bytes(f, len);
  }
  if (type == GGUF_ARRAY) {
    uint32_t elem_type = 0;
    uint64_t count = 0;
    if (!read_le(f, elem_type) || !read_le(f, count)) return false;
    size_t sz = scalar_size(elem_type);
    if (sz > 0) {
      if (count > UINT64_MAX / sz) return false;
      return skip_bytes(f, count * sz);
    }
    // Variable-size array (e.g. tokenizer.ggml.tokens): seek past each string with zero heap allocation.
    for (uint64_t i = 0; i < count; ++i) {
      if (!skip_value(f, elem_type, depth + 1)) return false;
    }
    return true;
  }
  size_t sz = scalar_size(type);
  return sz > 0 && skip_bytes(f, sz);
}

bool read_uint_scalar(std::FILE* f, uint32_t type, uint64_t& out) {
  switch (type) {
    case GGUF_UINT8:  { uint8_t v;  if (!read_le(f, v)) return false; out = v; return true; }
    case GGUF_INT8:   { int8_t v;   if (!read_le(f, v)) return false; out = v > 0 ? v : 0; return true; }
    case GGUF_UINT16: { uint16_t v; if (!read_le(f, v)) return false; out = v; return true; }
    case GGUF_INT16:  { int16_t v;  if (!read_le(f, v)) return false; out = v > 0 ? v : 0; return true; }
    case GGUF_UINT32: { uint32_t v; if (!read_le(f, v)) return false; out = v; return true; }
    case GGUF_INT32:  { int32_t v;  if (!read_le(f, v)) return false; out = v > 0 ? v : 0; return true; }
    case GGUF_UINT64: { uint64_t v; if (!read_le(f, v)) return false; out = v; return true; }
    case GGUF_INT64:  { int64_t v;  if (!read_le(f, v)) return false; out = v > 0 ? v : 0; return true; }
    default: return false;
  }
}

struct FileGuard {
  std::FILE* f = nullptr;
  ~FileGuard() { if (f) std::fclose(f); }
};

} // namespace

bool is_gguf_file(const std::string& path) {
  FileGuard fg{std::fopen(path.c_str(), "rb")};
  if (!fg.f) return false;
  char magic[4] = {};
  return std::fread(magic, 1, 4, fg.f) == 4 && std::memcmp(magic, "GGUF", 4) == 0;
}

bool read_gguf_info(const std::string& path, GgufInfo& out, std::string& err) {
  out = GgufInfo{};
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    err = "model file not found: " + path;
    return false;
  }
  out.file_size = fs::file_size(path, ec);

  FileGuard fg{std::fopen(path.c_str(), "rb")};
  if (!fg.f) {
    err = "cannot open model file: " + path;
    return false;
  }

  char magic[4] = {};
  if (std::fread(magic, 1, 4, fg.f) != 4 || std::memcmp(magic, "GGUF", 4) != 0) {
    err = "not a valid GGUF file (missing GGUF magic header): " + path;
    return false;
  }
  if (!read_le(fg.f, out.version) || (out.version < 2 || out.version > 3)) {
    err = "unsupported GGUF version " + std::to_string(out.version) + " (expected v2 or v3)";
    return false;
  }
  if (!read_le(fg.f, out.tensor_count) || !read_le(fg.f, out.kv_count)) {
    err = "truncated GGUF header";
    return false;
  }

  // Defer suffix matching in case general.architecture appears after other keys.
  std::unordered_map<std::string, uint64_t> uint_meta;
  std::unordered_map<std::string, std::pair<uint32_t, uint64_t>> kv_head_arrays; // key -> (max, sum)
  bool has_file_type = false;

  constexpr uint64_t kMaxKvs = 100000;
  uint64_t limit = std::min(out.kv_count, kMaxKvs);
  for (uint64_t i = 0; i < limit; ++i) {
    std::string key;
    uint32_t vtype = 0;
    if (!read_string(fg.f, key, 4096) || !read_le(fg.f, vtype)) {
      err = "truncated GGUF metadata at entry " + std::to_string(i);
      return false;
    }

    if (key == "general.architecture" && vtype == GGUF_STRING) {
      if (!read_string(fg.f, out.architecture, 256)) return false;
    } else if (key == "general.name" && vtype == GGUF_STRING) {
      if (!read_string(fg.f, out.name, 512)) return false;
    } else if (key == "tokenizer.chat_template" && vtype == GGUF_STRING) {
      uint64_t slen = 0;
      if (!read_le(fg.f, slen) || !skip_bytes(fg.f, slen)) return false;
      out.has_chat_template = (slen > 0);
    } else if (key == "general.file_type") {
      uint64_t ft = 0;
      if (read_uint_scalar(fg.f, vtype, ft)) {
        out.file_type = static_cast<uint32_t>(ft);
        out.quantization = file_type_name(out.file_type);
        has_file_type = true;
      } else if (!skip_value(fg.f, vtype, 0)) {
        return false;
      }
    } else if (ends_with(key, ".block_count") ||
               ends_with(key, ".context_length") ||
               ends_with(key, ".embedding_length") ||
               ends_with(key, ".attention.head_count") ||
               ends_with(key, ".attention.head_count_kv") ||
               ends_with(key, ".attention.key_length") ||
               ends_with(key, ".attention.value_length") ||
               ends_with(key, ".attention.sliding_window")) {
      if (vtype == GGUF_ARRAY && ends_with(key, ".attention.head_count_kv")) {
        uint32_t et = 0;
        uint64_t cnt = 0;
        if (!read_le(fg.f, et) || !read_le(fg.f, cnt) || cnt > 4096) return false;
        uint32_t mx = 0;
        uint64_t sum = 0;
        for (uint64_t j = 0; j < cnt; ++j) {
          uint64_t v = 0;
          if (!read_uint_scalar(fg.f, et, v)) return false;
          if (v > mx) mx = static_cast<uint32_t>(v);
          sum += v;
        }
        kv_head_arrays[key] = {mx, sum};
      } else {
        uint64_t v = 0;
        if (read_uint_scalar(fg.f, vtype, v)) {
          uint_meta[key] = v;
        } else if (!skip_value(fg.f, vtype, 0)) {
          return false;
        }
      }
    } else {
      if (!skip_value(fg.f, vtype, 0)) {
        err = "failed skipping GGUF metadata key '" + key + "'";
        return false;
      }
    }
  }

  auto lookup = [&](const std::string& suffix) -> uint32_t {
    if (!out.architecture.empty()) {
      auto it = uint_meta.find(out.architecture + "." + suffix);
      if (it != uint_meta.end()) return static_cast<uint32_t>(it->second);
    }
    for (const auto& [k, v] : uint_meta) {
      if (ends_with(k, "." + suffix)) return static_cast<uint32_t>(v);
    }
    return 0;
  };

  out.block_count = lookup("block_count");
  out.context_length = lookup("context_length");
  out.embedding_length = lookup("embedding_length");
  out.head_count = lookup("attention.head_count");
  out.head_count_kv = lookup("attention.head_count_kv");
  out.key_length = lookup("attention.key_length");
  out.value_length = lookup("attention.value_length");
  out.sliding_window = lookup("attention.sliding_window");

  if (out.head_count_kv == 0 && !kv_head_arrays.empty()) {
    auto it = kv_head_arrays.find(out.architecture + ".attention.head_count_kv");
    if (it == kv_head_arrays.end()) it = kv_head_arrays.begin();
    out.head_count_kv = it->second.first;
    out.total_kv_heads = it->second.second;
  } else {
    if (out.head_count_kv == 0) out.head_count_kv = out.head_count; // MHA default
    out.total_kv_heads = static_cast<uint64_t>(out.block_count) * out.head_count_kv;
  }

  if (out.key_length == 0 && out.head_count > 0 && out.embedding_length > 0) {
    out.key_length = out.embedding_length / out.head_count;
  }
  if (out.value_length == 0) out.value_length = out.key_length;

  if (!has_file_type) {
    std::string fn = to_lower(fs::path(path).filename().string());
    const char* quants[] = {"q4_k_m", "q4_k_s", "q4_k_l", "q5_k_m", "q5_k_s",
                            "q6_k", "q8_0", "q4_0", "q3_k_m", "q2_k", "bf16", "f16", "iq4_xs"};
    for (const char* q : quants) {
      if (fn.find(q) != std::string::npos) {
        std::string uq = q;
        for (char& c : uq) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        out.quantization = uq;
        break;
      }
    }
    if (out.quantization.empty()) out.quantization = "unknown";
  }

  out.has_metadata = (out.block_count > 0);
  return true;
}

} // namespace simpler
