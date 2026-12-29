// USB Audio Class 1 descriptor parsing (pure, no ESP-IDF dependency: unit-tested on the host).
#pragma once
#include <cstddef>
#include <cstdint>

namespace esphome {
namespace usbip {
namespace airplay {

// UAC1 AudioStreaming OUT alternate setting for 16-bit stereo PCM.
struct UacStream {
  bool valid{false};
  uint8_t iface{0};
  uint8_t alt{0};
  uint8_t ep{0};        // isochronous OUT endpoint address
  uint16_t mps{0};      // wMaxPacketSize
  uint32_t rate{0};     // prefer native 44100 Hz, fall back to 48000 Hz
  bool freq_ctl{false};  // endpoint has the sampling-frequency control
};

// Pure descriptor parser (no hardware access). `why` receives a short reason when nothing matches.
bool uac_parse_config(const uint8_t *cfg, size_t len, UacStream *out, char *why, size_t why_len);

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
