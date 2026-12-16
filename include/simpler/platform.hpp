#pragma once

#include <chrono>
#include <cstdint>
#include <thread>

#ifdef _WIN32
#include <io.h>
#include <process.h>
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif
#else
#include <unistd.h>
#endif

namespace simpler {

using ProcessId = int64_t;

#ifdef _WIN32
using SocketFd = uintptr_t;
constexpr SocketFd kInvalidSocket = static_cast<SocketFd>(~static_cast<uintptr_t>(0));
#else
using SocketFd = int;
constexpr SocketFd kInvalidSocket = -1;
#endif

inline bool is_valid_socket(SocketFd s) {
#ifdef _WIN32
  return s != kInvalidSocket;
#else
  return s >= 0;
#endif
}

inline void sleep_ms(int ms) {
  if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

inline ProcessId current_pid() {
#ifdef _WIN32
  return static_cast<ProcessId>(::_getpid());
#else
  return static_cast<ProcessId>(::getpid());
#endif
}

inline bool is_tty(int fd) {
#ifdef _WIN32
  return ::_isatty(fd) != 0;
#else
  return ::isatty(fd) != 0;
#endif
}

// Idempotent one-time platform initialization (Winsock + UTF-8/ANSI console on Windows).
void ensure_sockets_init();
void init_platform();

} // namespace simpler
