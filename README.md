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

Create `airusb/secrets.yaml` (gitignored):

```yaml
wifi_ssid: "YourNetwork"
wifi_password: "YourPassword"
api_encryption_key: "base64-32-bytes"  # esphome generate-key
```

Compile and flash:

```bash
PLATFORMIO_CORE_DIR=~/.platformio-airusb \
  uvx --python 3.13 esphome==2026.12.3 run airusb/printer.yaml --device /dev/cu.usbmodem*
```

> **Normally build and install from the ESPHome dashboard on the Pi** (esp32-printer -> Install). ESPHome 2026.12 or
> later is required: updates over Wi-Fi are encrypted with the API key, there is no OTA password. ESP-IDF is pinned
> to 5.5.6 because the USB host code is not tested on 6.x. The Mac command above is a fallback (not tested on 2026.12).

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
Chrome hides this: use **More settings → Print using system dialog…**

**Or pick a ready-made printer** (works in any app, and from Windows/Android):

| Pi queue | Use |
|---|---|
| `Canon_G1010_Smart` | **Everything**: sets ink and print mode from the paper type, colour and quality you pick |
| `Canon_G1010` | Plain paper, colour |
| `Canon_G1010_Photo` | Glossy photo paper |
| `Canon_G1010_BW` | Plain paper, grayscale only |

```bash
lpadmin -p CanonG1010_Smart -E -v ipp://rpi.local:631/printers/Canon_G1010_Smart -m everywhere -D "Canon G1010 Smart"
lpoptions -d CanonG1010_Smart   # make it the default
lpadmin -p CanonG1010_Photo -E -v ipp://rpi.local:631/printers/Canon_G1010_Photo -m everywhere -D "Canon G1010 Photo"
lpadmin -p CanonG1010_BW -E -v ipp://rpi.local:631/printers/Canon_G1010_BW -m everywhere -D "Canon G1010 B&W"
```

All default to A4.

**Smart queue:** the filter `rastertog1010smart` runs on the Pi, so it works for any client. Photo paper gets
photo mode; plain paper is lightened to 90%, colour and B&W (`PLAIN_INK` in the filter). Everything has a border unless a **Borderless** paper size is
picked (A4, Letter, 4x6, 5x7, 8x10). 4x6 and 5x7 are treated as glossy even if the app sends "plain".
Install: copy `rastertog1010smart`, `make-smart-ppd.py` and `setup-smart-queue.sh` from `scripts/rpi-v2/` to the
Pi and run `setup-smart-queue.sh`.

> `StpDensity` has **no effect** on this printer: Gutenprint 5.3.4 gives identical output from 30% to 100%. The smart
> filter lightens the page instead. `StpGamma`, `StpBrightness` and `StpInkLimit` do change the output.

### 4. Windows printing (not tested yet)

Printers & scanners → Add device → Add manually → enter
`http://rpi.local:631/printers/Canon_G1010` → driver **Microsoft IPP Class Driver**.

### 5. Android printing

**Plain paper documents (Mopria — no install needed):**  
Mopria Print Service is pre-installed on most Android phones (Samsung, Pixel, etc.).  
Settings → Connected Devices → Printing → Mopria Print Service → auto-discovers `Canon G1010`.

**Photo / glossy paper (CUPS Print app):**  
Samsung phones show paper type in the built-in print screen (**More options → Media type/Paper type**), as do recent
versions of Mopria Print Service. If yours doesn't, install [**CUPS Print**](https://play.google.com/store/apps/details?id=com.xcortech.cupsprint) (free) for full paper type selection:
1. Open CUPS Print → Add Printer → Manual
2. URL: `http://rpi.local:631/printers/Canon_G1010`
3. When printing → Options → Media Type → select paper loaded

## Monitoring

The board reports to Home Assistant (ESPHome integration, key = `api_encryption_key`): printer USB,
print server link, printing, data sent, uptime, last restart reason, Wi-Fi, temperature, memory, loop time,
plus a Restart button. Live logs are in the ESPHome dashboard on the Pi.

The dashboard has its own copy: `~/homeassistant/esphome/esp32-printer.yaml` and `components/usbip/`, with the key
named `printer_api_key`. Copy changes made here to it as well.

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

**"Multiple ways to build the same target" or FortranCommon error when compiling**  
Mixed toolchain versions in `~/.platformio`. Use the build command above, with its separate
`PLATFORMIO_CORE_DIR`, and move the stale `airusb/.esphome/build` aside.

**Prints die mid-page about every 15 minutes**  
`api:` in `airusb/printer.yaml` must keep `reboot_timeout: 0s`. Without it ESPHome restarts
the board after 15 min with no API client.

**OTA flash after initial USB flash**  
```bash
PLATFORMIO_CORE_DIR=~/.platformio-airusb \
  uvx --python 3.13 esphome==2026.12.3 run airusb/printer.yaml --device esp32-printer.local
```
