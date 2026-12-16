#include "simpler/http.hpp"
#include "simpler/util.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace simpler {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 32 * 1024 * 1024;
constexpr int kMaxConcurrentWorkers = 64;

struct FdGuard {
  int fd = -1;
  ~FdGuard() { if (fd >= 0) ::close(fd); }
  int release() { int t = fd; fd = -1; return t; }
};

void configure_socket(int fd) {
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

bool send_all(int fd, const char* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

void set_recv_timeout(int fd, int timeout_ms) {
  if (timeout_ms <= 0) return;
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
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
bool read_until_headers_end(int fd, std::string& header_block, std::string& leftover) {
  std::string buf;
  buf.reserve(1024);
  char tmp[2048];
  while (buf.size() < kMaxHeaderBytes) {
    ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
    if (n < 0) {
      if (errno == EINTR) continue;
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

int connect_tcp(const std::string& host, uint16_t port, int timeout_ms, std::string& err) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  std::string port_s = std::to_string(port);
  addrinfo* res = nullptr;
  int gai = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
  if (gai != 0 || !res) {
    err = "cannot resolve host '" + host + "': " + ::gai_strerror(gai);
    return -1;
  }

  int sock = -1;
  int last_err = ECONNREFUSED;
  for (addrinfo* p = res; p; p = p->ai_next) {
    int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd < 0) continue;
    configure_socket(fd);
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
    if (rc == 0) {
      sock = fd;
    } else if (errno == EINPROGRESS) {
      pollfd pfd{fd, POLLOUT, 0};
      int pr = ::poll(&pfd, 1, timeout_ms);
      if (pr > 0) {
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
          sock = fd;
        } else {
          last_err = so_err ? so_err : ECONNREFUSED;
        }
      } else {
        last_err = ETIMEDOUT;
      }
    } else {
      last_err = errno;
    }
    if (sock >= 0) {
      if (flags >= 0) ::fcntl(sock, F_SETFL, flags);
      break;
    }
    ::close(fd);
  }
  ::freeaddrinfo(res);
  if (sock < 0) {
    err = "connection to " + host + ":" + port_s + " failed: " + std::strerror(last_err);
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
                    "Access-Control-Allow-Headers: Content-Type, Authorization\r\n"
                    "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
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

HttpServer::~HttpServer() {
  stop();
}

bool HttpServer::listen(const std::string& host, uint16_t port, std::string& err) {
  ::signal(SIGPIPE, SIG_IGN);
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

  FdGuard fg{::socket(res->ai_family, res->ai_socktype, res->ai_protocol)};
  if (fg.fd < 0) {
    err = "socket() failed: " + std::string(std::strerror(errno));
    ::freeaddrinfo(res);
    return false;
  }
  int one = 1;
  ::setsockopt(fg.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  if (::bind(fg.fd, res->ai_addr, res->ai_addrlen) != 0) {
    err = "failed to bind " + host + ":" + port_s + ": " + std::strerror(errno);
    ::freeaddrinfo(res);
    return false;
  }
  ::freeaddrinfo(res);
  if (::listen(fg.fd, 64) != 0) {
    err = "listen() failed: " + std::string(std::strerror(errno));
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

void HttpServer::handle_client(int fd, std::string remote, const HttpHandler& handler) {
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
      ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
      if (n < 0) { if (errno == EINTR) continue; return; }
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
      ssize_t n = ::recv(fd, tmp, want, 0);
      if (n < 0) { if (errno == EINTR) continue; return; }
      if (n == 0) return;
      req.body.append(tmp, static_cast<size_t>(n));
    }
  }

  // Clear receive timeout before potentially long-running streaming inference.
  timeval none{0, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));

  handler(req, writer);
  if (!writer.headers_sent()) {
    writer.send_json(500, R"({"error":{"message":"handler produced no response"}})");
  }
}

void HttpServer::serve(HttpHandler handler) {
  while (running_.load()) {
    sockaddr_in cli{};
    socklen_t clen = sizeof(cli);
    int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clen);
    if (cfd < 0) {
      if (errno == EINTR) continue;
      if (!running_.load()) break;
      continue;
    }
    if (active_workers_.load() >= kMaxConcurrentWorkers) {
      HttpWriter w(cfd);
      w.send_json(503, R"({"error":{"message":"server busy; too many concurrent requests"}})");
      ::close(cfd);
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
  // Brief grace wait so in-flight responses finish cleanly before caller destroys state.
  for (int i = 0; i < 50 && active_workers_.load() > 0; ++i) {
    ::usleep(20000);
  }
}

void HttpServer::stop() {
  bool expected = true;
  if (running_.compare_exchange_strong(expected, false) || listen_fd_ >= 0) {
    int fd = listen_fd_;
    listen_fd_ = -1;
    if (fd >= 0) {
      ::shutdown(fd, SHUT_RDWR);
      ::close(fd);
    }
  }
}

HttpResponse http_request(const std::string& host,
                          uint16_t port,
                          const std::string& method,
                          const std::string& target,
                          const std::string& body,
                          const std::string& content_type,
                          int timeout_ms) {
  HttpResponse resp;
  FdGuard fg{connect_tcp(host, port, std::min(timeout_ms, 5000), resp.error)};
  if (fg.fd < 0) return resp;
  set_recv_timeout(fg.fd, timeout_ms);

  std::string req = method + " " + target + " HTTP/1.1\r\n"
                    "Host: " + host + ":" + std::to_string(port) + "\r\n"
                    "Connection: close\r\n";
  if (!body.empty() || method == "POST" || method == "PUT") {
    req += "Content-Type: " + content_type + "\r\n"
           "Content-Length: " + std::to_string(body.size()) + "\r\n";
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
      ssize_t n = ::recv(fg.fd, tmp, sizeof(tmp), 0);
      if (n < 0) { if (errno == EINTR) continue; resp.error = "read error"; return resp; }
      if (n == 0) break;
      st = dec.feed(tmp, static_cast<size_t>(n), on_data);
    }
  } else if (cl_it != resp.headers.end()) {
    size_t cl = static_cast<size_t>(std::strtoull(cl_it->second.c_str(), nullptr, 10));
    resp.body.reserve(std::min(cl, kMaxBodyBytes));
    resp.body.append(leftover, 0, std::min(leftover.size(), cl));
    while (resp.body.size() < cl) {
      ssize_t n = ::recv(fg.fd, tmp, std::min(sizeof(tmp), cl - resp.body.size()), 0);
      if (n < 0) { if (errno == EINTR) continue; resp.error = "read error"; return resp; }
      if (n == 0) break;
      resp.body.append(tmp, static_cast<size_t>(n));
    }
  } else {
    resp.body = std::move(leftover);
    while (resp.body.size() < kMaxBodyBytes) {
      ssize_t n = ::recv(fg.fd, tmp, sizeof(tmp), 0);
      if (n < 0) { if (errno == EINTR) continue; resp.error = "read error"; return resp; }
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
  if (fg.fd < 0) return err;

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

  auto recv_cancelable = [&](char* dst, size_t cap) -> ssize_t {
    while (true) {
      if (cancel && cancel->load()) return -2;
      if (cancel) {
        pollfd pfd{fg.fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 200);
        if (pr == 0) continue;
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
      }
      ssize_t n = ::recv(fg.fd, dst, cap, 0);
      if (n < 0 && errno == EINTR) continue;
      return n;
    }
  };

  char tmp[4096];
  if (is_chunked) {
    ChunkDecoder dec;
    int st = dec.feed(leftover.data(), leftover.size(), on_chunk);
    while (st == 0) {
      ssize_t n = recv_cancelable(tmp, sizeof(tmp));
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
      ssize_t n = recv_cancelable(tmp, std::min(sizeof(tmp), rem));
      if (n == -2 || n == 0) break;
      if (n < 0) return "stream read interrupted";
      if (!on_chunk(tmp, static_cast<size_t>(n))) return "";
      rem -= static_cast<size_t>(n);
    }
  } else {
    if (!leftover.empty() && !on_chunk(leftover.data(), leftover.size())) return "";
    while (true) {
      ssize_t n = recv_cancelable(tmp, sizeof(tmp));
      if (n == -2 || n == 0) break;
      if (n < 0) return "stream read interrupted";
      if (!on_chunk(tmp, static_cast<size_t>(n))) return "";
    }
  }
  return "";
}

} // namespace simpler
