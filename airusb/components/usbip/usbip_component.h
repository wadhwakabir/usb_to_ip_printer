#pragma once

#include "esphome/core/defines.h"
#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>

namespace esphome {
namespace usbip {

// USB/IP Protocol version
static constexpr uint16_t USBIP_VERSION = 0x0111;

// USB/IP operation codes
enum USBIPOpCode : uint16_t {
  OP_REQ_DEVLIST = 0x8005,
  OP_REP_DEVLIST = 0x0005,
  OP_REQ_IMPORT = 0x8003,
  OP_REP_IMPORT = 0x0003,
  USBIP_CMD_SUBMIT = 0x0001,
  USBIP_RET_SUBMIT = 0x0003,
  USBIP_CMD_UNLINK = 0x0002,
  USBIP_RET_UNLINK = 0x0004,
};

// USB/IP status codes
enum USBIPStatus : uint32_t {
  ST_OK = 0x00000000,
  ST_NA = 0x00000001,
};

// USB/IP header
struct __attribute__((packed)) USBIPHeader {
  uint16_t version;
  uint16_t command;
  uint32_t status;
};

// USB device path info for DEVLIST
struct __attribute__((packed)) USBIPDeviceInfo {
  char path[256];
  char busid[32];
  uint32_t busnum;
  uint32_t devnum;
  uint32_t speed;
  uint16_t idVendor;
  uint16_t idProduct;
  uint16_t bcdDevice;
  uint8_t bDeviceClass;
  uint8_t bDeviceSubClass;
  uint8_t bDeviceProtocol;
  uint8_t bConfigurationValue;
  uint8_t bNumConfigurations;
  uint8_t bNumInterfaces;
};

// USB interface info
struct __attribute__((packed)) USBIPInterfaceInfo {
  uint8_t bInterfaceClass;
  uint8_t bInterfaceSubClass;
  uint8_t bInterfaceProtocol;
  uint8_t padding;
};

// USBIP_RET_SUBMIT header
struct __attribute__((packed)) USBIPRetSubmit {
  uint32_t command;
  uint32_t seqnum;
  uint32_t devid;
  uint32_t direction;
  uint32_t ep;
  uint32_t status;
  uint32_t actual_length;
  uint32_t start_frame;
  uint32_t number_of_packets;
  uint32_t error_count;
  uint8_t setup[8];
};

// USBIP_RET_UNLINK header
struct __attribute__((packed)) USBIPRetUnlink {
  uint32_t command;
  uint32_t seqnum;
  uint32_t devid;
  uint32_t direction;
  uint32_t ep;
  uint32_t status;
  uint8_t padding[24];
};

// USB device speed (matching Linux USB/IP values)
enum USBIPSpeed : uint32_t {
  USBIP_SPEED_LOW = 1,
  USBIP_SPEED_FULL = 2,
  USBIP_SPEED_HIGH = 3,
};

// Client connection state
enum ClientState {
  CLIENT_STATE_IDLE,
  CLIENT_STATE_DEVLIST,
  CLIENT_STATE_ATTACHED,
};

// Interface descriptor info
struct InterfaceInfo {
  uint8_t interface_number{0};
  uint8_t interface_class{0};
  uint8_t interface_subclass{0};
  uint8_t interface_protocol{0};
};

// Endpoint info
struct EndpointInfo {
  uint8_t address{0};
  uint8_t attributes{0};
  uint16_t max_packet_size{64};
  uint8_t interval{0};
  uint8_t iface{0xFF};       // interface number this endpoint belongs to
  uint8_t alt{0};            // alternate setting this endpoint belongs to
};

// Stored USB device information
struct USBDevice {
  bool connected{false};
  bool enumerated{false};
  uint8_t dev_addr{0};
  uint16_t vid{0};
  uint16_t pid{0};
  uint16_t bcd_device{0};
  uint8_t device_class{0};
  uint8_t device_subclass{0};
  uint8_t device_protocol{0};
  uint8_t max_packet_size0{8};
  uint8_t num_configurations{1};
  uint8_t current_configuration{0};
  uint8_t num_interfaces{0};
  USBIPSpeed speed{USBIP_SPEED_FULL};

  // Interface info (alt-setting 0 of each interface, up to 8)
  InterfaceInfo interfaces[8];

  // Endpoint info (up to 16 endpoints)
  EndpointInfo endpoints[16];
  uint8_t num_endpoints{0};

  // Device descriptors (cached)
  std::vector<uint8_t> device_descriptor;
  std::vector<uint8_t> config_descriptor;
};

class USBIPComponent : public Component {
 public:
  USBIPComponent();
  ~USBIPComponent();

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_port(uint16_t port) { this->port_ = port; }
  // GPIO that switches 5 V on the USB-A port (e.g. a load-switch EN pin). -1 = no switch on this board.
  void set_vbus_pin(int pin) { this->vbus_pin_ = pin; }
  void set_usb_audio(bool en) { this->usb_audio_ = en; }
#ifdef USE_USBIP_AIRPLAY
  void set_airplay(const std::string &name) { this->airplay_name_ = name; }
#endif

  /// Returns true if bulk OUT or IN data was transferred within the last window_ms milliseconds.
  bool is_printing(uint32_t window_ms = 250) const {
    uint32_t last = this->last_out_ms_.load(std::memory_order_relaxed);
    return last != 0 && (millis() - last) < window_ms;
  }

  uint64_t get_bytes_out() const { return this->bytes_out_.load(std::memory_order_relaxed); }
  uint64_t get_bytes_in() const { return this->bytes_in_.load(std::memory_order_relaxed); }

  // Read-only state for diagnostic sensors in printer.yaml (local addition)
  bool is_usb_device_ready() const { return this->usb_device_.connected && this->usb_device_.enumerated; }
  bool is_client_attached() const { return this->client_state_ == CLIENT_STATE_ATTACHED; }

  // USB Host callbacks
  void on_device_connected(uint8_t dev_addr);
  void on_device_disconnected(uint8_t dev_addr);

 protected:
  // Dedicated TCP client task (see tcp_client_task_fn in .cpp)
  friend void tcp_client_task_fn(void *arg);

  // Network handling
  void start_server_();
  void handle_client_();
  void disconnect_client_();
  void graceful_disconnect_client_();  // FIN instead of RST — prevents Windows BSOD
  void drain_urb_response_queue_();  // Send completed async Bulk IN responses to Windows
  void drain_iso_queue_();           // Send completed isochronous (audio) responses

  // Protocol handling
  bool handle_devlist_request_();
  bool handle_import_request_();
  bool handle_urb_();

  // USB/IP message helpers
  void send_devlist_response_();
  void send_import_response_(bool success);
  void send_urb_response_(uint32_t seqnum, int32_t status, const uint8_t *data, uint32_t length);

  // USB host handling
  void usb_host_init_();
  void usb_hw_install_();
  bool enumerate_device_(uint8_t dev_addr);
  void init_printer_device_();

  // USB transfer helpers
  bool handle_control_transfer_(uint32_t seqnum, const uint8_t *setup_data, uint32_t data_length,
                                const uint8_t *out_data);
  bool handle_bulk_transfer_(uint32_t seqnum, uint32_t ep, uint32_t direction,
                             const uint8_t *data, uint32_t length);
  bool handle_iso_transfer_(uint32_t seqnum, uint32_t ep, uint32_t direction,
                            uint32_t length, uint32_t num_packets);
  void iso_stop_interface_(uint8_t iface_num);
  void send_iso_ok_(struct IsoMeta *m);

  // Utility functions
  static uint16_t htons_(uint16_t value);
  static uint32_t htonl_(uint32_t value);
  static uint16_t ntohs_(uint16_t value);
  static uint32_t ntohl_(uint32_t value);

  bool read_bytes_(uint8_t *buffer, size_t length, uint32_t timeout_ms = 1000);
  bool write_bytes_(const uint8_t *buffer, size_t length);

  // Configuration
  uint16_t port_{3240};
  int vbus_pin_{-1};
  bool usb_audio_{false};
#ifdef USE_USBIP_AIRPLAY
  std::string airplay_name_;
#endif
  uint8_t port_recycle_state_{0};
  uint32_t port_recycle_ms_{0};

  // Server state (using BSD sockets)
  int server_fd_{-1};
  int client_fd_{-1};
  ClientState client_state_{CLIENT_STATE_IDLE};
  uint32_t client_attached_ms_{0};

  // USB device state
  USBDevice usb_device_;
  bool usb_host_initialized_{false};
  void *usb_host_client_hdl_{nullptr};

  // Deferred USB host + server start — waits until the network is up
  bool usb_deferred_init_done_{false};

  // Timestamp (millis) of the most recent Bulk OUT/IN transfer for activity indication
  std::atomic<uint32_t> last_out_ms_{0};
  std::atomic<uint64_t> bytes_out_{0};
  std::atomic<uint64_t> bytes_in_{0};
};

// Global component reference for callbacks
extern USBIPComponent *g_usbip_component;

}  // namespace usbip
}  // namespace esphome
