#include "simpler/http.hpp"
#include "simpler/util.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace simpler {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 32 * 1024 * 1024;
constexpr int kMaxConcurrentWorkers = 64;

inline void close_socket(SocketFd fd) {
  if (!is_valid_socket(fd)) return;
#ifdef _WIN32
  ::closesocket(static_cast<SOCKET>(fd));
#else
  ::close(fd);
#endif
}

inline int sock_errno() {
#ifdef _WIN32
  return ::WSAGetLastError();
#else
  return errno;
#endif
}

inline bool sock_is_eintr(int e) {
#ifdef _WIN32
  return e == WSAEINTR;
#else
  return e == EINTR;
#endif
}

inline bool sock_is_in_progress(int e) {
#ifdef _WIN32
  return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
  return e == EINPROGRESS;
#endif
}

inline std::string sock_strerror(int e) {
#ifdef _WIN32
  return "WSA error " + std::to_string(e);
#else
  return std::strerror(e);
#endif
}

inline int64_t sock_send(SocketFd fd, const char* data, size_t len) {
#ifdef _WIN32
  int chunk = static_cast<int>(std::min<size_t>(len, 16 * 1024 * 1024));
  return static_cast<int64_t>(::send(static_cast<SOCKET>(fd), data, chunk, 0));
#else
  return static_cast<int64_t>(::send(fd, data, len, MSG_NOSIGNAL));
#endif
}

inline int64_t sock_recv(SocketFd fd, char* dst, size_t cap) {
#ifdef _WIN32
  int chunk = static_cast<int>(std::min<size_t>(cap, 16 * 1024 * 1024));
  return static_cast<int64_t>(::recv(static_cast<SOCKET>(fd), dst, chunk, 0));
#else
  return static_cast<int64_t>(::recv(fd, dst, cap, 0));
#endif
}

struct FdGuard {
  SocketFd fd = kInvalidSocket;
  ~FdGuard() { close_socket(fd); }
  SocketFd release() { SocketFd t = fd; fd = kInvalidSocket; return t; }
};

void configure_socket(SocketFd fd) {
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef SO_NOSIGPIPE
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&one), sizeof(one));
#endif
}

bool send_all(SocketFd fd, const char* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    int64_t n = sock_send(fd, data + sent, len - sent);
    if (n < 0) {
      if (sock_is_eintr(sock_errno())) continue;
      return false;
    }
    if (n == 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

void set_recv_timeout(SocketFd fd, int timeout_ms) {
  if (timeout_ms < 0) return;
#ifdef _WIN32
  DWORD ms = static_cast<DWORD>(timeout_ms);
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

bool parse_headers_block(const std::string& block,
                         std::string& first_line,
                         std::map<std::string, std::string>& headers) {
  size_t eol = block.find("\r\n");
  if (eol == std::string::npos) return false;
  first_line = block.substr(0, eol);
  size_t pos = eol + 2;
  while (pos < block.size()) {
    size_t next = block.find("\r\n", pos);
    if (next == std::string::npos) next = block.size();
    std::string line = block.substr(pos, next - pos);
    pos = next + 2;
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
      headers[to_lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
  }
  return true;
}

// Read until "\r\n\r\n" or header cap. Excess bytes already read remain in `leftover`.
bool read_until_headers_end(SocketFd fd, std::string& header_block, std::string& leftover) {
  std::string buf;
  buf.reserve(1024);
  char tmp[2048];
  while (buf.size() < kMaxHeaderBytes) {
    int64_t n = sock_recv(fd, tmp, sizeof(tmp));
    if (n < 0) {
      if (sock_is_eintr(sock_errno())) continue;
      return false;
    }
    if (n == 0) return false;
    buf.append(tmp, static_cast<size_t>(n));
    size_t sep = buf.find("\r\n\r\n");
    if (sep != std::string::npos) {
      header_block = buf.substr(0, sep);
      leftover = buf.substr(sep + 4);
      return true;
    }
  }
  return false;
}

// Incremental HTTP/1.1 chunked transfer decoder.
class ChunkDecoder {
public:
  // Feed raw bytes; invokes `emit(data, len)` for decoded payload.
  // Returns: 1 = finished final chunk, 0 = need more data, -1 = error/aborted.
  template <typename Fn>
  int feed(const char* data, size_t len, Fn&& emit) {
    buf_.append(data, len);
    while (true) {
      if (state_ == State::SizeLine) {
        size_t eol = buf_.find("\r\n");
        if (eol == std::string::npos) return 0;
        std::string line = buf_.substr(0, eol);
        buf_.erase(0, eol + 2);
        size_t semi = line.find(';');
        if (semi != std::string::npos) line.resize(semi);
        std::string trimmed = trim(line);
        if (trimmed.empty()) return -1;
        char* end = nullptr;
        unsigned long long sz = std::strtoull(trimmed.c_str(), &end, 16);
        if (!end || *end != '\0') return -1;
        if (sz == 0) {
          state_ = State::Done;
          return 1;
        }
        remaining_ = static_cast<size_t>(sz);
        state_ = State::Data;
      } else if (state_ == State::Data) {
        if (buf_.empty()) return 0;
        size_t take = std::min(remaining_, buf_.size());
        if (!emit(buf_.data(), take)) return -1;
        buf_.erase(0, take);
        remaining_ -= take;
        if (remaining_ == 0) state_ = State::Crlf;
      } else if (state_ == State::Crlf) {
        if (buf_.size() < 2) return 0;
        buf_.erase(0, 2);
        state_ = State::SizeLine;
      } else {
        return 1;
      }
    }
  }

private:
  enum class State { SizeLine, Data, Crlf, Done };
  State state_ = State::SizeLine;
  size_t remaining_ = 0;
  std::string buf_;
};

SocketFd connect_tcp(const std::string& host, uint16_t port, int timeout_ms, std::string& err) {
  ensure_sockets_init();
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  std::string port_s = std::to_string(port);
  addrinfo* res = nullptr;
  int gai = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
  if (gai != 0 || !res) {
    err = "cannot resolve host '" + host + "': " + ::gai_strerror(gai);
    return kInvalidSocket;
  }

  SocketFd sock = kInvalidSocket;
#ifdef _WIN32
  int last_err = WSAECONNREFUSED;
#else
  int last_err = ECONNREFUSED;
#endif
  for (addrinfo* p = res; p; p = p->ai_next) {
    SocketFd fd = static_cast<SocketFd>(::socket(p->ai_family, p->ai_socktype, p->ai_protocol));
    if (!is_valid_socket(fd)) continue;
    configure_socket(fd);
#ifdef _WIN32
    u_long nb = 1;
    ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &nb);
    int rc = ::connect(static_cast<SOCKET>(fd), p->ai_addr, static_cast<int>(p->ai_addrlen));
#else
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
#endif
    int ce = (rc == 0) ? 0 : sock_errno();
    if (rc == 0) {
      sock = fd;
    } else if (sock_is_in_progress(ce)) {
#ifdef _WIN32
      WSAPOLLFD pfd{static_cast<SOCKET>(fd), POLLOUT, 0};
      int pr = ::WSAPoll(&pfd, 1, timeout_ms);
#else
      pollfd pfd{fd, POLLOUT, 0};
      int pr = ::poll(&pfd, 1, timeout_ms);
#endif
      if (pr > 0) {
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &slen) == 0 &&
            so_err == 0) {
          sock = fd;
        } else {
#ifdef _WIN32
          last_err = so_err ? so_err : WSAECONNREFUSED;
#else
          last_err = so_err ? so_err : ECONNREFUSED;
#endif
        }
      } else {
#ifdef _WIN32
        last_err = WSAETIMEDOUT;
#else
        last_err = ETIMEDOUT;
#endif
      }
    } else {
      last_err = ce;
    }
    if (is_valid_socket(sock)) {
#ifdef _WIN32
      nb = 0;
      ::ioctlsocket(static_cast<SOCKET>(sock), FIONBIO, &nb);
#else
      if (flags >= 0) ::fcntl(sock, F_SETFL, flags);
#endif
      break;
    }
    close_socket(fd);
  }
  ::freeaddrinfo(res);
  if (!is_valid_socket(sock)) {
    err = "connection to " + host + ":" + port_s + " failed: " + sock_strerror(last_err);
  }
  return sock;
}

} // namespace

const char* http_status_text(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default:  return "Status";
  }
}

std::string parse_query_param(const std::string& query, const std::string& key) {
  for (const auto& part : split(query, '&')) {
    size_t eq = part.find('=');
    if (eq != std::string::npos && part.substr(0, eq) == key) {
      return part.substr(eq + 1);
    }
  }
  return "";
}

std::string url_decode(const std::string& s) {
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + c - 'a';
    if (c >= 'A' && c <= 'F') return 10 + c - 'A';
    return -1;
  };
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      int hi = hex(s[i + 1]);
      int lo = hex(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i] == '+' ? ' ' : s[i]);
  }
  return out;
}

bool HttpWriter::write_all(const char* data, size_t len) {
  return send_all(fd_, data, len);
}

void HttpWriter::send_bytes(int status, const std::string& content_type,
                            const char* data, size_t len,
                            const std::string& cache_control) {
  if (sent_) return;
  sent_ = true;
  std::string hdr = "HTTP/1.1 " + std::to_string(status) + " " + http_status_text(status) + "\r\n"
                    "Content-Type: " + content_type + "\r\n"
                    "Content-Length: " + std::to_string(len) + "\r\n"
                    "Cache-Control: " + cache_control + "\r\n"
                    "X-Content-Type-Options: nosniff\r\n"
                    "Referrer-Policy: no-referrer\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Access-Control-Allow-Headers: Content-Type, Authorization, X-API-Key\r\n"
                    "Access-Control-Allow-Methods: GET, POST, PUT, DELETE, OPTIONS\r\n"
                    "Connection: close\r\n\r\n";
  if (write_all(hdr.data(), hdr.size()) && data && len > 0) {
    write_all(data, len);
  }
}

void HttpWriter::send_text(int status, const std::string& content_type, const std::string& body) {
  send_bytes(status, content_type, body.data(), body.size());
}

void HttpWriter::send_json(int status, const std::string& json_body) {
  send_text(status, "application/json", json_body);
}

void HttpWriter::send_empty(int status) {
  send_text(status, "text/plain", "");
}

bool HttpWriter::begin_stream(int status, const std::string& content_type) {
  if (sent_) return false;
  sent_ = true;
  chunked_ = true;
  std::string hdr = "HTTP/1.1 " + std::to_string(status) + " " + http_status_text(status) + "\r\n"
                    "Content-Type: " + content_type + "\r\n"
                    "Transfer-Encoding: chunked\r\n"
                    "Cache-Control: no-cache\r\n"
                    "X-Accel-Buffering: no\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Connection: close\r\n\r\n";
  return write_all(hdr.data(), hdr.size());
}

bool HttpWriter::write_chunk(const char* data, size_t len) {
  if (!chunked_ || len == 0) return true;
  char prefix[32];
  int plen = std::snprintf(prefix, sizeof(prefix), "%zx\r\n", len);
  return write_all(prefix, static_cast<size_t>(plen)) &&
         write_all(data, len) &&
         write_all("\r\n", 2);
}

void HttpWriter::end_stream() {
  if (!chunked_) return;
  chunked_ = false;
  write_all("0\r\n\r\n", 5);
}

bool HttpServer::listen(const std::string& host, uint16_t port, std::string& err) {
  ensure_sockets_init();
#ifdef SIGPIPE
  ::signal(SIGPIPE, SIG_IGN);
#endif
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  std::string port_s = std::to_string(port);
  const char* node = (host.empty() || host == "0.0.0.0") ? nullptr : host.c_str();
  addrinfo* res = nullptr;
  int gai = ::getaddrinfo(node, port_s.c_str(), &hints, &res);
  if (gai != 0 || !res) {
    err = "cannot resolve bind address '" + host + "': " + ::gai_strerror(gai);
    return false;
  }

  FdGuard fg{static_cast<SocketFd>(::socket(res->ai_family, res->ai_socktype, res->ai_protocol))};
  if (!is_valid_socket(fg.fd)) {
    err = "socket() failed: " + sock_strerror(sock_errno());
    ::freeaddrinfo(res);
    return false;
  }
#ifndef _WIN32
  int one = 1;
  ::setsockopt(fg.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
  if (::bind(fg.fd, res->ai_addr, static_cast<int>(res->ai_addrlen)) != 0) {
    err = "failed to bind " + host + ":" + port_s + ": " + sock_strerror(sock_errno());
    ::freeaddrinfo(res);
    return false;
  }
  ::freeaddrinfo(res);
  if (::listen(fg.fd, 64) != 0) {
    err = "listen() failed: " + sock_strerror(sock_errno());
    return false;
  }
  sockaddr_in bound{};
  socklen_t blen = sizeof(bound);
  if (::getsockname(fg.fd, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
    bound_port_ = ntohs(bound.sin_port);
  } else {
    bound_port_ = port;
  }
  listen_fd_ = fg.release();
  running_.store(true);
  return true;
}

void HttpServer::handle_client(SocketFd fd, std::string remote, const HttpHandler& handler) {
  FdGuard fg{fd};
  configure_socket(fd);
  set_recv_timeout(fd, 30000);

  std::string hdr_block, leftover;
  if (!read_until_headers_end(fd, hdr_block, leftover)) return;

  HttpRequest req;
  req.remote_addr = std::move(remote);
  std::string req_line;
  if (!parse_headers_block(hdr_block, req_line, req.headers)) return;

  auto parts = split(req_line, ' ');
  if (parts.size() < 2) return;
  req.method = parts[0];
  std::string target = parts[1];
  size_t qpos = target.find('?');
  if (qpos != std::string::npos) {
    req.path = target.substr(0, qpos);
    req.query = target.substr(qpos + 1);
  } else {
    req.path = target;
  }

  HttpWriter writer(fd);
  if (req.method == "OPTIONS") {
    writer.send_empty(204);
    return;
  }

  auto te_it = req.headers.find("transfer-encoding");
  auto cl_it = req.headers.find("content-length");
  if (te_it != req.headers.end() && to_lower(te_it->second).find("chunked") != std::string::npos) {
    ChunkDecoder dec;
    auto on_data = [&](const char* d, size_t n) {
      if (req.body.size() + n > kMaxBodyBytes) return false;
      req.body.append(d, n);
      return true;
    };
    int st = dec.feed(leftover.data(), leftover.size(), on_data);
    char tmp[4096];
    while (st == 0) {
      int64_t n = sock_recv(fd, tmp, sizeof(tmp));
      if (n < 0) { if (sock_is_eintr(sock_errno())) continue; return; }
      if (n == 0) return;
      st = dec.feed(tmp, static_cast<size_t>(n), on_data);
    }
    if (st < 0) {
      writer.send_json(413, R"({"error":{"message":"invalid or oversized chunked body"}})");
      return;
    }
  } else if (cl_it != req.headers.end()) {
    unsigned long long cl = std::strtoull(cl_it->second.c_str(), nullptr, 10);
    if (cl > kMaxBodyBytes) {
      writer.send_json(413, R"({"error":{"message":"request body exceeds 32 MiB limit"}})");
      return;
    }
    req.body.reserve(static_cast<size_t>(cl));
    if (!leftover.empty()) {
      req.body.append(leftover, 0, std::min(leftover.size(), static_cast<size_t>(cl)));
    }
    char tmp[4096];
    while (req.body.size() < cl) {
      size_t want = std::min(sizeof(tmp), static_cast<size_t>(cl) - req.body.size());
      int64_t n = sock_recv(fd, tmp, want);
      if (n < 0) { if (sock_is_eintr(sock_errno())) continue; return; }
      if (n == 0) return;
      req.body.append(tmp, static_cast<size_t>(n));
    }
  }

  // Clear receive timeout before potentially long-running streaming inference.
  set_recv_timeout(fd, 0);

  handler(req, writer);
  if (!writer.headers_sent()) {
    writer.send_json(500, R"({"error":{"message":"handler produced no response"}})");
  }
}

void HttpServer::serve(HttpHandler handler) {
  while (running_.load()) {
    SocketFd lfd = listen_fd_;
    if (!is_valid_socket(lfd)) break;
#ifdef _WIN32
    WSAPOLLFD pfd{static_cast<SOCKET>(lfd), POLLRDNORM, 0};
    int pr = ::WSAPoll(&pfd, 1, 100);
#else
    pollfd pfd{lfd, POLLIN, 0};
    int pr = ::poll(&pfd, 1, 100);
#endif
    if (pr == 0) continue;
    if (pr < 0) {
      if (sock_is_eintr(sock_errno())) continue;
      if (!running_.load()) break;
      sleep_ms(10);
      continue;
    }
    if (!running_.load()) break;

    sockaddr_in cli{};
    socklen_t clen = sizeof(cli);
    SocketFd cfd = static_cast<SocketFd>(::accept(lfd, reinterpret_cast<sockaddr*>(&cli), &clen));
    if (!is_valid_socket(cfd)) {
      if (sock_is_eintr(sock_errno())) continue;
      if (!running_.load()) break;
      continue;
    }
    if (active_workers_.load() >= kMaxConcurrentWorkers) {
      HttpWriter w(cfd);
      w.send_json(503, R"({"error":{"message":"server busy; too many concurrent requests"}})");
      close_socket(cfd);
      continue;
    }
    char ip[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &cli.sin_addr, ip, sizeof(ip));
    active_workers_.fetch_add(1);
    std::thread([this, cfd, addr = std::string(ip), handler]() {
      handle_client(cfd, addr, handler);
      active_workers_.fetch_sub(1);
    }).detach();
  }
  // Close the listening socket from the accept thread (avoids cross-thread close/accept races on macOS/BSD).
  SocketFd fd = listen_fd_;
  listen_fd_ = kInvalidSocket;
  close_socket(fd);
  // Brief grace wait so in-flight responses finish cleanly before caller destroys state.
  for (int i = 0; i < 50 && active_workers_.load() > 0; ++i) {
    sleep_ms(20);
  }
}

HttpServer::~HttpServer() {
  stop();
  SocketFd fd = listen_fd_;
  listen_fd_ = kInvalidSocket;
  close_socket(fd);
}

void HttpServer::stop() {
  running_.store(false);
}

HttpResponse http_request(const std::string& host,
                          uint16_t port,
                          const std::string& method,
                          const std::string& target,
                          const std::string& body,
                          const std::string& content_type,
                          int timeout_ms,
                          const std::map<std::string, std::string>& extra_headers) {
  HttpResponse resp;
  FdGuard fg{connect_tcp(host, port, std::min(timeout_ms, 5000), resp.error)};
  if (!is_valid_socket(fg.fd)) return resp;
  set_recv_timeout(fg.fd, timeout_ms);

  std::string req = method + " " + target + " HTTP/1.1\r\n"
                    "Host: " + host + ":" + std::to_string(port) + "\r\n"
                    "Connection: close\r\n";
  if (!body.empty() || method == "POST" || method == "PUT") {
    req += "Content-Type: " + content_type + "\r\n"
           "Content-Length: " + std::to_string(body.size()) + "\r\n";
  }
  for (const auto& h : extra_headers) {
    bool valid_name = !h.first.empty() && h.first.size() <= 64;
    for (unsigned char c : h.first) {
      if (!(std::isalnum(c) || c == '-')) valid_name = false;
    }
    bool valid_value = h.second.size() <= 8192 &&
                       h.second.find('\r') == std::string::npos &&
                       h.second.find('\n') == std::string::npos;
    if (valid_name && valid_value) req += h.first + ": " + h.second + "\r\n";
  }
  req += "\r\n";
  if (!send_all(fg.fd, req.data(), req.size()) ||
      (!body.empty() && !send_all(fg.fd, body.data(), body.size()))) {
    resp.error = "failed sending HTTP request";
    return resp;
  }

  std::string hdr_block, leftover;
  if (!read_until_headers_end(fg.fd, hdr_block, leftover)) {
    resp.error = "failed reading HTTP response headers";
    return resp;
  }
  std::string status_line;
  if (!parse_headers_block(hdr_block, status_line, resp.headers)) {
    resp.error = "malformed HTTP response headers";
    return resp;
  }
  auto sp = split(status_line, ' ');
  if (sp.size() < 2) {
    resp.error = "malformed HTTP status line";
    return resp;
  }
  resp.status = std::atoi(sp[1].c_str());

  auto te_it = resp.headers.find("transfer-encoding");
  auto cl_it = resp.headers.find("content-length");
  char tmp[4096];
  if (te_it != resp.headers.end() && to_lower(te_it->second).find("chunked") != std::string::npos) {
    ChunkDecoder dec;
    auto on_data = [&](const char* d, size_t n) {
      if (resp.body.size() + n > kMaxBodyBytes) return false;
      resp.body.append(d, n);
      return true;
    };
    int st = dec.feed(leftover.data(), leftover.size(), on_data);
    while (st == 0) {
      int64_t n = sock_recv(fg.fd, tmp, sizeof(tmp));
      if (n < 0) { if (sock_is_eintr(sock_errno())) continue; resp.error = "read error"; return resp; }
      if (n == 0) break;
      st = dec.feed(tmp, static_cast<size_t>(n), on_data);
    }
  } else if (cl_it != resp.headers.end()) {
    size_t cl = static_cast<size_t>(std::strtoull(cl_it->second.c_str(), nullptr, 10));
    resp.body.reserve(std::min(cl, kMaxBodyBytes));
    resp.body.append(leftover, 0, std::min(leftover.size(), cl));
    while (resp.body.size() < cl) {
      int64_t n = sock_recv(fg.fd, tmp, std::min(sizeof(tmp), cl - resp.body.size()));
      if (n < 0) { if (sock_is_eintr(sock_errno())) continue; resp.error = "read error"; return resp; }
      if (n == 0) break;
      resp.body.append(tmp, static_cast<size_t>(n));
    }
  } else {
    resp.body = std::move(leftover);
    while (resp.body.size() < kMaxBodyBytes) {
      int64_t n = sock_recv(fg.fd, tmp, sizeof(tmp));
      if (n < 0) { if (sock_is_eintr(sock_errno())) continue; resp.error = "read error"; return resp; }
      if (n == 0) break;
      resp.body.append(tmp, static_cast<size_t>(n));
    }
  }
  return resp;
}

std::string http_post_stream(
    const std::string& host,
    uint16_t port,
    const std::string& target,
    const std::string& body,
    std::function<bool(int, const std::map<std::string, std::string>&)> on_headers,
    std::function<bool(const char*, size_t)> on_chunk,
    int connect_timeout_ms,
    std::atomic<bool>* cancel) {
  std::string err;
  FdGuard fg{connect_tcp(host, port, connect_timeout_ms, err)};
  if (!is_valid_socket(fg.fd)) return err;

  std::string req = "POST " + target + " HTTP/1.1\r\n"
                    "Host: " + host + ":" + std::to_string(port) + "\r\n"
                    "Content-Type: application/json\r\n"
                    "Accept: text/event-stream\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n"
                    "Connection: close\r\n\r\n";
  if (!send_all(fg.fd, req.data(), req.size()) ||
      (!body.empty() && !send_all(fg.fd, body.data(), body.size()))) {
    return "failed sending streaming request";
  }

  std::string hdr_block, leftover;
  if (!read_until_headers_end(fg.fd, hdr_block, leftover)) {
    return "failed reading streaming response headers";
  }
  std::string status_line;
  std::map<std::string, std::string> headers;
  if (!parse_headers_block(hdr_block, status_line, headers)) {
    return "malformed streaming response headers";
  }
  auto sp = split(status_line, ' ');
  int status = sp.size() >= 2 ? std::atoi(sp[1].c_str()) : 0;
  if (on_headers && !on_headers(status, headers)) return "";

  auto te_it = headers.find("transfer-encoding");
  auto cl_it = headers.find("content-length");
  bool is_chunked =
      (te_it != headers.end() && to_lower(te_it->second).find("chunked") != std::string::npos);

  auto recv_cancelable = [&](char* dst, size_t cap) -> int64_t {
    while (true) {
      if (cancel && cancel->load()) return -2;
      if (cancel) {
#ifdef _WIN32
        WSAPOLLFD pfd{static_cast<SOCKET>(fg.fd), POLLIN, 0};
        int pr = ::WSAPoll(&pfd, 1, 200);
#else
        pollfd pfd{fg.fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 200);
#endif
        if (pr == 0) continue;
        if (pr < 0) { if (sock_is_eintr(sock_errno())) continue; return -1; }
      }
      int64_t n = sock_recv(fg.fd, dst, cap);
      if (n < 0 && sock_is_eintr(sock_errno())) continue;
      return n;
    }
  };

  char tmp[4096];
  if (is_chunked) {
    ChunkDecoder dec;
    int st = dec.feed(leftover.data(), leftover.size(), on_chunk);
    while (st == 0) {
      int64_t n = recv_cancelable(tmp, sizeof(tmp));
      if (n == -2 || n == 0) break;
      if (n < 0) return "stream read interrupted";
      st = dec.feed(tmp, static_cast<size_t>(n), on_chunk);
    }
  } else if (cl_it != headers.end()) {
    size_t rem = static_cast<size_t>(std::strtoull(cl_it->second.c_str(), nullptr, 10));
    if (!leftover.empty()) {
      size_t take = std::min(rem, leftover.size());
      if (take > 0 && !on_chunk(leftover.data(), take)) return "";
      rem -= take;
    }
    while (rem > 0) {
      int64_t n = recv_cancelable(tmp, std::min(sizeof(tmp), rem));
      if (n == -2 || n == 0) break;
      if (n < 0) return "stream read interrupted";
      if (!on_chunk(tmp, static_cast<size_t>(n))) return "";
      rem -= static_cast<size_t>(n);
    }
  } else {
    if (!leftover.empty() && !on_chunk(leftover.data(), leftover.size())) return "";
    while (true) {
      int64_t n = recv_cancelable(tmp, sizeof(tmp));
      if (n == -2 || n == 0) break;
      if (n < 0) return "stream read interrupted";
      if (!on_chunk(tmp, static_cast<size_t>(n))) return "";
    }
  }
  return "";
}

} // namespace simpler
