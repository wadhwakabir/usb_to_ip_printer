#include "esphome/core/defines.h"
#ifdef USE_USBIP_AIRPLAY

#include "usb_audio_sink.h"
#include "local_usb_control.h"

#include <cstdio>
#include <cstring>
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace esphome {
namespace usbip {
namespace airplay {

static const char *const TAG = "airplay.usb";

// ---------------------------------------------------------------------------
// Control transfers (self-contained; callable from any task but the USB ones)
// ---------------------------------------------------------------------------
static bool ctrl_out(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t bmReq, uint8_t bReq,
                     uint16_t wValue, uint16_t wIndex, const uint8_t *data, uint16_t wLength) {
  LocalControl control(8 + wLength);
  auto *x = control.transfer();
  if (!x) return false;
  x->device_handle = dev;
  x->bEndpointAddress = 0;
  x->num_bytes = 8 + wLength;
  x->timeout_ms = 1000;
  usb_setup_packet_t *sp = (usb_setup_packet_t *) x->data_buffer;
  sp->bmRequestType = bmReq;
  sp->bRequest = bReq;
  sp->wValue = wValue;
  sp->wIndex = wIndex;
  sp->wLength = wLength;
  if (wLength && data) memcpy(x->data_buffer + 8, data, wLength);
  return control.submit(client, 1500);
}

// ---------------------------------------------------------------------------
// Isochronous OUT streaming
// ---------------------------------------------------------------------------
bool UsbAudioSink::start(usb_host_client_handle_t client, usb_device_handle_t dev, const UacStream &s,
                         PcmRing *ring) {
  if (running_) return true;
  // Let late callbacks from a stopped stream retire before reusing the sink.
  if (inflight_ != 0) return false;
  free_transfers_();
  client_ = client;
  dev_ = dev;
  s_ = s;
  ring_ = ring;
  errors_ = 0;
  broken_ = false;
  consecutive_err_ = 0;
  inflight_ = 0;

  // Same sequence the USB/IP audio path uses: release alt 0, SET_INTERFACE, claim the new alt.
  usb_host_interface_release(client, dev, s.iface);
  bool set_ok = ctrl_out(client, dev, 0x01, 0x0B, s.alt, s.iface, nullptr, 0);
  esp_err_t cl = usb_host_interface_claim(client, dev, s.iface, s.alt);
  ESP_LOGI(TAG, "interface %u -> alt %u (set=%s claim=%s)", s.iface, s.alt, set_ok ? "ok" : "fail",
           esp_err_to_name(cl));
  if (!set_ok || cl != ESP_OK) {
    if (cl == ESP_OK) usb_host_interface_release(client, dev, s.iface);
    if (set_ok) ctrl_out(client, dev, 0x01, 0x0B, 0, s.iface, nullptr, 0);
    usb_host_interface_claim(client, dev, s.iface, 0);
    return false;
  }
  alt_active_ = true;

  if (s.freq_ctl) {
    uint8_t f[3] = {uint8_t(s.rate), uint8_t(s.rate >> 8), uint8_t(s.rate >> 16)};
    if (!ctrl_out(client, dev, 0x22, 0x01, 0x0100, s.ep, f, 3))
      ESP_LOGW(TAG, "SET_CUR %u Hz rejected (device may be fixed-rate)", (unsigned) s.rate);
  }

  // Prime the entire queue before callbacks can consume the ring.
  for (int i = 0; i < kXfers; i++) {
    if (usb_host_transfer_alloc(kPkts * 192 + 64, kPkts, &x_[i]) != ESP_OK || !x_[i]) {
      ESP_LOGE(TAG, "iso transfer alloc failed (internal DMA memory low?)");
      x_[i] = nullptr;
      for (int j = 0; j < i; j++) {
        usb_host_transfer_free(x_[j]);
        x_[j] = nullptr;
      }
      stop(false);
      return false;
    }
    x_[i]->device_handle = dev;
    x_[i]->bEndpointAddress = s.ep;
    x_[i]->callback = iso_cb_;
    x_[i]->context = this;
    x_[i]->timeout_ms = 0;
    fill_(x_[i]);
  }
  stopping_ = false;
  for (int i = 0; i < kXfers; i++) {
    inflight_++;
    if (usb_host_transfer_submit(x_[i]) != ESP_OK) {
      inflight_--;
      errors_++;
      ESP_LOGW(TAG, "iso submit %d failed", i);
    }
  }
  if (inflight_ == 0) {
    stop(false);
    return false;
  }
  running_ = true;
  ESP_LOGI(TAG, "streaming %u Hz/16-bit/stereo on ep 0x%02X (mps %u)", (unsigned) s.rate, s.ep, s.mps);
  return true;
}

void UsbAudioSink::fill_(usb_transfer_t *t) {
  static_assert(kPkts == 10, "USB audio blocks must be 10 ms");
  const bool upsample = s_.rate == 48000;
  for (int p = 0; p < kPkts; p++) {
    // 9 x 44 frames + 1 x 45 for 44.1 kHz, or 10 x 48 for 48 kHz.
    t->isoc_packet_desc[p].num_bytes = (upsample ? 48 : (p == 9 ? 45 : 44)) * 4;
  }
  t->num_bytes = (upsample ? 480 : 441) * 4;
  if (upsample) ring_->read_48k_10ms(t->data_buffer);
  else ring_->read_mix(t->data_buffer, t->num_bytes);
}

void UsbAudioSink::iso_cb_(usb_transfer_t *t) { ((UsbAudioSink *) t->context)->on_done_(t); }

// Runs in the USB host client task: keep it short, no logging, no allocation.
void UsbAudioSink::on_done_(usb_transfer_t *t) {
  if (stopping_ || t->status == USB_TRANSFER_STATUS_NO_DEVICE || t->status == USB_TRANSFER_STATUS_CANCELED) {
    inflight_--;
    return;
  }
  if (t->status != USB_TRANSFER_STATUS_COMPLETED) {
    errors_++;
    if (++consecutive_err_ > 200) {  // pipe is broken; the session notices via broken()
      broken_ = true;
      stopping_ = true;
      inflight_--;
      return;
    }
  } else {
    consecutive_err_ = 0;
  }
  fill_(t);
  if (usb_host_transfer_submit(t) != ESP_OK) {
    errors_++;
    inflight_--;
    if (inflight_ == 0) broken_ = true;  // nothing left in the pipe: playback has stopped
  }
}

void UsbAudioSink::free_transfers_() {
  for (auto &x : x_) {
    if (x) usb_host_transfer_free(x);
    x = nullptr;
  }
}

void UsbAudioSink::stop(bool device_gone) {
  stopping_ = true;
  // In-flight iso transfers finish on their own (<= 60 ms); halting a running iso pipe is not safe.
  for (int w = 0; w < 400 && inflight_ > 0; w++) vTaskDelay(pdMS_TO_TICKS(2));
  if (inflight_ > 0) {
    ESP_LOGW(TAG, "Waiting to reclaim %d late USB audio transfers", (int) inflight_.load());
  } else {
    free_transfers_();
  }
  if (alt_active_ && !device_gone && dev_) {
    usb_host_interface_release(client_, dev_, s_.iface);
    ctrl_out(client_, dev_, 0x01, 0x0B, 0, s_.iface, nullptr, 0);
    esp_err_t cl = usb_host_interface_claim(client_, dev_, s_.iface, 0);
    ESP_LOGI(TAG, "interface %u back to alt 0 (claim=%s)", s_.iface, esp_err_to_name(cl));
  }
  alt_active_ = false;
  running_ = false;
}

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome

#endif  // USE_USBIP_AIRPLAY
