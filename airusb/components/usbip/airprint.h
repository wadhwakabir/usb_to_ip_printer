// AirUSB, GPL-3.0. USB printer ownership, IPP discovery and print worker.
#pragma once

#include "airprint_ipp.h"
#include "usb/usb_host.h"
#include <mutex>

namespace esphome::usbip {
struct USBDevice;

namespace airprint {

class Service : public Output {
 public:
  static Service &get();
  void device_added(usb_host_client_handle_t client, usb_device_handle_t dev, const USBDevice &info);
  void device_removed();
  bool claim_usbip() { return port_.claim(Port::Owner::USBIP); }
  void release_usbip() { port_.release(Port::Owner::USBIP); }
  bool available(uint32_t generation) const override;
  bool start(RequestBody &body, uint32_t generation) override;

 private:
  Service() = default;
  void serve_();
  void print_();
  bool write_(const uint8_t *data, size_t size);

  Port port_;
  Protocol protocol_;
  mutable std::mutex mutex_;
  Printer printer_{};
  usb_device_handle_t dev_{};
  uint8_t ep_{};
  uint32_t generation_{};
  bool server_started_{};

  // Owned by the worker from start() through its final USB completion.
  RequestBody job_;
  uint32_t job_generation_{};
  usb_transfer_t *bulk_{};
};

}  // namespace airprint
}  // namespace esphome::usbip
