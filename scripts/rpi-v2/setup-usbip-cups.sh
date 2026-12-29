#!/usr/bin/env bash
# RPi v2 setup: usbip + Gutenprint CUPS queue via USB/IP (airusb on ESP32-S3)
# canon-universal-driver (canonivec) was tested but doesn't support G1010 IVEC dialect.
# Gutenprint bjc-G1000-series (BJRaster3) is the working driver for G1010.
# Run once on the Raspberry Pi after flashing ESP32 with airusb firmware.
# Safe to re-run; existing CUPS queue is replaced.
set -euo pipefail

ESP32_HOST="${1:-esp32-printer.local}"
PRINTER_NAME="Canon_G1010"

echo "=== 1. Install usbip userspace tools ==="
sudo apt-get install -y usbip printer-driver-gutenprint

echo "=== 2. Load vhci-hcd kernel module ==="
sudo modprobe vhci-hcd
grep -q vhci-hcd /etc/modules || echo "vhci-hcd" | sudo tee -a /etc/modules

echo "=== 3. Attach printer via USB/IP ==="
echo "Devices on ${ESP32_HOST}:"
sudo usbip list -r "$ESP32_HOST" || { echo "ERROR: cannot reach $ESP32_HOST on port 3240"; exit 1; }
sudo usbip attach -r "$ESP32_HOST" -b 1-1
sleep 2
echo "Attached devices:"
usbip port

echo "=== 4. Install USB/IP watchdog (auto-reattach on disconnect) ==="
sudo tee /usr/local/bin/usbip-printer-watchdog.sh > /dev/null << 'SCRIPT'
#!/bin/bash
modprobe vhci-hcd
while true; do
  if ! usbip port 2>/dev/null | grep -q "Port in Use"; then
    echo "$(date): re-attaching printer..."
    usbip attach -r esp32-printer.local -b 1-1 2>&1 || true
    sleep 2
  fi
  sleep 10
done
SCRIPT
sudo chmod +x /usr/local/bin/usbip-printer-watchdog.sh

sudo tee /etc/systemd/system/usbip-printer.service > /dev/null << 'UNIT'
[Unit]
Description=USB/IP Canon G1010 watchdog
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
Restart=always
RestartSec=5
ExecStart=/usr/local/bin/usbip-printer-watchdog.sh

[Install]
WantedBy=multi-user.target
UNIT
sudo systemctl daemon-reload
sudo systemctl enable usbip-printer.service
sudo systemctl start usbip-printer.service

echo "=== 4b. Allow IPv6 link-local in CUPS (for macOS clients) ==="
if ! grep -q "Allow @LOCAL" /etc/cups/cupsd.conf; then
  sudo sed -i 's/Allow 192.168.0.0\/16/Allow 192.168.0.0\/16\n  Allow @LOCAL/g' /etc/cups/cupsd.conf
fi
sudo systemctl restart cups

echo "=== 5. Create Gutenprint CUPS queue ==="
# Discover USB device URI (USB/IP virtual device appears as usb://)
USB_URI=$(sudo /usr/lib/cups/backend/usb 2>/dev/null | grep -i canon | awk '{print $2}' | head -1)
echo "Detected URI: ${USB_URI:-usb://Canon/G1010%20series}"

sudo lpadmin -x "${PRINTER_NAME}" 2>/dev/null || true
sudo lpadmin -p "${PRINTER_NAME}" -E \
  -v "${USB_URI:-usb://Canon/G1010%20series}" \
  -m "gutenprint.5.3://bjc-G1000-series/expert" \
  -D "Canon G1010" \
  -L "Home Printer"
sudo cupsenable "${PRINTER_NAME}"
sudo cupsaccept "${PRINTER_NAME}"

# Plain paper defaults: 70% ink density prevents over-inking on normal paper.
# Override per-job with -o MediaType=PhotoPlusGloss2 -o StpDensity=10000 for photo.
sudo lpoptions -p "${PRINTER_NAME}" \
  -o MediaType=Plain \
  -o StpDensity=7000 \
  -o StpQuality=Standard \
  -o StpColorCorrection=None

echo ""
echo "=== Done ==="
lpstat -p "${PRINTER_NAME}" -v
echo ""
echo "Print a test page with:"
echo "  lp -d ${PRINTER_NAME} /usr/share/cups/data/testprint"
