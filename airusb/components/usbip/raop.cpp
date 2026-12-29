#include "esphome/core/defines.h"
#ifdef USE_USBIP_AIRPLAY

// AirPlay 1 (RAOP) receiver. See raop.h for provenance and licences.
#include "raop.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <lwip/sockets.h>

#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/task.h"

#include "aes/esp_aes.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"

#if __has_include("mdns.h")
#include "mdns.h"
#define AIRPLAY_HAVE_MDNS 1
#endif

#include "alac_wrap.h"

#ifdef AIRUSB_RAOP_KEY_FILE
// The receiver operator supplies a compatible PEM as a local build input.
// Pass only its path to the assembler. No credential appears in codegen.
extern "C" const unsigned char airusb_receiver_pem[], airusb_receiver_pem_end[];
asm(".pushsection .rodata.airusb_receiver,\"a\"\n"
    ".global airusb_receiver_pem\n"
    "airusb_receiver_pem:\n"
    ".incbin \"" AIRUSB_RAOP_KEY_FILE "\"\n"
    ".byte 0\n"
    ".global airusb_receiver_pem_end\n"
    "airusb_receiver_pem_end:\n"
    ".popsection\n");
#endif

namespace esphome {
namespace usbip {
namespace airplay {

static const char *const TAG = "airplay";

// The ring always holds 44.1 kHz source audio, including for 48 kHz USB sinks.
// Half a second of lead covers a 350 ms delivery pause plus a retransmission.
static constexpr size_t kPrebufFrames = 44100 / 2;
static constexpr size_t kPrebufBytes = kPrebufFrames * 4;
static constexpr size_t kTargetBytes = 44100 * 4 * 700 / 1000;
static constexpr size_t kLowBytes = 44100 * 4 * 60 / 1000;

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------
#ifdef AIRUSB_RAOP_KEY_FILE
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Tolerant decoder: ignores padding/whitespace (Apple senders drop the '=').
static int b64_decode(const char *s, uint8_t *out, size_t max) {
  uint32_t acc = 0;
  int bits = 0;
  size_t n = 0;
  for (; *s; s++) {
    const char *p = strchr(kB64, *s);
    if (*s == '=' || *s == '\r' || *s == '\n' || *s == ' ') continue;
    if (!p) return -1;
    acc = (acc << 6) | (uint32_t)(p - kB64);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (n >= max) return -1;
      out[n++] = (acc >> bits) & 0xFF;
    }
  }
  return (int) n;
}

// No trailing '=' (the sender accepts both; Apple's receivers omit it).
static void b64_encode(const uint8_t *in, size_t n, char *out) {
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
    out[o++] = kB64[(v >> 18) & 63];
    out[o++] = kB64[(v >> 12) & 63];
    if (i + 1 < n) out[o++] = kB64[(v >> 6) & 63];
    if (i + 2 < n) out[o++] = kB64[v & 63];
  }
  out[o] = 0;
}

static int rng_cb(void *, unsigned char *buf, size_t n) {
  esp_fill_random(buf, n);
  return 0;
}
#endif

static inline uint32_t now_ms() { return millis(); }
static inline int16_t seq_diff(uint16_t a, uint16_t b) { return (int16_t)(a - b); }

// ---------------------------------------------------------------------------
// RTSP request
// ---------------------------------------------------------------------------
struct RaopServer::Req {
  char *method{nullptr};
  struct { char *k; char *v; } h[24];
  int nh{0};
  char *body{nullptr};
  size_t body_len{0};
  const char *get(const char *name) const {
    for (int i = 0; i < nh; i++)
      if (!strcasecmp(h[i].k, name)) return h[i].v;
    return nullptr;
  }
};

// ---------------------------------------------------------------------------
// RSA
// ---------------------------------------------------------------------------
#ifdef AIRUSB_RAOP_KEY_FILE
static bool parse_receiver_key(mbedtls_pk_context *pk) {
  const size_t size = (uintptr_t) airusb_receiver_pem_end - (uintptr_t) airusb_receiver_pem;
  return mbedtls_pk_parse_key(pk, airusb_receiver_pem, size, nullptr, 0, rng_cb, nullptr) == 0 &&
         mbedtls_pk_can_do(pk, MBEDTLS_PK_RSA) && mbedtls_pk_get_bitlen(pk) == 2048;
}

bool RaopServer::rsa_decrypt_key_(const uint8_t *in, size_t n, uint8_t out[16]) {
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool ok = false;
  if (parse_receiver_key(&pk)) {
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(pk);
    mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1);
    uint8_t tmp[256];
    size_t olen = 0;
    if (n == mbedtls_rsa_get_len(rsa) &&
        mbedtls_rsa_pkcs1_decrypt(rsa, rng_cb, nullptr, &olen, in, tmp, sizeof(tmp)) == 0 && olen == 16) {
      memcpy(out, tmp, 16);
      ok = true;
    }
  }
  mbedtls_pk_free(&pk);
  return ok;
}

// "private encrypt" of the 32-byte (challenge | ip | mac | padding) block, PKCS#1 v1.5 type 1.
bool RaopServer::rsa_apple_response_(const uint8_t challenge[32], uint8_t sig[256], size_t *sig_len) {
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool ok = false;
  if (parse_receiver_key(&pk)) {
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(pk);
    mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    if (mbedtls_rsa_pkcs1_sign(rsa, rng_cb, nullptr, MBEDTLS_MD_NONE, 32, challenge, sig) == 0) {
      *sig_len = mbedtls_rsa_get_len(rsa);
      ok = true;
    }
  }
  mbedtls_pk_free(&pk);
  return ok;
}

#endif

// ---------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------
bool RaopServer::start(const char *display_name, const uint8_t mac[6], PcmRing *ring, const RaopHooks &hooks) {
  if (running_) return true;
#ifdef AIRUSB_RAOP_KEY_FILE
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool valid = parse_receiver_key(&pk);
  mbedtls_pk_free(&pk);
  if (!valid) {
    ESP_LOGE(TAG, "Expected an unencrypted 2048-bit RSA receiver PEM");
    return false;
  }
  static constexpr const char *encryption = "0,1";
#else
  static constexpr const char *encryption = "0";
  ESP_LOGI(TAG, "Clear RAOP audio only. iPhone playback requires a compatible receiver key.");
#endif
  snprintf(name_, sizeof(name_), "%s", display_name);
  memcpy(mac_, mac, 6);
  snprintf(instance_, sizeof(instance_), "%02X%02X%02X%02X%02X%02X@%s", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
           name_);
  ring_ = ring;
  hooks_ = hooks;

  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) return false;
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(port_);
#ifdef AIRUSB_HOST_TEST
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#else
  a.sin_addr.s_addr = htonl(INADDR_ANY);
#endif
  if (bind(listen_fd_, (struct sockaddr *) &a, sizeof(a)) < 0 || listen(listen_fd_, 2) < 0) {
    ESP_LOGE(TAG, "cannot listen on RTSP port %u: errno %d", port_, errno);
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  fcntl(listen_fd_, F_SETFL, fcntl(listen_fd_, F_GETFL, 0) | O_NONBLOCK);

  if (!done_) done_ = xSemaphoreCreateBinary();
  if (!done_) {
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  quit_ = false;
  running_ = true;
  if (xTaskCreate(task_, "raop", 8192, this, 5, &task_hdl_) != pdPASS) {
    running_ = false;
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }

#ifdef AIRPLAY_HAVE_MDNS
  mdns_txt_item_t txt[] = {
      {"txtvers", "1"}, {"ch", "2"},     {"cn", "0,1"},  {"da", "true"}, {"et", encryption}, {"md", "0,1,2"},
      {"pw", "false"},  {"sr", "44100"}, {"ss", "16"},   {"tp", "UDP"},  {"vn", "65537"}, {"vs", "105.1"},
      {"am", "AirUSB"}, {"sm", "false"}, {"sv", "false"}, {"ek", "1"},
  };
  esp_err_t e = mdns_service_add(instance_, "_raop", "_tcp", port_, txt, sizeof(txt) / sizeof(txt[0]));
  if (e == ESP_OK) {
    mdns_added_ = true;
    ESP_LOGI(TAG, "advertising _raop._tcp as \"%s\" (%s)", name_, instance_);
  } else {
    ESP_LOGW(TAG, "mdns_service_add failed: %s (is the mdns: component enabled?)", esp_err_to_name(e));
  }
#else
  ESP_LOGW(TAG, "built without mdns.h: not advertising; connect by IP to port %u", port_);
#endif
  return true;
}

void RaopServer::stop() {
  if (!running_) return;
#ifdef AIRPLAY_HAVE_MDNS
  if (mdns_added_) {
    mdns_service_remove("_raop", "_tcp");
    mdns_added_ = false;
  }
#endif
  quit_ = true;
  // The manager owns the ring until the network task releases the USB sink.
  while (xSemaphoreTake(done_, pdMS_TO_TICKS(5000)) != pdTRUE)
    ESP_LOGW(TAG, "Waiting for audio output to stop");
  running_ = false;
  task_hdl_ = nullptr;
  ESP_LOGI(TAG, "RAOP server stopped");
}

void RaopServer::task_(void *arg) {
  RaopServer *s = (RaopServer *) arg;
  s->run_();
  ESP_LOGI(TAG, "net task stack high-water mark: %u bytes free", (unsigned) uxTaskGetStackHighWaterMark(nullptr) * 4);
  xSemaphoreGive(s->done_);
  vTaskDelete(nullptr);
}

void RaopServer::run_() {
  while (!quit_) {
    fd_set rf;
    FD_ZERO(&rf);
    int maxfd = listen_fd_;
    FD_SET(listen_fd_, &rf);
    auto add = [&](int fd) {
      if (fd >= 0) {
        FD_SET(fd, &rf);
        if (fd > maxfd) maxfd = fd;
      }
    };
    add(rtsp_fd_);
    add(audio_fd_);
    add(ctrl_fd_);
    add(time_fd_);
    struct timeval tv = {0, 10000};  // 10 ms: also the playout pump cadence
    int n = select(maxfd + 1, &rf, nullptr, nullptr, &tv);
    if (n > 0) {
      if (FD_ISSET(listen_fd_, &rf)) accept_();
      if (rtsp_fd_ >= 0 && FD_ISSET(rtsp_fd_, &rf)) rtsp_readable_();
      if (audio_fd_ >= 0 && FD_ISSET(audio_fd_, &rf)) udp_readable_(audio_fd_, false);
      if (ctrl_fd_ >= 0 && FD_ISSET(ctrl_fd_, &rf)) udp_readable_(ctrl_fd_, true);
      if (time_fd_ >= 0 && FD_ISSET(time_fd_, &rf)) {
        uint8_t junk[128];
        recv(time_fd_, junk, sizeof(junk), MSG_DONTWAIT);  // timing replies: not used (see README)
      }
    }
    uint32_t now = now_ms();
    if (session_active_) {
      pump_(now);
      if (stream_open_ && hooks_.stream_ok && !hooks_.stream_ok(hooks_.ctx)) {
        ESP_LOGW(TAG, "USB audio stream failed - ending session");
        close_rtsp_();
      }
      // The sender vanished without a TEARDOWN (Wi-Fi lost, app killed).
      if (now - last_rtsp_ms_ > 45000 && now - last_audio_ms_ > 15000) {
        ESP_LOGW(TAG, "session idle - closing");
        close_rtsp_();
      }
      if (stream_open_ && now - last_stat_ms_ > 10000) {
        last_stat_ms_ = now;
        log_stats_();
      }
    }
  }
  close_rtsp_();
  close(listen_fd_);
  listen_fd_ = -1;
}

void RaopServer::accept_() {
  struct sockaddr_in pa;
  socklen_t pl = sizeof(pa);
  int fd = accept(listen_fd_, (struct sockaddr *) &pa, &pl);
  if (fd < 0) return;
  if (rtsp_fd_ >= 0) {
    // One sender at a time. 453 = "Not Enough Bandwidth", what AirPlay receivers answer when busy.
    static const char busy[] = "RTSP/1.0 453 Not Enough Bandwidth\r\nCSeq: 0\r\n\r\n";
    send(fd, busy, sizeof(busy) - 1, MSG_NOSIGNAL);
    close(fd);
    ESP_LOGI(TAG, "second sender refused (busy)");
    return;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  struct timeval st = {2, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof(st));
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  struct sockaddr_in la;
  socklen_t ll = sizeof(la);
  local_ip_ = getsockname(fd, (struct sockaddr *) &la, &ll) == 0 ? la.sin_addr.s_addr : 0;
  peer_ip_ = pa.sin_addr.s_addr;
  rbuf_ = (char *) heap_caps_malloc(kRtspBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!rbuf_) rbuf_ = (char *) malloc(kRtspBuf);
  if (!rbuf_) {
    close(fd);
    return;
  }
  rlen_ = 0;
  skip_ = 0;
  rtsp_fd_ = fd;
  last_rtsp_ms_ = last_audio_ms_ = now_ms();
  ESP_LOGI(TAG, "RTSP connection from %s", inet_ntoa(pa.sin_addr));
}

void RaopServer::close_rtsp_() {
  end_session_();
  if (rtsp_fd_ >= 0) {
    close(rtsp_fd_);
    rtsp_fd_ = -1;
  }
  free(rbuf_);
  rbuf_ = nullptr;
  rlen_ = 0;
}

void RaopServer::log_stats_() const {
  ESP_LOGI(TAG, "pkts=%u late=%u lost=%u resent=%u decerr=%u stuff=%u trim=%u ring=%ums underruns=%u",
           (unsigned) n_pkts_, (unsigned) n_late_, (unsigned) n_lost_, (unsigned) n_resent_,
           (unsigned) n_dec_err_, (unsigned) n_stuffed_, (unsigned) n_trimmed_,
           (unsigned)(ring_->fill() * 1000 / (44100 * 4)), (unsigned)(ring_->underruns() - underruns_at_start_));
}

void RaopServer::end_session_() {
  if (stream_open_) {
    log_stats_();  // Also cover short connections and the last partial 10-second interval.
    if (hooks_.stream_stop) hooks_.stream_stop(hooks_.ctx);
    stream_open_ = false;
  }
  if (session_active_) ESP_LOGI(TAG, "session ended");
  session_active_ = false;
  for (int *fd : {&audio_fd_, &ctrl_fd_, &time_fd_}) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
  }
  if (alac_) alac_destroy(alac_);
  alac_ = nullptr;
  free(pool_), free(scratch_), free(slot_seq_), free(slot_frames_), free(slot_valid_);
  pool_ = scratch_ = nullptr;
  slot_valid_ = nullptr;
  slot_seq_ = slot_frames_ = nullptr;
  if (ring_) ring_->set_playing(false);
  announced_ = false;
  encrypted_ = false;
}

// ---------------------------------------------------------------------------
// RTSP
// ---------------------------------------------------------------------------
void RaopServer::rtsp_readable_() {
  while (true) {
    if (skip_) {  // discarding an oversized body (cover art)
      char junk[512];
      int n = recv(rtsp_fd_, junk, std::min(sizeof(junk), skip_), 0);
      if (n <= 0) {
        if (n == 0 || (errno != EWOULDBLOCK && errno != EAGAIN)) close_rtsp_();
        return;
      }
      skip_ -= n;
      continue;
    }
    if (rlen_ >= (size_t) kRtspBuf - 1) {
      ESP_LOGW(TAG, "RTSP request too large");
      close_rtsp_();
      return;
    }
    int n = recv(rtsp_fd_, rbuf_ + rlen_, kRtspBuf - 1 - rlen_, 0);
    if (n == 0) {
      close_rtsp_();
      return;
    }
    if (n < 0) {
      if (errno != EWOULDBLOCK && errno != EAGAIN) close_rtsp_();
      return;
    }
    rlen_ += n;
    last_rtsp_ms_ = now_ms();
    // handle every complete request in the buffer
    while (rtsp_fd_ >= 0) {
      rbuf_[rlen_] = 0;
      char *hend = strstr(rbuf_, "\r\n\r\n");
      if (!hend) break;
      size_t hlen = hend + 4 - rbuf_;
      // Content-Length
      size_t clen = 0;
      const char *cl = strcasestr(rbuf_, "\r\nContent-Length:");
      if (cl && cl < hend) clen = strtoul(cl + 17, nullptr, 10);
      if (clen > (size_t) kRtspBuf - 1 - hlen) {
        // Body does not fit (artwork). Handle the header alone as a body-less request, drop the body.
        skip_ = clen - (rlen_ - hlen);
        clen = 0;
        rlen_ = hlen;
      } else if (rlen_ < hlen + clen) {
        break;  // body incomplete
      }
      // parse
      Req r;
      char *line = rbuf_;
      char *eol = strstr(line, "\r\n");
      *eol = 0;
      r.method = line;
      char *sp = strchr(line, ' ');
      if (sp) *sp = 0;
      line = eol + 2;
      while (line < hend && r.nh < 24) {
        eol = strstr(line, "\r\n");
        if (!eol) break;
        *eol = 0;
        char *colon = strchr(line, ':');
        if (colon) {
          *colon = 0;
          char *v = colon + 1;
          while (*v == ' ') v++;
          r.h[r.nh].k = line;
          r.h[r.nh].v = v;
          r.nh++;
        }
        line = eol + 2;
      }
      r.body = rbuf_ + hlen;
      r.body_len = clen;
      // A pipelined request can start immediately after this body.
      const char next = r.body[clen];
      r.body[clen] = 0;
      rtsp_handle_(r);
      if (rtsp_fd_ < 0) return;
      r.body[clen] = next;
      size_t consumed = hlen + clen;
      memmove(rbuf_, rbuf_ + consumed, rlen_ - consumed);
      rlen_ -= consumed;
      if (skip_) break;
    }
  }
}

void RaopServer::rtsp_reply_(int code, const char *text, const char *cseq, const char *extra, const char *body) {
  char head[1024];
  int n = snprintf(head, sizeof(head), "RTSP/1.0 %d %s\r\nServer: AirTunes/105.1\r\nCSeq: %s\r\n%s", code, text,
                   cseq ? cseq : "0", extra ? extra : "");
  if (n < 0 || size_t(n) >= sizeof(head)) return;
  int rest = body ? snprintf(head + n, sizeof(head) - n, "Content-Length: %u\r\n\r\n%s",
                             (unsigned) strlen(body), body)
                  : snprintf(head + n, sizeof(head) - n, "\r\n");
  if (rest < 0 || size_t(rest) >= sizeof(head) - n) return;
  send(rtsp_fd_, head, n + rest, MSG_NOSIGNAL);
}

static const char *sdp_line(const char *sdp, const char *key, char *out, size_t out_len) {
  const char *p = strstr(sdp, key);
  if (!p) return nullptr;
  p += strlen(key);
  size_t i = 0;
  while (*p && *p != '\r' && *p != '\n' && i + 1 < out_len) out[i++] = *p++;
  out[i] = 0;
  return out;
}

bool RaopServer::handle_announce_(const char *sdp) {
  char buf[400]{};
  end_session_();
  is_alac_ = false;
  bool pcm = false;
  if (sdp_line(sdp, "a=rtpmap:", buf, sizeof(buf))) {
    if (strcasestr(buf, "AppleLossless")) is_alac_ = true;
    else if (strcasestr(buf, "L16")) pcm = true;
  }
  if (!is_alac_ && !pcm) {
    ESP_LOGW(TAG, "ANNOUNCE: unsupported codec (%s)", buf);
    return false;
  }
  if (strstr(sdp, "a=fpaeskey")) {
    ESP_LOGW(TAG, "ANNOUNCE: FairPlay-encrypted stream (AirPlay 2) not supported");
    return false;
  }
  encrypted_ = false;
  if (sdp_line(sdp, "a=rsaaeskey:", buf, sizeof(buf))) {
#ifdef AIRUSB_RAOP_KEY_FILE
    uint8_t enc[260];
    int n = b64_decode(buf, enc, sizeof(enc));
    if (n <= 0 || !rsa_decrypt_key_(enc, n, aes_key_)) {
      ESP_LOGW(TAG, "ANNOUNCE: cannot decrypt the session key");
      return false;
    }
    char ivb[64];
    if (!sdp_line(sdp, "a=aesiv:", ivb, sizeof(ivb)) || b64_decode(ivb, aes_iv_, 16) != 16) return false;
    encrypted_ = true;
#else
    ESP_LOGW(TAG, "Encrypted RAOP requires a local receiver key");
    return false;
#endif
  }
  frames_ = 352;
  if (is_alac_) {
    if (!sdp_line(sdp, "a=fmtp:", fmtp_, sizeof(fmtp_))) return false;
    alac_ = alac_create(fmtp_);
    if (!alac_) {
      ESP_LOGW(TAG, "ANNOUNCE: unsupported ALAC parameters (%s)", fmtp_);
      return false;
    }
    frames_ = alac_frames_per_packet(alac_);
    if (frames_ <= 0 || frames_ > 480) return false;
  }
  announced_ = true;
  ESP_LOGI(TAG, "ANNOUNCE: %s, %s, %d frames/packet", is_alac_ ? "ALAC" : "PCM L16", encrypted_ ? "AES" : "clear",
           frames_);
  return true;
}

bool RaopServer::open_udp_(int *fd, uint16_t *port) {
  *fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (*fd < 0) return false;
  struct sockaddr_in a = {};
  a.sin_family = AF_INET;
#ifdef AIRUSB_HOST_TEST
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#else
  a.sin_addr.s_addr = htonl(INADDR_ANY);
#endif
  a.sin_port = 0;
  if (bind(*fd, (struct sockaddr *) &a, sizeof(a)) < 0) return false;
  socklen_t l = sizeof(a);
  getsockname(*fd, (struct sockaddr *) &a, &l);
  *port = ntohs(a.sin_port);
  fcntl(*fd, F_SETFL, fcntl(*fd, F_GETFL, 0) | O_NONBLOCK);
  return true;
}

bool RaopServer::handle_setup_(const char *transport, char *out, size_t out_len) {
  if (!announced_) return false;
  const char *p;
  peer_cport_ = peer_tport_ = 0;
  if ((p = strcasestr(transport, "control_port="))) peer_cport_ = (uint16_t) atoi(p + 13);
  if ((p = strcasestr(transport, "timing_port="))) peer_tport_ = (uint16_t) atoi(p + 12);
  for (int *fd : {&audio_fd_, &ctrl_fd_, &time_fd_}) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
  }
  if (!open_udp_(&audio_fd_, &audio_port_) || !open_udp_(&ctrl_fd_, &ctrl_port_) ||
      !open_udp_(&time_fd_, &time_port_)) {
    ESP_LOGE(TAG, "cannot open UDP sockets (out of lwIP sockets?)");
    return false;
  }
  int rb = 65536;
  setsockopt(audio_fd_, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
  free(pool_), free(scratch_), free(slot_seq_), free(slot_frames_), free(slot_valid_);
  pool_ = (uint8_t *) heap_caps_malloc((size_t) kSlots * kSlotBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  scratch_ = (uint8_t *) heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  slot_seq_ = (uint16_t *) calloc(kSlots, sizeof(uint16_t));
  slot_frames_ = (uint16_t *) calloc(kSlots, sizeof(uint16_t));
  slot_valid_ = (uint8_t *) calloc(kSlots, 1);
  if (!pool_ || !scratch_ || !slot_seq_ || !slot_frames_ || !slot_valid_) {
    ESP_LOGE(TAG, "out of memory for the jitter buffer");
    return false;
  }
  snprintf(out, out_len, "RTP/AVP/UDP;unicast;mode=record;server_port=%u;control_port=%u;timing_port=%u", audio_port_,
           ctrl_port_, time_port_);
  session_active_ = true;
  seq_init_ = false;
  last_stat_ms_ = now_ms();
  underruns_at_start_ = ring_->underruns();
  n_pkts_ = n_late_ = n_lost_ = n_resent_ = n_dec_err_ = n_stuffed_ = n_trimmed_ = 0;
  ESP_LOGI(TAG, "SETUP: audio=%u control=%u timing=%u (sender control=%u timing=%u)", audio_port_, ctrl_port_,
           time_port_, peer_cport_, peer_tport_);
  return true;
}

static bool rtp_info(const char *h, uint16_t *seq) {
  const char *p = h ? strcasestr(h, "seq=") : nullptr;
  if (!p) return false;
  *seq = (uint16_t) atoi(p + 4);
  return true;
}

void RaopServer::rtsp_handle_(Req &r) {
  const char *cseq = r.get("CSeq");
  const char *m = r.method;
  if (strcasecmp(m, "OPTIONS") != 0) ESP_LOGI(TAG, "RTSP %s", m);
  char extra[640] = "";

#ifdef AIRUSB_RAOP_KEY_FILE
  // Apple-Challenge can ride on any request (OPTIONS in practice).
  const char *ch = r.get("Apple-Challenge");
  if (ch) {
    uint8_t raw[24], block[32] = {0};
    int n = b64_decode(ch, raw, sizeof(raw));
    if (n < 0) n = 0;
    if (n > 16) n = 16;
    memcpy(block, raw, n);
    memcpy(block + n, &local_ip_, 4);
    memcpy(block + n + 4, mac_, 6);
    uint8_t sig[256];
    size_t sl = 0;
    if (rsa_apple_response_(block, sig, &sl)) {
      char b64[400];
      b64_encode(sig, sl, b64);
      snprintf(extra, sizeof(extra), "Apple-Response: %s\r\n", b64);
    } else {
      ESP_LOGW(TAG, "Apple-Response signing failed");
    }
  }

#endif
  if (!strcasecmp(m, "OPTIONS")) {
    size_t l = strlen(extra);
    snprintf(extra + l, sizeof(extra) - l,
             "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER\r\n");
    rtsp_reply_(200, "OK", cseq, extra);
  } else if (!strcasecmp(m, "ANNOUNCE")) {
    if (handle_announce_(r.body)) rtsp_reply_(200, "OK", cseq, extra);
    else rtsp_reply_(415, "Unsupported Media Type", cseq, nullptr);
  } else if (!strcasecmp(m, "SETUP")) {
    const char *t = r.get("Transport");
    char tr[160];
    if (t && handle_setup_(t, tr, sizeof(tr))) {
      snprintf(extra, sizeof(extra), "Transport: %s\r\nSession: 1\r\n", tr);
      rtsp_reply_(200, "OK", cseq, extra);
    } else {
      rtsp_reply_(500, "Internal Server Error", cseq, nullptr);
      close_rtsp_();
    }
  } else if (!strcasecmp(m, "RECORD")) {
    uint16_t seq = 0;
    bool have = rtp_info(r.get("RTP-Info"), &seq);
    reset_stream_(have, seq);
    if (!session_active_) {
      rtsp_reply_(455, "Method Not Valid in This State", cseq, nullptr);
    } else if (!stream_open_ && hooks_.stream_start && !hooks_.stream_start(hooks_.ctx)) {
      rtsp_reply_(503, "Service Unavailable", cseq, nullptr);
      close_rtsp_();
    } else {
      stream_open_ = true;
      snprintf(extra, sizeof(extra), "Audio-Latency: %u\r\n", (unsigned) kPrebufFrames);
      rtsp_reply_(200, "OK", cseq, extra);
    }
  } else if (!strcasecmp(m, "FLUSH")) {
    uint16_t seq = 0;
    bool have = rtp_info(r.get("RTP-Info"), &seq);
    reset_stream_(have, seq);
    rtsp_reply_(200, "OK", cseq, extra);
  } else if (!strcasecmp(m, "PAUSE")) {
    reset_stream_(false, 0);
    rtsp_reply_(200, "OK", cseq, extra);
  } else if (!strcasecmp(m, "TEARDOWN")) {
    snprintf(extra, sizeof(extra), "Connection: close\r\n");
    rtsp_reply_(200, "OK", cseq, extra);
    end_session_();
  } else if (!strcasecmp(m, "SET_PARAMETER")) {
    const char *ct = r.get("Content-Type");
    const char *p = r.body_len && ct && !strncasecmp(ct, "text/parameters", 15) ? strcasestr(r.body, "volume:") : nullptr;
    if (p) {
      volume_db_ = (float) atof(p + 7);
      float g = volume_db_ <= -100.0f ? 0.0f : powf(10.0f, volume_db_ / 20.0f);
      if (g > 1.0f) g = 1.0f;
      ring_->set_gain_q15((int32_t)(g * 32768.0f));
      ESP_LOGI(TAG, "volume %.1f dB", volume_db_);
    }  // progress, DMAP metadata and artwork are accepted and ignored
    rtsp_reply_(200, "OK", cseq, extra);
  } else if (!strcasecmp(m, "GET_PARAMETER")) {
    char body[48];
    snprintf(body, sizeof(body), "volume: %.6f\r\n", volume_db_);
    snprintf(extra + strlen(extra), sizeof(extra) - strlen(extra), "Content-Type: text/parameters\r\n");
    rtsp_reply_(200, "OK", cseq, extra, body);
  } else {
    rtsp_reply_(501, "Not Implemented", cseq, nullptr);
  }
}

// ---------------------------------------------------------------------------
// RTP
// ---------------------------------------------------------------------------
void RaopServer::reset_stream_(bool have_seq, uint16_t seq) {
  if (!session_active_) return;
  ring_->flush();
  if (slot_valid_) memset(slot_valid_, 0, kSlots);
  seq_init_ = false;
  have_floor_ = have_seq;
  floor_seq_ = seq;
  stuff_ = 0;
}

void RaopServer::udp_readable_(int fd, bool is_control) {
  uint8_t pkt[1500];
  for (int i = 0; i < 16; i++) {  // bounded burst per select() round
    int n = recv(fd, pkt, sizeof(pkt), MSG_DONTWAIT);
    if (n <= 0) return;
    if (n < 8 || !session_active_) continue;
    uint8_t type = pkt[1] & 0x7F;
    if (!is_control && type == 0x60) {
      on_audio_(pkt, n);
    } else if (is_control && type == 0x56 && n > 16) {  // retransmitted packet: RTP packet at offset 4
      n_resent_++;
      on_audio_(pkt + 4, n - 4);
    } else if (is_control && type == 0x54) {
      // sync packet: the sender's RTP/NTP clock. Not used (see README: no clock recovery).
    }
    last_audio_ms_ = now_ms();
  }
}

void RaopServer::on_audio_(const uint8_t *p, size_t n) {
  if (n <= 12 || !pool_) return;
  uint16_t seq = (uint16_t)(p[2] << 8 | p[3]);
  if (have_floor_ && !seq_init_ && seq_diff(seq, floor_seq_) < 0) return;  // from before the FLUSH
  if (!seq_init_) {
    seq_init_ = true;
    next_seq_ = highest_seq_ = seq;
    memset(slot_valid_, 0, kSlots);
    ESP_LOGI(TAG, "first packet seq=%u", seq);
  }
  int16_t d = seq_diff(seq, next_seq_);
  if (d < 0) {
    n_late_++;
    return;
  }
  if (d >= kSlots - 8) {  // sender jumped far ahead: resynchronise
    ESP_LOGW(TAG, "sequence jump %d - resync", d);
    memset(slot_valid_, 0, kSlots);
    next_seq_ = highest_seq_ = seq;
  }
  size_t plen = n - 12;
  int idx = seq & (kSlots - 1);
  // A requested retransmission can race the original. Decode each packet once.
  if (slot_valid_[idx] && slot_seq_[idx] == seq) return;
  if (plen > 2048) return;
  memcpy(scratch_, p + 12, plen);
  if (encrypted_) {
    size_t blk = plen & ~(size_t) 15;
    if (blk) {
      esp_aes_context aes;  // IDF's hardware-accelerated AES (mbedtls_aes_* is an alias for it)
      esp_aes_init(&aes);
      uint8_t iv[16];
      memcpy(iv, aes_iv_, 16);
      esp_aes_setkey(&aes, aes_key_, 128);
      esp_aes_crypt_cbc(&aes, ESP_AES_DECRYPT, blk, iv, scratch_, scratch_);
      esp_aes_free(&aes);
    }
  }
  uint8_t *dst = pool_ + (size_t) idx * kSlotBytes;
  int frames = 0;
  if (is_alac_) {
    frames = alac_decode(alac_, scratch_, plen, (int16_t *) dst, 480);
    if (frames <= 0) {
      n_dec_err_++;
      return;
    }
  } else {  // L16: big-endian 16-bit stereo
    frames = (int) (plen / 4);
    if (frames <= 0 || frames > 480) return;
    int16_t *o = (int16_t *) dst;
    for (int i = 0; i < frames * 2; i++) o[i] = (int16_t)(scratch_[2 * i] << 8 | scratch_[2 * i + 1]);
  }
  slot_seq_[idx] = seq;
  slot_frames_[idx] = (uint16_t) frames;
  slot_valid_[idx] = 1;
  n_pkts_++;
  if (seq_diff(seq, highest_seq_) > 0) {
    int16_t gap = seq_diff(seq, highest_seq_);
    if (gap > 1) request_resend_((uint16_t)(highest_seq_ + 1), (uint16_t)(gap - 1));
    highest_seq_ = seq;
  }
}

void RaopServer::request_resend_(uint16_t first, uint16_t count) {
  if (ctrl_fd_ < 0 || !peer_cport_ || count == 0) return;
  if (count > 32) count = 32;
  uint8_t req[8] = {0x80, 0xD5, (uint8_t)(req_seq_ >> 8), (uint8_t) req_seq_, (uint8_t)(first >> 8), (uint8_t) first,
                    (uint8_t)(count >> 8), (uint8_t) count};
  req_seq_++;
  struct sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_addr.s_addr = peer_ip_;
  to.sin_port = htons(peer_cport_);
  sendto(ctrl_fd_, req, sizeof(req), 0, (struct sockaddr *) &to, sizeof(to));
}

// Move in-order packets from the reorder window into the PCM ring the USB side drains.
void RaopServer::pump_(uint32_t now) {
  if (!seq_init_ || !stream_open_) return;
  // Slow clock-drift correction, ~10 frames/s at most (<= 230 ppm): see README.
  if (now - last_adj_ms_ >= 100) {
    last_adj_ms_ = now;
    if (ring_->playing() && ring_->fill() < 90 * 176) stuff_ = 1;                     // DAC is eating faster than the sender: repeat a frame
    else if (seq_diff(highest_seq_, next_seq_) > 40 && ring_->fill() > kTargetBytes - 4096) stuff_ = -1;  // sender faster: drop one
  }
  bool progressed = true;
  while (progressed && ring_->fill() < kTargetBytes) {
    progressed = false;
    int idx = next_seq_ & (kSlots - 1);
    int frames = frames_;
    const uint8_t *src = nullptr;
    if (slot_valid_[idx] && slot_seq_[idx] == next_seq_) {
      src = pool_ + (size_t) idx * kSlotBytes;
      frames = slot_frames_[idx];
    } else if (seq_diff(highest_seq_, next_seq_) > 0 &&
               (ring_->playing() ? ring_->fill() < kLowBytes : seq_diff(highest_seq_, next_seq_) >= 32)) {
      // Before playback starts, allow time to recover early gaps even when
      // the ring is still empty. A permanent gap must not stall startup.
      n_lost_++;
    } else {
      if (seq_diff(highest_seq_, next_seq_) > 0 && now - last_req_ms_ > 30) {
        last_req_ms_ = now;
        uint16_t run = 1;
        while (run < 16 && seq_diff(highest_seq_, (uint16_t)(next_seq_ + run)) > 0 &&
               !slot_valid_[(next_seq_ + run) & (kSlots - 1)])
          run++;
        request_resend_(next_seq_, run);
      }
      break;
    }
    if (ring_->space() < (size_t) frames * 4 + 8) break;
    if (src) {
      size_t skip = 0;
      if (stuff_ < 0) {
        skip = 1;
        n_trimmed_++;
        stuff_ = 0;
      }
      if (stuff_ > 0) {  // repeat this packet's first frame once
        ring_->write(src, 4);
        n_stuffed_++;
        stuff_ = 0;
      }
      ring_->write(src + skip * 4, (size_t)(frames - skip) * 4);
      slot_valid_[idx] = 0;
    } else {
      ring_->write_silence((size_t) frames * 4);
    }
    next_seq_++;
    progressed = true;
  }
  if (!ring_->playing() && ring_->fill() >= kPrebufBytes) ring_->set_playing(true);
}

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome

#endif  // USE_USBIP_AIRPLAY
