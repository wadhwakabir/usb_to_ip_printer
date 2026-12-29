# Wireless Printer Bridge

Turn a USB Canon G1010 into a network printer. An ESP32-S3 running
[airusb](https://github.com/M-Abozaid/airusb) exposes the printer over
USB/IP; a Raspberry Pi runs CUPS + Gutenprint as the print server. Any device
on the home network can print wirelessly.

## Architecture

```
Mac / Phone / Any device
        │ IPP
        ▼
  Raspberry Pi — CUPS + Gutenprint (bjc-G1000-series)
        │ USB/IP (port 3240)  ←  vhci-hcd kernel module
        ▼
  ESP32-S3 N16R16 — airusb (ESPHome)
        │ USB Host
        ▼
  Canon PIXMA G1010
```

> **Why USB/IP over raw socket?**  
> USB/IP exposes a real virtual USB device to the RPi kernel — printer status,
> job cancel via USB SOFT_RESET, and device enumeration all work. The older
> `socket://` approach (see `main` branch) is simpler but purely a byte pipe.
>
> **Why Gutenprint, not canon-universal-driver?**  
> canon-universal-driver targets IVEC protocol (G1020+ generation).
> The G1010 (2017) lists IVEC as a secondary protocol but its firmware
> implementation is incomplete — data arrives but the job is silently dropped.
> Gutenprint uses BJRaster3, the G1010's primary protocol, and works perfectly.

## Hardware

- ESP32-S3 N16R16 (16 MB flash, 16 MB octal PSRAM)
- Raspberry Pi running Home Assistant OS (Debian trixie arm64)
- Canon PIXMA G1010 connected via USB to ESP32

## Setup

### 1. Flash ESP32-S3

Fill in `airusb/secrets.yaml` (gitignored — copy from template):

```yaml
wifi_ssid: "YourNetwork"
wifi_password: "YourPassword"
ota_password: "choose-a-password"
api_encryption_key: "base64-32-bytes"  # esphome generate-key
```

Compile and flash:

```bash
SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1 \
  esphome run airusb/printer.yaml --device /dev/cu.usbmodem*
```

> `SCONS_LIB_DIR` is required — without it PlatformIO deletes tool-scons
> mid-build causing a FortranCommon import error.

### 2. Set up Raspberry Pi

```bash
scp scripts/rpi-v2/setup-usbip-cups.sh rpi:/tmp/
ssh rpi 'sudo bash /tmp/setup-usbip-cups.sh esp32-printer.local'
```

The script:
1. Installs `usbip` + `printer-driver-gutenprint`
2. Loads `vhci-hcd` kernel module (persisted in `/etc/modules`)
3. Attaches the printer via USB/IP (`usbip attach -r esp32-printer.local -b 1-1`)
4. Installs a systemd watchdog that re-attaches on disconnect every 10 s
5. Opens CUPS to IPv6 link-local (needed for macOS clients)
6. Creates the CUPS queue with Gutenprint `bjc-G1000-series` driver

### 3. Add printer on macOS

```bash
lpadmin -p CanonG1010 -E \
  -v ipp://rpi.local:631/printers/Canon_G1010 \
  -m everywhere \
  -D "Canon G1010"
lpoptions -d CanonG1010
```

Test:

```bash
lp -d CanonG1010 /usr/share/cups/data/testprint
```

**Selecting paper type (macOS):**  
Print dialog → expand **Media & Quality** → **Media Type** → choose the loaded paper.
Gutenprint adjusts ink density automatically — no manual flags needed.

### 4. Android printing

**Plain paper documents (Mopria — no install needed):**  
Mopria Print Service is pre-installed on most Android phones (Samsung, Pixel, etc.).  
Settings → Connected Devices → Printing → Mopria Print Service → auto-discovers `Canon G1010`.

**Photo / glossy paper (CUPS Print app):**  
Mopria doesn't expose media type. Install [**CUPS Print**](https://play.google.com/store/apps/details?id=com.xcortech.cupsprint) (free) for full paper type selection:
1. Open CUPS Print → Add Printer → Manual
2. URL: `http://rpi.local:631/printers/Canon_G1010`
3. When printing → Options → Media Type → select paper loaded

## Project Structure

```
airusb/
  printer.yaml          # ESPHome config for ESP32-S3 (airusb USB/IP firmware)
  secrets.yaml          # WiFi + OTA credentials (gitignored)
  components/usbip/     # Local patched airusb component (AUTO_LOAD fix for ESPHome 2026.x)
scripts/
  rpi-v2/
    setup-usbip-cups.sh # One-shot RPi setup: usbip + Gutenprint CUPS queue
  rpi-cups-setup.sh     # Legacy: original Gutenprint-over-socket RPi setup
docker/                 # Legacy: Docker CUPS (kept for debug/reference)
  print-server/
src/                    # Legacy: original ESP32 raw socket firmware
```

## Branches

| Branch | Description |
|---|---|
| `main` | Original working setup: raw TCP socket ESP32 firmware + Docker CUPS |
| `main-v2` | Current: airusb USB/IP + RPi native CUPS (this branch) |

## Troubleshooting

**Nothing prints / job goes idle on RPi**  
Check USB/IP connection: `usbip port`. If no port in use, the watchdog will
re-attach within 10 s. Force re-attach: `sudo systemctl restart usbip-printer`.

**Mac job held / Forbidden**  
RPi CUPS needs `Allow @LOCAL` in `/etc/cups/cupsd.conf` for IPv6 link-local.
The setup script adds this automatically.

**ESP32 FortranCommon error when compiling**  
Always prefix esphome with `SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1`.
PlatformIO removes tool-scons from `packages/` mid-build; SCONS_LIB_DIR points
it to the permanent copy in `tools/` that never gets deleted.

**OTA flash after initial USB flash**  
```bash
SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1 \
  esphome run airusb/printer.yaml --device esp32-printer.local
```
