// Thin C-callable wrapper around Apple's ALAC decoder (Apache-2.0, see alac/).
#pragma once
#include <cstddef>
#include <cstdint>

namespace esphome {
namespace usbip {
namespace airplay {

// Build a decoder from the RAOP "a=fmtp" line, e.g. "96 352 0 16 40 10 14 2 255 0 0 44100".
void *alac_create(const char *fmtp);
// Decode one RTP payload to interleaved 16-bit stereo. Returns frames decoded, <0 on error.
int alac_decode(void *dec, const uint8_t *in, size_t in_len, int16_t *out, int max_frames);
void alac_destroy(void *dec);
// Frames per packet announced by the sender (0 if unknown).
int alac_frames_per_packet(void *dec);

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
