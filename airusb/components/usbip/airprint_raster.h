// AirUSB, GPL-3.0. Apple Raster (URF) to Epson ESC/P-R, A4 plain paper.
#pragma once
#include <cstddef>
#include <cstdint>

namespace esphome::usbip::airprint {

using Write = bool (*)(void *arg, const uint8_t *bytes, size_t size);
struct RasterResult {
  uint32_t pages{};
  uint32_t rows{};
  size_t bytes{};
  const char *error{};
};

// A complete, spooled URF document. Reject unsupported jobs before sending
// any data to USB. A false return from the sink stops conversion immediately.
RasterResult print_raster(const uint8_t *data, size_t size, Write write, void *arg);

}  // namespace esphome::usbip::airprint
