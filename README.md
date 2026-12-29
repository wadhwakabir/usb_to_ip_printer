# Wireless Printer Bridge — Canon PIXMA G1010

Three approaches on separate branches. All use the same ESP32-S3 N16R16 hardware.

## Branches at a glance

| Branch | Approach | AirPrint | Glossy/Borderless | Quality control | RPi needed |
|---|---|---|---|---|---|
| `main` | ESP32 raw socket + Docker CUPS | ❌ | ✅ | ✅ Gutenprint | ❌ |
| `main-v2` | ESP32 airusb USB/IP + RPi CUPS | ❌ (IPP/Mopria) | ✅ | ✅ Gutenprint | ✅ |
| `main-v3` | ESP32 native AirPrint (no RPi) | ✅ | ❌ plain only | ⚠️ 300/600 dpi | ❌ |

**Daily driver: `main-v2`** — full Gutenprint options, Mac + Android.  
**Phone convenience: `main-v3`** — native AirPrint from iPhone/iPad, no infrastructure needed.

---

## main-v2 — airusb USB/IP + RPi CUPS (current working setup)

```
Any device → IPP/Mopria → RPi CUPS → Gutenprint → USB/IP → ESP32-S3 → USB → G1010
```

### ESP32 is currently flashed with: **airusb (v2)**

### Setup

**1. Flash ESP32-S3**

Fill `airusb/secrets.yaml` (gitignored — copy from template):
```yaml
wifi_ssid: "YourSSID"
wifi_password: "YourPassword"
ota_password: "change-me"
api_encryption_key: "generate-with: esphome generate-apikey"
```

Flash:
```bash
SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1 \
  esphome run airusb/printer.yaml --device /dev/cu.usbmodem*
```

OTA (after first USB flash):
```bash
SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1 \
  esphome run airusb/printer.yaml --device esp32-printer.local
```

> `SCONS_LIB_DIR` is required — without it, PlatformIO removes tool-scons mid-build
> causing a `ModuleNotFoundError: No module named 'SCons.Tool.FortranCommon'` error.

**2. Set up Raspberry Pi** (one-time)

```bash
scp scripts/rpi-v2/setup-usbip-cups.sh rpi:/tmp/
ssh rpi 'sudo bash /tmp/setup-usbip-cups.sh esp32-printer.local'
```

The script installs `usbip` + `printer-driver-gutenprint`, loads `vhci-hcd`,
attaches the printer, installs a watchdog systemd unit, and creates the CUPS queue.

**3. Add printer on macOS**

```bash
lpadmin -p CanonG1010 -E \
  -v ipp://rpi.local:631/printers/CanonG1010 \
  -m everywhere -D "Canon PIXMA G1010"
lpoptions -d CanonG1010
```

**Android:** Mopria Print Service auto-discovers the RPi CUPS queue via mDNS.

### Print options (Gutenprint)

```bash
# Glossy A4 photo
lp -d CanonG1010 -o MediaType=GlossyPaperStandard -o StpImageType=Photo photo.pdf

# High quality plain paper
lp -d CanonG1010 -o StpQuality=Standard document.pdf

# Draft / fast
lp -d CanonG1010 -o StpQuality=Fast document.pdf
```

### Troubleshooting

| Symptom | Fix |
|---|---|
| USB/IP drops between jobs | Watchdog auto-reattaches in 10 s. Force: `ssh rpi 'sudo systemctl restart usbip-printer'` |
| Mac job forbidden / held | RPi needs `Allow @LOCAL` in `/etc/cups/cupsd.conf` (setup script adds this) |
| esphome FortranCommon build error | Always prefix: `SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1` |
| Printer queue disabled on Mac | `cupsenable CanonG1010 && cupsaccept CanonG1010` |

---

## main-v3 — Native AirPrint (no RPi)

```
iPhone / iPad / Mac / Android → AirPrint / Mopria → ESP32-S3 → USB → G1010
```

Based on [ngxson/esp32-usb-to-airprint](https://github.com/ngxson/esp32-usb-to-airprint).
Canon G1010 support added in upstream [PR #12](https://github.com/ngxson/esp32-usb-to-airprint/pull/12) (merged Dec 2026).

**Limitations vs main-v2:**
- Plain paper only (no glossy, no photo media)
- A4 and Letter only
- 300 or 600 dpi only
- No borderless printing

### Setup

**1. Flash ESP32-S3**

```bash
cd airprint
cp .env.example .env
# Edit .env: set WIFI_SSID and WIFI_PASSWORD
pio run -e esp32s3 -t upload --upload-port /dev/cu.usbmodem*
```

OTA (after first USB flash with `MODE=debug`):
```bash
cd airprint
pio run -e esp32s3 -t ota
```

Watch logs:
```bash
pio run -e esp32s3 -t logs
```

**2. Add printer**

Printer appears as **"Canon G1010"** in AirPrint automatically on iPhone, iPad, and Mac
(no driver or manual setup needed). Android: Mopria Print Service auto-discovers it.

Web UI available at `http://canon-g1010.local/` for status and job history.

### How the G1010 is supported

The G1010 uses a BJRaster3 stream variant called G1000 which differs from other
Canon inkjet models in two ways:
- No `ESC (T` command (MegaTank fixed ink system, no cartridge selection)
- `ESC (t` sends 7 ink slots in K,C,M,Y order (not the standard 13-slot C,M,Y,K)

These are handled by `airprint/components/canon_bjl/canon_bjl.c` via `BJL_MODEL_G1000`.

### Configuration (`airprint/.env`)

| Key | Default | Description |
|---|---|---|
| `WIFI_SSID` | _(empty)_ | 2.4 GHz WiFi network name |
| `WIFI_PASSWORD` | _(empty)_ | WiFi password |
| `PRINTER_NAME` | `Canon G1010` | Name shown in AirPrint list |
| `HOSTNAME` | `canon-g1010` | mDNS hostname (`canon-g1010.local`) |
| `MODE` | `debug` | `normal` / `debug` (OTA + remote log) / `dev` (no printer needed) |

---

## Why not canon-universal-driver (IVEC)?

The G1010 (2017) lists IVEC as a secondary protocol (`CMD:BJRaster3,IVEC`) but its
IVEC firmware implementation is incomplete. When tested with airusb + canonivec backend,
~956 KB of IVEC data was sent and the printer returned `ivec-status idle` — data received
but silently discarded. The G1010 is not in [canon-universal-driver's supported models](https://github.com/noble6/canon-universal-driver/blob/main/docs/SUPPORTED_MODELS.md)
(list starts at G1020, the first model with full IVEC support).

BJRaster3 (Gutenprint / esp32-usb-to-airprint) is the correct protocol for G1010.

---

## Project Structure

```
airusb/
  printer.yaml              ESPHome config (ESP32-S3 N16R16, airusb USB/IP)
  secrets.yaml              WiFi/OTA creds (gitignored — fill before flash)
  components/usbip/         Patched airusb component (AUTO_LOAD fix for ESPHome 2026.x)
airprint/                   Native AirPrint firmware (esp32-usb-to-airprint fork)
  .env.example              Config template — copy to .env and fill in
  components/canon_bjl/     BJRaster3 stream generator (G1010 support via BJL_MODEL_G1000)
  components/printers/      Printer driver registry (canon_pixma.c has G1010 entry)
  sdkconfig.defaults        Board config (PSRAM 80 MHz for N16R16)
scripts/
  rpi-v2/setup-usbip-cups.sh   One-shot RPi setup: usbip + Gutenprint CUPS queue
docker/                     Legacy: Docker CUPS (reference/debug only)
src/                        Legacy: original ESP32 raw socket firmware (main branch)
```
