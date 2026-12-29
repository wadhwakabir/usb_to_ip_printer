// USB Audio Class 1 playback sink: the ESP acts as the USB audio host.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "pcm_ring.h"
#include "uac_parse.h"
#include "usb/usb_host.h"

namespace esphome {
namespace usbip {
namespace airplay {

class UsbAudioSink {
 public:
  // Blocking (tens of ms). Selects the alt setting and sample rate, queues the iso OUT transfers.
  bool start(usb_host_client_handle_t client, usb_device_handle_t dev, const UacStream &s, PcmRing *ring);
  // Stops streaming and puts the interface back to alt 0. device_gone: skip all device I/O.
  void stop(bool device_gone);
  bool running() const { return running_; }
  uint32_t errors() const { return errors_.load(); }
  bool broken() const { return broken_.load(); }

 private:
  static constexpr int kXfers = 6;      // x 10 ms in flight
  static constexpr int kPkts = 10;      // 1 ms packets per transfer
  static void iso_cb_(usb_transfer_t *t);
  void on_done_(usb_transfer_t *t);
  void free_transfers_();
  void fill_(usb_transfer_t *t);

  usb_host_client_handle_t client_{nullptr};
  usb_device_handle_t dev_{nullptr};
  UacStream s_;
  PcmRing *ring_{nullptr};
  usb_transfer_t *x_[kXfers] = {};
  std::atomic<int> inflight_{0};
  std::atomic<bool> stopping_{true};
  std::atomic<bool> broken_{false};
  std::atomic<uint32_t> errors_{0};
  uint32_t consecutive_err_{0};
  bool running_{false};
  bool alt_active_{false};
};

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
