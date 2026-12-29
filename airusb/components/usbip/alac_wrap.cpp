#include "esphome/core/defines.h"
#ifdef USE_USBIP_AIRPLAY

// Wrapper around Apple's ALAC decoder. See ALAC-README.txt for the licence.
#include "alac_wrap.h"

#include <cstdio>
#include <new>
#include <cstdlib>
#include <cstring>

#include "ALACDecoder.h"
#include "ALACBitUtilities.h"

namespace esphome {
namespace usbip {
namespace airplay {

namespace {
struct Alac {
  ALACDecoder dec;
  int frames{352};
};
inline void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
inline void put16(uint8_t *p, uint32_t v) { p[0] = v >> 8; p[1] = v; }
}  // namespace

void *alac_create(const char *fmtp) {
  // fmtp: <pt> frameLength compatVersion bitDepth pb mb kb channels maxRun maxFrameBytes avgBitRate sampleRate
  unsigned v[12] = {0};
  int n = sscanf(fmtp, "%u %u %u %u %u %u %u %u %u %u %u %u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                 &v[7], &v[8], &v[9], &v[10], &v[11]);
  if (n < 12) return nullptr;
  if (v[1] == 0 || v[1] > 4096 || v[3] != 16 || v[7] != 2 || v[11] != 44100) return nullptr;
  uint8_t cookie[24];
  put32(cookie + 0, v[1]);   // frameLength
  cookie[4] = (uint8_t) v[2];  // compatibleVersion
  cookie[5] = (uint8_t) v[3];  // bitDepth
  cookie[6] = (uint8_t) v[4];  // pb
  cookie[7] = (uint8_t) v[5];  // mb
  cookie[8] = (uint8_t) v[6];  // kb
  cookie[9] = (uint8_t) v[7];  // numChannels
  put16(cookie + 10, v[8]);    // maxRun
  put32(cookie + 12, v[9]);    // maxFrameBytes
  put32(cookie + 16, v[10]);   // avgBitRate
  put32(cookie + 20, v[11]);   // sampleRate
  Alac *a = new (std::nothrow) Alac();
  if (!a) return nullptr;
  if (a->dec.Init(cookie, sizeof(cookie)) != 0) {
    delete a;
    return nullptr;
  }
  a->frames = (int) v[1];
  return a;
}

int alac_decode(void *d, const uint8_t *in, size_t in_len, int16_t *out, int max_frames) {
  Alac *a = (Alac *) d;
  if (!a || in_len == 0) return -1;
  if (a->frames > max_frames) return -2;
  BitBuffer bits;
  BitBufferInit(&bits, const_cast<uint8_t *>(in), (uint32_t) in_len);
  uint32_t got = 0;
  if (a->dec.Decode(&bits, (uint8_t *) out, (uint32_t) a->frames, 2, &got) != 0) return -3;
  return (int) got;
}

void alac_destroy(void *d) { delete (Alac *) d; }

int alac_frames_per_packet(void *d) { return d ? ((Alac *) d)->frames : 0; }

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome

#endif  // USE_USBIP_AIRPLAY
