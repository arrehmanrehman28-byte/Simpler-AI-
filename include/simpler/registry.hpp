#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "simpler/config.hpp"
#include "simpler/json.hpp"

namespace simpler {

struct ModelAlias {
  std::string name;
  std::string repo;
  std::string filename;
  std::string approx_size;
  std::string description;
};

struct ModelEntry {
  std::string name;
  std::string filename;
  std::string path;
  uint64_t size_bytes = 0;
  std::string sha256;
  std::string source;
  std::string pulled_at;
  std::string architecture;
  std::string quantization;
  uint32_t context_length = 0;
  uint32_t layers = 0;
  bool has_chat_template = false;

  Json to_json() const;
  static ModelEntry from_json(const Json& j);
};

// Return curated, verified Hugging Face GGUF aliases.
const std::vector<ModelAlias>& builtin_aliases();

// Normalize a model reference (e.g. "llama3.2" -> "llama3.2:3b",
// "huggingface.co/.../blob/main/..." -> ".../resolve/main/...").
std::string normalize_hf_url(const std::string& url);

// Manages ~/.simpler-ai/models and its atomic manifest.json index.
class ModelRegistry {
public:
  explicit ModelRegistry(const Config& cfg);

  const std::string& models_dir() const { return models_dir_; }
  std::string manifest_path() const;

  // Read manifest entries (empty vector if manifest does not exist yet).
  std::vector<ModelEntry> list() const;
  std::optional<ModelEntry> find(const std::string& name) const;

  // Resolve a spec into a concrete local GGUF path and canonical name.
  // Supports manifest names, aliases, and direct existing .gguf file paths.
  bool resolve_local(const std::string& spec, std::string& out_name,
                     std::string& out_path) const;

  // True if spec matches a built-in alias, custom alias, hf: ref, or http(s) URL.
  bool is_pullable_spec(const std::string& spec) const;

  // Expand an alias, hf:<org>/<repo>[/<file>|:quant], URL, or local file.
  // If remote URL, is_local is false. For hf:<org>/<repo>[:quant], queries HF API.
  bool resolve_source(const std::string& spec,
                      const std::string& custom_name,
                      std::string& out_name,
                      std::string& out_filename,
                      std::string& out_url_or_path,
                      bool& out_is_local,
                      std::string& err) const;

  // Pull (download with resume, or copy local .gguf) and register in manifest.json.
  bool pull(const std::string& spec,
            const std::string& custom_name,
            const std::string& expected_sha256,
            bool quiet,
            ModelEntry& out_entry,
            std::string& err);

  // Remove a registered model from manifest and delete its file in models_dir.
  bool remove(const std::string& name, std::string& err);

  // Merge built-in aliases and user-defined custom_aliases from config.yaml.
  std::vector<ModelAlias> all_aliases() const;

private:
  std::string models_dir_;
  std::map<std::string, std::string> custom_aliases_;

  bool save_manifest(const std::vector<ModelEntry>& entries, std::string& err) const;
  bool download_url(const std::string& url, const std::string& dest_part,
                    bool quiet, std::string& err) const;
  bool query_hf_repo_gguf(const std::string& repo, const std::string& quant_hint,
                          std::string& out_filename, std::string& err) const;
};

} // namespace simpler
