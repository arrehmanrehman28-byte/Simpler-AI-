#pragma once

#include <cstddef>
#include <string>

namespace simpler {

struct WebAsset {
  const char* data = nullptr;
  size_t size = 0;
  const char* content_type = nullptr;
};

// Look up an embedded Web UI asset by URL path (e.g. "/", "/assets/app.css").
// Returns true if found. Assets are stored in .rodata with zero heap overhead.
bool lookup_web_asset(const std::string& path, WebAsset& out);

} // namespace simpler
