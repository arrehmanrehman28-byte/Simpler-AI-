#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace simpler {

constexpr const char* kVersion = "0.1.0";
constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
constexpr uint64_t kTiB = 1024ULL * 1024ULL * 1024ULL * 1024ULL;

// String helpers.
std::string trim(const std::string& s);
std::string to_lower(std::string s);
bool starts_with(const std::string& s, const std::string& prefix);
bool ends_with(const std::string& s, const std::string& suffix);
std::vector<std::string> split(const std::string& s, char delim);
std::string pad_right(const std::string& s, size_t width);
std::string pad_left(const std::string& s, size_t width);

// Byte and duration parsing/formatting.
// Byte suffixes (K/M/G/T, KB/MB/GB/TB, KiB/MiB/GiB/TiB) use binary 1024 powers.
// "auto" returns 0. Returns nullopt on invalid input or overflow.
std::optional<uint64_t> parse_bytes(const std::string& raw);
std::string format_bytes(uint64_t bytes);

// Duration parser accepting combinations like "5m", "1h30m", "300s", "300",
// plus "never" / "off" / "0" (meaning no auto-unload -> 0 seconds).
std::optional<int64_t> parse_duration_sec(const std::string& raw);
std::string format_duration_sec(int64_t sec);

// Paths and filesystem utilities.
std::string default_home_dir();
std::string expand_home(const std::string& path);
bool ensure_dir(const std::string& path, std::string& err);
bool read_file_text(const std::string& path, std::string& out);
bool write_file_atomic(const std::string& path, const std::string& content, std::string& err);
std::string tail_file(const std::string& path, size_t max_lines);
std::string sanitize_filename(const std::string& name);

// Time helpers.
int64_t unix_now_sec();
int64_t monotonic_ms();
std::string iso8601_now_utc();

// FIPS 180-4 SHA-256 (lowercase 64-char hex).
std::string sha256_bytes(const uint8_t* data, size_t len);
std::string sha256_string(const std::string& s);
bool sha256_file(const std::string& path, std::string& hex_out, std::string& err);

// Process and network helpers (no shell invocation).
// Returns process exit code, or -1 on spawn error / timeout.
int run_command_capture(const std::vector<std::string>& argv,
                        std::string& stdout_out,
                        int timeout_ms = 3000);
std::string find_executable(const std::string& name);
uint16_t pick_free_loopback_port();
std::string self_executable_path();

} // namespace simpler
