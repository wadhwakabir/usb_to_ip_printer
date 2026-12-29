#include "esphome/core/defines.h"
#ifdef USE_USBIP_AIRPLAY

#include "airplay.h"

#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esphome/core/application.h"
#include "esp_mac.h"
#include "freertos/task.h"

namespace esphome {
namespace usbip {
namespace airplay {

static const char *const TAG = "airplay";
static constexpr size_t kRingBytes = 262144;  // 1.5 s of 44.1 kHz stereo 16-bit (PSRAM)

Manager &Manager::get() {
  static Manager m;
  return m;
}

void Manager::enable(const std::string &display_name) {
  if (enabled_) return;
  name_ = display_name;
  if (name_.empty()) name_ = App.get_friendly_name().empty() ? App.get_name() : App.get_friendly_name();
  mtx_ = xSemaphoreCreateMutex();
  if (!mtx_) {
    ESP_LOGE(TAG, "No mutex available for AirPlay");
    return;
  }
  enabled_ = true;
  ESP_LOGI(TAG, "AirPlay receiver enabled as \"%s\"", name_.c_str());
}

void Manager::device_added(usb_host_client_handle_t client, usb_device_handle_t dev, const uint8_t *cfg,
                           size_t cfg_len) {
  if (!enabled_) return;
  char why[80] = "";
  UacStream s;
  xSemaphoreTake(mtx_, portMAX_DELAY);
  if (uac_parse_config(cfg, cfg_len, &s, why, sizeof(why))) {
    uac_ = s;
    client_ = client;
    dev_ = dev;
    device_present_ = true;
    device_gone_ = false;
    ESP_LOGI(TAG, "USB speaker found: %u Hz, interface %u alt %u, ep 0x%02X, max packet %u%s",
             (unsigned) s.rate, s.iface, s.alt, s.ep, s.mps,
             s.freq_ctl ? ", sampling-rate control" : "");
  } else {
    device_present_ = false;
    ESP_LOGI(TAG, "attached USB device is not usable for AirPlay: %s", why);
  }
  xSemaphoreGive(mtx_);
}

void Manager::device_removed() {
  if (!enabled_) return;
  xSemaphoreTake(mtx_, portMAX_DELAY);
  device_gone_ = true;  // the sink must not touch the (vanished) device while stopping
  disarm_();
  device_present_ = false;
  client_ = nullptr;
  dev_ = nullptr;
  xSemaphoreGive(mtx_);
}

void Manager::usbip_attach() {
  if (!enabled_) return;
  xSemaphoreTake(mtx_, portMAX_DELAY);
  usbip_busy_ = true;
  if (armed_) ESP_LOGW(TAG, "USB/IP client attached - stopping AirPlay and releasing the speaker");
  disarm_();
  xSemaphoreGive(mtx_);
}

void Manager::usbip_detach() {
  if (!enabled_) return;
  xSemaphoreTake(mtx_, portMAX_DELAY);
  usbip_busy_ = false;
  resume_at_ = millis() + 3000;  // let the client's teardown settle before taking the device back
  xSemaphoreGive(mtx_);
}

void Manager::loop() {
  if (!enabled_) return;
  uint32_t now = millis();
  if (now - last_check_ < 250) return;
  last_check_ = now;
  if (xSemaphoreTake(mtx_, 0) != pdTRUE) return;
  bool want = device_present_ && !usbip_busy_ && (int32_t)(now - resume_at_) >= 0 && (now - last_fail_ > 5000);
  if (want && !armed_) arm_();
  else if (!want && armed_) disarm_();
  else if (armed_ && !raop_.running()) disarm_();
  xSemaphoreGive(mtx_);
}

void Manager::arm_() {
  if (!ring_.init(kRingBytes)) {
    ESP_LOGE(TAG, "no PSRAM for the playout ring - is PSRAM enabled?");
    last_fail_ = millis();
    return;
  }
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  RaopHooks h{this, &Manager::hook_start_, &Manager::hook_stop_, &Manager::hook_ok_};
  if (!raop_.start(name_.c_str(), mac, &ring_, h)) {
    ESP_LOGE(TAG, "RAOP server failed to start");
    ring_.deinit();
    last_fail_ = millis();
    return;
  }
  armed_ = true;
}

void Manager::disarm_() {
  if (!armed_) return;
  raop_.stop();  // also ends any session -> hook_stop_ -> sink_.stop()
  ring_.deinit();
  armed_ = false;
}

bool Manager::hook_start_(void *p) {
  Manager *m = (Manager *) p;
  if (!m->device_present_ || !m->dev_) return false;
  if (m->sink_.start(m->client_, m->dev_, m->uac_, &m->ring_)) return true;
  ESP_LOGE(TAG, "could not start USB playback");
  return false;
}

void Manager::hook_stop_(void *p) {
  Manager *m = (Manager *) p;
  m->sink_.stop(m->device_gone_);
}

bool Manager::hook_ok_(void *p) {
  Manager *m = (Manager *) p;
  return m->sink_.running() && !m->sink_.broken();
}

}  // namespace airplay
}  // namespace usbip
}  // namespace esphome

#endif  // USE_USBIP_AIRPLAY
