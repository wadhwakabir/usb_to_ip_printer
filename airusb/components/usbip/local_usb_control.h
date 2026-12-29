// AirUSB, GPL-3.0. Synchronous class requests for the optional local services.
#pragma once

#include <atomic>
#include <new>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "usb/usb_host.h"

namespace esphome::usbip {

// USB callbacks run on the daemon task. If the waiting task times out, the
// eventual completion still owns its semaphore and transfer until it returns.
class LocalControl {
 public:
  explicit LocalControl(size_t size) : pending_(new (std::nothrow) Pending) {
    if (pending_ && pending_->done && usb_host_transfer_alloc(size, 0, &pending_->transfer) == ESP_OK)
      transfer_ = pending_->transfer;
  }
  ~LocalControl() { if (pending_) pending_->release(); }
  LocalControl(const LocalControl &) = delete;
  LocalControl &operator=(const LocalControl &) = delete;

  usb_transfer_t *transfer() const { return transfer_; }

  // A LocalControl is used for exactly one request.
  bool submit(usb_host_client_handle_t client, uint32_t timeout_ms) {
    if (!transfer_) return false;
    transfer_->context = pending_;
    transfer_->callback = [](usb_transfer_t *t) {
      auto *p = static_cast<Pending *>(t->context);
      xSemaphoreGive(p->done);
      p->release();
    };
    ++pending_->refs;
    if (usb_host_transfer_submit_control(client, transfer_) != ESP_OK) {
      pending_->release();
      return false;
    }
    return xSemaphoreTake(pending_->done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE &&
           transfer_->status == USB_TRANSFER_STATUS_COMPLETED;
  }

 private:
  struct Pending {
    SemaphoreHandle_t done{xSemaphoreCreateBinary()};
    usb_transfer_t *transfer{};
    std::atomic<int> refs{1};

    void release() {
      if (refs.fetch_sub(1) != 1) return;
      if (transfer) usb_host_transfer_free(transfer);
      if (done) vSemaphoreDelete(done);
      delete this;
    }
  };
  Pending *pending_;
  usb_transfer_t *transfer_{};
};

}  // namespace esphome::usbip
