#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace simpler {

constexpr const char* kVersion = "0.2.0";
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
bool is_readable_file(const std::string& path);
void remove_file_quiet(const std::string& path);
bool replace_file_atomic(const std::string& src, const std::string& dst, std::string& err);
bool read_file_text(const std::string& path, std::string& out);
bool write_file_atomic(const std::string& path, const std::string& content, std::string& err);
std::string tail_file(const std::string& path, size_t max_lines);
std::string sanitize_filename(const std::string& name);
std::string sanitize_id(const std::string& raw);
std::string user_home_dir();
std::string unique_temp_token();

// Security & validation helpers.
bool constant_time_equals(const std::string& a, const std::string& b);
std::string mask_secret(const std::string& secret);
bool is_safe_http_url(const std::string& url);

// Time helpers.
int64_t unix_now_sec();
int64_t monotonic_ms();
std::string iso8601_now_utc();

// FIPS 180-4 SHA-256 (lowercase 64-char hex).
std::string sha256_bytes(const uint8_t* data, size_t len);
std::string sha256_string(const std::string& s);
bool sha256_file(const std::string& path, std::string& hex_out, std::string& err);

// Process and network helpers (no shell invocation).
// Returns process exit code, or -1 on spawn error / timeout / abort.
using OutputChunkCallback = std::function<bool(const char* data, size_t len)>;
int run_command_capture(const std::vector<std::string>& argv,
                        std::string& stdout_out,
                        int timeout_ms = 3000);
int run_command_io(const std::vector<std::string>& argv,
                   const std::string* stdin_data,
                   std::string* stdout_out,
                   bool merge_stderr = false,
                   int timeout_ms = 10000,
                   size_t max_bytes = 4 * kMiB,
                   const OutputChunkCallback& on_chunk = nullptr,
                   bool* timed_out_out = nullptr);
std::string find_executable(const std::string& name);
uint16_t pick_free_loopback_port();
std::string self_executable_path();

#ifdef _WIN32
// Quote argv per Microsoft CommandLineToArgvW rules (for CreateProcess without a shell).
std::string win32_quote_cmdline(const std::vector<std::string>& argv);
// Build final CreateProcess command line, wrapping .cmd/.bat scripts via cmd.exe /d /c.
std::string win32_build_command_line(const std::vector<std::string>& argv);
// Open/create a UTF-8/ANSI path as an inheritable Win32 HANDLE for child redirection.
void* win32_open_inherit_file(const std::string& path, bool write, bool append);
// Spawn a child inheriting ONLY the explicit (h_in, h_out, h_err) handles so parent
// pipes (e.g. from subprocess capture) are never leaked into detached background processes.
bool win32_spawn_process(const std::vector<std::string>& argv,
                         void* h_in, void* h_out, void* h_err,
                         unsigned long creation_flags,
                         void*& out_process, void*& out_thread,
                         unsigned long& out_pid, unsigned long& out_err);
#endif

} // namespace simpler
