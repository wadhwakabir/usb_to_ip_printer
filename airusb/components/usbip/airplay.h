// AirPlay 1 receiver glue: decides when the AirUSB acts as an audio host.
//
//  * a UAC1 playback device is plugged in (device_added) and
//  * no USB/IP client is attached (usbip_attach / usbip_detach)
//    => the RAOP server runs and `_raop._tcp` is advertised.
//
// Everything is off (and nothing is allocated) unless `airplay: true` is configured.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pcm_ring.h"
#include "raop.h"
#include "usb_audio_sink.h"

namespace esphome {
namespace usbip {
namespace airplay {

class Manager {
 public:
  static Manager &get();
  void enable(const std::string &display_name);
  bool enabled() const { return enabled_; }

  // Called from the USB/IP component (main loop task unless noted).
  void device_added(usb_host_client_handle_t client, usb_device_handle_t dev, const uint8_t *cfg, size_t cfg_len);
  void device_removed();
  void usbip_attach();   // TCP task: a client imported the device. Blocks until AirPlay released it.
  void usbip_detach();   // TCP task / main loop: the client is gone.
  void loop();           // main loop: arm / disarm

 private:
  void arm_();
  void disarm_();
  static bool hook_start_(void *);
  static void hook_stop_(void *);
  static bool hook_ok_(void *);

  bool enabled_{false};
  std::string name_;
  SemaphoreHandle_t mtx_{nullptr};
  bool device_present_{false};
  std::atomic<bool> device_gone_{false};
  bool usbip_busy_{false};
  bool armed_{false};
  uint32_t resume_at_{0};
  uint32_t last_check_{0};
  uint32_t last_fail_{0};
  usb_host_client_handle_t client_{nullptr};
  usb_device_handle_t dev_{nullptr};
  UacStream uac_;
  PcmRing ring_;
  UsbAudioSink sink_;
  RaopServer raop_;
};

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
