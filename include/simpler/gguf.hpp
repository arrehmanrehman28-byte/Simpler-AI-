#pragma once

#include <cstdint>
#include <string>

#include "simpler/json.hpp"

namespace simpler {

// Metadata extracted directly from a GGUF v2/v3 file header (no weights loaded).
struct GgufInfo {
  uint64_t file_size = 0;
  uint32_t version = 0;
  uint64_t tensor_count = 0;
  uint64_t kv_count = 0;

  std::string architecture;
  std::string name;
  uint32_t file_type = 0;
  std::string quantization;

  uint32_t block_count = 0;       // transformer layers
  uint32_t context_length = 0;    // trained context window
  uint32_t embedding_length = 0;
  uint32_t head_count = 0;
  uint32_t head_count_kv = 0;     // per-layer KV heads (or max if heterogeneous)
  uint64_t total_kv_heads = 0;    // sum of KV heads across all layers
  uint32_t key_length = 0;        // head_dim_k
  uint32_t value_length = 0;      // head_dim_v
  uint32_t sliding_window = 0;
  bool has_chat_template = false;
  bool has_metadata = false;

  // Exact bytes per cached token across all layers for given KV-cache ggml types.
  double kv_bytes_per_token(const std::string& k_type, const std::string& v_type) const;
  Json to_json() const;
};

// Bytes per element for supported llama.cpp KV-cache quantization types.
// Returns 0.0 if unknown.
double kv_type_bytes_per_elem(const std::string& type);
bool is_valid_kv_type(const std::string& type);
bool is_quantized_kv_type(const std::string& type);

// Parse GGUF header metadata. Returns true if valid GGUF v2/v3.
bool read_gguf_info(const std::string& path, GgufInfo& out, std::string& err);

// Fast magic-byte check.
bool is_gguf_file(const std::string& path);

} // namespace simpler
