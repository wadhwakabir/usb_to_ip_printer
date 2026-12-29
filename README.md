# USB-to-IP Printer Bridge (ESP32-S3)

Turn any USB printer into a network printer. An ESP32-S3 accepts print jobs
over Wi-Fi on TCP port 9100 (RAW/AppSocket protocol) and forwards the data to
a USB printer via the host port. Printer responses (PJL status, etc.) are read
from the USB bulk IN endpoint and relayed back to the TCP client, providing
full **bidirectional communication**.

> **Canon G1010 is used as the reference printer.** The bridge works with any
> USB printer that exposes bulk endpoints (virtually all of them).

## How it works

```
macOS/Linux  ──IPP──▶  Docker CUPS  ──Gutenprint──▶  socket:9100  ──WiFi──▶  ESP32  ──USB──▶  Canon G1010
                        (port 6310)    (G1000 driver)               (TCP)
```

The Docker container runs Linux CUPS + Gutenprint 5.3.4 and processes print
jobs independently of the host OS. This is necessary on macOS 27+ where the
CUPS filter sandbox blocks Canon's `Raster2CanonIJS` filter from opening any
TCP socket, producing 0 bytes of output — no workaround exists on the macOS
side.

The ESP32 bridges TCP port 9100 to the printer's USB endpoint. It is a pure
byte-shuttle: no printer-specific firmware, no driver logic.

## Features

- **Bidirectional USB** — print data flows to the printer via bulk OUT;
  printer responses return via bulk IN and are relayed back to the TCP client
- **WiFi STA with AP fallback** — connects to an existing network or creates
  its own access point when no credentials are configured
- **mDNS advertisement** — `_printer._tcp` service record, reachable as
  `esp32-printer.local`
- **512 KB PSRAM ring buffer** — read-ahead buffer with a 64 KB pre-fill gate
  to smooth WiFi jitter before USB output begins
- **Dedicated FreeRTOS tasks** — drain task (core 0) for USB OUT, receive task
  (core 1) for USB IN polling
- **TCP debug console** on port 2323 — inspect live status, recover from USB
  faults, and reboot remotely
- **NeoPixel RGB LED** status indication
- **Native unit tests** for the ring buffer (runs on host, no hardware needed)

## Quick Start

### 1. Flash the ESP32

```bash
# Copy .env.example to .env and set your WiFi credentials
cp .env.example .env   # edit STA_SSID and STA_PASS

make flash             # compile + upload
make monitor           # watch it boot and get the IP
```

No static config. On first boot with no `.env`, the device creates a setup AP
(`esp32-printer` / `printprint`) with a captive portal — connect from a phone
browser and enter your home WiFi credentials.

### 2. Start the print server

```bash
docker compose up -d print-server
```

### 3. Add the printer on macOS

```bash
scripts/add-printer-macos.sh
```

Or manually:

```bash
lpadmin -p CanonG1010-Docker -E \
  -v ipp://localhost:6310/printers/CanonG1010 \
  -m everywhere
lpoptions -d CanonG1010-Docker
```

Print from any app. The Docker container handles driver rendering; the ESP32
forwards the bytes to the printer over USB.

---

## Setup Details

### Wi-Fi provisioning

Credentials can be pre-seeded at build time via `.env`:

```
STA_SSID=YourNetwork
STA_PASS=YourPassword
```

PlatformIO injects them as build flags; the firmware writes them to NVS on
first boot if NVS is empty. The `.env` file is gitignored — never commit it.

If no `.env` is provided, credentials are provisioned at first boot via the
captive portal (see Quick Start). To re-provision later:

```bash
nc <device-ip> 2323
esp32-print> forget-wifi
```

### Wire the USB printer

Connect the printer to the ESP32-S3's **USB host port** (not the
UART/programming port used for flashing). The printer must be powered before
the ESP32 starts, or plugged in while it is running — it auto-detects
attach/detach.

### Docker print server

The print server runs Linux CUPS + Gutenprint inside an `linux/amd64` Ubuntu
24.04 container. On Apple Silicon, Docker Desktop provides QEMU transparently.

```bash
docker compose up -d print-server      # start (auto-restarts on reboot)
docker compose logs -f print-server    # watch logs
```

If the macOS printer queue becomes disabled (can happen after sleep/wake):

```bash
cupsenable CanonG1010-Docker && cupsaccept CanonG1010-Docker
```

If the ESP32 IP changes, find the new one and update `docker-compose.yml`:

```bash
dns-sd -G v4 esp32-printer.local      # find current IP
# then update PRINTER_URI in docker-compose.yml and:
docker compose restart print-server
```

### Linux (direct CUPS)

Linux users can skip Docker and add the printer directly:

```bash
lpadmin -p CanonG1010 -E \
  -v "socket://esp32-printer.local:9100" \
  -m "gutenprint.5.3://bjc-G1000-series/expert" \
  -D "Canon G1010 (WiFi Bridge)"
lpoptions -d CanonG1010
```

Requires `printer-driver-gutenprint` (Ubuntu/Mint: `sudo apt install
printer-driver-gutenprint`).

### Windows

1. Settings → Bluetooth & devices → Printers & scanners → Add device → Add
   manually
2. Select **Add a printer using a TCP/IP address or hostname**
3. Address: `esp32-printer.local` — Protocol: **Raw** — Port: **9100**
4. Install the driver for your printer model

---

## Building and Flashing

| Command          | Purpose                                      |
|------------------|----------------------------------------------|
| `make build`     | Compile firmware                             |
| `make flash`     | Compile + flash to connected ESP32-S3        |
| `make monitor`   | Open serial monitor (115200 baud)            |
| `make dev`       | Flash then open monitor                      |
| `make test`      | Run native unit tests                        |
| `make ports`     | List attached USB serial devices             |
| `make doctor`    | Check environment for required tools         |
| `make clean`     | Remove build artefacts                       |

The Makefile auto-detects whether to use a local PlatformIO install or Docker.
Flashing always uses a local PlatformIO install (Docker cannot reliably forward
USB on macOS).

---

## Debug Console

```bash
nc <esp32-ip> 2323
```

| Command       | Description                                                    |
|---------------|----------------------------------------------------------------|
| `status`      | Full bridge status (network, USB, job, buffer, heap)           |
| `net`         | Mode / SSID / IP / RSSI                                        |
| `usb`         | USB counters, endpoints, last error                            |
| `job`         | Current job byte/chunk counters                                |
| `buf`         | Ring buffer usage and drain state                              |
| `heap`        | Free heap, uptime, boot count, reset reason                    |
| `clear-error` | Clear a stuck USB drain error after reattaching the printer    |
| `forget-wifi` | Erase saved Wi-Fi credentials and reboot into the setup portal |
| `reboot`      | Restart the ESP32                                              |
| `help`        | List all commands                                              |

---

## Troubleshooting

**Job completes but nothing prints.** Run `usb` on the debug console. If
`faulted=yes`, power-cycle the printer, then `clear-error` and reprint.

**Orange LED / "No USB printer attached".** Verify the printer is powered and
the cable goes to the ESP32's **host** USB port. Some printers need 30–60 s
after power-on to enumerate.

**Print stalls mid-page.** Usually WiFi jitter with a large job. Check `buf`;
if `used` is at max persistently, move the ESP32 closer to the AP.

**Device unreachable after reboot.** After ~2 minutes of failed STA reconnect,
the firmware brings up the setup AP (`esp32-printer` / `printprint`) at
`http://192.168.4.1`.

**macOS printer queue disabled.** Run:
```bash
cupsenable CanonG1010-Docker && cupsaccept CanonG1010-Docker
```

---

## LED Status

| Color / Pattern     | State             | Meaning                       |
|---------------------|-------------------|-------------------------------|
| White (solid)       | Booting           | Firmware initializing         |
| Blue (blinking)     | WifiConnecting    | Connecting to WiFi            |
| Purple (blinking)   | AccessPointReady  | AP mode active, waiting       |
| Orange (blinking)   | WaitingForPrinter | WiFi up, no USB printer yet   |
| Green (solid)       | Ready             | Ready for print jobs          |
| Cyan (solid)        | ClientConnected   | TCP client connected          |
| Yellow (fast blink) | Printing          | Receiving / printing data     |
| Green (fast blink)  | JobComplete       | Job finished successfully     |
| Red (fast blink)    | Error             | USB or system error           |

---

## Project Structure

```
src/
  main.cpp                    # WiFi, captive portal, TCP servers, LED, tasks
  usb_printer_bridge.cpp      # USB host driver (ESP-IDF USB Host Library)
include/
  ring_buffer.h               # Header-only lock-free ring buffer
  usb_printer_bridge.h        # USB host printer bridge API
test/
  test_ring_buffer/
    test_main.cpp             # Native unit tests (100+ tests)
docker/
  print-server/
    Dockerfile                # Ubuntu 24.04 + CUPS + Gutenprint 5.3.4
    entrypoint.sh             # Configures CUPS queue on startup
    cupsd.conf                # CUPS config (network access, no sandbox)
boards/
  esp32-s3-n16r8.json         # Custom board definition (16 MB flash, 8 MB PSRAM)
partitions/
  default_16MB.csv            # Partition table with dual OTA slots
scripts/
  add-printer-macos.sh        # One-shot macOS printer registration
  load_env.py                 # PlatformIO pre-build: injects .env into build flags
Dockerfile                    # ESP32 firmware build + native test runner
docker-compose.yml            # print-server, build, and test services
CanonIJG1000series.ppd.gz     # Canon G1010 PPD (for Linux direct CUPS use)
platformio.ini                # Build config (esp32-s3-n16r8 + native-tests)
setup.html                    # End-user setup guide
```
