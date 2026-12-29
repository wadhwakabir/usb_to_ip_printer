#pragma once

// --- Station mode (connect to your home/office Wi-Fi) ---
#define WIFI_STA_SSID     "YourSSID"
#define WIFI_STA_PASSWORD "YourPassword"

// --- Fallback access point (if station fails or SSID is empty) ---
#define WIFI_AP_SSID     "ESP32-Print-Bridge"
#define WIFI_AP_PASSWORD "printbridge"

// --- mDNS hostname (reachable as <hostname>.local) ---
#define PRINTER_HOSTNAME "esp32-printer"