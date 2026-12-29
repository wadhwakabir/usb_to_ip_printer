// AirUSB, GPL-3.0. HTTP transport for IPP on a trusted LAN.
#pragma once
#include "airprint_ipp.h"

namespace esphome::usbip::airprint {

// Apple clients often open spare TCP connections. Wait for readable data on
// all of them before selecting a client to handle a single HTTP request.
class Listener {
 public:
  Listener() = default;
  Listener(const Listener &) = delete;
  Listener &operator=(const Listener &) = delete;
  ~Listener() { stop(); }
  bool open(uint16_t port);
  int next();
  void stop();
  uint16_t port() const { return port_; }

 private:
  struct Socket {
    int fd{-1};
    uint32_t since{};
  };
  Socket pending_[4];
  int fd_{-1};
  uint16_t port_{};
};

// Handles and closes one connected socket. One request per connection.
// Returns the HTTP status. IPP operation errors travel inside HTTP 200.
int serve_client(int fd, Protocol &protocol, const Printer &p, Output &out);

}  // namespace esphome::usbip::airprint
