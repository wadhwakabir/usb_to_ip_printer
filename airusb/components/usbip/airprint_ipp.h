// AirUSB, GPL-3.0. IPP state machine independent of sockets and the USB host.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>

namespace esphome::usbip::airprint {

inline constexpr size_t MAX_DOCUMENT = 6 * 1024 * 1024;
inline constexpr size_t MAX_ATTRIBUTES = 16384;
inline constexpr size_t MAX_RESPONSE = 8192;
inline constexpr char URF[] = "V1.4,CP1,W8,SRGB24,RS300-360,IS1";
inline constexpr char FORMATS[] = "image/urf,application/octet-stream";

struct Printer {
  char make[40]{};
  char model[48]{};
  char description[96]{};
  char uuid[48]{};
  char uri[128]{};
  uint32_t generation{};
};

// Only announce a printer if its own IEEE-1284 ID supports the converter.
bool identify(const char *id, const char *hostname, const uint8_t mac[6], Printer &printer);
struct FreeBuffer {
  void operator()(uint8_t *p) const { std::free(p); }
};
using Buffer = std::unique_ptr<uint8_t, FreeBuffer>;

struct RequestBody {
  Buffer data;
  size_t size{};
  size_t offset{};
};

enum class State : uint8_t { NONE = 0, PENDING = 3, PRINTING = 5, CANCELED = 7, ABORTED = 8, COMPLETED = 9 };

// USB/IP imports and the print worker run on different tasks. Only a real
// import takes ownership. A device-list query must never interrupt a job.
class Port {
 public:
  enum class Owner : uint8_t { IDLE, USBIP, PRINTER };
  bool available() const { return owner_.load() == Owner::IDLE; }
  bool claim(Owner user) {
    Owner idle = Owner::IDLE;
    return owner_.compare_exchange_strong(idle, user);
  }
  void release(Owner user) { owner_.compare_exchange_strong(user, Owner::IDLE); }

 private:
  std::atomic<Owner> owner_{Owner::IDLE};
};

class Output {
 public:
  virtual bool available(uint32_t generation) const = 0;
  // On success the worker owns the document and calls complete() once.
  virtual bool start(RequestBody &body, uint32_t generation) = 0;
  virtual ~Output() = default;
};

class Protocol {
 public:
  // Called on a single network task with one fully received IPP request.
  // The caller supplies MAX_RESPONSE bytes in the reply buffer.
  size_t respond(RequestBody &body, const Printer &printer, Output &out, uint32_t now_ms, uint8_t *reply);
  void complete(bool ok) { state_.store(ok ? State::COMPLETED : State::ABORTED); }
  State state() const { return state_.load(); }

 private:
  std::atomic<State> state_{State::NONE};
  uint32_t generation_{}, pending_since_{};
  int32_t job_{};
};

}  // namespace esphome::usbip::airprint
