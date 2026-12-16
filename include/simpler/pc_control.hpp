#pragma once

#include <cstdint>
#include <string>

#include "simpler/json.hpp"

namespace simpler {

// Cross-platform desktop / PC controller helpers.
// All server routes exposing these operations are restricted to loopback clients
// and guarded by Config::pc_control plus explicit confirmation for impactful actions.
namespace pc {

// Live PC telemetry snapshot: OS, host, user, uptime, CPU %, RAM, disks, battery.
Json get_status();

// List curated friendly launch shortcuts (apps & standard folders).
Json list_shortcuts();

// Open a curated shortcut ID, an http(s):// URL, or a local file/folder/app without a shell.
bool open_target(const std::string& target, const std::string& models_dir, std::string& err);

// Adjust volume or playback: up | down | mute | set (0-100) | play_pause | next | prev.
bool control_volume(const std::string& action, int level, std::string& message_out, std::string& err);

// System power action: lock | sleep | restart | shutdown | cancel.
bool power_action(const std::string& action, std::string& message_out, std::string& err);

// List running processes sorted by memory usage descending.
Json list_processes(int limit = 30);

// Terminate a process by PID. Refuses PID <= 4 and the Simpler AI server itself.
bool kill_process(int64_t pid, std::string& err);

// Browse a directory (read-only, sorted dirs first, capped at 250 entries).
bool list_directory(const std::string& requested_path, const std::string& models_dir,
                    Json& out, std::string& err);

// Read up to max_bytes of a UTF-8/plain-text file for safe preview.
bool read_text_preview(const std::string& requested_path, size_t max_bytes,
                       Json& out, std::string& err);

// Read or write the system clipboard (UTF-8).
bool get_clipboard(std::string& text_out, std::string& err);
bool set_clipboard(const std::string& text, std::string& err);

// Capture the primary screen to a PNG file at out_path.
bool take_screenshot(const std::string& out_path, std::string& err);

// Run a shell command with timeout and output cap (stdout + stderr merged).
Json exec_command(const std::string& command, const std::string& shell, int timeout_ms = 15000);

// Validate that a shortcut key is safe and supported.
bool is_known_shortcut(const std::string& name);

} // namespace pc
} // namespace simpler
