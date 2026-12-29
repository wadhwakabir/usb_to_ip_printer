#include "esphome/core/defines.h"
#ifdef USE_USBIP_AIRPRINT

#include "airprint.h"
#include "airprint_http.h"
#include "local_usb_control.h"
#include "airprint_raster.h"
#include "usbip_component.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>
#include "esphome/core/application.h"
#include "esphome/core/log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"

namespace esphome::usbip::airprint {
namespace {
constexpr const char *TAG = "airprint";

bool read_id(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t iface, Printer &printer) {
  LocalControl control(8 + 255);
  auto *t = control.transfer();
  if (!t) return false;
  constexpr uint8_t request[] = {0xa1, 0, 0, 0, 0, 0, 255, 0};
  t->device_handle = dev;
  t->bEndpointAddress = 0;
  t->num_bytes = 8 + 255;
  memcpy(t->data_buffer, request, sizeof(request));
  t->data_buffer[5] = iface;

  bool supported = false;
  if (control.submit(client, 2000) && t->actual_num_bytes > 10) {
    const uint8_t *p = t->data_buffer + 8;
    // IEEE 1284 includes its two-byte big-endian length in the count.
    const int length = std::min((p[0] << 8) | p[1], t->actual_num_bytes - 8);
    if (length > 2 && length <= 255) {
      char id[256]{};
      memcpy(id, p + 2, length - 2);
      uint8_t mac[6];
      if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK)
        supported = identify(id, App.get_name().c_str(), mac, printer);
    }
  }
  return supported;
}

bool advertise(const Printer &p) {
  char product[52];
  snprintf(product, sizeof(product), "(%s)", p.model);
  mdns_txt_item_t txt[] = {
      {"txtvers", "1"}, {"qtotal", "1"}, {"rp", "ipp/print"}, {"ty", p.description},
      {"product", product}, {"pdl", FORMATS}, {"URF", URF}, {"kind", "document"},
      {"Color", "T"}, {"Duplex", "F"}, {"Scan", "F"}, {"Fax", "F"}, {"priority", "50"},
      {"usb_MFG", p.make}, {"usb_MDL", p.model}, {"PaperMax", "legal-A4"}, {"Copies", "F"},
      {"Transparent", "T"}, {"Binary", "T"}, {"note", "AirUSB"}, {"UUID", p.uuid + 9},
  };
  char instance[64];
  snprintf(instance, sizeof(instance), "%.42s @ %.17s", p.description, App.get_name().c_str());
  if (mdns_service_add(instance, "_ipp", "_tcp", 631, txt, sizeof(txt) / sizeof(*txt)) != ESP_OK)
    return false;
  // iOS browses this subtype when choosing a printer.
  if (mdns_service_subtype_add_for_host(nullptr, "_ipp", "_tcp", nullptr, "_universal") != ESP_OK) {
    mdns_service_remove("_ipp", "_tcp");
    return false;
  }
  ESP_LOGI(TAG, "Advertising %s on %s", instance, p.uri);
  return true;
}
}  // namespace

Service &Service::get() {
  static Service instance;
  return instance;
}

void Service::device_added(usb_host_client_handle_t client, usb_device_handle_t dev, const USBDevice &info) {
  if (info.vid != 0x04b8) return;
  // Use only a bulk OUT endpoint belonging to the printer interface. A
  // multifunction device can also expose a scanner with its own bulk pipes.
  for (unsigned i = 0; i < info.num_interfaces && i < 8; i++) {
    const auto &iface = info.interfaces[i];
    if (iface.interface_class != 7) continue;
    for (unsigned j = 0; j < info.num_endpoints && j < 16; j++) {
      const auto &ep = info.endpoints[j];
      if (ep.iface != iface.interface_number || ep.alt || (ep.attributes & 3) != 2 ||
          (ep.address & 0x80) || !ep.address) continue;
      Printer p;
      if (!read_id(client, dev, iface.interface_number, p)) {
        ESP_LOGI(TAG, "No supported ESC/P-R printer ID. USB/IP remains available.");
        return;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (!server_started_) {
        server_started_ = xTaskCreatePinnedToCore([](void *ctx) { static_cast<Service *>(ctx)->serve_(); },
                                                 "ipp", 8192, this, 3, nullptr, 1) == pdPASS;
        if (!server_started_) {
          ESP_LOGE(TAG, "Could not start IPP listener");
          return;
        }
      }
      p.generation = ++generation_;
      printer_ = p;
      ep_ = ep.address;
      dev_ = dev;
      return;
    }
  }
}

void Service::device_removed() {
  std::lock_guard<std::mutex> lock(mutex_);
  dev_ = nullptr;
  ++generation_;
}

bool Service::available(uint32_t generation) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return dev_ && generation == generation_ && port_.available();
}

void Service::serve_() {
  Listener listener;
  Printer current;
  bool announced = false;
  for (;;) {
    Printer p;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (dev_) p = printer_;
    }
    if (current.generation != p.generation) {
      if (announced) mdns_service_remove("_ipp", "_tcp");
      announced = false;
      listener.stop();
      current = p;
    }
    if (!current.generation) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    if (!listener.port() && !listener.open(631)) {
      ESP_LOGW(TAG, "Could not listen on TCP 631, retrying");
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!announced) {
      announced = advertise(current);
      if (!announced) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
      }
    }
    int fd = listener.next();
    if (fd >= 0) serve_client(fd, protocol_, current, *this);
  }
}

bool Service::start(RequestBody &body, uint32_t generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!dev_ || generation != generation_ || !port_.claim(Port::Owner::PRINTER)) return false;
  job_generation_ = generation;
  job_ = std::move(body);
  if (xTaskCreatePinnedToCore([](void *ctx) {
        static_cast<Service *>(ctx)->print_();
        vTaskDelete(nullptr);
      }, "escpr", 6144, this, 3, nullptr, 1) == pdPASS) return true;
  body = std::move(job_);
  port_.release(Port::Owner::PRINTER);
  return false;
}

void Service::print_() {
  bool ok = false;
  if (usb_host_transfer_alloc(4096, 0, &bulk_) == ESP_OK) {
    bulk_->context = xTaskGetCurrentTaskHandle();
    bulk_->callback = [](usb_transfer_t *t) { xTaskNotifyGive(static_cast<TaskHandle_t>(t->context)); };
    auto write = [](void *ctx, const uint8_t *bytes, size_t n) {
      return static_cast<Service *>(ctx)->write_(bytes, n);
    };
    auto result = print_raster(job_.data.get() + job_.offset, job_.size - job_.offset, write, this);
    usb_host_transfer_free(bulk_);
    bulk_ = nullptr;
    ok = !result.error;
    if (ok) ESP_LOGI(TAG, "Sent %lu pages, %u bytes", (unsigned long) result.pages, (unsigned) result.bytes);
    else ESP_LOGW(TAG, "Print job aborted: %s", result.error);
  } else {
    ESP_LOGE(TAG, "No USB transfer buffer for print job");
  }
  job_ = {};
  protocol_.complete(ok);
  port_.release(Port::Owner::PRINTER);
}

bool Service::write_(const uint8_t *data, size_t size) {
  if (size > bulk_->data_buffer_size) return false;
  memcpy(bulk_->data_buffer, data, size);
  bulk_->num_bytes = size;
  {
    // Do not hold the device lock while waiting for a printer to feed paper.
    // On unplug the host callback finishes the transfer with NO_DEVICE.
    std::lock_guard<std::mutex> lock(mutex_);
    if (!dev_ || job_generation_ != generation_) return false;
    bulk_->device_handle = dev_;
    bulk_->bEndpointAddress = ep_;
    if (usb_host_transfer_submit(bulk_) != ESP_OK) return false;
  }
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  return bulk_->status == USB_TRANSFER_STATUS_COMPLETED && bulk_->actual_num_bytes == int(size);
}

}  // namespace esphome::usbip::airprint
#endif
