#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "simpler/platform.hpp"

namespace simpler {

struct HttpRequest {
  std::string method;
  std::string path;
  std::string query;
  std::map<std::string, std::string> headers; // lowercased header names
  std::string body;
  std::string remote_addr;
};

struct HttpResponse {
  int status = 0;
  std::map<std::string, std::string> headers; // lowercased header names
  std::string body;
  std::string error; // non-empty on transport/parse error
};

// Writer passed into HttpServer route handlers (single response per request).
class HttpWriter {
public:
  explicit HttpWriter(SocketFd fd) : fd_(fd) {}

  void send_json(int status, const std::string& json_body);
  void send_text(int status, const std::string& content_type, const std::string& body);
  void send_bytes(int status, const std::string& content_type, const char* data, size_t len,
                  const std::string& cache_control = "no-cache");
  void send_empty(int status);

  // Begin a chunked HTTP/1.1 streaming response (e.g. text/event-stream).
  bool begin_stream(int status, const std::string& content_type);
  bool write_chunk(const char* data, size_t len);
  void end_stream();

  bool headers_sent() const { return sent_; }

private:
  SocketFd fd_;
  bool sent_ = false;
  bool chunked_ = false;

  bool write_all(const char* data, size_t len);
};

using HttpHandler = std::function<void(const HttpRequest&, HttpWriter&)>;

// Lightweight multithreaded HTTP/1.1 server built directly on POSIX sockets.
class HttpServer {
public:
  HttpServer() = default;
  ~HttpServer();

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  // Bind and listen on host:port. Call serve() to enter the accept loop.
  bool listen(const std::string& host, uint16_t port, std::string& err);
  uint16_t bound_port() const { return bound_port_; }

  // Blocking accept loop; returns after stop() is called.
  void serve(HttpHandler handler);

  // Safe to call from another thread or route handler.
  void stop();

private:
  SocketFd listen_fd_ = kInvalidSocket;
  uint16_t bound_port_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<int> active_workers_{0};

  static void handle_client(SocketFd fd, std::string remote, const HttpHandler& handler);
};

// Synchronous HTTP/1.1 client request (supports Content-Length, chunked, and EOF bodies).
HttpResponse http_request(const std::string& host,
                          uint16_t port,
                          const std::string& method,
                          const std::string& target,
                          const std::string& body = "",
                          const std::string& content_type = "application/json",
                          int timeout_ms = 30000,
                          const std::map<std::string, std::string>& extra_headers = {});

// Streaming HTTP/1.1 POST client (for SSE). Invokes on_headers once headers arrive,
// then on_chunk for each body slice as received (de-chunked automatically).
// Return false from on_chunk to abort the stream early (e.g. client disconnect / Ctrl+C).
// Returns empty string on success/clean abort, or an error description on transport failure.
std::string http_post_stream(
    const std::string& host,
    uint16_t port,
    const std::string& target,
    const std::string& body,
    std::function<bool(int status, const std::map<std::string, std::string>& headers)> on_headers,
    std::function<bool(const char* data, size_t len)> on_chunk,
    int connect_timeout_ms = 5000,
    std::atomic<bool>* cancel = nullptr);

const char* http_status_text(int status);
std::string parse_query_param(const std::string& query, const std::string& key);
std::string url_decode(const std::string& s);

} // namespace simpler
