// Single-producer / single-consumer PCM ring (16-bit stereo, 44.1 kHz) in PSRAM.
// Producer: the RAOP network task.  Consumer: the USB isochronous completion
// callback (read_mix).  Lock-free; byte counters are free-running.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "esp_heap_caps.h"

namespace esphome {
namespace usbip {
namespace airplay {

class PcmRing {
 public:
  bool init(size_t bytes_pow2) {
    if (buf_) return true;
    buf_ = (uint8_t *) heap_caps_malloc(bytes_pow2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf_) buf_ = (uint8_t *) malloc(bytes_pow2);
    if (!buf_) return false;
    cap_ = bytes_pow2;
    head_ = tail_ = 0;
    flush_req_ = flush_pos_ = flush_seen_ = 0;
    playing_ = false;
    have_prev_ = false;
    return true;
  }
  void deinit() {
    free(buf_);
    buf_ = nullptr;
    cap_ = 0;
  }
  size_t fill() const { return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire); }
  size_t space() const { return cap_ - fill(); }
  bool playing() const { return playing_.load(std::memory_order_acquire); }
  void set_playing(bool p) { playing_.store(p, std::memory_order_release); }
  uint32_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
  void set_gain_q15(int32_t g) { gain_.store(g, std::memory_order_relaxed); }

  // Producer. Returns bytes written (multiple of 4).
  size_t write(const uint8_t *src, size_t n) {
    n &= ~(size_t) 3;
    size_t sp = space() & ~(size_t) 3;
    if (n > sp) n = sp;
    uint32_t h = head_.load(std::memory_order_relaxed);
    size_t off = h & (cap_ - 1);
    size_t first = cap_ - off < n ? cap_ - off : n;
    memcpy(buf_ + off, src, first);
    if (n > first) memcpy(buf_, src + first, n - first);
    head_.store(h + (uint32_t) n, std::memory_order_release);
    return n;
  }
  size_t write_silence(size_t n) {
    static const uint8_t z[256] = {0};
    size_t done = 0;
    while (done < n) {
      size_t w = write(z, (n - done) < sizeof(z) ? (n - done) : sizeof(z));
      if (!w) break;
      done += w;
    }
    return done;
  }
  // Producer: drop everything queued (FLUSH / new stream). The consumer performs the drop.
  void flush() {
    playing_.store(false, std::memory_order_release);
    // Drop what is queued *now*; data written after this call must survive even if the
    // consumer only notices the request a few ms later.
    flush_pos_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
    flush_req_.fetch_add(1, std::memory_order_acq_rel);
  }

  // Consumer: fill dst with n bytes (multiple of 4). Silence unless playing and enough data is queued.
  // Applies the software volume. Never blocks, no allocation: safe in the USB client task.
  bool read_mix(uint8_t *dst, size_t n) {
    uint32_t fr = flush_req_.load(std::memory_order_acquire);
    if (fr != flush_seen_) {
      have_prev_ = false;
      flush_seen_ = fr;
      uint32_t fp = flush_pos_.load(std::memory_order_acquire);
      if ((int32_t)(fp - tail_.load(std::memory_order_relaxed)) > 0) tail_.store(fp, std::memory_order_release);
    }
    uint32_t t = tail_.load(std::memory_order_relaxed);
    if (!playing_.load(std::memory_order_acquire) || (size_t)(head_.load(std::memory_order_acquire) - t) < n) {
      if (playing_.load(std::memory_order_acquire)) {  // ran dry mid-stream: stop, producer re-buffers
        playing_.store(false, std::memory_order_release);
        underruns_.fetch_add(1, std::memory_order_relaxed);
      }
      memset(dst, 0, n);
      have_prev_ = false;
      return false;
    }
    size_t off = t & (cap_ - 1);
    size_t first = cap_ - off < n ? cap_ - off : n;
    memcpy(dst, buf_ + off, first);
    if (n > first) memcpy(dst + first, buf_, n - first);
    tail_.store(t + (uint32_t) n, std::memory_order_release);
    int32_t g = gain_.load(std::memory_order_relaxed);
    if (g != 32768) {
      int16_t *s = (int16_t *) dst;
      for (size_t i = 0; i < n / 2; i++) s[i] = (int16_t)(((int32_t) s[i] * g) >> 15);
    }
    return true;
  }

  // Exactly 10 ms of stereo audio: 441 source frames at 44.1 kHz become 480 at 48 kHz.
  // Work backwards in the USB buffer. One frame of delay lets the first output
  // interpolate across block boundaries without lookahead, allocation or drift.
  void read_48k_10ms(uint8_t *dst) {
    if (!read_mix(dst, 441 * 4)) {
      memset(dst + 441 * 4, 0, (480 - 441) * 4);
      return;
    }
    auto *s = reinterpret_cast<int16_t *>(dst);
    const int16_t last[] = {s[880], s[881]};
    for (int j = 479; j >= 0; --j) {
      const int pos = j * 147;
      const int i = pos / 160, frac = pos % 160;
      for (int ch = 0; ch < 2; ++ch) {
        const int b = s[2 * i + ch];
        const int a = i ? s[2 * (i - 1) + ch] : (have_prev_ ? prev_[ch] : b);
        const int v = a * (160 - frac) + b * frac;
        s[2 * j + ch] = static_cast<int16_t>((v + (v >= 0 ? 80 : -80)) / 160);
      }
    }
    prev_[0] = last[0];
    prev_[1] = last[1];
    have_prev_ = true;
  }

 private:
  uint8_t *buf_{nullptr};
  size_t cap_{0};
  std::atomic<uint32_t> head_{0}, tail_{0};
  std::atomic<uint32_t> flush_req_{0}, flush_pos_{0};
  uint32_t flush_seen_{0};
  int16_t prev_[2]{};
  bool have_prev_{false};
  std::atomic<bool> playing_{false};
  std::atomic<uint32_t> underruns_{0};
  std::atomic<int32_t> gain_{32768};
};

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
