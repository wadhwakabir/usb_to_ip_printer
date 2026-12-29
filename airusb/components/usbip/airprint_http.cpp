#include "airprint_http.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new>
#include <strings.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#else
#include <sys/select.h>
#endif

namespace esphome::usbip::airprint {
namespace {
constexpr size_t BODY_LIMIT = MAX_ATTRIBUTES + MAX_DOCUMENT;

uint32_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool send_all(int fd, const void *data, size_t n) {
  const auto *p = static_cast<const uint8_t *>(data);
  while (n) {
    auto sent = send(fd, p, n, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) continue;
    if (sent <= 0) return false;
    p += sent;
    n -= sent;
  }
  return true;
}

int reply(int fd, int code, const char *reason, const uint8_t *data = nullptr, size_t length = 0,
          const char *type = "application/ipp") {
  char header[192];
  int n = snprintf(header, sizeof(header), "HTTP/1.1 %d %s\r\nConnection: close\r\n"
                   "Content-Length: %zu\r\nContent-Type: %s\r\n\r\n", code, reason, length, type);
  if (n > 0 && size_t(n) < sizeof(header) && send_all(fd, header, n) && data) send_all(fd, data, length);
  return code;
}

struct Connection {
  int fd;
  uint8_t buf[4096];
  size_t pos{}, end{};
  char line[1024];
  uint8_t response[MAX_RESPONSE];

  bool fill() {
    if (pos < end) return true;
    auto n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) return false;
    pos = 0;
    end = n;
    return true;
  }
  bool read_line() {
    size_t len = 0;
    while (len + 1 < sizeof(line) && fill()) {
      const char c = buf[pos++];
      if (c == 0) return false;
      if (c == '\n') {
        if (len && line[len - 1] == '\r') --len;
        line[len] = 0;
        return true;
      }
      line[len++] = c;
    }
    return false;
  }
  bool read_exact(uint8_t *dst, size_t n) {
    while (n) {
      if (!fill()) return false;
      size_t take = std::min(n, end - pos);
      memcpy(dst, buf + pos, take);
      pos += take;
      dst += take;
      n -= take;
    }
    return true;
  }

  // Return 0, or an HTTP error. Keep small IPP status requests cheap even
  // when the active print worker already has a large spool in PSRAM.
  int receive(RequestBody &body) {
    if (!read_line()) return 400;
    const bool info = !strncmp(line, "GET ", 4);
    if (!info && strncmp(line, "POST ", 5)) return 405;
    char *path = line + (info ? 4 : 5);
    char *version = strchr(path, ' ');
    if (!version) return 400;
    *version++ = '\0';
    if (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0")) return 400;
    if (strcmp(path, "/ipp/print") && strncmp(path, "/ipp/print/", 11)) return 404;

    bool expect = false, chunked = false, fixed = false;
    size_t length = 0, headers = 0;
    for (;;) {
      if (!read_line() || (headers += strlen(line) + 2) > MAX_ATTRIBUTES) return 400;
      if (!line[0]) break;
      char *value = strchr(line, ':');
      if (!value) return 400;
      *value++ = '\0';
      while (*value == ' ' || *value == '\t') ++value;
      char *last = value + strlen(value);
      while (last > value && (last[-1] == ' ' || last[-1] == '\t')) *--last = 0;
      if (!strcasecmp(line, "Content-Length")) {
        if (fixed || chunked || *value < '0' || *value > '9') return 400;
        char *tail;
        length = strtoul(value, &tail, 10);
        if (*tail) return 400;
        if (length > BODY_LIMIT) return 413;
        fixed = true;
      } else if (!strcasecmp(line, "Transfer-Encoding")) {
        if (fixed || chunked || strcasecmp(value, "chunked")) return 400;
        chunked = true;
      } else if (!strcasecmp(line, "Expect")) {
        if (strcasecmp(value, "100-continue")) return 417;
        expect = true;
      } else if (!strcasecmp(line, "Content-Type") && strcasecmp(value, "application/ipp")) {
        return 415;
      }
    }
    if (info) return 200;
    if (!chunked && !fixed) return 411;
    if (expect) {
      static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
      if (!send_all(fd, cont, sizeof(cont) - 1)) return 400;
    }
    size_t capacity = 0;
    do {
      if (chunked) {
        if (!read_line() || !isxdigit(static_cast<unsigned char>(line[0]))) return 400;
        char *tail;
        length = strtoul(line, &tail, 16);
        if (*tail && *tail != ';') return 400;
        if (!length) {
          do {
            if (!read_line() || (headers += strlen(line) + 2) > MAX_ATTRIBUTES) return 400;
          } while (*line);
          break;
        }
        if (length > BODY_LIMIT - body.size) return 413;
      }
      const size_t need = body.size + length;
      if (!need) return 400;
      if (need > capacity) {
        capacity = chunked ? std::max(need, std::min(BODY_LIMIT, std::max(MAX_ATTRIBUTES, capacity * 2))) : need;
#ifdef ESP_PLATFORM
        // Leave small jobs small. For large chunked jobs reserve a contiguous
        // spool before growing it would require two multi-megabyte blocks.
        constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        if (chunked && need > 256 * 1024) {
          constexpr size_t reserve = 128 * 1024;
          size_t largest = heap_caps_get_largest_free_block(caps);
          if (largest > reserve) capacity = std::max(need, std::min(BODY_LIMIT, largest - reserve));
        }
        void *data = heap_caps_realloc(body.data.get(), capacity, caps);
        if (!data && capacity > need) {
          capacity = need;
          data = heap_caps_realloc(body.data.get(), capacity, caps);
        }
#else
        void *data = std::realloc(body.data.get(), capacity);
#endif
        if (!data) return 503;
        body.data.release();
        body.data.reset(static_cast<uint8_t *>(data));
      }
      if (!read_exact(body.data.get() + body.size, length)) return 400;
      body.size = need;
      if (chunked && (!read_line() || line[0])) return 400;
    } while (chunked);
#ifdef ESP_PLATFORM
    // Release unused space while the print worker owns the document.
    if (body.size && capacity > body.size + MAX_ATTRIBUTES) {
      if (auto *data = heap_caps_realloc(body.data.get(), body.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        body.data.release();
        body.data.reset(static_cast<uint8_t *>(data));
      }
    }
#endif
    return body.size ? 0 : 400;
  }
};
}  // namespace

bool Listener::open(uint16_t port) {
  stop();
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) return false;
  int on = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
#ifdef ESP_PLATFORM
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
#else
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
  addr.sin_port = htons(port);
  socklen_t n = sizeof(addr);
  if (fd >= FD_SETSIZE || bind(fd, reinterpret_cast<sockaddr *>(&addr), n) ||
      listen(fd, 4) || getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &n)) {
    close(fd);
    return false;
  }
  fd_ = fd;
  port_ = ntohs(addr.sin_port);
  return true;
}

void Listener::stop() {
  for (auto &s : pending_) {
    if (s.fd >= 0) close(s.fd);
    s.fd = -1;
  }
  if (fd_ >= 0) close(fd_);
  fd_ = -1;
  port_ = 0;
}

int Listener::next() {
  if (fd_ < 0) return -1;
  const auto now = now_ms();
  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd_, &set);
  int highest = fd_;
  for (auto &s : pending_) {
    if (s.fd < 0) continue;
    if (now - s.since > 15000) {
      close(s.fd);
      s.fd = -1;
      continue;
    }
    highest = std::max(highest, s.fd);
    FD_SET(s.fd, &set);
  }
  timeval timeout{0, 200000};
  if (select(highest + 1, &set, nullptr, nullptr, &timeout) <= 0) return -1;
  for (auto &s : pending_) {
    if (s.fd < 0 || !FD_ISSET(s.fd, &set)) continue;
    int ready = s.fd;
    s.fd = -1;
    return ready;
  }
  if (FD_ISSET(fd_, &set)) {
    int fd = accept(fd_, nullptr, nullptr);
    if (fd < 0) return -1;
    if (fd >= FD_SETSIZE) {
      close(fd);
      return -1;
    }
    Socket *slot = &pending_[0];
    for (auto &s : pending_) {
      if (s.fd < 0) { slot = &s; break; }
      if (now - s.since > now - slot->since) slot = &s;
    }
    if (slot->fd >= 0) close(slot->fd);
    *slot = {fd, now};
  }
  return -1;
}

int serve_client(int fd, Protocol &protocol, const Printer &p, Output &out) {
  timeval timeout{10, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  std::unique_ptr<Connection> conn(new (std::nothrow) Connection);
  RequestBody body;
  int code = 503;
  if (conn) {
    conn->fd = fd;
    code = conn->receive(body);
    if (code == 200) {
      char info[192];
      const char *state = protocol.state() == State::PRINTING ? "Printing" :
                          !out.available(p.generation) ? "Busy" :
                          protocol.state() == State::PENDING ? "Waiting for document" : "Ready";
      snprintf(info, sizeof(info), "AirUSB - %s\n%s\nA4 plain paper, one-sided\n", p.description, state);
      reply(fd, 200, "OK", reinterpret_cast<const uint8_t *>(info), strlen(info), "text/plain; charset=utf-8");
    } else if (!code) {
      const size_t n = protocol.respond(body, p, out, now_ms(), conn->response);
      code = n ? reply(fd, 200, "OK", conn->response, n) : 500;
    }
  }
  if (code != 200) {
    const char *reason = code == 503 ? "Service Unavailable" : code == 413 ? "Content Too Large" :
                         code == 404 ? "Not Found" : code == 411 ? "Length Required" :
                         code == 415 ? "Unsupported Media Type" : code == 417 ? "Expectation Failed" :
                         code == 405 ? "Method Not Allowed" : code == 500 ? "Internal Server Error" :
                         "Bad Request";
    reply(fd, code, reason);
  }
  close(fd);
  return code;
}

}  // namespace esphome::usbip::airprint
