// AirPlay 1 (RAOP) receiver: RTSP server, RTP audio/control/timing, AES + ALAC/PCM decode.
//
// Protocol handling is original code written for AirUSB; the structure and the
// RSA/Apple-Response handshake follow squeezelite-esp32's raop.c / rtp.c
// (philippe44, MIT; HairTunes by James Laird, MIT-style) and libraop. See the
// README "AirPlay" section for the licence list.
#pragma once
#include <cstddef>
#include <cstdint>
#include <atomic>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pcm_ring.h"

namespace esphome {
namespace usbip {
namespace airplay {

struct RaopHooks {
  void *ctx;
  bool (*stream_start)(void *ctx);  // RECORD: open the USB device for playback
  void (*stream_stop)(void *ctx);   // TEARDOWN / disconnect: release it
  bool (*stream_ok)(void *ctx);     // false once the USB side broke
};

class RaopServer {
 public:
  // display_name: what the iPhone shows. mac: used for the mDNS instance and Apple-Response.
  bool start(const char *display_name, const uint8_t mac[6], PcmRing *ring, const RaopHooks &hooks);
  // Blocks until the network task has exited; removes the mDNS record.
  void stop();
  void set_port(uint16_t p) { port_ = p; }  // default 5000 (tests use another)
  bool running() const { return running_; }
  bool session_active() const { return session_active_; }

 private:
  static constexpr int kSlots = 256;          // reorder window (power of two) ~2 s
  static constexpr int kSlotBytes = 480 * 4;  // up to 480 frames per packet
  static constexpr int kRtspBuf = 16384;

  struct Req;

  static void task_(void *arg);
  void run_();
  // RTSP
  void accept_();
  void rtsp_readable_();
  void rtsp_handle_(Req &r);
  void rtsp_reply_(int code, const char *text, const char *cseq, const char *extra_headers, const char *body = nullptr);
  bool handle_announce_(const char *sdp);
  bool handle_setup_(const char *transport, char *out, size_t out_len);
  bool open_udp_(int *fd, uint16_t *port);
  void end_session_();
  void close_rtsp_();
  // RTP
  void udp_readable_(int fd, bool is_control);
  void on_audio_(const uint8_t *p, size_t n);
  void request_resend_(uint16_t first, uint16_t count);
  void pump_(uint32_t now);
  void log_stats_() const;
  void reset_stream_(bool have_seq, uint16_t seq);
  // crypto helpers
  bool rsa_decrypt_key_(const uint8_t *in, size_t n, uint8_t out[16]);
  bool rsa_apple_response_(const uint8_t challenge[32], uint8_t sig[256], size_t *sig_len);

  std::atomic<bool> running_{false};
  std::atomic<bool> quit_{false};
  std::atomic<bool> session_active_{false};
  SemaphoreHandle_t done_{nullptr};
  TaskHandle_t task_hdl_{nullptr};

  uint16_t port_{5000};
  char name_[48]{};
  char instance_[80]{};
  uint8_t mac_[6]{};
  PcmRing *ring_{nullptr};
  RaopHooks hooks_{};
  bool mdns_added_{false};

  int listen_fd_{-1}, rtsp_fd_{-1}, audio_fd_{-1}, ctrl_fd_{-1}, time_fd_{-1};
  uint16_t audio_port_{0}, ctrl_port_{0}, time_port_{0};
  uint32_t peer_ip_{0};  // network byte order
  uint16_t peer_cport_{0}, peer_tport_{0};
  uint32_t local_ip_{0};
  char *rbuf_{nullptr};
  size_t rlen_{0};
  size_t skip_{0};  // bytes of an oversized body still to discard
  uint32_t last_rtsp_ms_{0}, last_audio_ms_{0};

  // session
  bool announced_{false};
  bool encrypted_{false};
  uint8_t aes_key_[16]{}, aes_iv_[16]{};
  bool is_alac_{false};
  void *alac_{nullptr};
  char fmtp_[160]{};
  int frames_{352};
  bool stream_open_{false};
  float volume_db_{-15.0f};

  // reorder / playout
  uint8_t *pool_{nullptr};
  uint8_t *scratch_{nullptr};
  uint16_t *slot_seq_{nullptr};
  uint16_t *slot_frames_{nullptr};
  uint8_t *slot_valid_{nullptr};
  bool seq_init_{false};
  bool have_floor_{false};
  uint16_t floor_seq_{0};
  uint16_t next_seq_{0}, highest_seq_{0};
  uint32_t last_req_ms_{0}, last_adj_ms_{0}, last_stat_ms_{0};
  int stuff_{0};
  uint32_t n_pkts_{0}, n_late_{0}, n_lost_{0}, n_resent_{0}, n_dec_err_{0}, n_stuffed_{0}, n_trimmed_{0};
  uint32_t underruns_at_start_{0};
  uint16_t req_seq_{1};
};

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome
