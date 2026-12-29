#include "usbip_component.h"
#ifdef USE_USBIP_AIRPRINT
#include "airprint.h"
#endif
#ifdef USE_USBIP_AIRPLAY
#include "airplay.h"
#endif
#include "esphome/core/log.h"
#include "esphome/core/hal.h"

#include <cstring>
#include <algorithm>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

// ESP-IDF USB Host includes
#include "usb/usb_host.h"
#include "usb/usb_types_ch9.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_intr_alloc.h"
#include "esp_task_wdt.h"
#include "esp_system.h"
#include "soc/soc.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"

#include <lwip/sockets.h>

namespace esphome {
namespace usbip {

#define BULK_MPS 64              // Full-Speed bulk max packet size (USB spec, cannot change)
#define ESPAPI_IN_MIN_ALLOC 8192 // Minimum size of the reusable bulk IN transfer buffer

// Result codes for bulk transfers (the bulk OUT task maps ESP-IDF results onto these)
enum class BulkResult {
  OK = 0,
  ERROR_TIMEOUT = -3,
  ERROR_STALL = -4,
};

// ── Network interface helpers — WiFi *or* Ethernet ───────────────────────────
// Resolve whichever interface is actually present (WiFi STA first, then
// Ethernet), so the deferred-init gate in loop() also opens on a board that
// uses an Ethernet PHY instead of WiFi.
static esp_netif_t *active_netif() {
  esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (n == nullptr) n = esp_netif_get_handle_from_ifkey("ETH_DEF");
  return n;
}

// True once an interface actually holds a non-zero IP. Replaces
// esp_wifi_sta_get_ap_info() as the "is the network usable yet?" test.
static bool network_is_up() {
  esp_netif_t *n = active_netif();
  if (n == nullptr) return false;
  esp_netif_ip_info_t ip;
  return esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0;
}


static const char *const TAG = "usbip";



// USB standard requests
static constexpr uint8_t USB_REQ_GET_STATUS = 0x00;
static constexpr uint8_t USB_REQ_CLEAR_FEATURE = 0x01;
static constexpr uint8_t USB_REQ_SET_FEATURE = 0x03;
static constexpr uint8_t USB_REQ_SET_ADDRESS = 0x05;
static constexpr uint8_t USB_REQ_GET_DESCRIPTOR = 0x06;
static constexpr uint8_t USB_REQ_SET_DESCRIPTOR = 0x07;
static constexpr uint8_t USB_REQ_GET_CONFIGURATION = 0x08;
static constexpr uint8_t USB_REQ_SET_CONFIGURATION = 0x09;
static constexpr uint8_t USB_REQ_GET_INTERFACE = 0x0A;
static constexpr uint8_t USB_REQ_SET_INTERFACE = 0x0B;

// USB descriptor types
static constexpr uint8_t USB_DESC_DEVICE = 0x01;
static constexpr uint8_t USB_DESC_CONFIGURATION = 0x02;
static constexpr uint8_t USB_DESC_STRING = 0x03;
static constexpr uint8_t USB_DESC_INTERFACE = 0x04;
static constexpr uint8_t USB_DESC_ENDPOINT = 0x05;

// USB Printer Class requests (class code 0x07)
static constexpr uint8_t USB_PRINTER_CLASS = 0x07;
static constexpr uint8_t PRINTER_REQ_GET_DEVICE_ID = 0x00;
static constexpr uint8_t PRINTER_REQ_GET_PORT_STATUS = 0x01;
static constexpr uint8_t PRINTER_REQ_SOFT_RESET = 0x02;


// Global component reference for callbacks
USBIPComponent *g_usbip_component = nullptr;

// USB Host library client handle
static usb_host_client_handle_t usb_client_hdl = nullptr;
static usb_device_handle_t usb_device_hdl = nullptr;
static SemaphoreHandle_t usb_event_sem = nullptr;

// ── DMA Transfer Pool ────────────────────────────────────────────────────────
// Pre-allocated pool of USB transfers to eliminate runtime DMA alloc/free.
// DMA fragmentation from repeated alloc/free eventually starves the WiFi
// stack, causing crashes in ppCalTxAMPDULength.
//
// Pool capacity: 6 × 4096 bytes = 24KB DMA allocated once at boot.
// - 1 for control transfers (sequential, TCP task)
// - 1 for streaming bulk IN (sequential, TCP task)
// - 4 for concurrent async bulk IN (submitted from TCP, completed by daemon)
//
// Transfers larger than 4096 bytes fall back to regular alloc/free
// (rare — only enumeration and large sync OUT which use espapi).

static constexpr int    kPoolSize      = 12;   // 12 × 4KB = 48KB — proven stable for concurrent scan+print+enum
static constexpr size_t kPoolBufSize   = 4096;
static QueueHandle_t    s_transfer_pool = nullptr;
static bool             s_pool_initialized = false;

// Initialize the pool: allocate kPoolSize transfers into a FreeRTOS queue.
// Called once from usb_host_init_().  Returns false on OOM.
static bool pool_init() {
  s_transfer_pool = xQueueCreate(kPoolSize, sizeof(usb_transfer_t *));
  if (!s_transfer_pool) return false;

  for (int i = 0; i < kPoolSize; i++) {
    usb_transfer_t *xfer = nullptr;
    esp_err_t err = usb_host_transfer_alloc(kPoolBufSize, 0, &xfer);
    if (err != ESP_OK || !xfer) {
      ESP_LOGE("pool", "Failed to allocate pool transfer %d: %s", i, esp_err_to_name(err));
      return false;
    }
    if (xQueueSend(s_transfer_pool, &xfer, 0) != pdTRUE) {
      usb_host_transfer_free(xfer);
      return false;
    }
  }
  s_pool_initialized = true;
  ESP_LOGI("pool", "Transfer pool initialized: %d × %u bytes = %uKB DMA",
           kPoolSize, (unsigned)kPoolBufSize, (unsigned)(kPoolSize * kPoolBufSize / 1024));
  return true;
}

// Acquire a transfer from the pool. Returns nullptr if pool empty after timeout.
// For requests larger than kPoolBufSize, falls back to regular alloc.
static usb_transfer_t *pool_acquire(size_t needed_size, uint32_t timeout_ms = 1000) {
  // Oversized request: fall back to regular alloc (rare, e.g. enumeration)
  if (needed_size > kPoolBufSize || !s_pool_initialized) {
    usb_transfer_t *xfer = nullptr;
    esp_err_t err = usb_host_transfer_alloc(needed_size, 0, &xfer);
    return (err == ESP_OK) ? xfer : nullptr;
  }

  usb_transfer_t *xfer = nullptr;
  TickType_t ticks = pdMS_TO_TICKS(100);  // Short wait, then fallback
  if (xQueueReceive(s_transfer_pool, &xfer, ticks) == pdTRUE) {
    return xfer;
  }
  // Pool exhausted: fall back to runtime alloc so we never hard-fail a URB.
  // This preserves pool benefits 99% of the time while surviving bursts.
  ESP_LOGW("pool", "Pool exhausted (needed=%u) — falling back to alloc", (unsigned)needed_size);
  esp_err_t err = usb_host_transfer_alloc(needed_size, 0, &xfer);
  return (err == ESP_OK) ? xfer : nullptr;
}

// Return a transfer to the pool. For oversized transfers, falls back to free.
static void pool_release(usb_transfer_t *xfer) {
  if (!xfer) return;

  // Only return pool-sized transfers to the pool.
  // Fallback-allocated transfers (different size) must be freed — returning them
  // to the pool would corrupt it: a 263-byte fallback transfer returned to the
  // pool could be handed out to a caller writing up to 4096 bytes.
  if (!s_pool_initialized || xfer->data_buffer_size != kPoolBufSize) {
    esp_err_t ferr = usb_host_transfer_free(xfer);
    if (ferr != ESP_OK) {
      ESP_LOGE("pool", "transfer free failed (%s) - %u B DMA leaked",
               esp_err_to_name(ferr), (unsigned)xfer->data_buffer_size);
    }
    return;
  }

  // Return to pool (non-blocking — if full, something is very wrong)
  if (xQueueSend(s_transfer_pool, &xfer, 0) != pdTRUE) {
    ESP_LOGE("pool", "Pool overflow! Freeing transfer to avoid leak.");
    usb_host_transfer_free(xfer);
  }
}

// Transfer completion handling
static SemaphoreHandle_t transfer_done_sem = nullptr;
static volatile bool transfer_completed = false;
static volatile usb_transfer_status_t transfer_status = USB_TRANSFER_STATUS_ERROR;
static volatile int transfer_actual_bytes = 0;
static volatile uint32_t transfer_seq_expected = 0;  // Expected sequence number
static volatile uint32_t transfer_seq_completed = 0; // Completed sequence number
static uint32_t transfer_seq_counter = 1;            // Global sequence counter

// Printer state tracking
static bool printer_initialized = false;
static int8_t printer_interface_num = -1;
static bool interface_selected = false;  // Track if SET_INTERFACE was sent

// ── Discovered bulk endpoint addresses (set during enumeration, cleared on disconnect) ─
// Populated from the actual USB config descriptor — no hardcoded vendor-specific values.
// g_device_bulk_out_ep: the OUT endpoint used for commands/data (e.g. scan commands, print data)
// g_device_bulk_in_ep:  the IN endpoint used for status/data  (e.g. scan data, port status)
// Both are 0 when no device is connected.
static uint8_t g_device_bulk_out_ep = 0;
static uint8_t g_device_bulk_in_ep  = 0;

// USB Host daemon task handles
static TaskHandle_t usb_daemon_task_hdl = nullptr;
static TaskHandle_t usb_client_task_hdl = nullptr;  // Dedicated client event task
static volatile bool usb_daemon_running = false;

// ── Per-task heartbeat counters ──────────────────────────────────────────────
// Each task increments its counter on every iteration. The health monitor
// checks if counters advanced since last check — if not, the task is stuck.
// This detects freezes WITHOUT relying on TWDT (which only fires after its
// configured timeout, and produces a crash trace but no pre-mortem context).
static volatile uint32_t g_heartbeat_tcp_client  = 0;

// ── Dirty-session recovery ──────────────────────────────────────────────────
// A session that dies mid-transfer leaves some devices stuck: a flash drive cut
// off in the middle of a READ keeps waiting to send the rest and then ignores
// the next host (control transfers time out). When that
// happens the firmware "replugs" the device by switching the port's 5 V off
// and on (boards with a VBUS switch only).
static volatile bool g_session_dirty = false;      // a transfer was cut off / timed out this session
static volatile bool g_port_recycle_req = false;   // main loop: power-cycle the USB-A port

// ── Main-loop stall tracker ─────────────────────────────────────────────
// loop() records the source line it is at; a small monitor task logs where the
// loop is stuck if it stops advancing for >5 s (the task watchdog fires at 30 s).
// The last breadcrumb survives the watchdog reset in RTC memory.
static volatile uint32_t g_loop_bc_line = 0;
static volatile uint32_t g_loop_bc_ms = 0;
static RTC_NOINIT_ATTR uint32_t s_rtc_stall_magic;
static RTC_NOINIT_ATTR uint32_t s_rtc_stall_line;
static RTC_NOINIT_ATTR uint32_t s_rtc_stall_ms;
#define LOOP_BC() do { g_loop_bc_line = __LINE__; g_loop_bc_ms = millis(); } while (0)
static void loop_stall_monitor_task(void *) {
  uint32_t reported_ms = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    uint32_t at = g_loop_bc_ms, line = g_loop_bc_line;
    if (at == 0) continue;
    uint32_t stuck = millis() - at;
    if (stuck > 5000 && (reported_ms == 0 || stuck - reported_ms >= 5000)) {
      reported_ms = stuck;
      s_rtc_stall_magic = 0x5747A11u; s_rtc_stall_line = line; s_rtc_stall_ms = stuck;
      ESP_LOGE("stall", "MAIN LOOP STUCK %lu ms at usbip_component.cpp:%lu",
               (unsigned long)stuck, (unsigned long)line);
    } else if (stuck < 1000) {
      reported_ms = 0;
    }
  }
}
static volatile uint32_t g_heartbeat_usb_daemon  = 0;
static volatile uint32_t g_heartbeat_usb_bout     = 0;

// ============================================================================
// FreeRTOS Pipeline: TCP receiver queues bulk OUT data; USB executor delivers
// ============================================================================
struct BulkOutItem {
  uint8_t ep_addr;    // USB endpoint address
  uint8_t dev_addr;   // USB device address
  uint32_t length;    // payload length
  uint8_t *data;      // buffer freed by usb_bulk_out_task
};

static QueueHandle_t  s_bulk_out_queue   = nullptr;  // TCP → USB pipeline

// ── ESP-IDF Bulk OUT helper ──
// Uses a pre-allocated static transfer. NEVER calls endpoint_halt/flush/clear
// because those race with the daemon task and crash in hcd_urb_dequeue.
// On timeout, the transfer stays in-flight; next call waits for it first.
static SemaphoreHandle_t s_espapi_out_sem = nullptr;
static usb_transfer_t *s_espapi_out_xfer = nullptr;
static volatile bool s_espapi_out_inflight = false;

static void espapi_out_callback(usb_transfer_t *transfer) {
  s_espapi_out_inflight = false;
  if (s_espapi_out_sem) xSemaphoreGive(s_espapi_out_sem);
}

// Returns: bytes sent (>=0), ERROR_STALL (-4), or -1 on error.
// timeout_ms == 0 means wait forever (portMAX_DELAY).
// Use 0 for large print data so the DWC2 keeps retrying NAKs in hardware
// indefinitely — the printer's auto-FF timer never fires because the USB
// bus always has activity. Only use a finite timeout for small status polls.
static int espapi_bulk_out(uint8_t dev_addr, uint8_t ep_addr, const uint8_t *data, uint32_t length, uint32_t timeout_ms) {
  if (!usb_device_hdl || !s_espapi_out_sem) return -1;

  TickType_t ticks = (timeout_ms == 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);

  // If previous transfer still in-flight, wait for it first
  if (s_espapi_out_inflight) {
    if (xSemaphoreTake(s_espapi_out_sem, ticks) != pdTRUE) {
      // Previous transfer STILL stuck — clear the flag so next caller can retry.
      // Endpoint recovery (halt+flush+clear) happens in bulk_out_task after this returns.
      ESP_LOGW("espapi", "Bulk OUT ep 0x%02X: prev transfer stuck after %lums — clearing flag",
               ep_addr, (unsigned long)timeout_ms);
      s_espapi_out_inflight = false;
      return -1;
    }
  }

  // Ensure transfer object exists and is big enough
  if (s_espapi_out_xfer && s_espapi_out_xfer->data_buffer_size < length) {
    usb_host_transfer_free(s_espapi_out_xfer);
    s_espapi_out_xfer = nullptr;
  }
  if (!s_espapi_out_xfer) {
    uint32_t sz = length > 512 ? length : 512;
    esp_err_t err = usb_host_transfer_alloc(sz, 0, &s_espapi_out_xfer);
    if (err != ESP_OK || !s_espapi_out_xfer) return -1;
  }

  if (length > 0 && data) memcpy(s_espapi_out_xfer->data_buffer, data, length);
  s_espapi_out_xfer->num_bytes = length;
  s_espapi_out_xfer->device_handle = usb_device_hdl;
  s_espapi_out_xfer->bEndpointAddress = ep_addr;
  s_espapi_out_xfer->callback = espapi_out_callback;
  s_espapi_out_xfer->timeout_ms = 0;

  xSemaphoreTake(s_espapi_out_sem, 0);  // Clear stale
  s_espapi_out_inflight = true;

  esp_err_t err = usb_host_transfer_submit(s_espapi_out_xfer);
  if (err != ESP_OK) {
    s_espapi_out_inflight = false;
    ESP_LOGW("espapi", "Bulk OUT submit failed: %s", esp_err_to_name(err));
    return -1;
  }

  if (xSemaphoreTake(s_espapi_out_sem, ticks) == pdTRUE) {
    usb_transfer_status_t st = s_espapi_out_xfer->status;
    if (st == USB_TRANSFER_STATUS_COMPLETED) {
      return s_espapi_out_xfer->actual_num_bytes;
    }
    if (st == USB_TRANSFER_STATUS_STALL) {
      return (int)BulkResult::ERROR_STALL;
    }
    // NO_DEVICE, CANCELED, etc. — device is gone.
    ESP_LOGD("espapi", "Bulk OUT ep 0x%02X: transfer ended with status=%d", ep_addr, (int)st);
    return -1;
  }

  // Timed out (only reachable when timeout_ms > 0, i.e. status poll path).
  // Clear the inflight flag so the next caller doesn't block on us.
  // Endpoint recovery (halt+flush+clear) happens in bulk_out_task after this returns.
  ESP_LOGW("espapi", "Bulk OUT ep 0x%02X: %lums timeout — flagging for recovery",
           ep_addr, (unsigned long)timeout_ms);
  s_espapi_out_inflight = false;
  return -1;
}

// ── ESP-IDF Bulk IN helper ──
// Same pattern: static transfer, no abort, no crash.
static SemaphoreHandle_t s_espapi_in_sem = nullptr;
static usb_transfer_t *s_espapi_in_xfer = nullptr;
static volatile bool s_espapi_in_inflight = false;

static void espapi_in_callback(usb_transfer_t *transfer) {
  s_espapi_in_inflight = false;
  if (s_espapi_in_sem) xSemaphoreGive(s_espapi_in_sem);
}

// Returns: bytes read (>=0) or -1 on error/timeout
static int espapi_bulk_in(uint8_t dev_addr, uint8_t ep_addr, uint8_t *data_out, uint32_t max_len, uint32_t timeout_ms) {
  if (!usb_device_hdl || !s_espapi_in_sem) return -1;

  // If previous transfer still in-flight, wait for it to complete.
  // The HCD is already polling the scanner (retrying NAKs). When the scanner
  // responds, the callback fires and we get the data here.
  if (s_espapi_in_inflight) {
    if (xSemaphoreTake(s_espapi_in_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
      // Previous transfer completed! Return its data.
      usb_transfer_status_t st = s_espapi_in_xfer->status;
      if (st == USB_TRANSFER_STATUS_COMPLETED) {
        int result = s_espapi_in_xfer->actual_num_bytes;
        if (result > (int)max_len) result = (int)max_len;
        if (result > 0 && data_out) {
          memcpy(data_out, s_espapi_in_xfer->data_buffer, result);
        }
        return result;
      }
      ESP_LOGD("espapi", "Bulk IN: prev completed with status=%d", st);
      // Fall through to submit a new one
    } else {
      // Still stuck — return -1, let caller decide
      return -1;
    }
  }

  uint32_t alloc_len = max_len;
  if (alloc_len < BULK_MPS) alloc_len = BULK_MPS;

  // Ensure transfer object exists and is big enough  
  if (s_espapi_in_xfer && s_espapi_in_xfer->data_buffer_size < alloc_len) {
    usb_host_transfer_free(s_espapi_in_xfer);
    s_espapi_in_xfer = nullptr;
  }
  if (!s_espapi_in_xfer) {
    uint32_t sz = alloc_len > ESPAPI_IN_MIN_ALLOC ? alloc_len : ESPAPI_IN_MIN_ALLOC;
    esp_err_t err = usb_host_transfer_alloc(sz, 0, &s_espapi_in_xfer);
    if (err != ESP_OK || !s_espapi_in_xfer) return -1;
  }

  s_espapi_in_xfer->num_bytes = alloc_len;
  s_espapi_in_xfer->device_handle = usb_device_hdl;
  s_espapi_in_xfer->bEndpointAddress = ep_addr | 0x80;
  s_espapi_in_xfer->callback = espapi_in_callback;
  s_espapi_in_xfer->timeout_ms = 0;

  xSemaphoreTake(s_espapi_in_sem, 0);  // Clear stale
  s_espapi_in_inflight = true;

  esp_err_t err = usb_host_transfer_submit(s_espapi_in_xfer);
  if (err != ESP_OK) {
    s_espapi_in_inflight = false;
    ESP_LOGD("espapi", "Bulk IN submit failed: %s", esp_err_to_name(err));
    return -1;
  }

  if (xSemaphoreTake(s_espapi_in_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
    usb_transfer_status_t st = s_espapi_in_xfer->status;
    if (st == USB_TRANSFER_STATUS_COMPLETED) {
      int result = s_espapi_in_xfer->actual_num_bytes;
      if (result > (int)max_len) result = (int)max_len;
      if (result > 0 && data_out) {
        memcpy(data_out, s_espapi_in_xfer->data_buffer, result);
      }
      return result;
    }
    ESP_LOGD("espapi", "Bulk IN status=%d", st);
    return -1;
  }

  // Timeout — transfer stays in-flight, HCD keeps polling scanner
  return -1;
}

// ── Dedicated TCP client task ──────────────────────────────────────────────────
// Runs on Core 0 at priority 8 (above ESPHome's main loop at priority 1,
// below lwIP/WiFi at 18+). Wakes in <1ms when TCP data arrives via select(),
// versus the 5–50ms ESPHome loop cadence. This is the primary throughput lever.
static TaskHandle_t       s_tcp_client_task_hdl = nullptr;
static SemaphoreHandle_t  s_tcp_client_sem      = nullptr;  // given on connect

// Context for async bulk IN — tracks seqnum + original URB length for clamping
struct AsyncInCtx {
  uint32_t seqnum;
  uint32_t max_len;  // Original length from Linux URB (clamp response to this)
};

void tcp_client_task_fn(void *arg) {
  USBIPComponent *self = (USBIPComponent *)arg;
  for (;;) {
    // Wait for loop() to signal that a client connected
    xSemaphoreTake(s_tcp_client_sem, portMAX_DELAY);

    ESP_LOGI("tcp_task", "Client handler started");
    // Register with task watchdog AFTER semaphore take (not before!)
    // If we register before, the WDT fires while we're blocked waiting
    // for a client connection → crash.
    esp_task_wdt_add(NULL);
    while (self->client_fd_ >= 0) {
      // select(5ms): wakes immediately when data arrives, otherwise yields 5ms.
      // NOTE: Do NOT reduce below 5ms. On ESP-IDF with configTICK_RATE_HZ=100,
      // pdMS_TO_TICKS(1)=0 making select() return instantly with no yield,
      // spinning the TCP task at 100% CPU and starving the USB daemon task.
      // Mouse jitter fix (0-5ms): use a notify pipe in async callback instead.
      fd_set rfds;
      FD_ZERO(&rfds);
      int fd = self->client_fd_;
      if (fd < 0) break;
      FD_SET(fd, &rfds);
      struct timeval tv = {0, 5000};  // 5ms (minimum safe value given FreeRTOS tick rate)
      int sel = select(fd + 1, &rfds, nullptr, nullptr, &tv);
      if (sel < 0) break;  // fd closed or error
      g_heartbeat_tcp_client++;  // Heartbeat: prove task is alive
      esp_task_wdt_reset();  // Feed the Task WDT (30s timeout)
      // ALWAYS drain async IN responses — not just on timeout.
      // With continuous interrupt endpoints (mouse/keyboard), select() never
      // times out because Linux re-submits IN requests instantly. If we only
      // drain on sel==0, responses pile up and Core 0 runs at 100% with no
      // idle task time → INT_WDT fires after ~50s.
      self->drain_urb_response_queue_();
      if (sel == 0) {
        continue;
      }
      self->handle_client_();
    }
    // Deregister from WDT before blocking on semaphore for next client
    esp_task_wdt_delete(NULL);
    ESP_LOGI("tcp_task", "Client handler done");
  }
}

static TaskHandle_t   s_bulk_out_task_hdl = nullptr;


// Global job stats updated by usb_bulk_out_task
static volatile uint32_t g_job_bytes_out      = 0;
static volatile uint32_t g_job_transfers_out  = 0;
static volatile uint32_t g_job_start_time     = 0;
static volatile bool     g_job_active         = false;
static volatile bool     g_force_disconnect   = false;
static volatile bool     g_bulk_out_busy      = false;  // Set while USB transfer in-flight
// Set to false the moment USB_HOST_CLIENT_EVENT_DEV_GONE fires.
// Prevents usb_host_endpoint_halt/flush/clear on pipes that are already INVALID
// (which triggers an assertion in hcd_dwc.c:_pipe_cmd_halt and crashes the device).
static volatile bool     g_usb_pipes_active   = false;

// ── Safe endpoint wrappers ─────────────────────────────────────────────────
// usb_host_endpoint_halt/flush/clear assert that the pipe is in ACTIVE state.
// When the USB device disconnects, pipes transition to INVALID. Calling halt on
// an INVALID pipe triggers _pipe_cmd_halt → assert → crash. These wrappers
// guard every call site by checking g_usb_pipes_active first.
static inline void safe_ep_halt (usb_device_handle_t h, uint8_t ep) {
  if (!h || !g_usb_pipes_active) return;
  usb_host_endpoint_halt(h, ep);
}
static inline void safe_ep_flush(usb_device_handle_t h, uint8_t ep) {
  if (!h || !g_usb_pipes_active) return;
  usb_host_endpoint_flush(h, ep);
}
static inline void safe_ep_clear(usb_device_handle_t h, uint8_t ep) {
  if (!h || !g_usb_pipes_active) return;
  usb_host_endpoint_clear(h, ep);
}

// ── Async URB Response Pipeline ───────────────────────────────────────────
// Instead of blocking the TCP task in wait_for_transfer(), Bulk IN transfers
// are submitted and return immediately. When the USB callback fires (from the
// USB daemon task), the response is copied into s_urb_response_queue. The
// TCP task drains this queue at the top of each URB loop iteration and sends
// the pending responses to Windows via send_urb_response_().
//
// This eliminates the 10-second TCP task stall that caused visible print
// pauses: while an ep 0x81 IN was pending, the TCP task couldn't read new
// ep 0x04 OUT URBs, so Windows stalled and the printer's buffer drained.

struct UrbResponse {
  uint32_t        seqnum;
  int32_t         status;     // 0 = success, negative errno = error
  usb_transfer_t *transfer;   // non-null on success: drain sends data_buffer[0..data_len] then frees
  uint32_t        data_len;   // actual bytes to send (already clamped to max_len)
};

struct PendingInEntry {
  uint32_t        seqnum;
  uint8_t         ep_addr;
  uint32_t        max_len;    // clamped to linux-requested length
  volatile bool   active;     // true = in-flight; false = completed/orphaned
  usb_transfer_t *transfer;   // used by UNLINK to orphan in-flight transfer
};

static constexpr int    kPendingInTableSize     = 16;
static PendingInEntry   s_pending_in_table[kPendingInTableSize];
static SemaphoreHandle_t s_pending_in_mutex     = nullptr;

static constexpr int    kUrbResponseQueueDepth  = 32;
static QueueHandle_t    s_urb_response_queue    = nullptr;

// ── Isochronous (audio) pipeline ────────────────────────────────────────────
// USB audio streams a small packet every 1 ms frame. Linux keeps several iso
// URBs in flight (each a handful of packets); every one is submitted to the
// host library asynchronously and answered from the TCP task when it finishes.
// USB/IP iso format: CMD_SUBMIT carries number_of_packets, OUT data, then one
// 16-byte descriptor per packet (offset, length, actual_length, status). The
// RET_SUBMIT must echo number_of_packets, send IN data packed back to back
// (only the actual bytes), then the descriptors; actual_length must equal the
// sum of the per-packet actual lengths or Linux drops the connection.
struct IsoMeta {
  uint32_t seqnum;
  uint32_t gen;            // session generation at submit time
  uint16_t n;
  uint8_t  dir_in;
  uint8_t  slot;           // inflight counter slot
  bool     unlinked;       // PC cancelled it: send no RET_SUBMIT
  bool     acked;          // RET_SUBMIT already sent early (playback jitter buffer)
  uint32_t off[64];        // packet offsets as the PC sent them
  uint32_t len[64];        // packet lengths as the PC sent them
};
static uint32_t          g_fifo_info      = 0;   // depth<<16 | custom-applied flag
// In-flight iso URBs (TCP task only), so an UNLINK can find them.
static constexpr int     kIsoLiveMax      = 96;
static struct IsoMeta   *s_iso_live[kIsoLiveMax] = {};
// Playback jitter buffer. Linux keeps only ~2 iso URBs in flight and sends the
// next one when one completes, so every Wi-Fi round trip left a gap in the
// audio (crackles, slow playback). Instead the board confirms OUT URBs early
// while it holds less than ~kIsoLeadMs of audio queued on the USB pipe; the
// rest are confirmed as the DAC plays them. Linux then sees completions at the
// real playback rate while the board always has audio queued ahead.
static constexpr int     kIsoLeadMs       = 40;    // must stay below the PC sound server's fill level (PipeWire headroom)
static int16_t           s_iso_ahead_ms[32] = {};          // early-confirmed audio still queued
static struct IsoMeta   *s_iso_deferred[32][32] = {};      // submitted, not yet confirmed (FIFO)
static uint8_t           s_iso_def_n[32] = {};
static uint8_t           s_iso_last_slot = 0;
static uint32_t          s_iso_underruns = 0;   // playback pipe ran empty mid-stream
// The lead must grow slowly. Confirming 100 ms of audio instantly made the PC's
// sound server see the device clock jump ahead and restart the stream over
// and over. Start at 20 ms, then add 1 ms per 8 ms played (~12% fast) up to the
// full lead, which the server's rate matching absorbs.
static int16_t           s_iso_lead_target[32] = {};
static uint16_t          s_iso_played_ms[32] = {};
static constexpr int     kIsoMaxPackets   = 64;   // hcd_dwc XFER_LIST_LEN_ISOC
static constexpr int     kIsoFreeMax      = 40;
static QueueHandle_t     s_iso_done_queue = nullptr;
static usb_transfer_t   *s_iso_free[kIsoFreeMax];
static int               s_iso_free_n     = 0;
static volatile uint32_t s_iso_gen        = 0;
static volatile int16_t  s_iso_inflight[32] = {};
static uint32_t          s_iso_stat_urbs = 0, s_iso_stat_err = 0, s_iso_stat_last_ms = 0;

static inline uint8_t iso_slot(uint8_t ep_addr) { return (ep_addr & 0x0F) | ((ep_addr & 0x80) ? 16 : 0); }

// Runs in the USB host client task: hand the transfer to the TCP task, nothing else.
static void iso_transfer_cb(usb_transfer_t *t) {
  if (!s_iso_done_queue || xQueueSend(s_iso_done_queue, &t, 0) != pdTRUE) {
    // Queue full (should not happen: depth > max in flight). Leak-free fallback.
    IsoMeta *m = (IsoMeta *)t->context;
    if (m) { s_iso_inflight[m->slot]--; free(m); }
    usb_host_transfer_free(t);
  }
}

static usb_transfer_t *iso_acquire(size_t bytes, int n) {
  for (int i = 0; i < s_iso_free_n; i++) {
    usb_transfer_t *t = s_iso_free[i];
    if (t->num_isoc_packets == n && t->data_buffer_size >= bytes) {
      s_iso_free[i] = s_iso_free[--s_iso_free_n];
      return t;
    }
  }
  usb_transfer_t *t = nullptr;
  // Round up so the same transfer can be reused when packet sizes vary (44.1 kHz).
  size_t cap = (bytes + 511) & ~(size_t)511;
  if (usb_host_transfer_alloc(cap, n, &t) != ESP_OK) return nullptr;
  return t;
}

static void iso_release(usb_transfer_t *t) {
  if (s_iso_free_n < kIsoFreeMax) s_iso_free[s_iso_free_n++] = t;
  else usb_host_transfer_free(t);
}

static void iso_free_all() {
  while (s_iso_free_n > 0) usb_host_transfer_free(s_iso_free[--s_iso_free_n]);
}

// Timing diagnostics: measure gap between OUT completion and Windows IN request
static volatile uint32_t s_last_out_ms = 0;  // millis() when last ep=0x02 OUT succeeded
static uint32_t s_last_stream_end_ms = 0;    // millis() when last streaming IN completed

// Lightweight guard: set while daemon processes USB events.
static volatile bool s_daemon_processing_events = false;

// Enumeration filter callback - required when CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK is enabled
// Returns true to allow enumeration of the device, false to reject it
// This callback fires BEFORE the USB_HOST_CLIENT_EVENT_NEW_DEV callback
static bool enum_filter_callback(const usb_device_desc_t *dev_desc, uint8_t *bConfigurationValue) {
  ESP_LOGD("usbip", "Enum filter: VID=%04X PID=%04X Class=%02X",
           dev_desc->idVendor, dev_desc->idProduct, dev_desc->bDeviceClass);
  // Use configuration value 1 (most common)
  *bConfigurationValue = 1;
  return true;  // Allow all devices
}

// Pending device actions (set by callback, processed by main loop)
static volatile uint8_t pending_dev_addr = 0;
static volatile bool pending_dev_connect = false;
static volatile bool pending_dev_disconnect = false;

// Device discovery request (set by daemon task, processed by main loop)
// This avoids calling usb_host_device_open() from within the daemon task
static volatile bool request_device_discovery = false;

// Port power state - start unpowered, power on after client is registered
static volatile bool port_power_requested = false;
static volatile bool port_powered = false;

// Helper function to send SET_INTERFACE(interface, alt_setting) control transfer
// USB Spec 9.1.1.5: "This includes setting the data toggle of any endpoint
// using data toggles to the value DATA0."
static bool send_set_interface(uint8_t interface_num, uint8_t alt_setting) {
  if (!usb_device_hdl || !usb_client_hdl) {
    ESP_LOGW("usb_direct", "send_set_interface: device not ready");
    return false;
  }

  ESP_LOGD("usb_direct", "Sending SET_INTERFACE(%d, %d) to reset DATA toggle to DATA0",
           interface_num, alt_setting);

  usb_transfer_t *transfer = nullptr;
  // Must allocate at least 8 bytes for setup packet in data_buffer
  esp_err_t err = usb_host_transfer_alloc(64, 0, &transfer);
  if (err != ESP_OK || !transfer) {
    ESP_LOGE("usb_direct", "Failed to allocate control transfer: %s", esp_err_to_name(err));
    return false;
  }

  // SET_INTERFACE: bmRequestType=0x01 (Host-to-Device, Standard, Interface)
  //                bRequest=0x0B (SET_INTERFACE)
  //                wValue=alt_setting, wIndex=interface
  transfer->device_handle = usb_device_hdl;
  transfer->bEndpointAddress = 0;  // Control endpoint
  transfer->callback = [](usb_transfer_t *t) {
    // Signal completion via semaphore
    SemaphoreHandle_t sem = (SemaphoreHandle_t)t->context;
    if (sem) xSemaphoreGive(sem);
  };

  SemaphoreHandle_t done_sem = xSemaphoreCreateBinary();
  transfer->context = done_sem;
  transfer->num_bytes = 8;  // Setup packet only, no data phase

  // Build setup packet
  usb_setup_packet_t *setup = (usb_setup_packet_t *)transfer->data_buffer;
  setup->bmRequestType = 0x01;  // OUT, Standard, Interface
  setup->bRequest = 0x0B;       // SET_INTERFACE
  setup->wValue = alt_setting;
  setup->wIndex = interface_num;
  setup->wLength = 0;

  err = usb_host_transfer_submit_control(usb_client_hdl, transfer);
  if (err != ESP_OK) {
    ESP_LOGW("usb_direct", "SET_INTERFACE submit failed: %s", esp_err_to_name(err));
    vSemaphoreDelete(done_sem);
    usb_host_transfer_free(transfer);
    return false;
  }

  // Wait for completion
  bool success = false;
  if (xSemaphoreTake(done_sem, pdMS_TO_TICKS(1000)) == pdTRUE) {
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
      ESP_LOGD("usb_direct", "SET_INTERFACE completed successfully - toggle should be DATA0");
      success = true;
    } else {
      ESP_LOGW("usb_direct", "SET_INTERFACE status: %d", transfer->status);
    }
  } else {
    ESP_LOGW("usb_direct", "SET_INTERFACE timeout");
  }

  vSemaphoreDelete(done_sem);
  usb_host_transfer_free(transfer);

  // Process any pending events
  if (usb_client_hdl) {
    usb_host_client_handle_events(usb_client_hdl, 10);
  }

  return success;
}

// USB Host daemon task - continuously processes USB events in background
static void usb_host_daemon_task(void *arg) {
  ESP_LOGD("usbip", "USB Host daemon task started");
  // Register with task watchdog so hangs produce a crash trace
  esp_task_wdt_add(NULL);
  usb_daemon_running = true;

  static uint32_t startup_time = 0;
  static bool initial_discovery_done = false;

  // Record startup time for enumeration wait
  startup_time = xTaskGetTickCount() * portTICK_PERIOD_MS;

  while (usb_daemon_running) {
    // Process library-level events (device connect/disconnect, transfer completion)
    uint32_t event_flags = 0;
    s_daemon_processing_events = true;
    esp_err_t err = usb_host_lib_handle_events(10, &event_flags);

    // Log library events
    if (event_flags != 0) {
      ESP_LOGD("usbip", "USB lib event flags: 0x%lX", (unsigned long)event_flags);
    }
    if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
      ESP_LOGE("usbip", "usb_host_lib_handle_events error: %s", esp_err_to_name(err));
    }

    // Process client events — delivers transfer callbacks
    if (usb_client_hdl) {
      usb_host_client_handle_events(usb_client_hdl, 10);
    }
    s_daemon_processing_events = false;



    uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;

    // Power on the port 500ms after startup (once client is registered)
    // This ensures enumeration happens AFTER our client is ready to receive NEW_DEV callback
    if (port_power_requested && !port_powered && (now - startup_time) > 500) {
      ESP_LOGI("usbip", "Powering on USB root port...");
      err = usb_host_lib_set_root_port_power(true);
      if (err == ESP_OK) {
        ESP_LOGD("usbip", "USB root port powered ON - waiting for device enumeration");
        port_powered = true;
      } else {
        ESP_LOGE("usbip", "Failed to power on root port: %s", esp_err_to_name(err));
      }
    }

    // Wait 5 seconds after port power-on before checking for manual discovery
    // This gives time for device enumeration via the normal callback path
    if (port_powered && !initial_discovery_done && (now - startup_time) > 5500) {
      initial_discovery_done = true;

      usb_host_lib_info_t lib_info;
      if (usb_host_lib_info(&lib_info) == ESP_OK) {
        ESP_LOGD("usbip", "Enumeration check: %d devices in library, handle=%p",
                 lib_info.num_devices, usb_device_hdl);

        // Only request manual discovery if device in library but callback never fired
        if (lib_info.num_devices > 0 && usb_device_hdl == nullptr && !pending_dev_connect) {
          ESP_LOGW("usbip", "Device in library but NEW_DEV callback never fired - requesting manual discovery");
          request_device_discovery = true;
        }
      }
    }

    // Fast loop: 1ms delay for responsive callback delivery
    g_heartbeat_usb_daemon++;  // Heartbeat: prove daemon is alive
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(1));
  }

  ESP_LOGD("usbip", "USB Host lib daemon task stopped");
  vTaskDelete(NULL);
}


// ============================================================================
// USB Bulk OUT Pipeline Task — "Infinite Patience" executor
//
// No forward declaration needed anymore.
static void usb_bulk_out_task(void *arg) {
  ESP_LOGI(TAG, "USB OUT pipeline task started on core %d", xPortGetCoreID());

  BulkOutItem item;
  uint32_t last_progress = 0;
  int32_t  consec_errors[16] = {};  // consecutive XACTERR count per endpoint number

  while (true) {
    // Block here — zero CPU usage — until TCP receiver pushes a chunk
    if (xQueueReceive(s_bulk_out_queue, &item, portMAX_DELAY) != pdTRUE) continue;
    g_heartbeat_usb_bout++;  // Heartbeat: prove OUT task is alive (ticks on each dequeue)

    // FIX: Safe poison pill check using sentinel ep_addr, not nullptr.
    // This prevents ZLP (zero-length packets with data==nullptr) from
    // accidentally killing the pipeline task.
    if (item.ep_addr == 0xFF) {
      if (item.data) free(item.data);
      break;  // Poison pill: shut down
    }

    if (!usb_device_hdl) {
      if (item.data) free(item.data);
      continue;
    }

    g_bulk_out_busy = true;  // Signal: USB transfer in-flight (blocks control URB forwarding)

    // Safety clamp: transfer buffer is 16KB. Linux Full-Speed USB URBs are typically ≤8KB
    // but guard against any oversized URB that would corrupt the heap.
    if (item.length > 16384) {
      ESP_LOGE(TAG, "USB OUT: URB length %lu exceeds 16384 — clamping to prevent heap corruption!",
               (unsigned long)item.length);
      item.length = 16384;
    }

    // Both sizes go through the ESP-IDF API; only the timeout policy differs:
    // - Small transfers (≤512 bytes): status polls / scanner commands, finite
    //   timeout plus endpoint recovery + IN drain if the device keeps NAKing.
    // - Large transfers (>512 bytes): print data, wait forever on NAKs.
    uint32_t actual_sent = 0;
    BulkResult result = BulkResult::OK;

    if (item.length > 0 && item.data) {
      ESP_LOGV(TAG, "USB OUT chunk: ep=0x%02X len=%lu", item.ep_addr, (unsigned long)item.length);
      if (item.length <= 512) {
        // ── Small OUT: scanner commands / status polls ──
        // USB devices commonly NAK OUT transfers until the host reads pending
        // IN data, so never block IN traffic while this is in flight.
        ESP_LOGD(TAG, "Bulk OUT %lu bytes via ESP-IDF API (ep 0x%02X)",
                 (unsigned long)item.length, item.ep_addr);
        // Small endpoints (status polls, scanner commands): use a longer timeout
        // (10s) to handle the case where DATA1 bulk-OUT completes slowly on the
        // ESP32-S3 DWC2. With 3000ms we were timing out DATA1 transfers that the
        // hardware may have ACKed a bit late, triggering unnecessary recoveries
        // that bombarded the printer with CLEAR_FEATURE and corrupted its state.
        // Log scanner command OUT transfers (first 2 bytes, any length)
        if (g_device_bulk_out_ep != 0 && item.ep_addr == g_device_bulk_out_ep
            && item.data && item.length >= 1) {
          ESP_LOGD(TAG, "[TIMING] CMD OUT ep=0x%02X: %02X %02X (+%lu more bytes)",
                   item.ep_addr, item.data[0],
                   item.length > 1 ? item.data[1] : 0x00,
                   (unsigned long)(item.length > 2 ? item.length - 2 : 0));
        }
        // During streaming, scanner NAKs OUT (busy sending data on ep 0x81).
        // Use 60s timeout to avoid triggering halt/flush/clear recovery which
        // sends CLEAR_FEATURE and disrupts the active scan. The DWC2 retries
        // NAKs in hardware at zero CPU cost — scanner accepts between data bursts.
        // After streaming, scanner needs time to finalize (1B 65 end-scan).
        // Use 30s timeout within 30s of last stream, 3s otherwise.
        bool post_stream = (s_last_stream_end_ms > 0 &&
                            (millis() - s_last_stream_end_ms) < 30000);
        uint32_t out_timeout = post_stream ? 30000 : 3000;
        int ret = espapi_bulk_out(item.dev_addr, item.ep_addr,
                                  item.data, item.length, out_timeout);
        // Record timestamp after the primary bulk OUT completes (for IN timing diagnostics)
        if (g_device_bulk_out_ep != 0 && item.ep_addr == g_device_bulk_out_ep && ret >= 0) {
          s_last_out_ms = millis();
        }
        if (ret >= 0) {
          actual_sent = ret;
          result = BulkResult::OK;
        } else {
          result = BulkResult::ERROR_TIMEOUT;
        }
      } else {
        // ── All large OUT via espapi ─────────────────────────────────────────
        // No DMA mode switch, no guard, no race condition with async IN.
        // The library uses descriptor DMA for all HCD channels simultaneously.
        // ep=0x04 OUT and ep=0x81 IN run concurrently in hardware — the DWC2
        // schedules tokens for both on the half-duplex USB bus automatically.
        //
        // Printer flow control via NAK: when the printer's buffer is full it
        // responds with NAK tokens. The DWC2 retries automatically at hardware
        // speed (~8000 tokens/sec) with no CPU involvement. Once the printer
        // drains enough to accept data it ACKs and our callback fires.
        // We never need to time out on NAKs — the hardware handles it for free.
        //
        // The 30s timeout is a safety net for physical disconnect: if the printer
        // is gone (cable pulled, power off), no ACK/NAK will ever arrive, so the
        // callback never fires and we'd wait forever without it.
        ESP_LOGD(TAG, "Bulk OUT %lu bytes → ep 0x%02X (espapi, infinite patient wait)",
                 (unsigned long)item.length, item.ep_addr);
        int ret = espapi_bulk_out(item.dev_addr, item.ep_addr,
                                  item.data, item.length, 0);  // 0 = wait forever
        if (ret >= 0) {
          actual_sent = ret;
          result = BulkResult::OK;
        } else if (ret == (int)BulkResult::ERROR_STALL) {
          result = BulkResult::ERROR_STALL;
          ESP_LOGW(TAG, "Bulk OUT ep 0x%02X: genuine STALL (endpoint halted by device)",
                   item.ep_addr);
        } else {
          // -1: transfer timed out after 30s or bus error.
          // If printer is present but busy → it NAKs and hardware waits → never times out.
          // If printer is gone → no response for 30s → we get here.
          result = BulkResult::ERROR_TIMEOUT;
          ESP_LOGW(TAG, "Bulk OUT ep 0x%02X: 30s timeout — printer gone? (status=%d)",
                   item.ep_addr, ret);
        }
      }


      free(item.data);
      item.data = nullptr;
    }

    if (result == BulkResult::OK) {
      g_job_bytes_out     += actual_sent;
      g_job_transfers_out += 1;
      consec_errors[item.ep_addr & 0x0F] = 0;
      ESP_LOGV(TAG, "Bulk OUT ep 0x%02X OK: %lu bytes", item.ep_addr, (unsigned long)actual_sent);

      // DATA toggle note: the direct USB capture confirms the Epson printer handles
      // DATA0/DATA1 alternating correctly on direct USB. Do NOT send CLEAR_FEATURE
      // after a successful OUT: it signals Epson firmware to reset scanner state,
      // flushing the ep=0x81 response buffer and causing 2-minute IN stalls.

    } else if (result == BulkResult::ERROR_TIMEOUT) {
      // OUT NAK: the scanner refuses OUT while it has pending IN data.
      // In native USB the host controller drains IN + retries OUT concurrently.
      // We emulate this: recover ep, drain ep=0x81 completely, then retry OUT.
      ESP_LOGD(TAG, "USB OUT ep 0x%02X: poll timeout — recovering endpoint", item.ep_addr);
      if (g_usb_pipes_active && usb_device_hdl) {
        safe_ep_halt(usb_device_hdl, item.ep_addr);
        safe_ep_flush(usb_device_hdl, item.ep_addr);
        vTaskDelay(pdMS_TO_TICKS(50));
        xSemaphoreTake(s_espapi_out_sem, pdMS_TO_TICKS(100));
        s_espapi_out_inflight = false;
        safe_ep_clear(usb_device_hdl, item.ep_addr);
      }

      // ── Drain ep=0x81 to unblock the scanner ──────────────────────────────
      // The scanner NAKs OUT because it has pending IN data.  Read and discard
      // all of it.  Each IN round takes ~1ms (DWC2 hardware).  A full scan page
      // is ~260KB → ~500 rounds → ~0.5s.  After draining, the scanner accepts OUT.
      // ONLY drain during scan sessions (within 30s of last streaming).
      // During printing, just retry with longer timeout — don't drain status data.
      bool in_scan_session = (s_last_stream_end_ms > 0 &&
                              (millis() - s_last_stream_end_ms) < 30000);
      // Drain the IN endpoint to unblock the device.
      // Generic: only run if we discovered matching bulk IN/OUT endpoints during enumeration.
      // This handles any bidirectional USB device (MFP, scanner, CDC) where the device
      // NAKs OUT commands while it has pending IN data to deliver.
      if (g_device_bulk_out_ep != 0 && g_device_bulk_in_ep != 0 &&
          item.ep_addr == g_device_bulk_out_ep &&
          g_usb_pipes_active && usb_device_hdl && in_scan_session) {
        ESP_LOGI(TAG, "[DRAIN] Device NAKing OUT ep=0x%02X — draining IN ep=0x%02X",
                 g_device_bulk_out_ep, g_device_bulk_in_ep);
        uint8_t drain_buf[512];
        int drained_total = 0;
        int drain_rounds = 0;
        for (int i = 0; i < 4000; i++) {  // Safety cap: 4000 × 512 = 2MB
          int bytes = espapi_bulk_in(0, g_device_bulk_in_ep, drain_buf, 512, 200);
          if (bytes <= 0) break;  // Device NAKed IN → buffer empty
          drained_total += bytes;
          drain_rounds++;
          if (drain_rounds % 200 == 0) {
            ESP_LOGD(TAG, "[DRAIN] %d bytes so far (%d rounds)", drained_total, drain_rounds);
            vTaskDelay(1);  // Yield + WDT reset
          }
        }
        ESP_LOGI(TAG, "[DRAIN] Flushed %d bytes from ep=0x%02X (%d rounds)",
                 drained_total, g_device_bulk_in_ep, drain_rounds);

        // Retry the OUT — device should accept now that IN buffer is drained
        int retry = espapi_bulk_out(item.dev_addr, item.ep_addr,
                                    item.data, item.length, 5000);
        if (retry >= 0) {
          actual_sent = retry;
          result = BulkResult::OK;
          s_last_out_ms = millis();
          ESP_LOGI(TAG, "[DRAIN] OUT retry succeeded after drain (%lu bytes)",
                   (unsigned long)actual_sent);
        } else {
          ESP_LOGW(TAG, "[DRAIN] OUT retry still failed after draining %d bytes",
                   drained_total);
        }
      }
    } else if (result == BulkResult::ERROR_STALL) {
      // Genuine STALL: the device halted this endpoint (not buffer-full, which is NAK).
      // Standard recovery: host must send CLEAR_FEATURE(HALT) to unblock it.
      // This should be rare now that we wait patiently on NAKs instead of timing out.
      int ep_idx = item.ep_addr & 0x0F;
      consec_errors[ep_idx]++;
      ESP_LOGW(TAG, "USB OUT ep 0x%02X: STALL (consecutive=%d) — sending CLEAR_FEATURE",
               item.ep_addr, (int)consec_errors[ep_idx]);
      if (usb_device_hdl) {
        safe_ep_halt(usb_device_hdl, ep_idx);
        safe_ep_flush(usb_device_hdl, ep_idx);
        vTaskDelay(pdMS_TO_TICKS(500));           // brief pause, let device settle
        safe_ep_clear(usb_device_hdl, ep_idx);   // CLEAR_FEATURE(HALT) — unblocks ep
      }
      if (consec_errors[ep_idx] >= 5) {
        ESP_LOGE(TAG, "USB OUT ep 0x%02X: %d consecutive STALLs — endpoint stuck, disconnecting",
                 item.ep_addr, (int)consec_errors[ep_idx]);
        g_force_disconnect = true;
      }
    } else {
      // Bus error (XACTERR, etc.): transient. Log it and continue — no recovery needed.
      // The pipe stays ACTIVE after XACTERR; toggle is unchanged (USB only advances on ACK).
      int ep_idx = item.ep_addr & 0x0F;
      consec_errors[ep_idx]++;
      ESP_LOGW(TAG, "USB OUT ep 0x%02X: bus error (consecutive=%d) — continuing",
               item.ep_addr, (int)consec_errors[ep_idx]);
      if (consec_errors[ep_idx] >= 5) {
        ESP_LOGE(TAG, "USB OUT ep 0x%02X: %d consecutive bus errors — stuck, disconnecting",
                 item.ep_addr, (int)consec_errors[ep_idx]);
        g_force_disconnect = true;
      }
    }


    g_bulk_out_busy = false;  // Transfer done, safe for control URBs

    // Log progress every 2 seconds
    uint32_t now = millis();
    if (g_job_active && (now - last_progress) >= 2000) {
      last_progress = now;
      uint32_t elapsed_s = (now - g_job_start_time) / 1000;
      uint32_t rate = elapsed_s > 0 ? (g_job_bytes_out / elapsed_s) : 0;
      ESP_LOGI(TAG, "Print progress: %lu bytes sent (%lu transfers, %lu B/s, %lus)",
               (unsigned long)g_job_bytes_out, (unsigned long)g_job_transfers_out,
               (unsigned long)rate, (unsigned long)elapsed_s);
    }
  }

  vTaskDelete(NULL);
}


// USB transfer completion callback (called from USB Host task context, not ISR)
// Sentinel context value: transfer was orphaned (timed-out; host moved on).
// The callback must FREE it rather than signaling — the buffer is still live.
static constexpr uint32_t kOrphanedTransferSeq = 0xFFFFFFFFu;

static void usb_transfer_callback(usb_transfer_t *transfer) {
  uint32_t seq = (uint32_t)(uintptr_t)transfer->context;

  // Orphaned transfer: timed out, host already retried. Just free the buffer
  // to prevent the use-after-free that happens when we free before callback.
  if (seq == kOrphanedTransferSeq) {
    ESP_LOGD("usbip", "Orphaned transfer freed (ep=0x%02X status=%d actual=%d)",
             transfer->bEndpointAddress, transfer->status, transfer->actual_num_bytes);
    pool_release(transfer);
    return;
  }

  ESP_LOGD("usbip", "Transfer callback: seq=%lu status=%d actual=%d ep=0x%02X",
           (unsigned long)seq, transfer->status, transfer->actual_num_bytes, transfer->bEndpointAddress);

  // Route to semaphore for synchronous wait_for_transfer() (control transfers)
  if (seq == transfer_seq_expected) {
    transfer_status = transfer->status;
    transfer_actual_bytes = transfer->actual_num_bytes;
    transfer_seq_completed = seq;
    transfer_completed = true;
    if (transfer_done_sem) {
      xSemaphoreGive(transfer_done_sem);
    }
  } else {
    ESP_LOGD("usbip", "Ignoring stale callback: expected seq=%lu got seq=%lu",
             (unsigned long)transfer_seq_expected, (unsigned long)seq);
  }
}

// Async Bulk IN callback — called from USB daemon task context (stack ~4KB).
// MUST be minimal: no malloc, no ESP_LOG, no memcpy.
// Ownership of the transfer passes to s_urb_response_queue on success.
// The drain function (TCP task, large stack) does logging and sends the data.
static void usb_async_in_callback(usb_transfer_t *transfer) {
  // Atomically claim the entry: swap context to nullptr.
  // If UNLINK handler already cleared it, we get nullptr — bail out.
  // If we win, we own the entry exclusively.
  PendingInEntry *entry = (PendingInEntry*)__atomic_exchange_n(
      (void **)&transfer->context, nullptr, __ATOMIC_ACQ_REL);

  if (!entry) {
    // Transfer was UNLINK'd (or double-freed) — return to pool.
    pool_release(transfer);
    return;
  }

  UrbResponse resp;
  resp.seqnum   = entry->seqnum;
  resp.transfer = nullptr;
  resp.data_len = 0;

  if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
    int actual = transfer->actual_num_bytes;
    if (actual > (int)entry->max_len) actual = (int)entry->max_len;
    resp.status   = 0;
    resp.transfer = transfer;            // pass ownership to drain
    resp.data_len = (uint32_t)actual;
  } else {
    resp.status = -32;  // -EPIPE
    pool_release(transfer);    // error path: return to pool
  }

  entry->active = false;


  if (s_urb_response_queue) {
    if (xQueueSend(s_urb_response_queue, &resp, 0) != pdTRUE) {
      if (resp.transfer) pool_release(resp.transfer);
    }
  } else {
    if (resp.transfer) pool_release(resp.transfer);
  }
}





// Prepare a transfer with a unique sequence number
static uint32_t prepare_transfer(usb_transfer_t *transfer) {
  uint32_t seq = transfer_seq_counter++;
  if (transfer_seq_counter == kOrphanedTransferSeq) transfer_seq_counter = 1;  // skip sentinel
  transfer->context = (void *)(uintptr_t)seq;
  transfer_seq_expected = seq;
  transfer_completed = false;
  transfer_status = USB_TRANSFER_STATUS_ERROR;
  transfer_actual_bytes = 0;
  if (transfer_done_sem) {
    xSemaphoreTake(transfer_done_sem, 0);  // Clear any pending signals
  }
  return seq;
}

// Wait for transfer completion - actively pump USB events while waiting.
// Both usb_host_lib_handle_events() and usb_host_client_handle_events() must
// be called inline: lib events dequeue completed URBs from the HCD pipe,
// client events deliver them to our usb_transfer_callback.
// NOTE: The daemon task also calls these functions. While ESP-IDF docs say
// the USB host library is not thread-safe, this concurrent approach has been
// proven stable in production and is required for printing to work correctly.
static bool wait_for_transfer(uint32_t timeout_ms, bool dump_hw_state = false) {
  uint32_t start = millis();
  while (!transfer_completed && (millis() - start) < timeout_ms) {
    uint32_t event_flags;
    usb_host_lib_handle_events(1, &event_flags);
    if (usb_client_hdl) {
      usb_host_client_handle_events(usb_client_hdl, 1);
    }
    esp_task_wdt_reset();
  }
  if (!transfer_completed) {
    ESP_LOGW("usbip", "Wait timeout %lums: completed=%d",
             (unsigned long)timeout_ms, transfer_completed);
  }
  return transfer_completed;
}

// USB Host event callback - called from usb_host_client_handle_events context
// IMPORTANT: Do not block or do heavy work here - just set flags for daemon task
static void usb_host_client_event_callback(const usb_host_client_event_msg_t *event_msg, void *arg) {
  switch (event_msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
      ESP_LOGD(TAG, "USB_HOST_CLIENT_EVENT_NEW_DEV: address=%d", event_msg->new_dev.address);
      pending_dev_addr = event_msg->new_dev.address;
      pending_dev_connect = true;
      break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
      ESP_LOGD(TAG, "USB_HOST_CLIENT_EVENT_DEV_GONE");
      // Set BEFORE pending_dev_disconnect so TCP task stops calling endpoint
      // halt/flush/clear immediately. Pipes become INVALID when on_device_disconnected
      // calls usb_host_device_close, so we must clear the flag as early as possible.
      g_usb_pipes_active    = false;
      pending_dev_disconnect = true;
      break;
    default:
      ESP_LOGW(TAG, "Unknown USB client event: %d", event_msg->event);
      break;
  }
  if (usb_event_sem) {
    xSemaphoreGive(usb_event_sem);
  }
}

USBIPComponent::USBIPComponent() {
  g_usbip_component = this;
}

USBIPComponent::~USBIPComponent() {
  // Stop USB daemon task first
  if (usb_daemon_task_hdl) {
    usb_daemon_running = false;
    vTaskDelay(pdMS_TO_TICKS(100));  // Give task time to exit
    usb_daemon_task_hdl = nullptr;
  }

  if (this->client_fd_ >= 0) {
    close(this->client_fd_);
  }
  if (this->server_fd_ >= 0) {
    close(this->server_fd_);
  }
  if (usb_client_hdl) {
    usb_host_client_deregister(usb_client_hdl);
    usb_client_hdl = nullptr;
  }
  if (usb_event_sem) {
    vSemaphoreDelete(usb_event_sem);
    usb_event_sem = nullptr;
  }
  g_usbip_component = nullptr;
}

float USBIPComponent::get_setup_priority() const {
  return setup_priority::AFTER_WIFI;
}

void USBIPComponent::setup() {
  // Report where the main loop was stuck before a watchdog reset
  if (s_rtc_stall_magic == 0x5747A11u) {
    ESP_LOGE("stall", "PREVIOUS BOOT: main loop was stuck %lu ms at usbip_component.cpp:%lu",
             (unsigned long)s_rtc_stall_ms, (unsigned long)s_rtc_stall_line);
  }
  s_rtc_stall_magic = 0;
  xTaskCreatePinnedToCore(loop_stall_monitor_task, "stallmon", 3072, nullptr, 2, nullptr, 1);
  // Log reset reason to help diagnose crashes
  esp_reset_reason_t reason = esp_reset_reason();
  const char* reason_str = "UNKNOWN";
  switch (reason) {
    case ESP_RST_POWERON:  reason_str = "POWER_ON"; break;
    case ESP_RST_SW:       reason_str = "SOFTWARE"; break;
    case ESP_RST_PANIC:    reason_str = "PANIC (crash!)"; break;
    case ESP_RST_INT_WDT:  reason_str = "INT_WDT (interrupt watchdog)"; break;
    case ESP_RST_TASK_WDT: reason_str = "TASK_WDT (task watchdog)"; break;
    case ESP_RST_WDT:      reason_str = "OTHER_WDT"; break;
    case ESP_RST_BROWNOUT: reason_str = "BROWNOUT"; break;
    case ESP_RST_DEEPSLEEP: reason_str = "DEEP_SLEEP"; break;
    default: break;
  }
  ESP_LOGW(TAG, "=== BOOT: reset reason = %s (%d) ===", reason_str, (int)reason);

  // Log resource stats on every boot
  uint32_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA);
  uint32_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
  uint32_t heap_free = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
  ESP_LOGW(TAG, "=== BOOT RESOURCES: DMA free=%lu largest=%lu heap=%lu ===",
           (unsigned long)dma_free, (unsigned long)dma_largest, (unsigned long)heap_free);

#ifdef USE_USBIP_AIRPLAY
  airplay::Manager::get().enable(this->airplay_name_);
#endif

  // Initialize queues, semaphores, USB tasks and DMA buffers.
  // MUST run in setup() so USB gets first dibs on DMA memory.
  // If deferred to loop(), WiFi grabs DMA first → scanner stall.
  this->usb_host_init_();

  // The USB host library and the TCP server start from loop() once the
  // network is up (see the deferred-init block there).
  this->usb_deferred_init_done_ = false;
}

void USBIPComponent::usb_host_init_() {

  // Create semaphore for USB events
  usb_event_sem = xSemaphoreCreateBinary();
  if (!usb_event_sem) {
    ESP_LOGE(TAG, "Failed to create USB event semaphore");
    return;
  }

  // Create semaphore for transfer completion
  transfer_done_sem = xSemaphoreCreateBinary();
  if (!transfer_done_sem) {
    ESP_LOGE(TAG, "Failed to create transfer semaphore");
    return;
  }

  // FreeRTOS pipeline: queue + semaphore + executor task

#if defined(CONFIG_SPIRAM)
  s_bulk_out_queue = xQueueCreate(24, sizeof(BulkOutItem));  // 24 × 8KB = 192KB PSRAM budget
#else
  s_bulk_out_queue = xQueueCreate(8, sizeof(BulkOutItem));   // 8 × 8KB max = 64KB. Larger avoids TCP↔OUT task ping-pong
#endif
  s_espapi_out_sem = xSemaphoreCreateBinary();
  s_espapi_in_sem = xSemaphoreCreateBinary();
  if (!s_bulk_out_queue) {
    ESP_LOGE(TAG, "Failed to create bulk OUT queue");
  }

  // Async Bulk IN pipeline resources
  s_urb_response_queue = xQueueCreate(kUrbResponseQueueDepth, sizeof(UrbResponse));
  s_pending_in_mutex   = xSemaphoreCreateMutex();
  memset(s_pending_in_table, 0, sizeof(s_pending_in_table));
  if (!s_urb_response_queue || !s_pending_in_mutex) {
    ESP_LOGE(TAG, "Failed to create async IN pipeline resources");
  } else {
    ESP_LOGI(TAG, "Async Bulk IN pipeline initialized (queue depth=%d, table=%d)",
             kUrbResponseQueueDepth, kPendingInTableSize);
  }

  // Dedicated TCP client task — Core 0, priority 8
  // Core 0: same as WiFi/lwIP for direct access to receive buffers.
  // USB DWC2 timing-sensitive work also runs here — keeping TCP close
  // avoids cross-core contention on USB/WiFi shared resources.
  s_tcp_client_sem = xSemaphoreCreateBinary();
  if (s_tcp_client_sem) {
    BaseType_t tcp_task = xTaskCreatePinnedToCore(
        tcp_client_task_fn, "tcp_client", 8192, this,
        8,  // priority 8: above ESPHome (1), below lwIP (18+)
        &s_tcp_client_task_hdl,
        0   // Core 0: same as WiFi/lwIP
    );
    if (tcp_task != pdTRUE) {
      ESP_LOGE(TAG, "Failed to create TCP client task");
    } else {
      ESP_LOGI(TAG, "TCP client task started on Core 0 (priority 8)");
    }
  }

  // USB executor task — core 1 on dual-core (S3), core 0 on single-core (S2)
#if CONFIG_FREERTOS_UNICORE
  const BaseType_t usb_out_core = 0;
#else
  const BaseType_t usb_out_core = 1;
#endif
  BaseType_t task_created = xTaskCreatePinnedToCore(
      usb_bulk_out_task,
      "usb_bout",
      8192,
      nullptr,
      5,
      &s_bulk_out_task_hdl,
      usb_out_core
  );
  if (task_created != pdTRUE) {
    ESP_LOGE(TAG, "Failed to create USB bulk OUT task");
  }
  ESP_LOGI(TAG, "USB Host ready: queue pipeline active, infinite patience enabled");

}

void USBIPComponent::usb_hw_install_() {
  if (this->usb_host_initialized_) return;

  // FIFO split. The controller has a small shared FIFO (GHWCFG3.dfifodepth
  // 4-byte lines, ~200 on the S3). The default "balanced" split gives periodic
  // OUT only 128 B: too small for USB audio (a 48-96 kHz DAC uses 192-384 B
  // packets). Give periodic TX 384 B, non-periodic TX 128 B (2 bulk packets)
  // and the rest to RX.
  // GHWCFG3 reads 0 until the USB peripheral is clocked (inside usb_host_install),
  // so use the S3's documented value: 200 lines (GHWCFG3 = 0x00C804B5 on the bench).
  // Only applied when usb_audio is enabled in the YAML; otherwise the IDF
  // default split is kept, so printers and scanners behave exactly as before.
  const uint32_t fifo_depth = 200;
  uint32_t ptx = 0, nptx = 0, rx = 0;   // all zero = Kconfig default split
  if (this->usb_audio_) {
    ptx = 96; nptx = 32; rx = fifo_depth - ptx - nptx;
    g_fifo_info = (fifo_depth << 16) | 1;
    ESP_LOGI(TAG, "USB FIFO (usb_audio): depth=%lu lines -> rx=%lu nptx=%lu ptx=%lu",
             (unsigned long)fifo_depth, (unsigned long)rx, (unsigned long)nptx, (unsigned long)ptx);
  }

  // Install USB Host library
  usb_host_config_t host_config = {
      .skip_phy_setup = false,
      .root_port_unpowered = true,  // Start unpowered, power on after client is registered
      .intr_flags = ESP_INTR_FLAG_LOWMED,
      .enum_filter_cb = enum_filter_callback,  // Required when ENABLE_ENUM_FILTER_CALLBACK is set
      .fifo_settings_custom = {nptx, ptx, rx},
      .peripheral_map = 0,                     // Use default peripheral
  };

  esp_err_t err = usb_host_install(&host_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to install USB Host library: %s", esp_err_to_name(err));
    return;
  }

  ESP_LOGD(TAG, "USB Host library installed");

  // Register USB Host client
  usb_host_client_config_t client_config = {
      .is_synchronous = false,
      .max_num_event_msg = 5,
      .async = {
          .client_event_callback = usb_host_client_event_callback,
          .callback_arg = nullptr,
      },
  };

  err = usb_host_client_register(&client_config, &usb_client_hdl);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to register USB Host client: %s", esp_err_to_name(err));
    usb_host_uninstall();
    return;
  }

  // Start USB Host lib daemon task (handles lib-level events, port power)
  BaseType_t task_created = xTaskCreatePinnedToCore(
      usb_host_daemon_task,
      "usb_daemon",
      16384,
      nullptr,
      5,  // Higher priority than main loop
      &usb_daemon_task_hdl,
      0   // Pin to core 0
  );
  if (task_created != pdTRUE) {
    ESP_LOGE(TAG, "Failed to create USB daemon task");
  }

  this->usb_host_client_hdl_ = usb_client_hdl;
  this->usb_host_initialized_ = true;

  // Initialize DMA transfer pool now that USB host is installed
  if (!pool_init()) {
    ESP_LOGW(TAG, "Transfer pool init failed — falling back to runtime alloc");
  }

  // Request port power-on (daemon task will handle it after a delay)
  // This ensures enumeration happens after our client is registered
  port_power_requested = true;
  ESP_LOGI(TAG, "Hardware USB Host installed successfully");
}

void USBIPComponent::start_server_() {

  this->server_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (this->server_fd_ < 0) {
    ESP_LOGE(TAG, "Failed to create socket: %d", errno);
    return;
  }

  // Set socket options — SO_REUSEADDR allows immediate rebind after crash
  int opt = 1;
  setsockopt(this->server_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  // Set non-blocking
  int flags = fcntl(this->server_fd_, F_GETFL, 0);
  fcntl(this->server_fd_, F_SETFL, flags | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = INADDR_ANY;
  addr.sin_port = htons(this->port_);

  if (bind(this->server_fd_, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    ESP_LOGE(TAG, "Failed to bind socket: %d", errno);
    close(this->server_fd_);
    this->server_fd_ = -1;
    return;
  }

  if (listen(this->server_fd_, 1) < 0) {
    ESP_LOGE(TAG, "Failed to listen: %d", errno);
    close(this->server_fd_);
    this->server_fd_ = -1;
    return;
  }

  ESP_LOGI(TAG, "USB/IP server listening on port %d", this->port_);
}


void USBIPComponent::loop() {
  LOOP_BC();
  // ── Deferred init — wait for the network before opening port 3240 ─────────
  // Queues, tasks and DMA buffers are already set up in setup(). The USB host
  // library (and its 48 KB DMA transfer pool) is installed here, after Wi-Fi
  // has taken its own buffers; plug/unplug events are then handled by the
  // ESP-IDF host stack.
  if (!this->usb_deferred_init_done_) {
    if (network_is_up()) {
      this->usb_deferred_init_done_ = true;
      ESP_LOGI(TAG, "Network up — starting USB host and USB/IP server");
      this->usb_hw_install_();
      this->start_server_();
    }
    return;  // Don't run rest of loop until network is up
  }

  // ── USB-A port power-cycle ("replug") after a dirty session ───────────────
  // off -> wait for the device to drain -> on -> give it time to boot -> let
  // the host stack enumerate it again. Non-blocking.
  if (this->vbus_pin_ >= 0) {
    uint32_t rnow = millis();
    switch (this->port_recycle_state_) {
      case 0:
        if (g_port_recycle_req && this->client_fd_ < 0) {
          g_port_recycle_req = false;
          gpio_set_level((gpio_num_t) this->vbus_pin_, 0);
          this->port_recycle_state_ = 1;
          this->port_recycle_ms_ = rnow;
        }
        break;
      case 1:  // device has seen the unplug; now hold the root port off too
        if (rnow - this->port_recycle_ms_ > 500) {
          port_power_requested = false;
          usb_host_lib_set_root_port_power(false);
          port_powered = false;
          this->port_recycle_state_ = 2;
        }
        break;
      case 2:
        if (rnow - this->port_recycle_ms_ > 2000) {
          gpio_set_level((gpio_num_t) this->vbus_pin_, 1);
          this->port_recycle_state_ = 3;
        }
        break;
      case 3:  // device has had 1.5 s of power; enumerate
        if (rnow - this->port_recycle_ms_ > 3500) {
          port_power_requested = true;  // daemon task powers the root port back on
          this->port_recycle_state_ = 0;
          ESP_LOGI(TAG, "USB port power-cycle done - device will re-enumerate");
        }
        break;
    }
  }


#ifdef USE_USBIP_AIRPLAY
  airplay::Manager::get().loop();
#endif

  // USB executor task signals a hard error (printer disconnected mid-transfer)
  LOOP_BC();
  if (g_force_disconnect) {
    g_force_disconnect = false;
    ESP_LOGE(TAG, "USB pipeline error — disconnecting TCP client to force resync");
    this->disconnect_client_();
  }

  // Handle device discovery request from daemon task
  // IMPORTANT: usb_host_device_open() must be called from main loop, not daemon task
  // ESP-IDF 5.5.x changed internal state management which causes crashes if called from daemon
  LOOP_BC();
  if (request_device_discovery && usb_client_hdl && usb_device_hdl == nullptr) {
    request_device_discovery = false;
    ESP_LOGD(TAG, "Processing device discovery request from main loop...");

    for (uint8_t addr = 1; addr <= 10; addr++) {
      usb_device_handle_t dev_hdl = nullptr;
      esp_err_t open_err = usb_host_device_open(usb_client_hdl, addr, &dev_hdl);
      if (open_err == ESP_OK && dev_hdl != nullptr) {
        ESP_LOGD(TAG, "Opened device at address %d, handle=%p", addr, dev_hdl);
        usb_device_hdl = dev_hdl;
        pending_dev_addr = addr;
        pending_dev_connect = true;
        break;
      } else if (open_err != ESP_ERR_NOT_FOUND) {
        ESP_LOGD(TAG, "Address %d: %s", addr, esp_err_to_name(open_err));
      }
    }
  }

  // Handle pending device connect/disconnect (set by callback or discovery)
  // Process disconnect FIRST to clean up old device before opening new one
  LOOP_BC();
  if (pending_dev_disconnect) {
    pending_dev_disconnect = false;
    ESP_LOGD(TAG, "Processing device disconnect");
    this->on_device_disconnected(0);
  }
  LOOP_BC();
  if (pending_dev_connect) {
    uint8_t addr = pending_dev_addr;
    pending_dev_connect = false;
    ESP_LOGD(TAG, "Processing device connect for address %d", addr);
    this->on_device_connected(addr);
  }

  // Handle TCP client connections
  LOOP_BC();
  if (this->server_fd_ >= 0) {
    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);
    int new_client = accept(this->server_fd_, (struct sockaddr *)&client_addr, &client_len);
    if (new_client >= 0) {
      if (this->client_fd_ >= 0) {
        if (this->client_state_ == CLIENT_STATE_ATTACHED) {
          // Device is in use. Normally reject the newcomer, but a PC whose vhci dropped
          // its socket without a FIN (detach, app restart, Wi-Fi blip) would otherwise be
          // locked out for the full 90 s keepalive. So peek at what the newcomer asks for:
          //  - OP_REQ_IMPORT from the SAME IP as the attached session, or any IMPORT while
          //    the old socket is provably dead  -> preempt the stale session now.
          //  - anything else (a bare TCP reachability check that sends nothing and closes,
          //    DEVLIST polls, another PC while the session is alive) -> reject as before.
          // Same-IP alone must NOT preempt: a client app may probe from the same IP.
          bool preempt = false;
          struct sockaddr_in old_peer;
          socklen_t opl = sizeof(old_peer);
          bool same_ip = getpeername(this->client_fd_, (struct sockaddr *) &old_peer, &opl) == 0 &&
                         old_peer.sin_addr.s_addr == client_addr.sin_addr.s_addr;
          char probe;
          int pn = recv(this->client_fd_, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
          bool old_dead = pn == 0 || (pn < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
          uint32_t now_ms = millis();
          uint32_t last_act = this->last_out_ms_.load(std::memory_order_relaxed);
          // Idle takeover only for printer-only devices (class 0x07). Idle is
          // judged from bulk traffic, so a keyboard/mouse/gamepad (interrupt
          // endpoints) would always look idle, and yanking a flash drive that
          // is merely quiet could corrupt its filesystem.
          bool printer_only = this->usb_device_.num_interfaces > 0;
          for (uint8_t k = 0; k < this->usb_device_.num_interfaces && k < 8; k++) {
            if (this->usb_device_.interfaces[k].interface_class != 0x07) printer_only = false;
          }
          bool old_idle = printer_only &&
                          (now_ms - this->client_attached_ms_) >= 5000 &&
                          (last_act == 0 || (now_ms - last_act) >= 5000);
          if (same_ip || old_dead || old_idle) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(new_client, &rf);
            struct timeval tv = {0, 250000};  // IMPORT follows connect immediately; a ping FINs at once
            uint8_t hdr[4];
            if (select(new_client + 1, &rf, nullptr, nullptr, &tv) > 0 &&
                recv(new_client, hdr, sizeof(hdr), MSG_PEEK | MSG_DONTWAIT) == (int) sizeof(hdr)) {
              uint16_t code = (uint16_t) ((hdr[2] << 8) | hdr[3]);
              preempt = code == OP_REQ_IMPORT;
            }
          }
          if (!preempt) {
            ESP_LOGW(TAG, "New client rejected — device already attached to active session");
            close(new_client);
            goto accept_done;
          }
          ESP_LOGW(TAG, "Attach request from %s — preempting session (same_ip=%d old_dead=%d old_idle=%d)",
                   same_ip ? "same PC" : "new PC", same_ip, old_dead, old_idle);
        }
        // Previous session was idle (connected but never attached) — safe to replace
        ESP_LOGW(TAG, "New client connecting — replacing idle stale connection");
        this->disconnect_client_();
      }

      ESP_LOGI(TAG, "New USB/IP client connected");
      this->client_fd_ = new_client;
      this->client_state_ = CLIENT_STATE_IDLE;

      int opt = 1;
      setsockopt(this->client_fd_, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
      int rcvbuf = 131072;  // 128KB: pipeline=8 needs >66KB (8×8240), old 64KB caused TCP stall
      setsockopt(this->client_fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
      // Increase TCP send buffer: during scan streams, USB reads at ~1.3 MB/s
      // but WiFi pushes at ~200-300 KB/s. 64KB absorbs burst backpressure,
      // preventing write_bytes_() from blocking on WiFi micro-stalls.
      int sndbuf = 65536;
      setsockopt(this->client_fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
      esp_wifi_set_ps(WIFI_PS_NONE);
      setsockopt(this->client_fd_, SOL_SOCKET, SO_KEEPALIVE, &opt, sizeof(opt));
      // Generous keepalive: 30s idle + 6×10s = 90s before RST.
      // ESP32-S3 WiFi RX can blackout for 10-15s during USB DWC2 bus contention.
      // Previous values (5+3×2=11s) killed healthy connections mid-scan.
      int idle = 30, interval = 10, count = 6;
      setsockopt(this->client_fd_, IPPROTO_TCP, TCP_KEEPIDLE,   &idle,     sizeof(idle));
      setsockopt(this->client_fd_, IPPROTO_TCP, TCP_KEEPINTVL,  &interval, sizeof(interval));
      setsockopt(this->client_fd_, IPPROTO_TCP, TCP_KEEPCNT,    &count,    sizeof(count));

      int flags = fcntl(this->client_fd_, F_GETFL, 0);
      fcntl(this->client_fd_, F_SETFL, flags | O_NONBLOCK);

      // Hand off to the dedicated TCP task — it uses select() for <1ms wakeup
      if (s_tcp_client_sem) xSemaphoreGive(s_tcp_client_sem);
    }
    accept_done:;
    // handle_client_() is now owned by tcp_client_task_fn, NOT called here
  }

  // ── Health Monitor ─────────────────────────────────────────────────────────
  // Non-blocking, runs every 10s in the main loop task. Logs DMA heap trends,
  // task heartbeat status, WiFi RSSI, and stack high-water marks.
  LOOP_BC();
  {
    static uint32_t last_health_ms = 0;
    static size_t   prev_dma_free = 0;
    static uint32_t prev_hb_tcp    = 0;
    static uint32_t prev_hb_daemon = 0;
    static uint32_t prev_hb_bout   = 0;
    uint32_t now = millis();
    if (now - last_health_ms >= 10000) {
      last_health_ms = now;

      size_t dma_free    = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      size_t heap_free   = heap_caps_get_free_size(MALLOC_CAP_8BIT);
      size_t dma_min     = heap_caps_get_minimum_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

      // Pool usage: count how many slots are available
      int pool_avail = s_pool_initialized ? uxQueueMessagesWaiting(s_transfer_pool) : -1;

      // Pending async IN count
      int pending_in = 0;
      if (s_pending_in_mutex) {
        xSemaphoreTake(s_pending_in_mutex, portMAX_DELAY);
        for (int i = 0; i < kPendingInTableSize; i++) {
          if (s_pending_in_table[i].active) pending_in++;
        }
        xSemaphoreGive(s_pending_in_mutex);
      }

      // Delta from last check
      int delta = (int)dma_free - (int)prev_dma_free;
      prev_dma_free = dma_free;

      // WiFi RSSI — key diagnostic for TCP write timeouts
      int8_t rssi = 0;
      wifi_ap_record_t ap_info;
      if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
      }

      // Task heartbeat check — detect stuck tasks
      uint32_t hb_tcp    = g_heartbeat_tcp_client;
      uint32_t hb_daemon = g_heartbeat_usb_daemon;
      uint32_t hb_bout   = g_heartbeat_usb_bout;
      bool tcp_alive    = (hb_tcp    != prev_hb_tcp)    || (this->client_fd_ < 0);  // idle = OK
      bool daemon_alive = (hb_daemon != prev_hb_daemon);
      bool bout_alive   = (hb_bout   != prev_hb_bout)   || !g_job_active;           // idle = OK
      prev_hb_tcp    = hb_tcp;
      prev_hb_daemon = hb_daemon;
      prev_hb_bout   = hb_bout;

      // Task stack high-water marks (bytes remaining before overflow)
      UBaseType_t stk_tcp    = s_tcp_client_task_hdl ? uxTaskGetStackHighWaterMark(s_tcp_client_task_hdl) * 4 : 0;
      UBaseType_t stk_daemon = usb_daemon_task_hdl   ? uxTaskGetStackHighWaterMark(usb_daemon_task_hdl) * 4   : 0;
      UBaseType_t stk_bout   = s_bulk_out_task_hdl   ? uxTaskGetStackHighWaterMark(s_bulk_out_task_hdl) * 4   : 0;
      TaskHandle_t httpd_hdl = xTaskGetHandle("httpd");          // ESP-IDF web server task (ESPHome web_server)
      UBaseType_t stk_httpd  = httpd_hdl ? uxTaskGetStackHighWaterMark(httpd_hdl) * 4 : 0;

      // Build task status string
      const char *tcp_status    = tcp_alive    ? "ok" : "STUCK";
      const char *daemon_status = daemon_alive ? "ok" : "STUCK";
      const char *bout_status   = bout_alive   ? "ok" : "idle";

      // Choose log level based on DMA health
      if (dma_free < 16384) {
        ESP_LOGE(TAG, "[HEALTH] CRITICAL DMA=%u (min=%u lrg=%u) heap=%u pool=%d/%d pend=%d Δ=%+d",
                 (unsigned)dma_free, (unsigned)dma_min, (unsigned)dma_largest,
                 (unsigned)heap_free, pool_avail, kPoolSize, pending_in, delta);
      } else if (dma_free < 32768) {
        ESP_LOGW(TAG, "[HEALTH] LOW DMA=%u (min=%u lrg=%u) heap=%u pool=%d/%d pend=%d Δ=%+d",
                 (unsigned)dma_free, (unsigned)dma_min, (unsigned)dma_largest,
                 (unsigned)heap_free, pool_avail, kPoolSize, pending_in, delta);
      } else {
        ESP_LOGI(TAG, "[HEALTH] DMA=%u (min=%u lrg=%u) heap=%u pool=%d/%d pend=%d Δ=%+d",
                 (unsigned)dma_free, (unsigned)dma_min, (unsigned)dma_largest,
                 (unsigned)heap_free, pool_avail, kPoolSize, pending_in, delta);
      }
      // Always log task health + WiFi on a separate line for clarity
      if (!tcp_alive || !daemon_alive) {
        ESP_LOGE(TAG, "[HEALTH] RSSI=%ddBm tasks: tcp=%s daemon=%s bout=%s stk: tcp=%u daemon=%u bout=%u httpd=%u",
                 (int)rssi, tcp_status, daemon_status, bout_status,
                 (unsigned)stk_tcp, (unsigned)stk_daemon, (unsigned)stk_bout, (unsigned)stk_httpd);
      } else {
        ESP_LOGI(TAG, "[HEALTH] last reset reason=%d (4=panic 5=int_wdt 6=task_wdt 7=wdt 9=brownout) usb fifo rx=%lu", (int)esp_reset_reason(), (unsigned long)REG_READ(0x60080024));
        ESP_LOGI(TAG, "[HEALTH] RSSI=%ddBm tasks: tcp=%s daemon=%s bout=%s stk: tcp=%u daemon=%u bout=%u httpd=%u",
                 (int)rssi, tcp_status, daemon_status, bout_status,
                 (unsigned)stk_tcp, (unsigned)stk_daemon, (unsigned)stk_bout, (unsigned)stk_httpd);
      }
    }
  }
  LOOP_BC();
}

void USBIPComponent::on_device_connected(uint8_t dev_addr) {
  ESP_LOGD(TAG, "on_device_connected: addr=%d, usb_device_hdl=%p", dev_addr, usb_device_hdl);

  // Open the device if not already open
  if (usb_device_hdl == nullptr) {
    esp_err_t err = usb_host_device_open(usb_client_hdl, dev_addr, &usb_device_hdl);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to open USB device: %s", esp_err_to_name(err));
      return;
    }
    ESP_LOGD(TAG, "Device opened, handle=%p", usb_device_hdl);
  }

  this->usb_device_.connected = true;
  this->usb_device_.dev_addr = dev_addr;

  // Enumerate the device
  if (!this->enumerate_device_(dev_addr)) {
    ESP_LOGW(TAG, "Failed to enumerate device");
    return;
  }

#ifdef USE_USBIP_AIRPRINT
  airprint::Service::get().device_added(usb_client_hdl, usb_device_hdl, this->usb_device_);
#endif
#ifdef USE_USBIP_AIRPLAY
  airplay::Manager::get().device_added(usb_client_hdl, usb_device_hdl, this->usb_device_.config_descriptor.data(),
                                       this->usb_device_.config_descriptor.size());
#endif
  this->usb_device_.enumerated = true;
  ESP_LOGI(TAG, "Device enumerated: VID=%04X PID=%04X Class=%02X",
           this->usb_device_.vid, this->usb_device_.pid, this->usb_device_.device_class);


  // Initialize printer device if it's a printer class
  this->init_printer_device_();
}

void USBIPComponent::on_device_disconnected(uint8_t dev_addr) {
  ESP_LOGI(TAG, "USB device disconnected");
#ifdef USE_USBIP_AIRPRINT
  airprint::Service::get().device_removed();
#endif
#ifdef USE_USBIP_AIRPLAY
  airplay::Manager::get().device_removed();   // stops AirPlay before the device handle closes
#endif
  iso_free_all();   // idle audio transfers; in-flight ones come back via the queue

  // Flush pipeline queue before closing device to avoid use-after-free
  if (s_bulk_out_queue) {
    BulkOutItem item;
    while (xQueueReceive(s_bulk_out_queue, &item, 0) == pdTRUE) {
      if (item.data) free(item.data);
    }
  }
  g_job_active = false;

  if (usb_device_hdl) {
    // Mark pipes inactive BEFORE releasing interfaces/device so no other task
    // can call safe_ep_halt on pipes that are about to become INVALID.
    g_usb_pipes_active = false;
    // Release all claimed interfaces
    for (uint8_t i = 0; i < this->usb_device_.num_interfaces && i < 8; i++) {
      uint8_t iface_num = this->usb_device_.interfaces[i].interface_number;
      usb_host_interface_release(usb_client_hdl, usb_device_hdl, iface_num);
    }
    usb_host_device_close(usb_client_hdl, usb_device_hdl);
    usb_device_hdl = nullptr;
  }

  // Reset printer/interface state
  printer_initialized = false;
  printer_interface_num = -1;
  interface_selected = false;
  // Clear discovered endpoints — will be re-populated on next device connect
  g_device_bulk_out_ep = 0;
  g_device_bulk_in_ep  = 0;

  this->usb_device_.connected = false;
  this->usb_device_.enumerated = false;
  this->usb_device_.dev_addr = 0;
  this->usb_device_.device_descriptor.clear();
  this->usb_device_.config_descriptor.clear();
  this->usb_device_.num_interfaces = 0;
  this->usb_device_.num_endpoints = 0;


  // Close TCP connection so the Linux USB/IP client detects the disconnect
  if (this->client_state_ == CLIENT_STATE_ATTACHED) {
    this->disconnect_client_();
  }
}

bool USBIPComponent::enumerate_device_(uint8_t dev_addr) {
  if (!usb_device_hdl) {
    return false;
  }

  // Feed watchdog before potentially long operations
  esp_task_wdt_reset();

  // Give USB stack time to fully initialize device after open
  // ESP-IDF 5.5.x requires more settling time
  vTaskDelay(pdMS_TO_TICKS(100));
  esp_task_wdt_reset();

  // Get device descriptor
  const usb_device_desc_t *dev_desc;
  esp_err_t err = usb_host_get_device_descriptor(usb_device_hdl, &dev_desc);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to get device descriptor: %s", esp_err_to_name(err));
    return false;
  }

  esp_task_wdt_reset();

  // Store device info
  this->usb_device_.vid = dev_desc->idVendor;
  this->usb_device_.pid = dev_desc->idProduct;
  this->usb_device_.bcd_device = dev_desc->bcdDevice;
  this->usb_device_.device_class = dev_desc->bDeviceClass;
  this->usb_device_.device_subclass = dev_desc->bDeviceSubClass;
  this->usb_device_.device_protocol = dev_desc->bDeviceProtocol;
  this->usb_device_.max_packet_size0 = dev_desc->bMaxPacketSize0;
  this->usb_device_.num_configurations = dev_desc->bNumConfigurations;

  // Store raw device descriptor
  this->usb_device_.device_descriptor.assign(
      reinterpret_cast<const uint8_t *>(dev_desc),
      reinterpret_cast<const uint8_t *>(dev_desc) + sizeof(usb_device_desc_t));

  ESP_LOGD(TAG, "Device: VID=%04X PID=%04X Class=%02X",
           this->usb_device_.vid, this->usb_device_.pid, this->usb_device_.device_class);

  // Allow USB events to be processed before getting config descriptor
  vTaskDelay(pdMS_TO_TICKS(50));
  esp_task_wdt_reset();

  // Get configuration descriptor
  // In ESP-IDF 5.4.0+, multiconfiguration support was added
  // usb_host_get_active_config_descriptor() may return nullptr if no config is active yet
  const usb_config_desc_t *config_desc = nullptr;
  err = usb_host_get_active_config_descriptor(usb_device_hdl, &config_desc);

  if (err == ESP_OK && config_desc == nullptr) {
    // No active configuration yet - try to get config descriptor by configuration value
    // Most devices use bConfigurationValue = 1 for first configuration
    ESP_LOGW(TAG, "No active config, trying to get config descriptor for config value 1");
    err = usb_host_get_config_desc(usb_client_hdl, usb_device_hdl, 1, &config_desc);
  }

  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to get config descriptor: %s", esp_err_to_name(err));
    return false;
  }

  if (config_desc == nullptr) {
    ESP_LOGE(TAG, "Config descriptor is NULL even after fallback");
    return false;
  }

  esp_task_wdt_reset();

  // Validate config descriptor
  uint16_t total_length = config_desc->wTotalLength;
  if (total_length < sizeof(usb_config_desc_t) || total_length > 4096) {
    ESP_LOGE(TAG, "Invalid config descriptor length: %d", total_length);
    return false;
  }

  // Store raw config descriptor
  this->usb_device_.config_descriptor.assign(
      reinterpret_cast<const uint8_t *>(config_desc),
      reinterpret_cast<const uint8_t *>(config_desc) + total_length);

  this->usb_device_.num_interfaces = config_desc->bNumInterfaces;
  this->usb_device_.current_configuration = config_desc->bConfigurationValue;

  ESP_LOGD(TAG, "Config: %d interfaces, %d bytes",
           this->usb_device_.num_interfaces, total_length);

  esp_task_wdt_reset();

  // Parse interfaces and endpoints from config descriptor
  const uint8_t *desc_ptr = reinterpret_cast<const uint8_t *>(config_desc);
  size_t offset = config_desc->bLength;
  uint8_t interface_idx = 0;
  uint8_t endpoint_idx = 0;
  uint8_t cur_iface = 0xFF, cur_alt = 0;

  while (offset < total_length && endpoint_idx < 16) {
    uint8_t desc_len = desc_ptr[offset];
    uint8_t desc_type = desc_ptr[offset + 1];

    if (desc_len < 2) break;

    if (desc_type == USB_DESC_INTERFACE && desc_len >= 9) {
      cur_iface = desc_ptr[offset + 2];
      cur_alt = desc_ptr[offset + 3];
      // Alternate settings (audio streaming, some scanners) repeat the same
      // interface number; keep one entry per interface (alt 0) for claiming.
      if (cur_alt != 0 || interface_idx >= 8) { offset += desc_len; continue; }
      this->usb_device_.interfaces[interface_idx].interface_number = desc_ptr[offset + 2];
      this->usb_device_.interfaces[interface_idx].interface_class = desc_ptr[offset + 5];
      this->usb_device_.interfaces[interface_idx].interface_subclass = desc_ptr[offset + 6];
      this->usb_device_.interfaces[interface_idx].interface_protocol = desc_ptr[offset + 7];

      ESP_LOGD(TAG, "  Interface %d: Class=%02X SubClass=%02X Protocol=%02X",
               desc_ptr[offset + 2],
               this->usb_device_.interfaces[interface_idx].interface_class,
               this->usb_device_.interfaces[interface_idx].interface_subclass,
               this->usb_device_.interfaces[interface_idx].interface_protocol);

      interface_idx++;
    } else if (desc_type == USB_DESC_ENDPOINT && desc_len >= 7) {
      this->usb_device_.endpoints[endpoint_idx].address = desc_ptr[offset + 2];
      this->usb_device_.endpoints[endpoint_idx].attributes = desc_ptr[offset + 3];
      this->usb_device_.endpoints[endpoint_idx].max_packet_size =
          desc_ptr[offset + 4] | (desc_ptr[offset + 5] << 8);
      this->usb_device_.endpoints[endpoint_idx].interval = desc_ptr[offset + 6];
      this->usb_device_.endpoints[endpoint_idx].iface = cur_iface;
      this->usb_device_.endpoints[endpoint_idx].alt = cur_alt;

      ESP_LOGD(TAG, "  Endpoint %02X: Attr=%02X MaxPacket=%d",
               this->usb_device_.endpoints[endpoint_idx].address,
               this->usb_device_.endpoints[endpoint_idx].attributes,
               this->usb_device_.endpoints[endpoint_idx].max_packet_size);

      endpoint_idx++;
    }

    offset += desc_len;
  }

  this->usb_device_.num_endpoints = endpoint_idx;

  // Determine device speed (convert ESP-IDF speed to Linux USB/IP speed values)
  usb_device_info_t dev_info;
  err = usb_host_device_info(usb_device_hdl, &dev_info);
  if (err == ESP_OK) {
    // ESP-IDF uses: USB_SPEED_LOW=0, USB_SPEED_FULL=1
    // Linux USB/IP uses: USB_SPEED_LOW=1, USB_SPEED_FULL=2, USB_SPEED_HIGH=3
    if (dev_info.speed == 0) {  // ESP-IDF USB_SPEED_LOW
      this->usb_device_.speed = USBIP_SPEED_LOW;
    } else {  // ESP-IDF USB_SPEED_FULL or higher
      this->usb_device_.speed = USBIP_SPEED_FULL;
    }
    ESP_LOGD(TAG, "Device speed: ESP-IDF=%d -> USBIP=%lu",
             dev_info.speed, (unsigned long)this->usb_device_.speed);
  }

  esp_task_wdt_reset();

  // If device has no active configuration, we need to set it first
  // This is required in ESP-IDF 5.4.0+ when using usb_host_get_config_desc()
  const usb_config_desc_t *active_config = nullptr;
  err = usb_host_get_active_config_descriptor(usb_device_hdl, &active_config);
  if (err == ESP_OK && active_config == nullptr) {
    ESP_LOGD(TAG, "Setting configuration %d...", this->usb_device_.current_configuration);

    // Send SET_CONFIGURATION control transfer
    usb_transfer_t *ctrl_transfer;
    err = usb_host_transfer_alloc(64, 0, &ctrl_transfer);
    if (err == ESP_OK) {
      ctrl_transfer->device_handle = usb_device_hdl;
      ctrl_transfer->bEndpointAddress = 0;
      ctrl_transfer->callback = usb_transfer_callback;
      ctrl_transfer->context = nullptr;
      ctrl_transfer->num_bytes = 8;  // Just setup packet, no data stage

      // SET_CONFIGURATION setup packet
      ctrl_transfer->data_buffer[0] = 0x00;  // bmRequestType: host-to-device, standard, device
      ctrl_transfer->data_buffer[1] = 0x09;  // bRequest: SET_CONFIGURATION
      ctrl_transfer->data_buffer[2] = this->usb_device_.current_configuration;  // wValue low
      ctrl_transfer->data_buffer[3] = 0x00;  // wValue high
      ctrl_transfer->data_buffer[4] = 0x00;  // wIndex low
      ctrl_transfer->data_buffer[5] = 0x00;  // wIndex high
      ctrl_transfer->data_buffer[6] = 0x00;  // wLength low
      ctrl_transfer->data_buffer[7] = 0x00;  // wLength high

      prepare_transfer(ctrl_transfer);
      err = usb_host_transfer_submit_control(usb_client_hdl, ctrl_transfer);
      if (err == ESP_OK) {
        wait_for_transfer(1000);
        if (transfer_status == USB_TRANSFER_STATUS_COMPLETED) {
          ESP_LOGD(TAG, "Configuration set successfully");
        } else {
          ESP_LOGW(TAG, "SET_CONFIGURATION failed: status=%d", transfer_status);
        }
      } else {
        ESP_LOGW(TAG, "SET_CONFIGURATION submit failed: %s", esp_err_to_name(err));
      }
      usb_host_transfer_free(ctrl_transfer);

      // Give device and USB stack time to configure
      // Process USB events actively to update library state
      for (int wait = 0; wait < 10; wait++) {
        vTaskDelay(pdMS_TO_TICKS(50));
        uint32_t event_flags;
        usb_host_lib_handle_events(10, &event_flags);
        if (usb_client_hdl) {
          usb_host_client_handle_events(usb_client_hdl, 10);
        }
        esp_task_wdt_reset();
      }
    }
  }

  // Verify configuration is now active
  active_config = nullptr;
  err = usb_host_get_active_config_descriptor(usb_device_hdl, &active_config);
  if (active_config != nullptr) {
    ESP_LOGD(TAG, "Active configuration confirmed: %d interfaces", active_config->bNumInterfaces);
  } else {
    ESP_LOGW(TAG, "Library reports no active config (will try claiming anyway)");
  }

  // Always try to claim interfaces - we've sent SET_CONFIGURATION so the device should be ready
  // Even if the library doesn't track the active config, claiming might still work
  ESP_LOGD(TAG, "Claiming %d interfaces...", interface_idx);
  bool any_claimed = false;
  for (uint8_t i = 0; i < interface_idx && i < 8; i++) {
    uint8_t iface_num = this->usb_device_.interfaces[i].interface_number;
    err = usb_host_interface_claim(usb_client_hdl, usb_device_hdl, iface_num, 0);
    if (err == ESP_OK) {
      ESP_LOGD(TAG, "Claimed interface %d", iface_num);
      any_claimed = true;
    } else {
      ESP_LOGW(TAG, "Failed to claim interface %d: %s (0x%x)", iface_num, esp_err_to_name(err), err);
    }
    esp_task_wdt_reset();
  }

  if (!any_claimed) {
    ESP_LOGW(TAG, "No interfaces could be claimed - bulk transfers may fail");
  } else {
    // Pipes are now ACTIVE — allow halt/flush/clear from this point on.
    g_usb_pipes_active = true;

    // Reset DATA toggle to DATA0 on all bulk endpoints (both host-side pipe and
    // device-side via CLEAR_FEATURE). Without this, if the previous USB/IP session
    // ended mid-cycle the device retains its DATA toggle state (e.g. ep=0x81 at
    // DATA1) while the newly-created DWC2 pipes start at DATA0, causing a silent
    // mismatch that drops the first 02020100 response.
    // IMPORTANT: usb_host_endpoint_clear requires the pipe to be in HALTED state
    // first — calling it on an ACTIVE pipe is undefined behavior.
    ESP_LOGD(TAG, "Resetting DATA toggles on all bulk endpoints...");
    for (uint8_t i = 0; i < this->usb_device_.num_endpoints && i < 16; i++) {
      uint8_t ep   = this->usb_device_.endpoints[i].address;
      uint8_t attr = this->usb_device_.endpoints[i].attributes;
      if ((attr & 0x03) == 0x02) {  // bulk endpoint
        safe_ep_halt(usb_device_hdl, ep);   // ACTIVE → HALTED (required before clear)
        vTaskDelay(pdMS_TO_TICKS(5));        // allow pipe state to settle
        safe_ep_clear(usb_device_hdl, ep);  // CLEAR_FEATURE + HALTED → ACTIVE @ DATA0
        ESP_LOGD(TAG, "  ep=0x%02X → DATA0", ep);
      }
    }
  }

  return true;
}


void USBIPComponent::init_printer_device_() {
  // Reset state
  printer_initialized = false;
  printer_interface_num = -1;
  g_device_bulk_out_ep = 0;
  g_device_bulk_in_ep  = 0;

  // ── Discover bulk endpoints from the raw config descriptor ──────────────
  // Parse ALL interfaces to find the primary bulk OUT and bulk IN endpoints.
  // Prefer printer class (0x07) interface endpoints; fall back to any bulk
  // endpoint. This is fully vendor-agnostic — works on Epson, Canon, HP,
  // Brother, and any other USB device without hardcoded endpoint addresses.
  uint8_t preferred_out = 0, preferred_in = 0;  // from printer class interface
  uint8_t fallback_out  = 0, fallback_in  = 0;  // from any interface
  bool in_printer_iface = false;

  const auto &cfg = this->usb_device_.config_descriptor;
  if (cfg.size() >= 4) {
    size_t pos = 0;
    while (pos + 1 < cfg.size()) {
      uint8_t bLength   = cfg[pos];
      uint8_t bDescType = cfg[pos + 1];
      if (bLength < 2 || pos + bLength > cfg.size()) break;

      if (bDescType == 0x04 && bLength >= 9) {  // Interface descriptor
        uint8_t iface_class = cfg[pos + 5];
        in_printer_iface = (iface_class == USB_PRINTER_CLASS);
        if (in_printer_iface) {
          printer_interface_num = (int8_t)cfg[pos + 2];
        }
      }

      if (bDescType == 0x05 && bLength >= 7) {  // Endpoint descriptor
        uint8_t ep_addr = cfg[pos + 2];
        uint8_t ep_attr = cfg[pos + 3];
        bool is_bulk    = (ep_attr & 0x03) == 0x02;
        bool is_in      = (ep_addr & 0x80) != 0;

        if (is_bulk) {
          if (is_in) {
            if (in_printer_iface && preferred_in == 0) preferred_in = ep_addr;
            if (fallback_in == 0)                     fallback_in  = ep_addr;
          } else {
            if (in_printer_iface && preferred_out == 0) preferred_out = ep_addr;
            if (fallback_out == 0)                      fallback_out  = ep_addr;
          }
        }
      }
      pos += bLength;
    }
  }

  g_device_bulk_out_ep = preferred_out ? preferred_out : fallback_out;
  g_device_bulk_in_ep  = preferred_in  ? preferred_in  : fallback_in;

  ESP_LOGI(TAG, "Bulk endpoints discovered: OUT=0x%02X IN=0x%02X",
           g_device_bulk_out_ep, g_device_bulk_in_ep);

  if (printer_interface_num < 0) {
    // Non-printer device (HID, CDC, storage, etc.) — still register endpoints
    // so bidirectional drain logic works for any class.
    ESP_LOGI(TAG, "No USB Printer class interface found — device is class 0x%02X",
             this->usb_device_.device_class);
    // Still mark as usable for raw passthrough
    printer_initialized = (g_device_bulk_out_ep != 0);
    return;
  }

  // ========================================================================
  // IMPORTANT: Do NOT send any speculative control transfers here!
  // (See detailed comment in git history — EP0 stall on SET_INTERFACE is
  //  unrecoverable via the public ESP-IDF API).
  // The host handles all printer initialization itself via USB/IP.
  // ========================================================================

  ESP_LOGI(TAG, "Printer interface %d ready (Linux host will initialize)",
           printer_interface_num);
  printer_initialized = true;
}

void USBIPComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "USB/IP Component:");
  ESP_LOGCONFIG(TAG, "  Port: %d", this->port_);
#ifdef USE_USBIP_AIRPRINT
  ESP_LOGCONFIG(TAG, "  AirPrint: Epson ESC/P-R, A4");
#endif
#ifdef USE_USBIP_AIRPLAY
  ESP_LOGCONFIG(TAG, "  AirPlay receiver: %s", "enabled");
#endif
  ESP_LOGCONFIG(TAG, "  USB Host initialized: %s", this->usb_host_initialized_ ? "yes" : "no");
  if (this->usb_device_.connected) {
    ESP_LOGCONFIG(TAG, "  USB Device: VID=%04X PID=%04X Class=%02X",
                  this->usb_device_.vid, this->usb_device_.pid, this->usb_device_.device_class);
    ESP_LOGCONFIG(TAG, "  Device enumerated: %s", this->usb_device_.enumerated ? "yes" : "no");
    if (!this->usb_device_.device_descriptor.empty()) {
      char hex[18*3+1] = {0};
      int dlen = this->usb_device_.device_descriptor.size();
      for (int i = 0; i < dlen && i < 18; i++) sprintf(hex+i*3, "%02X ", this->usb_device_.device_descriptor[i]);
      ESP_LOGCONFIG(TAG, "  DEV_DESC[%d]: %s", dlen, hex);
    }
    if (!this->usb_device_.config_descriptor.empty()) {
      char hex[32*3+1] = {0};
      int clen = this->usb_device_.config_descriptor.size();
      for (int i = 0; i < clen && i < 32; i++) sprintf(hex+i*3, "%02X ", this->usb_device_.config_descriptor[i]);
      ESP_LOGCONFIG(TAG, "  CFG_DESC[%d]: %s", clen, hex);
    }
  } else {
    ESP_LOGCONFIG(TAG, "  USB Device: not connected");
  }
}

void USBIPComponent::handle_client_() {
  // Check if data is available
  uint8_t peek;
  int result = recv(this->client_fd_, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
  if (result == 0) {
    // Connection closed
    ESP_LOGI(TAG, "Client disconnected");
    this->disconnect_client_();
    return;
  }
  if (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
    ESP_LOGW(TAG, "Socket error: %d", errno);
    this->disconnect_client_();
    return;
  }
  if (result < 0) {
    return;  // No data available
  }

  // After IMPORT, the protocol switches to URB format (different header)
  if (this->client_state_ == CLIENT_STATE_ATTACHED) {
    // TCP BACKPRESSURE: only stop reading if queue is 100% full.
    // (was <= 1 which was too aggressive — blocked after just 3/4 slots used)
    if (s_bulk_out_queue && uxQueueSpacesAvailable(s_bulk_out_queue) == 0) {
      // Queue full: yield CPU to let bulk OUT task drain before retrying.
      // Without this delay, select() fires instantly → 100% CPU spin → TWDT reset.
      // Also drain any pending async IN responses so Windows doesn't stall.
      this->drain_urb_response_queue_();
      vTaskDelay(pdMS_TO_TICKS(5));
      return;
    }
    // BATCH DRAIN: process pending URBs with periodic yields for WiFi.
    // Without yields, the scan setup phase (20+ ESCI commands back-to-back)
    // creates seconds of continuous USB DMA + TCP TX that starves WiFi RX
    // interrupt processing. LwIP misses incoming ACKs/data, triggering
    // spurious retransmissions and eventually a keepalive RST.
    int avail;
    int batch_count = 0;
    do {
      // Drain any completed async Bulk IN responses BEFORE reading the next URB.
      // This ensures Windows receives IN responses promptly even when there's
      // a burst of pending OUT URBs in the queue.
      this->drain_urb_response_queue_();
      // Pre-flight: check queue space BEFORE reading the next URB.
      // Avoids consuming TCP payload we can't deliver (which corrupts framing).
      if (s_bulk_out_queue && uxQueueSpacesAvailable(s_bulk_out_queue) == 0) break;
      if (!this->handle_urb_()) {
        // Stream corruption or connection closed — must disconnect.
        // Without this, we'd loop forever reading zeros from a dead socket.
        this->disconnect_client_();
        return;
      }
      batch_count++;
      // Yield every 4 URBs to let WiFi/LwIP process RX frames.
      // taskYIELD only yields to same-priority tasks; vTaskDelay(1) yields
      // to ALL lower-priority tasks AND lets the WiFi RX ISR bottom-half run.
      if ((batch_count % 4) == 0) {
        vTaskDelay(pdMS_TO_TICKS(1));
      }
      // Non-blocking peek: check if another full URB header is waiting
      uint8_t peek_byte;
      avail = recv(this->client_fd_, &peek_byte, 1, MSG_PEEK | MSG_DONTWAIT);
    } while (avail > 0);
    return;
  }

  // Operation command header format: version(2) + command(2) + status(4) = 8 bytes
  USBIPHeader header;
  if (!this->read_bytes_(reinterpret_cast<uint8_t *>(&header), sizeof(header))) {
    ESP_LOGW(TAG, "Failed to read USB/IP header");
    this->disconnect_client_();
    return;
  }

  uint16_t version = ntohs_(header.version);
  uint16_t command = ntohs_(header.command);

  ESP_LOGD(TAG, "USB/IP command: version=0x%04X, command=0x%04X", version, command);

  switch (command) {
    case OP_REQ_DEVLIST:
      ESP_LOGD(TAG, "DEVLIST request");
      this->handle_devlist_request_();
      break;

    case OP_REQ_IMPORT:
      ESP_LOGD(TAG, "IMPORT request");
      this->handle_import_request_();
      break;

    default:
      ESP_LOGW(TAG, "Unknown USB/IP command: 0x%04X", command);
      break;
  }
}

bool USBIPComponent::handle_devlist_request_() {
  // Note: The status field is already part of the header we read, no additional data to read
  this->send_devlist_response_();
  return true;
}

void USBIPComponent::send_devlist_response_() {
  bool has_device = this->usb_device_.connected && this->usb_device_.enumerated;

  ESP_LOGD(TAG, "Preparing DEVLIST response: device=%s", has_device ? "yes" : "no");

  // Send header
  USBIPHeader header;
  header.version = htons_(USBIP_VERSION);
  header.command = htons_(OP_REP_DEVLIST);
  header.status = htonl_(ST_OK);

  if (!this->write_bytes_(reinterpret_cast<uint8_t *>(&header), sizeof(header))) {
    ESP_LOGE(TAG, "Failed to send DEVLIST header");
    return;
  }

  // Send device count
  uint32_t device_count = has_device ? htonl_(1) : htonl_(0);
  if (!this->write_bytes_(reinterpret_cast<uint8_t *>(&device_count), sizeof(device_count))) {
    ESP_LOGE(TAG, "Failed to send device count");
    return;
  }

  if (has_device) {
    // Send device info
    USBIPDeviceInfo dev_info;
    memset(&dev_info, 0, sizeof(dev_info));

    strncpy(dev_info.path, "/sys/devices/pci0000:00/0000:00:01.2/usb1/1-1", sizeof(dev_info.path) - 1);
    strncpy(dev_info.busid, "1-1", sizeof(dev_info.busid) - 1);
    dev_info.busnum = htonl_(1);
    dev_info.devnum = htonl_(this->usb_device_.dev_addr);
    dev_info.speed = htonl_(this->usb_device_.speed);
    dev_info.idVendor = htons_(this->usb_device_.vid);
    dev_info.idProduct = htons_(this->usb_device_.pid);
    dev_info.bcdDevice = htons_(this->usb_device_.bcd_device);
    dev_info.bDeviceClass = this->usb_device_.device_class;
    dev_info.bDeviceSubClass = this->usb_device_.device_subclass;
    dev_info.bDeviceProtocol = this->usb_device_.device_protocol;
    dev_info.bConfigurationValue = this->usb_device_.current_configuration;
    dev_info.bNumConfigurations = this->usb_device_.num_configurations;
    dev_info.bNumInterfaces = this->usb_device_.num_interfaces;

    ESP_LOGD(TAG, "Sending device: VID=%04X PID=%04X interfaces=%d",
             this->usb_device_.vid, this->usb_device_.pid, this->usb_device_.num_interfaces);

    if (!this->write_bytes_(reinterpret_cast<uint8_t *>(&dev_info), sizeof(dev_info))) {
      ESP_LOGE(TAG, "Failed to send device info");
      return;
    }

    // Send interface info for each interface
    for (uint8_t i = 0; i < this->usb_device_.num_interfaces && i < 8; i++) {
      USBIPInterfaceInfo iface_info;
      iface_info.bInterfaceClass = this->usb_device_.interfaces[i].interface_class;
      iface_info.bInterfaceSubClass = this->usb_device_.interfaces[i].interface_subclass;
      iface_info.bInterfaceProtocol = this->usb_device_.interfaces[i].interface_protocol;
      iface_info.padding = 0;

      ESP_LOGD(TAG, "  Interface %d: class=%02X", i, iface_info.bInterfaceClass);

      if (!this->write_bytes_(reinterpret_cast<uint8_t *>(&iface_info), sizeof(iface_info))) {
        ESP_LOGE(TAG, "Failed to send interface info");
        return;
      }
    }
  }

  ESP_LOGD(TAG, "Sent DEVLIST response: %d device(s)", has_device ? 1 : 0);
}

bool USBIPComponent::handle_import_request_() {
  char busid[32];
  memset(busid, 0, sizeof(busid));
  if (!this->read_bytes_(reinterpret_cast<uint8_t *>(busid), sizeof(busid))) {
    ESP_LOGE(TAG, "Failed to read busid");
    return false;
  }

  // Ensure null termination
  busid[31] = '\0';
  ESP_LOGD(TAG, "Import request for bus ID: '%s'", busid);

  bool has_device = this->usb_device_.connected && this->usb_device_.enumerated;
  bool success = has_device && (strcmp(busid, "1-1") == 0);
#ifdef USE_USBIP_AIRPRINT
  if (success && !airprint::Service::get().claim_usbip()) {
    ESP_LOGW(TAG, "AirPrint is using the printer");
    success = false;
  }
#endif

  ESP_LOGD(TAG, "Import: has_device=%d, busid_match=%d, success=%d",
           has_device, strcmp(busid, "1-1") == 0, success);

  // USB/IP has priority over AirPlay: release the speaker before the client talks to it.
#ifdef USE_USBIP_AIRPLAY
  if (success) airplay::Manager::get().usbip_attach();
#endif

  this->send_import_response_(success);

  if (success) {
    this->client_state_ = CLIENT_STATE_ATTACHED;
    this->client_attached_ms_ = millis();
    ESP_LOGI(TAG, "Device attached to client, waiting for URBs");
    g_session_dirty = false;

    // ── Flush stale DWC2 state from previous session ──────────────────────
    // When a client disconnects, disconnect_client_() halts/flushes endpoints.
    // But if the TCP task was blocked and the old session's cleanup didn't
    // complete before the new client connects, stale async IN transfers can
    // remain queued in the DWC2 hardware, blocking the pipe.
    // Belt-and-suspenders: flush all bulk endpoints again at IMPORT time.
    if (usb_device_hdl) {
      for (uint8_t i = 0; i < this->usb_device_.num_endpoints && i < 16; i++) {
        uint8_t ep_addr = this->usb_device_.endpoints[i].address;
        uint8_t ep_type = this->usb_device_.endpoints[i].attributes & 0x03;
        if (ep_type == 0x02) {  // Bulk only
          safe_ep_halt(usb_device_hdl, ep_addr);
          safe_ep_flush(usb_device_hdl, ep_addr);
          safe_ep_clear(usb_device_hdl, ep_addr);
        }
      }
      ESP_LOGD(TAG, "Flushed all bulk endpoints for clean session start");
    }
  } else {
    ESP_LOGW(TAG, "Import failed: device=%d, busid='%s'", has_device, busid);
  }

  return true;
}

void USBIPComponent::send_import_response_(bool success) {
  ESP_LOGD(TAG, "Sending IMPORT response: success=%d", success);

  USBIPHeader header;
  header.version = htons_(USBIP_VERSION);
  header.command = htons_(OP_REP_IMPORT);
  header.status = htonl_(success ? ST_OK : ST_NA);

  ESP_LOGD(TAG, "IMPORT header: version=0x%04X cmd=0x%04X status=0x%08lX",
           ntohs_(header.version), ntohs_(header.command), (unsigned long)ntohl_(header.status));

  if (!this->write_bytes_(reinterpret_cast<uint8_t *>(&header), sizeof(header))) {
    ESP_LOGE(TAG, "Failed to send IMPORT header");
    return;
  }

  if (success) {
    USBIPDeviceInfo dev_info;
    memset(&dev_info, 0, sizeof(dev_info));

    strncpy(dev_info.path, "/sys/devices/pci0000:00/0000:00:01.2/usb1/1-1", sizeof(dev_info.path) - 1);
    strncpy(dev_info.busid, "1-1", sizeof(dev_info.busid) - 1);
    dev_info.busnum = htonl_(1);
    dev_info.devnum = htonl_(this->usb_device_.dev_addr);
    dev_info.speed = htonl_(this->usb_device_.speed);
    dev_info.idVendor = htons_(this->usb_device_.vid);
    dev_info.idProduct = htons_(this->usb_device_.pid);
    dev_info.bcdDevice = htons_(this->usb_device_.bcd_device);
    dev_info.bDeviceClass = this->usb_device_.device_class;
    dev_info.bDeviceSubClass = this->usb_device_.device_subclass;
    dev_info.bDeviceProtocol = this->usb_device_.device_protocol;
    dev_info.bConfigurationValue = this->usb_device_.current_configuration;
    dev_info.bNumConfigurations = this->usb_device_.num_configurations;
    dev_info.bNumInterfaces = this->usb_device_.num_interfaces;

    ESP_LOGD(TAG, "IMPORT device: VID=%04X PID=%04X speed=%lu devnum=%d config=%d interfaces=%d",
             this->usb_device_.vid, this->usb_device_.pid,
             (unsigned long)this->usb_device_.speed, this->usb_device_.dev_addr,
             this->usb_device_.current_configuration, this->usb_device_.num_interfaces);
    ESP_LOGD(TAG, "IMPORT device info size: %zu bytes", sizeof(dev_info));

    if (!this->write_bytes_(reinterpret_cast<uint8_t *>(&dev_info), sizeof(dev_info))) {
      ESP_LOGE(TAG, "Failed to send IMPORT device info");
      return;
    }

    ESP_LOGD(TAG, "IMPORT response sent (%zu + %zu bytes)",
             sizeof(header), sizeof(dev_info));
  } else {
    ESP_LOGD(TAG, "IMPORT response sent (failure)");
  }
}

bool USBIPComponent::handle_urb_() {
  // URB header format (48 bytes total):
  // command(4) + seqnum(4) + devid(4) + direction(4) + ep(4) +
  // transfer_flags(4) + transfer_buffer_length(4) + start_frame(4) +
  // number_of_packets(4) + interval(4) + setup[8]
  uint8_t header[48];
  if (!this->read_bytes_(header, sizeof(header))) {
    ESP_LOGW(TAG, "Failed to read URB header");
    return false;
  }

  uint32_t command = ntohl_(*reinterpret_cast<uint32_t *>(&header[0]));
  uint32_t seqnum = ntohl_(*reinterpret_cast<uint32_t *>(&header[4]));
  uint32_t devid = ntohl_(*reinterpret_cast<uint32_t *>(&header[8]));
  uint32_t direction = ntohl_(*reinterpret_cast<uint32_t *>(&header[12]));
  uint32_t ep = ntohl_(*reinterpret_cast<uint32_t *>(&header[16]));
  uint32_t transfer_flags = ntohl_(*reinterpret_cast<uint32_t *>(&header[20]));
  uint32_t transfer_buffer_length = ntohl_(*reinterpret_cast<uint32_t *>(&header[24]));
  uint32_t number_of_packets = ntohl_(*reinterpret_cast<uint32_t *>(&header[32]));
  uint8_t *setup = &header[40];

  const char *dir_str = direction ? "IN" : "OUT";
  const char *ep_type = (ep == 0) ? "ctrl" : "bulk";
  // Per-URB debug log: suppress during active print jobs to cut ~100 ESP_LOG calls/sec
  if (!g_job_active) {
    ESP_LOGD(TAG, "URB: seq=%lu ep%lu %s %s len=%lu",
             (unsigned long)seqnum, (unsigned long)ep, ep_type, dir_str,
             (unsigned long)transfer_buffer_length);
  }

  // Handle UNLINK command
  if (command == USBIP_CMD_UNLINK) {
    // The target seqnum to unlink is at offset 20 in the header.
    uint32_t target_seqnum = ntohl_(*reinterpret_cast<uint32_t*>(&header[20]));
    ESP_LOGW(TAG, ">>> UNLINK request for seqnum %lu (unlinking %lu) <<<",
             (unsigned long)seqnum, (unsigned long)target_seqnum);

    // If there's an in-flight async Bulk IN transfer for this seqnum, orphan it.
    // The callback will see context=nullptr and just free the transfer. We send
    // the UNLINK response immediately — no need to wait for the callback.
    // Track if we successfully claimed an active transfer for forced cancellation.
    // Isochronous (audio) URB still in flight? It can't be cancelled on its own
    // (it finishes within a few ms), so mark it: no RET_SUBMIT will follow, and
    // answer the UNLINK as "cancelled" right away. Linux treats a RET_SUBMIT
    // arriving after RET_UNLINK as a protocol error and drops the connection.
    this->drain_iso_queue_();
    for (int i = 0; i < kIsoLiveMax; i++) {
      if (s_iso_live[i] && s_iso_live[i]->seqnum == target_seqnum && !s_iso_live[i]->unlinked && !s_iso_live[i]->acked) {
        s_iso_live[i]->unlinked = true;
        USBIPRetUnlink r;
        memset(&r, 0, sizeof(r));
        r.command = htonl_(USBIP_RET_UNLINK);
        r.seqnum = htonl_(seqnum);
        r.status = htonl_((uint32_t)-104);   // -ECONNRESET: cancelled
        this->write_bytes_(reinterpret_cast<uint8_t *>(&r), sizeof(r));
        return true;
      }
    }

    uint8_t cancel_ep = 0;
    if (s_pending_in_mutex) xSemaphoreTake(s_pending_in_mutex, portMAX_DELAY);
    for (int i = 0; i < kPendingInTableSize; i++) {
      if (s_pending_in_table[i].active &&
          s_pending_in_table[i].seqnum == target_seqnum) {
        // Atomically claim the entry: swap context to nullptr.
        // If callback already ran (and cleared context), we get nullptr — the
        // callback won the race and already sent a RET_SUBMIT. UNLINK response
        // is still sent below (Windows needs it to free the URB slot).
        PendingInEntry *claimed = (PendingInEntry*)__atomic_exchange_n(
            (void **)&s_pending_in_table[i].transfer->context,
            nullptr, __ATOMIC_ACQ_REL);
        if (claimed) {
          // We claimed it: callback will see nullptr and just free the transfer.
          // We MUST also evict the transfer from the DWC2 hardware queue.
          // Without this, the orphaned transfer stays alive in the DWC2 ep=0x81
          // channel, blocking all subsequent IN transfers. The printer only
          // produces ~one auto-response every 2 minutes in idle state, so the
          // orphan consumes it and forces every real IN to wait another 2 min.
          cancel_ep = s_pending_in_table[i].ep_addr;
          s_pending_in_table[i].active = false;
          ESP_LOGD(TAG, "UNLINK: cancelling active async IN seqnum %lu ep=0x%02X from DWC2",
                   (unsigned long)target_seqnum, cancel_ep);
        } else {
          // Callback already ran: RET_SUBMIT was already sent. Just clear table.
          s_pending_in_table[i].active = false;
          ESP_LOGV(TAG, "UNLINK: async IN seqnum %lu already completed by callback",
                   (unsigned long)target_seqnum);
        }
        break;
      }
    }
    if (s_pending_in_mutex) xSemaphoreGive(s_pending_in_mutex);

    // Forcibly evict the orphaned transfer from the DWC2 ep queue.
    // halt: stops the DWC2 channel (host-side, no USB transaction).
    // flush: cancels the queued transfer — fires CANCELLED callback in USB daemon
    //        which calls usb_host_transfer_free (context already nullptr, no-op).
    // clear: returns pipe to ACTIVE so the next IN can be submitted immediately.
    //        Also sends CLEAR_FEATURE to the device, resetting its ep toggle to
    //        DATA0 — acceptable since the abandoned cycle was incomplete anyway.
    if (cancel_ep && g_usb_pipes_active && usb_device_hdl) {
      safe_ep_halt(usb_device_hdl, cancel_ep);
      safe_ep_flush(usb_device_hdl, cancel_ep);
      vTaskDelay(pdMS_TO_TICKS(20));   // give USB daemon time to fire CANCELLED cb
      safe_ep_clear(usb_device_hdl, cancel_ep);
      ESP_LOGD(TAG, "UNLINK: ep=0x%02X halted+flushed+cleared — DWC2 queue drained", cancel_ep);
    }


    // If cancel_ep == 0, the callback already ran (claimed == nullptr) OR no
    // matching async entry existed. Either way: drain the response queue NOW so
    // any pending RET_SUBMIT (e.g. the 31-byte trailing read) arrives at Windows
    // BEFORE our RET_UNLINK. Reversed order causes Windows to discard the data.
    if (cancel_ep == 0) {
      this->drain_urb_response_queue_();
    }

    USBIPRetUnlink response;
    memset(&response, 0, sizeof(response));
    response.command = htonl_(USBIP_RET_UNLINK);
    response.seqnum = htonl_(seqnum);
    // status=0     → successfully cancelled DWC2 transfer (cancel_ep was set)
    // status=-ENOENT → transfer already completed; RET_SUBMIT already sent above
    response.status = htonl_(cancel_ep ? 0u : (uint32_t)(-2));
    this->write_bytes_(reinterpret_cast<uint8_t *>(&response), sizeof(response));

    return true;
  }

  if (command != USBIP_CMD_SUBMIT) {
    ESP_LOGW(TAG, "Unknown URB command: 0x%04lX — stream corrupt, disconnecting", (unsigned long)command);
    this->disconnect_client_();
    return false;
  }

  (void)devid;
  (void)transfer_flags;

  // Isochronous (audio/video): number_of_packets is set; bulk/interrupt send 0 or 0xFFFFFFFF.
  if (ep != 0 && number_of_packets != 0 && number_of_packets != 0xFFFFFFFFu) {
    return this->handle_iso_transfer_(seqnum, ep, direction, transfer_buffer_length, number_of_packets);
  }

  // ── LOOPBACK TEST MODE ──────────────────────────────────────────────────
  // ep=0x3F is a reserved/non-existent USB endpoint used by the throughput
  // test to measure pure WiFi→TCP→ESP32 bandwidth without involving the
  // USB hardware at all. The firmware drains the TCP payload and immediately
  // fake-ACKs, keeping the queue empty throughout the test.
  // P0: Cap TCP-supplied length before any allocation.
  // For bulk OUT and control: the host-supplied buffer is allocated in firmware
  // RAM, so a malformed 0xFFFFFFFF length would OOM/crash.
  // For bulk IN: the streaming path allocates only 4096 bytes (CHUNK_SIZE)
  // regardless of request size, so NO cap is needed and capping is HARMFUL:
  // the scanner queues the full scan line on ep 0x81; if we stop reading mid-
  // line, the scanner deadlocks ep 0x02 OUT until all IN data is consumed.
  // For bulk OUT: large URBs (e.g. Windows sends 64KB) are handled by chunked
  // reading inside handle_bulk_transfer_ — no clamping needed here.

  if (ep == 0x3F && direction == 0 && transfer_buffer_length > 0) {
    uint8_t *drain = (uint8_t *)malloc(transfer_buffer_length);
    if (!drain || !this->read_bytes_(drain, transfer_buffer_length, 10000)) {
      if (drain) free(drain);
      return false;
    }
    free(drain);
    this->send_urb_response_(seqnum, 0, nullptr, transfer_buffer_length);
    return true;
  }

  // ZERO-COPY OPTIMIZATION: For bulk OUT (ep != 0), skip the intermediate std::vector.
  if (ep != 0 && direction == 0 && transfer_buffer_length > 0) {
    return this->handle_bulk_transfer_(seqnum, ep, direction, nullptr, transfer_buffer_length);
  }

  // Control OUT transfers are small — use vector
  std::vector<uint8_t> buffer;
  if (direction == 0 && transfer_buffer_length > 0) {
    buffer.resize(transfer_buffer_length);
    if (!this->read_bytes_(buffer.data(), transfer_buffer_length, 10000)) {
      ESP_LOGW(TAG, "Failed to read transfer buffer");
      return false;
    }
  }

  if (ep == 0) {
    return this->handle_control_transfer_(seqnum, setup, transfer_buffer_length, buffer.data());
  } else {
    // Bulk IN (direction==1) path — data is nullptr, length tells us how many bytes to request
    return this->handle_bulk_transfer_(seqnum, ep, direction, buffer.data(), transfer_buffer_length);
  }
}

bool USBIPComponent::handle_control_transfer_(uint32_t seqnum, const uint8_t *setup_data,
                                               uint32_t data_length, const uint8_t *out_data) {
  uint8_t bmRequestType = setup_data[0];
  uint8_t bRequest = setup_data[1];
  uint16_t wValue = setup_data[2] | (setup_data[3] << 8);
  uint16_t wIndex = setup_data[4] | (setup_data[5] << 8);
  uint16_t wLength = setup_data[6] | (setup_data[7] << 8);

  // ========================================================================
  // CRITICAL FIX: Prevent GET_PORT_STATUS from interrupting printer mid-sweep
  //
  // Because bulk OUTs are fake-ACK'd over TCP, Linux thinks the data is
  // already printed and sends GET_PORT_STATUS to check printer health.
  // But the data is still queued! If this control transfer reaches the
  // printer while its motors are actively sweeping the carriage, the
  // printer aborts the sweep — leaving a blank ~8mm horizontal band.
  //
  // Fix: If bulk data is queued or actively transferring, return a faked
  // "Printer Ready" status (0x18) so Linux stays happy without disturbing
  // the physical print process.
  // ========================================================================
  if (s_bulk_out_queue &&
      (uxQueueMessagesWaiting(s_bulk_out_queue) > 0 || g_bulk_out_busy)) {
    if (bRequest == PRINTER_REQ_GET_PORT_STATUS && (bmRequestType & 0x60) == 0x20) {
      ESP_LOGD(TAG, "Printer busy with queued data — faking GET_PORT_STATUS to prevent sweep abort");
      uint8_t fake_status = 0x18;  // Selected=1, NotError=1, PaperOK=1
      this->send_urb_response_(seqnum, 0, &fake_status, 1);
      return true;
    }
  }

  // Human-readable control transfer logging
  const char *req_name = "UNKNOWN";
  if (!(bmRequestType & 0x60)) {
    // Standard requests
    switch (bRequest) {
      case USB_REQ_GET_STATUS: req_name = "GET_STATUS"; break;
      case USB_REQ_CLEAR_FEATURE: req_name = "CLEAR_FEATURE"; break;
      case USB_REQ_SET_FEATURE: req_name = "SET_FEATURE"; break;
      case USB_REQ_SET_ADDRESS: req_name = "SET_ADDRESS"; break;
      case USB_REQ_GET_DESCRIPTOR: {
        uint8_t dt = wValue >> 8;
        if (dt == USB_DESC_DEVICE) req_name = "GET_DESCRIPTOR(DEVICE)";
        else if (dt == USB_DESC_CONFIGURATION) req_name = "GET_DESCRIPTOR(CONFIG)";
        else if (dt == USB_DESC_STRING) req_name = "GET_DESCRIPTOR(STRING)";
        else req_name = "GET_DESCRIPTOR(OTHER)";
        break;
      }
      case USB_REQ_SET_DESCRIPTOR: req_name = "SET_DESCRIPTOR"; break;
      case USB_REQ_GET_CONFIGURATION: req_name = "GET_CONFIGURATION"; break;
      case USB_REQ_SET_CONFIGURATION: req_name = "SET_CONFIGURATION"; break;
      case USB_REQ_GET_INTERFACE: req_name = "GET_INTERFACE"; break;
      case USB_REQ_SET_INTERFACE: req_name = "SET_INTERFACE"; break;
    }
  } else if ((bmRequestType & 0x60) == 0x20) {
    // Class requests
    if ((bmRequestType & 0x1F) == 0x01) {
      // Interface class request
      switch (bRequest) {
        case PRINTER_REQ_GET_DEVICE_ID: req_name = "PRINTER:GET_DEVICE_ID"; break;
        case PRINTER_REQ_GET_PORT_STATUS: req_name = "PRINTER:GET_PORT_STATUS"; break;
        case PRINTER_REQ_SOFT_RESET: req_name = "PRINTER:SOFT_RESET"; break;
        default: req_name = "CLASS_REQUEST"; break;
      }
    } else {
      req_name = "CLASS_REQUEST";
    }
  } else if ((bmRequestType & 0x60) == 0x40) {
    req_name = "VENDOR_REQUEST";
  }
  ESP_LOGD(TAG, "Control: %s bmReqType=0x%02X bReq=0x%02X wVal=0x%04X wIdx=0x%04X wLen=%d",
           req_name, bmRequestType, bRequest, wValue, wIndex, wLength);

  std::vector<uint8_t> response_data;
  int32_t status = 0;

  if (!this->usb_device_.connected || !this->usb_device_.enumerated) {
    this->send_urb_response_(seqnum, -19, nullptr, 0);  // -ENODEV
    return false;
  }

  // For GET_DESCRIPTOR requests, try to use cached descriptors first
  bool use_cached = false;
  if ((bmRequestType & 0x80) && bRequest == USB_REQ_GET_DESCRIPTOR) {
    uint8_t desc_type = wValue >> 8;

    if (desc_type == USB_DESC_DEVICE && !this->usb_device_.device_descriptor.empty()) {
      response_data = this->usb_device_.device_descriptor;
      if (response_data.size() > wLength) {
        response_data.resize(wLength);
      }
      use_cached = true;
      ESP_LOGD(TAG, "Using cached device descriptor (%zu bytes)", response_data.size());
    } else if (desc_type == USB_DESC_CONFIGURATION && !this->usb_device_.config_descriptor.empty()) {
      response_data = this->usb_device_.config_descriptor;
      if (response_data.size() > wLength) {
        response_data.resize(wLength);
      }
      use_cached = true;
      ESP_LOGD(TAG, "Using cached config descriptor (%zu bytes)", response_data.size());
    }
  }

  // Intercept SET_CONFIGURATION - ESP-IDF already configured the device
  // Forwarding it again can cause issues with endpoint state
  // Must verify bmRequestType is STANDARD (type bits 5:6 = 0), not CLASS (0x20)
  // because HID SET_REPORT also uses bRequest=0x09 with bmRequestType=0x21
  if (bRequest == USB_REQ_SET_CONFIGURATION && (bmRequestType & 0xE0) == 0x00 && !(bmRequestType & 0x80)) {
    uint8_t config_val = wValue & 0xFF;
    ESP_LOGD(TAG, "Intercepted SET_CONFIGURATION(%d) - already configured", config_val);
    // Return success without actually sending to device
    this->send_urb_response_(seqnum, 0, nullptr, 0);
    return true;
  }

  // Handle SET_INTERFACE — forward to device, fall back to release/re-claim on STALL.
  // Some devices (Epson L3210 scanner) NEED SET_INTERFACE to activate bulk endpoints.
  // Others (some printers) STALL because they have no alternate settings.
  // Strategy: try forwarding first. If it fails, do release/re-claim as fallback.
  if (bRequest == USB_REQ_SET_INTERFACE && !(bmRequestType & 0x80)) {
    uint8_t alt_setting = wValue & 0xFF;
    uint8_t iface_num = wIndex & 0xFF;
    ESP_LOGI(TAG, "SET_INTERFACE(%d, %d) - forwarding to device", iface_num, alt_setting);

    // Audio streaming: the endpoints only exist in the non-zero alt setting, so
    // the host library must claim that alt to open pipes for them. Release the
    // old alt (after stopping its in-flight transfers), switch the device, claim.
    bool is_audio = false;
    for (uint8_t i = 0; i < this->usb_device_.num_interfaces && i < 8; i++)
      if (this->usb_device_.interfaces[i].interface_number == iface_num &&
          this->usb_device_.interfaces[i].interface_class == 0x01) is_audio = true;
    if (is_audio && usb_device_hdl) {
      this->iso_stop_interface_(iface_num);
      esp_err_t rel = usb_host_interface_release(usb_client_hdl, usb_device_hdl, iface_num);
      bool sent = send_set_interface(iface_num, alt_setting);
      esp_err_t cl = usb_host_interface_claim(usb_client_hdl, usb_device_hdl, iface_num, alt_setting);
      ESP_LOGI(TAG, "[AUDIO] interface %d -> alt %d (release=%s set=%s claim=%s)", iface_num, alt_setting,
               esp_err_to_name(rel), sent ? "ok" : "fail", esp_err_to_name(cl));
      this->send_urb_response_(seqnum, (sent || cl == ESP_OK) ? 0 : -32, nullptr, 0);
      return true;
    }

    bool fwd_ok = send_set_interface(iface_num, alt_setting);
    if (!fwd_ok) {
      // Device STALL'd or failed — fall back to release/re-claim
      ESP_LOGW(TAG, "SET_INTERFACE(%d, %d) failed/STALL — using release/re-claim fallback",
               iface_num, alt_setting);
      if (usb_device_hdl) {
        usb_host_interface_release(usb_client_hdl, usb_device_hdl, iface_num);
        esp_err_t claim_err = usb_host_interface_claim(usb_client_hdl, usb_device_hdl, iface_num, alt_setting);
        if (claim_err != ESP_OK) {
          ESP_LOGW(TAG, "Re-claim interface %d failed: %s", iface_num, esp_err_to_name(claim_err));
        }
      }
    }
    // Always report success to Linux (even if device STALL'd — Linux doesn't need to know)
    this->send_urb_response_(seqnum, 0, nullptr, 0);
    return true;
  }

  // Intercept CLEAR_FEATURE(ENDPOINT_HALT) - also clear ESP-IDF's internal endpoint state
  // Without this, ESP-IDF rejects subsequent transfers with ESP_ERR_INVALID_STATE
  if (bRequest == USB_REQ_CLEAR_FEATURE && !(bmRequestType & 0x80) &&
      (bmRequestType & 0x1F) == 0x02 && wValue == 0x0000) {
    uint8_t target_ep = wIndex & 0xFF;
    ESP_LOGD(TAG, "CLEAR_FEATURE(ENDPOINT_HALT) on ep 0x%02X", target_ep);
    // MUST halt first, then flush, then clear. Without halt, flush throws
    // ESP_ERR_INVALID_STATE because the endpoint is still active.
    if (usb_device_hdl) {
      safe_ep_halt(usb_device_hdl, target_ep);
      vTaskDelay(pdMS_TO_TICKS(10));
      safe_ep_flush(usb_device_hdl, target_ep);
      vTaskDelay(pdMS_TO_TICKS(50));  // Let daemon task process events (no direct call — race!)
      safe_ep_clear(usb_device_hdl, target_ep);
    }
    // Respond success directly — don't forward to device (it may NAK)
    this->send_urb_response_(seqnum, 0, nullptr, 0);
    return true;
  }

  if (!use_cached) {
    if (usb_device_hdl) {
      // Perform actual USB control transfer
      usb_transfer_t *transfer;
      size_t alloc_size = wLength > 0 ? wLength + 8 : 64;
      // Diagnostic: log heap state before every control alloc so OOM is traceable
      size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      ESP_LOGD(TAG, "ctrl alloc %u bytes: DMA free=%u largest=%u", (unsigned)alloc_size, (unsigned)dma_free, (unsigned)dma_largest);
      transfer = pool_acquire(alloc_size);
      if (!transfer) {
        ESP_LOGE(TAG, "Failed to acquire pool transfer (%u bytes): DMA free=%u largest=%u",
                 (unsigned)alloc_size, (unsigned)dma_free, (unsigned)dma_largest);
        this->send_urb_response_(seqnum, -12, nullptr, 0);  // -ENOMEM
        return false;
      }

    // Build setup packet
    transfer->device_handle = usb_device_hdl;
    transfer->bEndpointAddress = 0;
    transfer->callback = usb_transfer_callback;
    transfer->context = nullptr;
    transfer->num_bytes = wLength + 8;
    transfer->timeout_ms = 1000;

    // Copy setup packet
    memcpy(transfer->data_buffer, setup_data, 8);

    // Copy OUT data if present
    if (!(bmRequestType & 0x80) && out_data && wLength > 0) {
      memcpy(transfer->data_buffer + 8, out_data, wLength);
    }

    // Prepare transfer with unique sequence number
    uint32_t seq = prepare_transfer(transfer);
    ESP_LOGV(TAG, "Control transfer seq=%lu", (unsigned long)seq);

    // Submit control transfer
    esp_err_t err = usb_host_transfer_submit_control(usb_client_hdl, transfer);

    // RECOVERY: If the control pipe is stuck (HALTED/ERROR from a previous crash or timeout),
    // recover it and retry once. Without this, ALL control transfers fail permanently.
    if (err == ESP_ERR_INVALID_STATE && usb_device_hdl) {
      ESP_LOGW(TAG, "Control pipe stuck — recovering EP0 and retrying...");
      safe_ep_halt(usb_device_hdl, 0);
      safe_ep_flush(usb_device_hdl, 0);
      usb_host_client_handle_events(usb_client_hdl, 50);
      safe_ep_clear(usb_device_hdl, 0);
      vTaskDelay(pdMS_TO_TICKS(50));
      // Re-prepare (clear stale seq) and retry
      prepare_transfer(transfer);
      err = usb_host_transfer_submit_control(usb_client_hdl, transfer);
      if (err == ESP_OK) {
        ESP_LOGI(TAG, "Control pipe recovered successfully");
      }
    }

    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Control transfer submit failed: %s", esp_err_to_name(err));
      pool_release(transfer);
      status = -32;  // -EPIPE
    } else {
      // Wait for transfer completion while processing USB events
      if (wait_for_transfer(5000)) {
        if (transfer_status == USB_TRANSFER_STATUS_COMPLETED) {
          if (bmRequestType & 0x80) {
            // IN transfer - copy response data
            size_t data_len = transfer_actual_bytes > 8 ? transfer_actual_bytes - 8 : 0;
            if (data_len > 0) {
              response_data.assign(transfer->data_buffer + 8,
                                   transfer->data_buffer + 8 + data_len);
            }
          }
          ESP_LOGD(TAG, "Control transfer completed, %d bytes", transfer_actual_bytes);

          // If this was SET_CONFIGURATION, re-claim interfaces
          // SET_CONFIGURATION resets device state, so we need to re-claim
          if (bRequest == USB_REQ_SET_CONFIGURATION) {
            ESP_LOGD(TAG, "SET_CONFIGURATION completed, re-claiming interfaces");
            vTaskDelay(pdMS_TO_TICKS(50));

            // Re-claim all interfaces
            for (uint8_t i = 0; i < this->usb_device_.num_interfaces && i < 8; i++) {
              uint8_t iface_num = this->usb_device_.interfaces[i].interface_number;
              // First try to release (ignore errors)
              usb_host_interface_release(usb_client_hdl, usb_device_hdl, iface_num);
              // Then re-claim
              esp_err_t claim_err = usb_host_interface_claim(usb_client_hdl, usb_device_hdl, iface_num, 0);
              if (claim_err == ESP_OK) {
                ESP_LOGD(TAG, "Re-claimed interface %d", iface_num);
              } else {
                ESP_LOGW(TAG, "Failed to re-claim interface %d: %s", iface_num, esp_err_to_name(claim_err));
              }
            }
          }
        } else {
          ESP_LOGW(TAG, "Control transfer status: %d", transfer_status);
          status = -32;  // -EPIPE
        }
      } else {
        ESP_LOGW(TAG, "Control transfer timeout");
        g_session_dirty = true;
        status = -110;  // -ETIMEDOUT
      }
      pool_release(transfer);
    }
  }
  }

  // Log control transfer result
  if (status != 0) {
    ESP_LOGW(TAG, "Control %s failed: status=%ld", req_name, (long)status);
  } else if (!response_data.empty()) {
    // Log response data preview for class requests
    if ((bmRequestType & 0x60) == 0x20 && response_data.size() > 0) {
      char hex[96];
      int hex_len = 0;
      for (size_t i = 0; i < response_data.size() && i < 32 && hex_len < 90; i++) {
        hex_len += snprintf(hex + hex_len, sizeof(hex) - hex_len, "%02X ", response_data[i]);
      }
      ESP_LOGD(TAG, "Control %s response (%zu bytes): %s", req_name, response_data.size(), hex);
    }
    // Log GET_PORT_STATUS specifically
    if (bRequest == PRINTER_REQ_GET_PORT_STATUS && (bmRequestType & 0x60) == 0x20 && response_data.size() >= 1) {
      uint8_t ps = response_data[0];
      ESP_LOGI(TAG, "Printer port status: 0x%02X paper=%s selected=%s error=%s",
               ps, (ps & 0x20) ? "EMPTY" : "OK", (ps & 0x10) ? "YES" : "NO", (ps & 0x08) ? "NONE" : "ERROR");
    }
  }

  this->send_urb_response_(seqnum, status, response_data.data(), response_data.size());
  return true;
}

bool USBIPComponent::handle_bulk_transfer_(uint32_t seqnum, uint32_t ep, uint32_t direction,
                                            const uint8_t *data, uint32_t length) {
  if (!this->usb_device_.connected || !this->usb_device_.enumerated || 
      !usb_device_hdl) {
    this->send_urb_response_(seqnum, -19, nullptr, 0);  // -ENODEV
    return false;
  }

  // Every bulk URB that reaches the bridge
  ESP_LOGD(TAG, "Bulk URB: seq=%lu ep=0x%02X dir=%s len=%lu",
           (unsigned long)seqnum, (uint8_t)((ep & 0x0F) | (direction ? 0x80 : 0x00)),
           direction ? "IN" : "OUT", (unsigned long)length);

  // Print job progress tracking
  static uint32_t job_bytes_out = 0;
  static uint32_t job_bytes_in = 0;
  static uint32_t job_transfers_out = 0;
  static uint32_t job_transfers_in = 0;
  static uint32_t job_start_time = 0;
  static uint32_t last_progress_log = 0;
  static bool job_active = false;

  static uint32_t last_transfer_time = 0;

  // Detect job idle (>5s gap between transfers) and reset
  if (job_active && (millis() - last_transfer_time) > 5000) {
    uint32_t elapsed_s = (last_transfer_time - job_start_time) / 1000;
    ESP_LOGI(TAG, "Print job ended (idle): %lu bytes OUT, %lu bytes IN, %lu OUT transfers, %lu IN transfers, %lus",
             (unsigned long)job_bytes_out, (unsigned long)job_bytes_in,
             (unsigned long)job_transfers_out, (unsigned long)job_transfers_in,
             (unsigned long)elapsed_s);
    job_active = false;
  }

  // Detect start of new print job (first bulk OUT after idle)
  if (direction == 0 && length > 0) {
    uint32_t now = millis();
    this->last_out_ms_.store(now ? now : 1, std::memory_order_relaxed);
    this->bytes_out_.fetch_add(length, std::memory_order_relaxed);
  }
  if (direction == 0 && !job_active) {
    job_active = true;
    job_bytes_out = 0;
    job_bytes_in = 0;
    job_transfers_out = 0;
    job_transfers_in = 0;
    job_start_time = millis();
    last_progress_log = 0;
    ESP_LOGI(TAG, "Print job started: first bulk OUT %lu bytes to ep%lu", (unsigned long)length, (unsigned long)ep);

    // Log data format identifier (first 32 bytes of first transfer)
    // NOTE: data may be nullptr in zero-copy path (TCP reads directly into queue buffer)
    if (length > 0 && data != nullptr) {
      char preview[128];
      int plen = 0;
      // Show as ASCII where printable, hex otherwise
      for (uint32_t i = 0; i < length && i < 48 && plen < 120; i++) {
        if (data[i] >= 0x20 && data[i] < 0x7F) {
          preview[plen++] = data[i];
        } else {
          plen += snprintf(preview + plen, sizeof(preview) - plen, "\\x%02X", data[i]);
        }
      }
      preview[plen] = 0;
      ESP_LOGI(TAG, "Job data start: %s", preview);
    }
  }

  last_transfer_time = millis();

  std::vector<uint8_t> response_data;
  int32_t status = 0;
  bool already_acked = false;  // pipeline: track if RET_SUBMIT was sent early

  uint8_t ep_addr = (ep & 0x0F) | (direction ? 0x80 : 0x00);

  if (direction == 0) {
    // ── ZERO-COPY QUEUE PIPELINE ────────────────────────────────────────────
    // 1. Malloc into PSRAM (falls back to DRAM if needed)
    // 2. Read TCP data directly into that buffer  
    // 3. Push pointer to s_bulk_out_queue (usb_bulk_out_task owns it)
    // 4. Fake-ACK to Linux → it sends the next URB immediately
    // 5. Return — main loop is FREE, Bulk IN / control URBs still flow
    //
    // If the printer pauses (head cleaning, paper transport, etc.):
    //   → queue fills → backpressure check in handle_client_() fires
    //   → socket not read → TCP window closes → Linux waits gracefully
    //   → zero data lost, zero timeout, zero disconnect
    // ────────────────────────────────────────────────────────────────────────

    // Track job start
    if (!g_job_active) {
      g_job_active        = true;
      g_job_bytes_out     = 0;
      g_job_transfers_out = 0;
      g_job_start_time    = millis();
    }

    // Large OUT URBs from Windows (up to 64KB) must be split into chunks
    // to stay within DMA-capable SRAM limits. We read ALL bytes from the TCP
    // stream into multiple BulkOutItems and send ONE URB ACK for the full length.
    // Adaptive sizing: try 8KB first for fewer USB transfers (2x speedup),
    // fall back to 4KB per-chunk if malloc fails. Each alloc is checked
    // individually so we never OOM from queue buildup.
    uint32_t remaining = length;
    uint32_t consumed  = 0;

    while (remaining > 0) {
      // Try 8KB first, fall back to 4KB
      uint32_t chunk = (remaining < 8192) ? remaining : 8192;
      uint8_t *copy_data = (uint8_t *)malloc(chunk);
      if (!copy_data && chunk > 4096) {
        chunk = (remaining < 4096) ? remaining : 4096;
        copy_data = (uint8_t *)malloc(chunk);
      }
#if defined(CONFIG_SPIRAM)
      if (!copy_data) copy_data = (uint8_t *)heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
      if (!copy_data) copy_data = (uint8_t *)heap_caps_malloc(chunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      if (!copy_data) {
        ESP_LOGE(TAG, "OOM: cannot buffer %lu bytes for USB OUT (offset %lu/%lu)",
                 (unsigned long)chunk, (unsigned long)consumed, (unsigned long)length);
        // Drain remaining TCP bytes to keep stream in sync, then fake-ACK full length.
        // Disconnecting here would leave the printer with partial ESC/P2 data (page corruption).
        uint8_t discard_buf[256];
        uint32_t to_drain = remaining;
        while (to_drain > 0) {
          uint32_t d = (to_drain < sizeof(discard_buf)) ? to_drain : (uint32_t)sizeof(discard_buf);
          if (!this->read_bytes_(discard_buf, d, 2000)) break;
          to_drain -= d;
        }
        // Fake-ACK full length — Windows thinks we received it all.
        // The dropped bytes mean a corrupt band, which is bad, but less bad
        // than a TCP stream desync or print job abort.
        this->send_urb_response_(seqnum, 0, nullptr, length);
        return true;
      }

      if (data != nullptr) {
        // Pre-read buffer (control fallback path — always a single small chunk)
        memcpy(copy_data, data + consumed, chunk);
      } else {
        // Zero-copy: read TCP stream directly into the queue buffer
        if (!this->read_bytes_(copy_data, chunk, 10000)) {
          ESP_LOGW(TAG, "Failed to read bulk OUT data from TCP at offset %lu", (unsigned long)consumed);
          free(copy_data);
          this->disconnect_client_();
          return false;
        }
      }

      BulkOutItem item;
      item.ep_addr  = ep_addr;
      item.dev_addr = this->usb_device_.dev_addr;
      item.length   = chunk;
      item.data     = copy_data;

      // Poll the queue with short waits so we can feed the task watchdog
      // and detect g_force_disconnect without blocking. Allow up to 30s for
      // laser printer fuser warm-up.
      bool queued = false;
      uint32_t q_start = millis();
      while ((millis() - q_start) < 30000) {
        if (xQueueSend(s_bulk_out_queue, &item, pdMS_TO_TICKS(100)) == pdTRUE) {
          queued = true;
          break;
        }
        esp_task_wdt_reset();
        if (g_force_disconnect) break;
      }
      if (!queued) {
        ESP_LOGW(TAG, "Bulk OUT queue full / force disconnect — dropping client");
        free(copy_data);
        this->disconnect_client_();
        return false;
      }

      consumed  += chunk;
      remaining -= chunk;

      // Drain any completed async Bulk IN responses every chunk.
      // This frees usb_transfer_t DMA objects promptly, preventing DMA heap
      // exhaustion when processing large OUT URBs alongside async IN transfers.
      this->drain_urb_response_queue_();

      esp_task_wdt_reset();
    }

    // One URB ACK for all chunks — host sees it as a single completed transfer
    this->send_urb_response_(seqnum, 0, nullptr, length);
    already_acked = true;
    return true;

  } else {
    // Bulk IN — STREAMING: read from scanner in 4KB DMA chunks, stream directly
    // to TCP. No large accumulator buffer needed. We send the USBIP response
    // header first (with expected length), then stream each chunk.

    // PROTOCOL BARRIER: Wait only for the OUT to be DEQUEUED (submitted to USB).
    // We do NOT wait for espapi to complete (g_bulk_out_busy) because the USB
    // daemon is busy processing ep=0x81 NAK events and delays the OUT callback,
    // causing the barrier to always time out at 1000ms.
    // Once the OUT item is dequeued by bulk_out_task, it is submitted to the USB
    // hardware. The DWC2 then handles ep=0x02 OUT and ep=0x81 IN concurrently
    // at hardware speed — exactly as direct USB does (IN follows OUT by 0.2ms).
    // Log when Windows requests an ep=0x81 IN and how long after the last ESCI OUT
    if (ep_addr == 0x81 && s_last_out_ms > 0) {
      uint32_t gap_ms = millis() - s_last_out_ms;
      ESP_LOGD(TAG, "[TIMING] Windows IN request ep=0x81 seqnum=%lu arrived +%lu ms after OUT",
               (unsigned long)seqnum, (unsigned long)gap_ms);
    }



    if (s_bulk_out_queue) {
      bool was_waiting = (uxQueueMessagesWaiting(s_bulk_out_queue) > 0);
      if (was_waiting) {
        ESP_LOGD(TAG, "Bulk IN ep=0x%02X: waiting for OUT dequeue (seqnum=%lu)",
                 ep_addr, (unsigned long)seqnum);
      }
      int wait_count = 0;
      while (uxQueueMessagesWaiting(s_bulk_out_queue) > 0 && wait_count < 10) {
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(5));
        wait_count++;
      }
      if (was_waiting) {
        ESP_LOGD(TAG, "Bulk IN ep=0x%02X: OUT dequeued after %dms (timed_out=%s)",
                 ep_addr, wait_count * 5, wait_count >= 10 ? "YES" : "no");
      }
    }

    uint32_t total_req = length > 0 ? length : BULK_MPS;

    // DMA chunk size for streaming IN — 16KB.
    // The transfer pool is 12 x 4KB, so a streaming chunk is always an
    // oversized pool_acquire() -> a fresh usb_host_transfer_alloc() from the
    // internal DMA heap for every URB. At 24KB a test board bottomed out
    // at ~6.6KB free DMA during a scan (largest block 31744); 16KB leaves
    // ~14KB and survives more fragmentation. pipe_buf itself goes to PSRAM.
    const uint32_t CHUNK_SIZE = 16384;

    // NOTE: No cap on ep=0x81 IN requests. The 260160-byte scan data transfer
    // goes through the streaming path (line ~4315) which commits to the full
    // size upfront and streams 4096-byte chunks from the scanner to TCP.
    // Previous cap was wrong: it forced the async path which has a 120s timeout,
    // but physical scans take 2-3 minutes. The streaming path handles this
    // correctly with a 300s first-chunk timeout. The TCP task blocks during
    // the scan, but the packet capture proves Windows sends nothing during
    // this time — just keep-alives (handled by LwIP automatically).

    // Look up actual endpoint MPS — MUST happen before dma_alloc calculation.
    // ESP-IDF requires num_bytes to be an integer multiple of the endpoint's
    // MaxPacketSize. Hardcoding BULK_MPS=64 breaks devices with non-64-byte
    // MPS (e.g., HID mice with MPS=7: 64 % 7 ≠ 0 → ESP_ERR_INVALID_ARG).
    uint32_t ep_mps = BULK_MPS;   // default FS bulk MPS
    bool ep_is_interrupt = false;
    for (int ei = 0; ei < this->usb_device_.num_endpoints; ei++) {
      if (this->usb_device_.endpoints[ei].address == ep_addr) {
        ep_mps          = this->usb_device_.endpoints[ei].max_packet_size;
        ep_is_interrupt = ((this->usb_device_.endpoints[ei].attributes & 0x03) == 0x03);
        break;
      }
    }
    if (ep_mps == 0) ep_mps = BULK_MPS;  // safety: avoid div-by-zero

    // Align dma_alloc to actual endpoint MPS (not hardcoded 64).
    // For interrupt endpoints, request exactly 1 packet to avoid multi-poll stall.
    uint32_t dma_alloc;
    if (ep_is_interrupt) {
      // Interrupt: request exactly ep_mps bytes (1 poll). Larger requests
      // cause the DWC2 to issue hundreds of polls → timeout.
      dma_alloc = ep_mps;
    } else if (total_req <= CHUNK_SIZE) {
      dma_alloc = ((total_req + ep_mps - 1) / ep_mps) * ep_mps;
    } else {
      dma_alloc = CHUNK_SIZE;
    }

    usb_transfer_t *transfer;
    transfer = pool_acquire(dma_alloc);
    if (!transfer) {
      ESP_LOGE(TAG, "Bulk IN pool acquire failed (size=%lu)", (unsigned long)dma_alloc);
      this->send_urb_response_(seqnum, -12, nullptr, 0);
      return true;
    }

    transfer->device_handle    = usb_device_hdl;
    transfer->bEndpointAddress = ep_addr;
    transfer->timeout_ms       = ep_is_interrupt ? 5000 : 120000;  // interrupt: 5s, bulk: 120s
    transfer->callback         = usb_transfer_callback;  // required for stream wait_for_transfer()

    // ── SMALL BULK IN: ASYNC PATH ────────────────────────────────────────────
    // For small requests (≤4096 bytes), submit the transfer and return
    // immediately. The USB callback (usb_async_in_callback) copies the data
    // into s_urb_response_queue. The TCP task drains that queue at the top of
    // each URB loop iteration and forwards the response to Windows.
    //
    // This eliminates the previous 10-second blocking wait (wait_for_transfer)
    // that froze the TCP task and prevented new print data from being read.
    if (total_req <= CHUNK_SIZE) {

      PendingInEntry *entry = nullptr;
      if (s_pending_in_mutex) xSemaphoreTake(s_pending_in_mutex, portMAX_DELAY);
      for (int i = 0; i < kPendingInTableSize; i++) {
        if (!s_pending_in_table[i].active) {
          entry = &s_pending_in_table[i];
          entry->seqnum   = seqnum;
          entry->ep_addr  = ep_addr;
          entry->max_len  = total_req;
          entry->active   = true;
          entry->transfer = transfer;
          break;
        }
      }
      if (s_pending_in_mutex) xSemaphoreGive(s_pending_in_mutex);

      if (!entry) {
        // Table full (shouldn't happen at normal concurrency) — fall back to
        // synchronous path so we don't silently drop the response.
        ESP_LOGW(TAG, "Pending IN table full, using sync for seqnum %lu", (unsigned long)seqnum);
        // Sync fallback: brief wait then orphan if still pending
        transfer->num_bytes = dma_alloc;
        transfer->callback  = usb_transfer_callback;
        transfer->context   = nullptr;
        uint32_t seq = prepare_transfer(transfer);
        (void)seq;
        esp_err_t err = usb_host_transfer_submit(transfer);
        if (err == ESP_OK && wait_for_transfer(2000, false)) {
          int actual = transfer_actual_bytes;
          if (actual > (int)total_req) actual = (int)total_req;
          this->send_urb_response_(seqnum, 0, transfer->data_buffer, actual);
          pool_release(transfer);
        } else {
          transfer->context = (void*)(uintptr_t)kOrphanedTransferSeq;
          this->send_urb_response_(seqnum, 0, nullptr, 0);
        }
        return true;
      }

      // Configure transfer with async callback
      transfer->num_bytes = dma_alloc;
      transfer->callback  = usb_async_in_callback;
      transfer->context   = entry;

      esp_err_t err = usb_host_transfer_submit(transfer);
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "Async Bulk IN submit failed: %s ep=0x%02X",
                 esp_err_to_name(err), ep_addr);
        // Clean up pending table entry and respond with error
        if (s_pending_in_mutex) xSemaphoreTake(s_pending_in_mutex, portMAX_DELAY);
        entry->active = false;
        if (s_pending_in_mutex) xSemaphoreGive(s_pending_in_mutex);
        pool_release(transfer);
        this->send_urb_response_(seqnum, -32, nullptr, 0);
        return true;
      }

      // Transfer submitted — return immediately. Response arrives via callback.

      ESP_LOGD(TAG, "Async Bulk IN submitted: ep=0x%02X max=%lu seqnum=%lu",
               ep_addr, (unsigned long)total_req, (unsigned long)seqnum);
      return true;
    }

    // STREAMING MODE for large requests (>4096 bytes, e.g., scan data)
    // PIPELINED: overlap USB fetch with TCP write using a copy buffer.
    // While we write chunk N to TCP, chunk N+1 is already being read from USB.

    // NOTE: TCP_NODELAY is already set globally on the socket (connection setup).

    // Step 1 (the RET_SUBMIT header committing to total_req bytes) is sent
    // only AFTER the first chunk arrives — see below. Devices such as CCID
    // smart-card readers post a 64 KB+ read buffer (libccid: 65557) but answer
    // with a few dozen bytes; committing to total_req up front left the host
    // waiting for bytes that never come (30 s stall, then connection drop).

    // Step 2: Stream chunks from scanner directly to TCP (pipelined)
    uint32_t total_sent = 0;
    bool stream_error = false;
    uint32_t stream_start_ms = millis();

    // Log WiFi RSSI at stream start for correlation with failures
    {
      wifi_ap_record_t ap_info;
      if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        ESP_LOGD(TAG, "STREAM START: %lu bytes from ep 0x%02X, RSSI=%ddBm",
                 (unsigned long)total_req, ep_addr, (int)ap_info.rssi);
      } else {
        ESP_LOGD(TAG, "STREAM START: %lu bytes from ep 0x%02X, RSSI=unknown",
                 (unsigned long)total_req, ep_addr);
      }
    }

    // Pipeline buffer: holds chunk data while the DMA buffer is reused for
    // the next USB transfer. With PSRAM enabled, this 16KB alloc goes to
    // PSRAM automatically (SPIRAM_MALLOC_ALWAYSINTERNAL=4096).
    uint8_t *pipe_buf = (uint8_t *)heap_caps_malloc(CHUNK_SIZE, MALLOC_CAP_DEFAULT);
    if (!pipe_buf) {
      ESP_LOGW(TAG, "Pipeline buffer alloc failed, using non-pipelined path");
    }

    // Timeout for the FIRST chunk: scanner needs time to complete the physical
    // scan (~120s at full resolution). Subsequent chunks arrive fast (buffered).
    bool first_chunk = true;

    // Submit the first USB transfer
    {
      uint32_t remaining = total_req - total_sent;
      uint32_t chunk = (remaining < CHUNK_SIZE) ? remaining : CHUNK_SIZE;
      chunk = ((chunk + BULK_MPS - 1) / BULK_MPS) * BULK_MPS;
      if (chunk > dma_alloc) chunk = dma_alloc;
      transfer->num_bytes = chunk;
      transfer->context = nullptr;
      uint32_t seq = prepare_transfer(transfer);
      esp_err_t err = usb_host_transfer_submit(transfer);
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "Bulk IN stream: initial submit failed");
        if (pipe_buf) heap_caps_free(pipe_buf);
        pool_release(transfer);
        return false;
      }
    }

    // Wait for first chunk (physical scan timeout: 300s)
    if (!wait_for_transfer(300000, false)) {
      ESP_LOGW(TAG, "Bulk IN stream: first chunk timeout (300s)");
      safe_ep_halt(usb_device_hdl, ep_addr);
      vTaskDelay(pdMS_TO_TICKS(10));
      safe_ep_flush(usb_device_hdl, ep_addr);
      vTaskDelay(pdMS_TO_TICKS(50));
      safe_ep_clear(usb_device_hdl, ep_addr);
      if (pipe_buf) heap_caps_free(pipe_buf);
      pool_release(transfer);
      return false;
    }
    first_chunk = false;

    // First transfer failed (e.g. STALL): report it as an error URB instead of
    // committing to total_req and then closing the connection.
    if (transfer_status != USB_TRANSFER_STATUS_COMPLETED) {
      ESP_LOGW(TAG, "Bulk IN ep=0x%02X: first chunk status=%d (seqnum=%lu)",
               ep_addr, (int)transfer_status, (unsigned long)seqnum);
      if (transfer_status == USB_TRANSFER_STATUS_STALL) safe_ep_clear(usb_device_hdl, ep_addr);
      this->send_urb_response_(seqnum, -32, nullptr, 0);
      if (pipe_buf) heap_caps_free(pipe_buf);
      pool_release(transfer);
      return true;
    }

    // Short first transfer = the device ended the USB transfer (short packet
    // or ZLP) before filling the buffer. Answer with the real length, exactly
    // like the small/async path does, instead of streaming total_req bytes.
    if (transfer_status == USB_TRANSFER_STATUS_COMPLETED &&
        transfer_actual_bytes < (int)transfer->num_bytes) {
      int actual = transfer_actual_bytes;
      if (actual < 0) actual = 0;
      if ((uint32_t)actual > total_req) actual = (int)total_req;
      ESP_LOGD(TAG, "Bulk IN ep=0x%02X: short reply %d/%lu bytes (seqnum=%lu)",
               ep_addr, actual, (unsigned long)total_req, (unsigned long)seqnum);
      this->send_urb_response_(seqnum, 0, transfer->data_buffer, actual);
      if (pipe_buf) heap_caps_free(pipe_buf);
      pool_release(transfer);
      return true;
    }

    // Full first chunk: commit to total_req and stream the rest.
    {
      USBIPRetSubmit response;
      memset(&response, 0, sizeof(response));
      response.command = htonl_(USBIP_RET_SUBMIT);
      response.seqnum = htonl_(seqnum);
      response.status = 0;  // success
      response.actual_length = htonl_(total_req);
      this->write_bytes_(reinterpret_cast<uint8_t *>(&response), sizeof(response));
    }

    while (total_sent < total_req && !stream_error) {
      // Scanner may disconnect mid-scan
      if (!g_usb_pipes_active) {
        ESP_LOGW(TAG, "Bulk IN stream: USB disconnect at %lu/%lu bytes",
                 (unsigned long)total_sent, (unsigned long)total_req);
        stream_error = true;
        break;
      }

      if (transfer_status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "Bulk IN stream error status=%d at %lu", transfer_status, (unsigned long)total_sent);
        safe_ep_halt(usb_device_hdl, ep_addr);
        vTaskDelay(pdMS_TO_TICKS(10));
        safe_ep_flush(usb_device_hdl, ep_addr);
        vTaskDelay(pdMS_TO_TICKS(50));
        safe_ep_clear(usb_device_hdl, ep_addr);
        stream_error = true;
        break;
      }

      int actual = transfer_actual_bytes;
      if (actual == 0) {
        // True ZLP — scanner signalled end-of-data
        ESP_LOGI(TAG, "Bulk IN stream: ZLP at %lu/%lu — scanner done",
                 (unsigned long)total_sent, (unsigned long)total_req);
        break;
      }

      // Clamp to remaining bytes
      uint32_t to_send = actual;
      if (total_sent + to_send > total_req) {
        to_send = total_req - total_sent;
        uint32_t excess = actual - to_send;
        if (excess > 0) {
          ESP_LOGW(TAG, "STREAM CLAMP: capping to %lu, discarding %lu excess bytes",
                   (unsigned long)to_send, (unsigned long)excess);
        }
      }

      // ── PIPELINED PATH ──────────────────────────────────────────────
      // 1. Copy current chunk to pipe_buf
      // 2. Submit NEXT USB transfer (reuses DMA buffer immediately)
      // 3. Write pipe_buf to TCP (overlaps with USB fetch for next chunk)
      uint32_t next_offset = total_sent + to_send;
      bool has_next = (next_offset < total_req) && pipe_buf && !stream_error;

      if (pipe_buf) {
        memcpy(pipe_buf, transfer->data_buffer, to_send);
      }

      if (has_next) {
        uint32_t remaining = total_req - next_offset;
        uint32_t next_chunk = (remaining < CHUNK_SIZE) ? remaining : CHUNK_SIZE;
        next_chunk = ((next_chunk + BULK_MPS - 1) / BULK_MPS) * BULK_MPS;
        if (next_chunk > dma_alloc) next_chunk = dma_alloc;
        transfer->num_bytes = next_chunk;
        transfer->context = nullptr;
        uint32_t seq = prepare_transfer(transfer);
        esp_err_t err = usb_host_transfer_submit(transfer);
        if (err != ESP_OK) {
          ESP_LOGW(TAG, "Pipeline: next submit failed at %lu, falling back",
                   (unsigned long)next_offset);
          has_next = false;
          // Write directly from pipe_buf (already copied)
        }
      }

      // Write to TCP — if pipelined, USB is fetching next chunk in parallel
      const uint8_t *write_src = pipe_buf ? pipe_buf : transfer->data_buffer;
      if (!this->write_bytes_(write_src, to_send)) {
        ESP_LOGE(TAG, "STREAM TCP write failed at %lu bytes!", (unsigned long)total_sent);
        g_session_dirty = true;
        // The pipelined transfer for the NEXT chunk is still in flight. Freeing an
        // in-flight transfer fails silently and leaked its 16 KB DMA buffer on every
        // mid-stream disconnect (DMA 41 KB -> 14 KB after a few). Retire it first: wait briefly, else halt/flush the endpoint.
        if (has_next && !wait_for_transfer(2000, false)) {
          safe_ep_halt(usb_device_hdl, ep_addr);
          vTaskDelay(pdMS_TO_TICKS(10));
          safe_ep_flush(usb_device_hdl, ep_addr);
          wait_for_transfer(500, false);
          safe_ep_clear(usb_device_hdl, ep_addr);
        }
        stream_error = true;
        total_sent += to_send;
        break;
      }
      total_sent += to_send;
      esp_task_wdt_reset();
      g_heartbeat_tcp_client++;  // Prove we're alive during streaming

      // Log stream progress at completion (STREAM DONE log below shows final rate)
      if (total_sent >= total_req) {
          uint32_t elapsed_ms = millis() - stream_start_ms;
          uint32_t pct = (uint32_t)((uint64_t)total_sent * 100 / total_req);
          uint32_t rate_kbps = elapsed_ms > 0 ? (total_sent * 8 / elapsed_ms) : 0;
          ESP_LOGD(TAG, "STREAM PROGRESS: %lu/%lu bytes (%lu%%) %lums %lu kbit/s",
                   (unsigned long)total_sent, (unsigned long)total_req,
                   (unsigned long)pct, (unsigned long)elapsed_ms,
                   (unsigned long)rate_kbps);
      }

      // Wait for the pipelined USB transfer
      if (has_next) {
        if (!wait_for_transfer(30000, false)) {
          ESP_LOGW(TAG, "Bulk IN stream: pipeline wait timeout at %lu/%lu",
                   (unsigned long)total_sent, (unsigned long)total_req);
          safe_ep_halt(usb_device_hdl, ep_addr);
          vTaskDelay(pdMS_TO_TICKS(10));
          safe_ep_flush(usb_device_hdl, ep_addr);
          vTaskDelay(pdMS_TO_TICKS(50));
          safe_ep_clear(usb_device_hdl, ep_addr);
          stream_error = true;
          break;
        }
      } else if (total_sent < total_req && !stream_error) {
        // Non-pipelined fallback: submit and wait for next chunk
        uint32_t remaining = total_req - total_sent;
        uint32_t chunk = (remaining < CHUNK_SIZE) ? remaining : CHUNK_SIZE;
        chunk = ((chunk + BULK_MPS - 1) / BULK_MPS) * BULK_MPS;
        if (chunk > dma_alloc) chunk = dma_alloc;
        transfer->num_bytes = chunk;
        transfer->context = nullptr;
        uint32_t seq = prepare_transfer(transfer);
        esp_err_t err = usb_host_transfer_submit(transfer);
        if (err != ESP_OK) {
          ESP_LOGW(TAG, "Bulk IN stream submit failed at %lu bytes", (unsigned long)total_sent);
          stream_error = true;
          break;
        }
        if (!wait_for_transfer(30000, false)) {
          ESP_LOGW(TAG, "Bulk IN stream timeout at %lu/%lu",
                   (unsigned long)total_sent, (unsigned long)total_req);
          safe_ep_halt(usb_device_hdl, ep_addr);
          vTaskDelay(pdMS_TO_TICKS(10));
          safe_ep_flush(usb_device_hdl, ep_addr);
          vTaskDelay(pdMS_TO_TICKS(50));
          safe_ep_clear(usb_device_hdl, ep_addr);
          stream_error = true;
          break;
        }
      }

      // NOTE: do NOT break on short transfers during the scan. The scanner
      // sends full 64-byte USB packets in bursts of 512 bytes, then NAKs.
      // DWC2 accumulates until 4096 bytes received — no short packet occurs
      // until end-of-data (ZLP above). Removing break prevents premature stop.
    }

    // NEVER zero-pad — that corrupts the image. If we sent less than promised
    // the TCP stream is misaligned; log prominently and close the connection.


    if (pipe_buf) heap_caps_free(pipe_buf);

    if (total_sent < total_req) {
      ESP_LOGW(TAG, "STREAM SHORT: sent %lu/%lu bytes (error=%d) — TCP will be misaligned",
               (unsigned long)total_sent, (unsigned long)total_req, (int)stream_error);
      pool_release(transfer);
      return false;
    }

    {
      uint32_t stream_elapsed_ms = millis() - stream_start_ms;
      uint32_t rate_kbps = stream_elapsed_ms > 0 ? (total_sent * 8 / stream_elapsed_ms) : 0;
      ESP_LOGD(TAG, "STREAM DONE: %lu bytes from ep 0x%02X in %lums (%lu kbit/s)",
               (unsigned long)total_sent, ep_addr,
               (unsigned long)stream_elapsed_ms, (unsigned long)rate_kbps);
    }

    pool_release(transfer);
    s_last_stream_end_ms = millis();

    return true;
  }

  // For bulk OUT: already sent fake RET_SUBMIT above (pipeline mode) — skip duplicate.
  // For bulk IN and errors: send the real response now.
  if (!already_acked) {
    if (direction == 0 && status == 0) {
      this->send_urb_response_(seqnum, status, nullptr, length);
    } else {
      this->send_urb_response_(seqnum, status, response_data.data(), response_data.size());
    }
  } else if (status != 0) {
    // USB failed after we already fake-ACK'd — log it prominently
    ESP_LOGW(TAG, "PIPELINE: USB bulk OUT failed (status=%ld) after ACK was sent — print data lost", (long)status);
  }
  return true;
}

void USBIPComponent::send_urb_response_(uint32_t seqnum, int32_t status,
                                         const uint8_t *data, uint32_t length) {
  if (status != 0) {
    ESP_LOGW(TAG, "URB response: seq=%lu status=%ld len=%lu",
             (unsigned long)seqnum, (long)status, (unsigned long)length);
  } else if (!g_job_active) {
    ESP_LOGD(TAG, "URB response: seq=%lu status=OK len=%lu",
             (unsigned long)seqnum, (unsigned long)length);
  }

  USBIPRetSubmit response;
  memset(&response, 0, sizeof(response));

  response.command = htonl_(USBIP_RET_SUBMIT);
  response.seqnum = htonl_(seqnum);
  response.devid = 0;
  response.direction = 0;
  response.ep = 0;
  response.status = htonl_(static_cast<uint32_t>(status));
  response.actual_length = htonl_(length);
  response.start_frame = 0;
  response.number_of_packets = 0;
  response.error_count = 0;

  this->write_bytes_(reinterpret_cast<uint8_t *>(&response), sizeof(response));

  if (data && length > 0) {
    if (status == 0) {
      if (length >= 64) {
        uint32_t now = millis();
        this->last_out_ms_.store(now ? now : 1, std::memory_order_relaxed);
      }
      this->bytes_in_.fetch_add(length, std::memory_order_relaxed);
    }
    this->write_bytes_(data, length);
  }
}

// Drain the async URB response queue and send any completed Bulk IN responses
// to Windows. Runs in TCP task context (large stack) — safe for logging and sends.
void USBIPComponent::drain_urb_response_queue_() {
  this->drain_iso_queue_();
  if (!s_urb_response_queue) return;
  UrbResponse resp;
  while (xQueueReceive(s_urb_response_queue, &resp, 0) == pdTRUE) {
    if (resp.transfer) {
      // Success path: send directly from transfer->data_buffer (no copy needed)
      uint8_t ep = resp.transfer->bEndpointAddress;
      ESP_LOGD("usbip", "Bulk IN (async): %lu bytes from ep 0x%02X seqnum=%lu",
               (unsigned long)resp.data_len, ep, (unsigned long)resp.seqnum);
      // For ep=0x81: log actual bytes + timing gap since last 1b21 OUT
      if (ep == 0x81 && resp.data_len > 0) {
        uint32_t gap_ms = (s_last_out_ms > 0) ? (millis() - s_last_out_ms) : 0;
        char hex[64] = {};
        int hlen = 0;
        for (uint32_t i = 0; i < resp.data_len && i < 8 && hlen < 60; i++)
          hlen += snprintf(hex + hlen, sizeof(hex) - hlen, "%02X ", resp.transfer->data_buffer[i]);
        ESP_LOGI("usbip", "[TIMING] ep=0x81 IN: %lu bytes = [%s] (+%lu ms after OUT)",
                 (unsigned long)resp.data_len, hex, (unsigned long)gap_ms);
      }
      this->send_urb_response_(resp.seqnum, 0,
                               resp.data_len > 0 ? resp.transfer->data_buffer : nullptr,
                               resp.data_len);
      pool_release(resp.transfer);
    } else {
      // Error path
      this->send_urb_response_(resp.seqnum, resp.status, nullptr, 0);
    }
  }
}

// Graceful disconnect: sends FIN (not RST), giving the remote driver time to
// process queued ENODEV responses before the connection closes. Used on USB
// device removal to prevent Windows BSOD.
void USBIPComponent::graceful_disconnect_client_() {
  if (this->client_fd_ >= 0) {
    // No SO_LINGER with timeout 0 — let TCP send a clean FIN
    shutdown(this->client_fd_, SHUT_RDWR);
    close(this->client_fd_);
    this->client_fd_ = -1;
    ESP_LOGI(TAG, "TCP client gracefully disconnected (FIN)");
  }
#if defined(USE_USBIP_AIRPLAY) || defined(USE_USBIP_AIRPRINT)
  if (this->client_state_ != CLIENT_STATE_ATTACHED) return;
#endif
  this->client_state_ = CLIENT_STATE_IDLE;
  g_job_active = false;
  g_job_bytes_out = 0;
  g_job_transfers_out = 0;

  // Flush queues (already drained by on_device_disconnected, but be safe)
  if (s_bulk_out_queue) {
    BulkOutItem item;
    while (xQueueReceive(s_bulk_out_queue, &item, 0) == pdTRUE) {
      if (item.data) free(item.data);
    }
  }
#ifdef USE_USBIP_AIRPRINT
  airprint::Service::get().release_usbip();
#endif
#ifdef USE_USBIP_AIRPLAY
  airplay::Manager::get().usbip_detach();
#endif
}

void USBIPComponent::disconnect_client_() {
  if (this->client_fd_ >= 0) {
    // Immediate close — don't linger in TIME_WAIT
    struct linger sl = {1, 0};  // linger on, timeout 0 = RST immediately
    setsockopt(this->client_fd_, SOL_SOCKET, SO_LINGER, &sl, sizeof(sl));
    shutdown(this->client_fd_, SHUT_RDWR);
    close(this->client_fd_);
    this->client_fd_ = -1;
  }
#if defined(USE_USBIP_AIRPLAY) || defined(USE_USBIP_AIRPRINT)
  // Device-list queries and rejected imports never took the USB port.
  // Flushing endpoints here would interrupt a local print or audio stream.
  if (this->client_state_ != CLIENT_STATE_ATTACHED) return;
#endif
  this->client_state_ = CLIENT_STATE_IDLE;
  s_iso_gen++;   // audio URBs still in flight belong to the old session: drop their replies

  // Clear job state immediately so bulk_out_task stops logging progress
  // for the just-closed session. Must happen BEFORE the queue drain wait,
  // otherwise we spend 5 seconds printing 'print progress' for a dead connection.
  g_job_active = false;
  g_job_bytes_out = 0;
  g_job_transfers_out = 0;

  // Flush any queued bulk OUT data — but WAIT for natural drain first.
  // Allow up to 30s so a laser printer can warm up its fuser and drain
  // the tail of the job before we flush.
  if (s_bulk_out_queue) {
    uint32_t drain_start = millis();
    while (uxQueueMessagesWaiting(s_bulk_out_queue) > 0 &&
           (millis() - drain_start) < 30000) {
      esp_task_wdt_reset();
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  bool bulk_out_clean = (s_bulk_out_queue == nullptr || uxQueueMessagesWaiting(s_bulk_out_queue) == 0) &&
                        !s_espapi_out_inflight;

  // Flush any remaining queued bulk OUT data if drain timed out
  if (s_bulk_out_queue) {
    BulkOutItem item;
    while (xQueueReceive(s_bulk_out_queue, &item, 0) == pdTRUE) {
      bulk_out_clean = false;
      if (item.data) free(item.data);
    }
  }

  // Flush the async IN response queue — the socket is closed, discard all
  // pending responses. Also clear the pending table so the next session
  // doesn't see stale entries from this session.
  if (s_urb_response_queue) {
    UrbResponse resp;
    while (xQueueReceive(s_urb_response_queue, &resp, 0) == pdTRUE) {
      // Free the usb_transfer_t if it was passed to the queue on success
      if (resp.transfer) pool_release(resp.transfer);
    }
  }
  if (s_pending_in_mutex) xSemaphoreTake(s_pending_in_mutex, portMAX_DELAY);
  for (int i = 0; i < kPendingInTableSize; i++) {
    if (s_pending_in_table[i].active) {
      // Orphan the in-flight transfer so its callback just frees it
      s_pending_in_table[i].transfer->context = nullptr;
      s_pending_in_table[i].active = false;
      // An unanswered BULK read at disconnect = the device is mid-command.
      // (Interrupt endpoints always have a poll pending; that is normal.)
      for (uint8_t e = 0; e < this->usb_device_.num_endpoints && e < 16; e++) {
        if (this->usb_device_.endpoints[e].address == s_pending_in_table[i].ep_addr &&
            (this->usb_device_.endpoints[e].attributes & 0x03) == 0x02) {
          g_session_dirty = true;
        }
      }
    }
  }
  if (s_pending_in_mutex) xSemaphoreGive(s_pending_in_mutex);

  // ── Generic endpoint cleanup on disconnect ─────────────────────────────────
  // Problem: orphaned IN transfers may still be blocking endpoints, and OUT
  // endpoints may have stale DATA toggle state. Without cleanup, the next
  // session inherits corrupted toggle state → NAKs and timeouts.
  //
  // Fix: iterate over ALL device endpoints and halt+flush+clear each one.
  // This is device-agnostic — works for any USB device (printer, scanner,
  // flash drive, receipt printer, etc.)
  if (usb_device_hdl) {
    // Wait briefly for any in-flight espapi OUT to settle
    if (s_espapi_out_inflight) {
      xSemaphoreTake(s_espapi_out_sem, pdMS_TO_TICKS(200));
    }

    // Phase 1: halt+flush endpoints to cancel orphaned transfers.
    // Skip Bulk OUT if it drained cleanly so host and printer DATA toggles stay in sync.
    for (uint8_t i = 0; i < this->usb_device_.num_endpoints && i < 16; i++) {
      uint8_t ep_addr = this->usb_device_.endpoints[i].address;
      uint8_t ep_type = this->usb_device_.endpoints[i].attributes & 0x03;
      if (bulk_out_clean && (ep_addr & 0x80) == 0 && ep_type == 0x02) continue;
      safe_ep_halt(usb_device_hdl, ep_addr);
      safe_ep_flush(usb_device_hdl, ep_addr);
    }
    vTaskDelay(pdMS_TO_TICKS(50));  // USB daemon processes cancellation callbacks

    // Phase 2: clear endpoints (resets host DATA toggle)
    for (uint8_t i = 0; i < this->usb_device_.num_endpoints && i < 16; i++) {
      uint8_t ep_addr = this->usb_device_.endpoints[i].address;
      uint8_t ep_type = this->usb_device_.endpoints[i].attributes & 0x03;
      if (bulk_out_clean && (ep_addr & 0x80) == 0 && ep_type == 0x02) continue;
      safe_ep_clear(usb_device_hdl, ep_addr);
    }
    vTaskDelay(pdMS_TO_TICKS(20));

    // Phase 3: drain stale IN data from all bulk IN endpoints
    static uint8_t drain_buf[64];
    for (uint8_t i = 0; i < this->usb_device_.num_endpoints && i < 16; i++) {
      uint8_t ep_addr = this->usb_device_.endpoints[i].address;
      uint8_t ep_type = this->usb_device_.endpoints[i].attributes & 0x03;
      if ((ep_addr & 0x80) && ep_type == 0x02) {  // Bulk IN only
        for (int d = 0; d < 3; d++) {
          int got = espapi_bulk_in(this->usb_device_.dev_addr, ep_addr,
                                   drain_buf, sizeof(drain_buf), 300);
          if (got <= 0) break;
          ESP_LOGD(TAG, "Disconnect drain: ep 0x%02X → %d bytes discarded", ep_addr, got);
        }
      }
    }
  }

  // Dirty session on a mass-storage device (class 0x08): replug it via VBUS so
  // the next host finds it in a clean state. Limited to storage for now — the
  // printer/scanner paths recover with the endpoint cleanup above and were
  // validated that way.
  if (g_session_dirty && usb_device_hdl && this->vbus_pin_ >= 0 &&
      this->usb_device_.num_interfaces > 0 &&
      this->usb_device_.interfaces[0].interface_class == 0x08) {
    ESP_LOGW(TAG, "Session ended mid-transfer on a storage device - power-cycling the USB port");
    g_port_recycle_req = true;
  }
  g_session_dirty = false;

#ifdef USE_USBIP_AIRPRINT
  airprint::Service::get().release_usbip();
#endif
#ifdef USE_USBIP_AIRPLAY
  airplay::Manager::get().usbip_detach();
#endif
  ESP_LOGI(TAG, "Client disconnected");
}

bool USBIPComponent::read_bytes_(uint8_t *buffer, size_t length, uint32_t timeout_ms) {
  if (this->client_fd_ < 0) return false;

  size_t total_read = 0;
  uint32_t start = millis();

  while (total_read < length && (millis() - start) < timeout_ms) {
    ssize_t n = recv(this->client_fd_, buffer + total_read, length - total_read, 0);
    if (n > 0) {
      total_read += n;
    } else if (n == 0) {
      ESP_LOGW(TAG, "TCP recv 0 - Connection closed by peer");
      return false;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
      ESP_LOGW(TAG, "TCP recv error %d (%s)", errno, strerror(errno));
      return false;
    } else {
      // EAGAIN: next TCP segment not yet in socket buffer.
      // vTaskDelay(1) yields to ALL lower-priority tasks (ESPHome main loop,
      // USB daemon, etc). taskYIELD() only yields to EQUAL priority — at
      // Priority 8 with no peers, it spins at 100% CPU and starves everything.
      esp_task_wdt_reset();
      vTaskDelay(pdMS_TO_TICKS(1));
    }
  }

  if (total_read < length) {
    ESP_LOGW(TAG, "TCP recv timeout: %zu/%zu bytes", total_read, length);
  }
  return total_read == length;
}

bool USBIPComponent::write_bytes_(const uint8_t *buffer, size_t length) {
  if (this->client_fd_ < 0) {
    return false;
  }

  size_t total_written = 0;
  uint32_t write_start = millis();
  while (total_written < length) {
    uint32_t elapsed = millis() - write_start;
    if (elapsed > 30000) {
      // Log WiFi RSSI and socket state for diagnostics
      int8_t rssi = 0;
      wifi_ap_record_t ap_info;
      if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
      }
      int so_err = 0;
      socklen_t so_len = sizeof(so_err);
      getsockopt(this->client_fd_, SOL_SOCKET, SO_ERROR, &so_err, &so_len);
      ESP_LOGW(TAG, "Write timeout after %lums (%zu/%zu bytes) RSSI=%ddBm SO_ERROR=%d",
               (unsigned long)elapsed, total_written, length, (int)rssi, so_err);
      return false;
    }
    ssize_t n = send(this->client_fd_, buffer + total_written, length - total_written, MSG_NOSIGNAL);
    if (n > 0) {
      total_written += n;
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      ESP_LOGW(TAG, "TCP send error %d (%s)", errno, strerror(errno));
      return false;
    } else {
      esp_task_wdt_reset();
      vTaskDelay(1);
    }
  }

  return total_written == length;
}

uint16_t USBIPComponent::htons_(uint16_t value) {
  return ((value & 0xFF) << 8) | ((value >> 8) & 0xFF);
}

uint32_t USBIPComponent::htonl_(uint32_t value) {
  return ((value & 0xFF) << 24) |
         ((value & 0xFF00) << 8) |
         ((value >> 8) & 0xFF00) |
         ((value >> 24) & 0xFF);
}

uint16_t USBIPComponent::ntohs_(uint16_t value) {
  return htons_(value);
}

uint32_t USBIPComponent::ntohl_(uint32_t value) {
  return htonl_(value);
}



// ── Isochronous (audio) transfers ───────────────────────────────────────────
bool USBIPComponent::handle_iso_transfer_(uint32_t seqnum, uint32_t ep, uint32_t direction,
                                          uint32_t length, uint32_t num_packets) {
  if (num_packets > kIsoMaxPackets || length > 65536) {
    ESP_LOGW(TAG, "[AUDIO] iso URB too large (%lu packets, %lu bytes) - disconnecting",
             (unsigned long)num_packets, (unsigned long)length);
    this->disconnect_client_();
    return false;
  }
  if (!s_iso_done_queue) s_iso_done_queue = xQueueCreate(96, sizeof(usb_transfer_t *));

  const bool dir_in = direction != 0;
  const uint8_t ep_addr = (ep & 0x0F) | (dir_in ? 0x80 : 0x00);

  // OUT payload, then the packet descriptors
  uint8_t *out = nullptr;
  if (!dir_in && length > 0) {
    out = (uint8_t *)heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) out = (uint8_t *)malloc(length);
    if (!out || !this->read_bytes_(out, length, 5000)) { free(out); return false; }
  }
  IsoMeta *m = (IsoMeta *)heap_caps_malloc(sizeof(IsoMeta), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!m) m = (IsoMeta *)malloc(sizeof(IsoMeta));
  uint8_t desc[16];
  for (uint32_t i = 0; i < num_packets; i++) {
    if (!this->read_bytes_(desc, 16, 5000)) { free(out); free(m); return false; }
    if (m) {
      m->off[i] = ntohl_(*reinterpret_cast<uint32_t *>(&desc[0]));
      m->len[i] = ntohl_(*reinterpret_cast<uint32_t *>(&desc[4]));
    }
  }
  if (!m) { free(out); this->disconnect_client_(); return false; }
  m->seqnum = seqnum; m->gen = s_iso_gen; m->n = num_packets; m->dir_in = dir_in; m->slot = iso_slot(ep_addr);
  m->unlinked = false;
  m->acked = false;

  // Endpoint max packet size (IN packets must be requested in whole MPS units)
  uint16_t mps = 0;
  for (uint8_t k = 0; k < this->usb_device_.num_endpoints; k++)
    if (this->usb_device_.endpoints[k].address == ep_addr && (this->usb_device_.endpoints[k].attributes & 0x03) == 0x01)
      mps = std::max<uint16_t>(mps, this->usb_device_.endpoints[k].max_packet_size & 0x7FF);

  size_t total = 0;
  for (uint32_t i = 0; i < num_packets; i++) {
    uint32_t want = m->len[i];
    if (dir_in && mps) want = ((want + mps - 1) / mps) * mps;
    total += want;
  }

  usb_transfer_t *t = nullptr;
  bool ready = this->usb_device_.connected && usb_device_hdl && g_usb_pipes_active;
  if (ready) t = iso_acquire(total ? total : 1, num_packets);
  if (t) {
    t->device_handle = usb_device_hdl;
    t->bEndpointAddress = ep_addr;
    t->callback = iso_transfer_cb;
    t->context = m;
    t->num_bytes = total;
    t->timeout_ms = 0;
    size_t pos = 0;
    for (uint32_t i = 0; i < num_packets; i++) {
      uint32_t want = m->len[i];
      if (dir_in && mps) want = ((want + mps - 1) / mps) * mps;
      t->isoc_packet_desc[i].num_bytes = want;
      if (!dir_in && want) {
        if (m->off[i] + want <= length) memcpy(t->data_buffer + pos, out + m->off[i], want);
        else memset(t->data_buffer + pos, 0, want);
      }
      pos += want;
    }
    s_iso_inflight[m->slot]++;
    esp_err_t err = usb_host_transfer_submit(t);
    if (err == ESP_OK) {
      for (int i = 0; i < kIsoLiveMax; i++) if (!s_iso_live[i]) { s_iso_live[i] = m; break; }
      if (!dir_in) {
        uint8_t sl = m->slot;
        if (s_iso_inflight[sl] == 1 && s_iso_ahead_ms[sl] <= 0) {   // stream (re)start
          s_iso_lead_target[sl] = kIsoLeadMs; s_iso_played_ms[sl] = 0;
        }
        if (s_iso_ahead_ms[sl] < s_iso_lead_target[sl] && s_iso_def_n[sl] == 0) {
          this->send_iso_ok_(m);
        } else if (s_iso_def_n[sl] < 32) {
          s_iso_deferred[sl][s_iso_def_n[sl]++] = m;
        }
      }
    } else {
      s_iso_inflight[m->slot]--;
      ESP_LOGW(TAG, "[AUDIO] iso submit ep 0x%02X failed: %s", ep_addr, esp_err_to_name(err));
      iso_release(t);
      t = nullptr;
    }
  }
  free(out);

  if (!t) {
    // Answer with the packet list anyway: Linux insists number_of_packets matches.
    s_iso_stat_err++;
    uint8_t *buf = (uint8_t *)malloc(48 + 16 * num_packets);
    if (!buf) { free(m); return false; }
    memset(buf, 0, 48 + 16 * num_packets);
    auto put = [&](size_t o, uint32_t v) { uint32_t be = htonl_(v); memcpy(buf + o, &be, 4); };
    put(0, USBIP_RET_SUBMIT); put(4, seqnum);
    put(20, (uint32_t)(ready ? -18 : -19));   // -EXDEV / -ENODEV
    put(32, num_packets); put(36, num_packets);
    for (uint32_t i = 0; i < num_packets; i++) {
      put(48 + 16 * i, m->off[i]); put(52 + 16 * i, m->len[i]);
      put(56 + 16 * i, 0); put(60 + 16 * i, (uint32_t)-18);
    }
    this->write_bytes_(buf, 48 + 16 * num_packets);
    free(buf);
    free(m);
  }
  return true;
}

void USBIPComponent::drain_iso_queue_() {
  if (!s_iso_done_queue) return;
  usb_transfer_t *t;
  while (xQueueReceive(s_iso_done_queue, &t, 0) == pdTRUE) {
    IsoMeta *m = (IsoMeta *)t->context;
    if (!m) { iso_release(t); continue; }
    s_iso_inflight[m->slot]--;
    for (int i = 0; i < kIsoLiveMax; i++) if (s_iso_live[i] == m) { s_iso_live[i] = nullptr; break; }
    if (!m->dir_in) {
      uint8_t sl = m->slot;
      if (m->acked) s_iso_ahead_ms[sl] -= m->n;
      s_iso_played_ms[sl] += m->n;
      while (s_iso_played_ms[sl] >= 8) {
        s_iso_played_ms[sl] -= 8;
        if (s_iso_lead_target[sl] < kIsoLeadMs) s_iso_lead_target[sl]++;
      }
      if (s_iso_inflight[sl] == 0 && t->status == USB_TRANSFER_STATUS_COMPLETED) s_iso_underruns++;
      // drop from the deferred FIFO if it finished before being confirmed
      for (int i = 0; i < s_iso_def_n[sl]; i++) if (s_iso_deferred[sl][i] == m) {
        memmove(&s_iso_deferred[sl][i], &s_iso_deferred[sl][i + 1], (s_iso_def_n[sl] - i - 1) * sizeof(IsoMeta *));
        s_iso_def_n[sl]--; break;
      }
    }
    if (m->acked || m->unlinked || m->gen != s_iso_gen || this->client_fd_ < 0) {   // confirmed early / cancelled / old session
      free(m); iso_release(t); continue;
    }
    const uint32_t n = m->n;
    size_t data_bytes = 0;
    if (m->dir_in) {
      for (uint32_t i = 0; i < n; i++)
        data_bytes += std::min<uint32_t>(t->isoc_packet_desc[i].actual_num_bytes, m->len[i]);
    }
    size_t sz = 48 + data_bytes + 16 * n;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (uint8_t *)malloc(sz);
    if (!buf) { free(m); iso_release(t); this->disconnect_client_(); return; }
    memset(buf, 0, 48);
    auto put = [&](size_t o, uint32_t v) { uint32_t be = htonl_(v); memcpy(buf + o, &be, 4); };

    int32_t status = 0;
    if (t->status == USB_TRANSFER_STATUS_NO_DEVICE) status = -19;        // -ENODEV
    else if (t->status == USB_TRANSFER_STATUS_CANCELED) status = -104;   // -ECONNRESET

    uint32_t actual_total = 0, errors = 0;
    size_t dpos = 48, spos = 0, dsc = 48 + data_bytes;
    for (uint32_t i = 0; i < n; i++) {
      const usb_isoc_packet_desc_t &pd = t->isoc_packet_desc[i];
      uint32_t act = std::min<uint32_t>(pd.actual_num_bytes, m->len[i]);
      int32_t pst = 0;
      if (pd.status == USB_TRANSFER_STATUS_COMPLETED) pst = 0;
      else if (pd.status == USB_TRANSFER_STATUS_SKIPPED) { pst = -18; act = 0; errors++; }   // -EXDEV
      else { pst = -71; act = 0; errors++; }                                               // -EPROTO
      if (!m->dir_in) act = (pst == 0) ? m->len[i] : 0;
      if (m->dir_in && act) { memcpy(buf + dpos, t->data_buffer + spos, act); dpos += act; }
      spos += pd.num_bytes;
      actual_total += act;
      put(dsc + 16 * i + 0, m->off[i]);
      put(dsc + 16 * i + 4, m->len[i]);
      put(dsc + 16 * i + 8, act);
      put(dsc + 16 * i + 12, (uint32_t)pst);
    }
    // IN packets dropped above shrink the data part: move the descriptors up.
    size_t real_data = dpos - 48;
    if (real_data != data_bytes) memmove(buf + 48 + real_data, buf + dsc, 16 * n);
    sz = 48 + real_data + 16 * n;

    put(0, USBIP_RET_SUBMIT); put(4, m->seqnum);
    put(20, (uint32_t)status);
    put(24, actual_total);
    put(28, 0);            // start_frame
    put(32, n);            // number_of_packets
    put(36, errors);       // error_count
    this->write_bytes_(buf, sz);
    free(buf);

    s_iso_stat_urbs++;
    s_iso_stat_err += errors;
    free(m);
    iso_release(t);
  }
  if (s_iso_stat_urbs && millis() - s_iso_stat_last_ms > 5000) {
    s_iso_stat_last_ms = millis();
    ESP_LOGI(TAG, "[AUDIO] iso URBs answered: %lu, packet errors: %lu, underruns: %lu, playback lead %d ms, deferred %u, in flight %d",
             (unsigned long)s_iso_stat_urbs, (unsigned long)s_iso_stat_err, (unsigned long)s_iso_underruns, s_iso_ahead_ms[s_iso_last_slot], (unsigned)s_iso_def_n[s_iso_last_slot], s_iso_inflight[s_iso_last_slot]);
  }
  // Top the lead back up: confirm the oldest deferred URBs (in order).
  for (int sl = 0; sl < 32; sl++) {
    while (s_iso_def_n[sl] > 0 && s_iso_ahead_ms[sl] < s_iso_lead_target[sl]) {
      IsoMeta *d = s_iso_deferred[sl][0];
      memmove(&s_iso_deferred[sl][0], &s_iso_deferred[sl][1], (s_iso_def_n[sl] - 1) * sizeof(IsoMeta *));
      s_iso_def_n[sl]--;
      if (!d->unlinked && d->gen == s_iso_gen && this->client_fd_ >= 0) this->send_iso_ok_(d);
    }
  }
}

// Early "completed" reply for a playback URB that is queued on the USB pipe.
void USBIPComponent::send_iso_ok_(IsoMeta *m) {
  const uint32_t n = m->n;
  size_t sz = 48 + 16 * n;
  uint8_t buf[48 + 16 * 64];
  memset(buf, 0, 48);
  auto put = [&](size_t o, uint32_t v) { uint32_t be = htonl_(v); memcpy(buf + o, &be, 4); };
  uint32_t total = 0;
  for (uint32_t i = 0; i < n; i++) {
    put(48 + 16 * i, m->off[i]); put(52 + 16 * i, m->len[i]);
    put(56 + 16 * i, m->len[i]); put(60 + 16 * i, 0);
    total += m->len[i];
  }
  put(0, USBIP_RET_SUBMIT); put(4, m->seqnum); put(24, total); put(32, n);
  this->write_bytes_(buf, sz);
  m->acked = true;
  s_iso_last_slot = m->slot;
  s_iso_ahead_ms[m->slot] += n;
  s_iso_stat_urbs++;
}

// Stop in-flight iso transfers on an interface before its alt setting changes
// (the host library refuses to release an interface with busy endpoints).
void USBIPComponent::iso_stop_interface_(uint8_t iface_num) {
  if (!usb_device_hdl || !g_usb_pipes_active) return;
  for (uint8_t k = 0; k < this->usb_device_.num_endpoints; k++) {
    const EndpointInfo &e = this->usb_device_.endpoints[k];
    if (e.iface != iface_num || (e.attributes & 0x03) != 0x01) continue;
    uint8_t slot = iso_slot(e.address);
    // Linux has stopped submitting (it unlinks first); in-flight iso URBs finish
    // on their own within a few 1 ms frames. Wait for them instead of halting
    // the pipe (halt/flush on a running iso pipe is not safe in the HCD).
    for (int w = 0; w < 100 && s_iso_inflight[slot] > 0; w++) {
      vTaskDelay(pdMS_TO_TICKS(2));
      this->drain_iso_queue_();
    }
    if (s_iso_inflight[slot] > 0)
      ESP_LOGW(TAG, "[AUDIO] ep 0x%02X still has %d iso URBs in flight", e.address, s_iso_inflight[slot]);
  }
  this->drain_iso_queue_();
}

}  // namespace usbip
}  // namespace esphome
