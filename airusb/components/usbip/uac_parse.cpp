#include "uac_parse.h"
#ifdef ESP_PLATFORM
#include "esphome/core/defines.h"
#endif
#if !defined(ESP_PLATFORM) || defined(USE_USBIP_AIRPLAY)

#include <cstdio>

namespace esphome {
namespace usbip {
namespace airplay {

bool uac_parse_config(const uint8_t *cfg, size_t len, UacStream *out, char *why, size_t why_len) {
  auto fail = [&](const char *m) {
    if (why && why_len) snprintf(why, why_len, "%s", m);
    return false;
  };
  bool any_audio = false, any_out = false, any_uac2 = false;
  // state of the AudioStreaming alt setting being parsed
  bool in_as = false;
  uint8_t iface = 0, alt = 0;
  bool rate44 = false, rate48 = false, stereo16 = false;
  bool pcm = false;
  uint8_t ep = 0;
  uint16_t mps = 0;
  bool freq_ctl = false;
  bool ep_found = false;
  UacStream best;

  auto commit = [&]() {
    // 44.1 kHz needs occasional 45-frame packets. 48 kHz always needs 48.
    const uint32_t rate = rate44 && mps >= 180 ? 44100 : (rate48 && mps >= 192 ? 48000 : 0);
    if (in_as && pcm && ep_found && rate && (!best.valid || rate < best.rate)) {
      best.valid = true;
      best.iface = iface;
      best.alt = alt;
      best.ep = ep;
      best.mps = mps;
      best.rate = rate;
      best.freq_ctl = freq_ctl;
    }
  };

  size_t pos = 0;
  while (pos + 2 <= len) {
    uint8_t bl = cfg[pos], bt = cfg[pos + 1];
    if (bl < 2 || pos + bl > len) break;
    const uint8_t *d = cfg + pos;
    if (bt == 0x04 && bl >= 9) {  // interface
      commit();
      in_as = false;
      pcm = rate44 = rate48 = false;
      ep_found = false;
      freq_ctl = false;
      if (d[5] == 0x01 && d[6] == 0x02) {  // Audio / AudioStreaming
        any_audio = true;
        if (d[7] != 0x00) any_uac2 = true;  // UAC2 (protocol 0x20) is not supported
        else if (d[3] != 0 && d[4] > 0) {   // alt != 0 with endpoints
          in_as = true;
          iface = d[2];
          alt = d[3];
        }
      }
    } else if (in_as && bt == 0x24 && bl >= 7 && d[2] == 0x01) {  // AS_GENERAL wFormatTag
      pcm = d[5] == 1 && d[6] == 0;
    } else if (in_as && bt == 0x24 && bl >= 8 && d[2] == 0x02) {  // FORMAT_TYPE descriptor
      // bFormatType=1 (Type I), bNrChannels, bSubframeSize, bBitResolution, bSamFreqType
      if (d[3] == 0x01 && d[4] == 2 && d[5] == 2 && d[6] == 16) {
        stereo16 = true;
        uint8_t nf = d[7];
        if (nf == 0 && bl >= 14) {  // continuous range
          uint32_t lo = d[8] | d[9] << 8 | d[10] << 16, hi = d[11] | d[12] << 8 | d[13] << 16;
          rate44 = lo <= 44100 && 44100 <= hi;
          rate48 = lo <= 48000 && 48000 <= hi;
        } else {
          for (uint8_t i = 0; i < nf && 8 + 3 * i + 3 <= bl; i++) {
            uint32_t f = d[8 + 3 * i] | d[9 + 3 * i] << 8 | d[10 + 3 * i] << 16;
            if (f == 44100) rate44 = true;
            if (f == 48000) rate48 = true;
          }
        }
      }
    } else if (in_as && bt == 0x05 && bl >= 7) {  // endpoint
      if ((d[3] & 0x03) == 0x01 && !(d[2] & 0x80) && d[6] == 1) {  // 1 ms isochronous OUT
        any_out = true;
        ep = d[2];
        mps = d[4] | d[5] << 8;
        ep_found = true;
      }
    } else if (in_as && ep_found && bt == 0x25 && bl >= 7 && d[2] == 0x01) {  // class-specific endpoint
      freq_ctl = (d[3] & 0x01) != 0;
    }
    pos += bl;
  }
  commit();
  if (best.valid) {
    if (out) *out = best;
    return true;
  }
  if (!any_audio) return fail("no USB audio streaming interface");
  if (any_uac2 && !any_out) return fail("USB Audio Class 2 only (not supported)");
  if (!any_out) return fail("no isochronous OUT (playback) endpoint");
  if (stereo16) return fail("need 44.1 or 48 kHz stereo PCM and a large enough OUT packet");
  return fail("no 16-bit stereo PCM format");
}

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
#endif
