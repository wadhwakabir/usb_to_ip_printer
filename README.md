# Wireless Printer Bridge — Canon PIXMA G1010

Three approaches, each on its own branch. Pick based on your needs.

## Branches

| Branch | Approach | AirPrint | Glossy/Borderless | RPi needed |
|---|---|---|---|---|
| `main` | ESP32 raw socket + Docker CUPS | ❌ | ✅ | ❌ |
| `main-v2` | ESP32 airusb USB/IP + RPi CUPS | ❌ (IPP/Mopria) | ✅ | ✅ |
| `main-v3` | ESP32 AirPrint (esp32-usb-to-airprint) | ✅ | ❌ plain paper only | ❌ |

**Daily driver: `main-v2`** — full Gutenprint options (glossy, borderless, quality), works from Mac/Android.  
**Phone convenience: `main-v3`** — native AirPrint from iPhone/iPad, no RPi, plain paper only.

---

## main-v2 — airusb USB/IP + RPi CUPS (recommended)

```
Any device → IPP/Mopria → RPi CUPS → Gutenprint → USB/IP → ESP32-S3 → USB → G1010
```

### Setup

**1. Flash ESP32-S3**

```bash
cp airprint/.env.example airusb/secrets.yaml   # fill wifi_ssid / wifi_password
SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1 \
  esphome run airusb/printer.yaml --device /dev/cu.usbmodem*
```

**2. Set up Raspberry Pi**

```bash
scp scripts/rpi-v2/setup-usbip-cups.sh rpi:/tmp/
ssh rpi 'sudo bash /tmp/setup-usbip-cups.sh esp32-printer.local'
```

**3. Add printer on macOS**

```bash
lpadmin -p CanonG1010 -E \
  -v ipp://rpi.local:631/printers/CanonG1010 \
  -m everywhere -D "Canon PIXMA G1010"
lpoptions -d CanonG1010
```

**Android:** Mopria Print Service → auto-discovers RPi CUPS via mDNS.

### Print options (Gutenprint)

```bash
# Glossy A4 photo
lp -d CanonG1010 -o MediaType=GlossyPaperStandard -o StpImageType=Photo photo.pdf

# Borderless 4x6
lp -d CanonG1010 -o PageSize=w288h432 -o StpImageType=Photo -o MediaType=PhotoPlusGloss2 photo.jpg

# Draft quality plain paper
lp -d CanonG1010 -o StpQuality=Fast document.pdf
```

### Troubleshooting

| Symptom | Fix |
|---|---|
| USB/IP drops between jobs | Watchdog auto-reattaches in 10s. Force: `ssh rpi 'sudo systemctl restart usbip-printer'` |
| Mac job forbidden | RPi needs `Allow @LOCAL` in `/etc/cups/cupsd.conf` (setup script adds this) |
| esphome FortranCommon error | Always prefix: `SCONS_LIB_DIR=~/.platformio/tools/tool-scons/scons-local-4.11.1` |
| OTA flash | `SCONS_LIB_DIR=... esphome run airusb/printer.yaml --device esp32-printer.local` |

---

## main-v3 — Native AirPrint (no RPi)

```
iPhone/iPad/Mac → AirPrint → ESP32-S3 → USB → G1010
```

Plain paper + A4/Letter only. No glossy, no borderless. Great for quick phone prints.

### Setup

```bash
cd airprint
cp .env.example .env    # fill WIFI_SSID, WIFI_PASSWORD
pio run -e esp32s3 -t upload --upload-port /dev/cu.usbmodem*
```

Printer appears as `Canon G1010` in AirPrint on all Apple devices automatically.

OTA flash (after first USB flash with `MODE=debug`):
```bash
pio run -e esp32s3 -t ota
```

---

## Project Structure

```
airusb/
  printer.yaml              ESPHome config (ESP32-S3 N16R16, airusb USB/IP)
  secrets.yaml              WiFi/OTA creds (gitignored — fill before flash)
  components/usbip/         Patched airusb component (AUTO_LOAD fix for ESPHome 2026.x)
airprint/                   esp32-usb-to-airprint fork (native AirPrint, plain paper)
  .env.example              Config template
  components/printers/      Printer drivers (canon_pixma.c has G1010 entry)
  sdkconfig.defaults        Board config (PSRAM 80MHz for N16R16)
scripts/
  rpi-v2/setup-usbip-cups.sh   One-shot RPi setup: usbip + Gutenprint CUPS queue
docker/                     Legacy Docker CUPS (reference/debug only)
src/                        Legacy ESP32 raw socket firmware (main branch)
```
