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

# Notice a dead link (e.g. the ESP32 restarted) in ~35 s instead of 2 h, so the watchdog reattaches
sudo tee /etc/sysctl.d/90-usbip-keepalive.conf > /dev/null << 'SYSCTL'
net.ipv4.tcp_keepalive_time = 20
net.ipv4.tcp_keepalive_intvl = 5
net.ipv4.tcp_keepalive_probes = 3
SYSCTL
sudo sysctl -q -p /etc/sysctl.d/90-usbip-keepalive.conf

echo "=== 4b. Allow IPv6 link-local in CUPS (for macOS clients) ==="
if ! grep -q "Allow @LOCAL" /etc/cups/cupsd.conf; then
  sudo sed -i 's/Allow 192.168.0.0\/16/Allow 192.168.0.0\/16\n  Allow @LOCAL/g' /etc/cups/cupsd.conf
fi
# Wait for the printer if the USB/IP link is down: retry every 30 s, 20 times
grep -q "^JobRetryInterval" /etc/cups/cupsd.conf || echo "JobRetryInterval 30" | sudo tee -a /etc/cups/cupsd.conf > /dev/null
grep -q "^JobRetryLimit" /etc/cups/cupsd.conf || echo "JobRetryLimit 20" | sudo tee -a /etc/cups/cupsd.conf > /dev/null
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

# Plain paper defaults. StpDensity is kept but has no effect on this printer (see README).
# Set with lpadmin so it applies to jobs from any device (lpoptions is local to the Pi).
# StpDensity is in thousandths: 700 = 70%, None = driver default (100%). Photos: use the Photo queue.
sudo lpadmin -p "${PRINTER_NAME}" \
  -o PageSize=A4 -o MediaType=Plain \
  -o StpDensity=700 \
  -o StpQuality=Standard \
  -o StpColorCorrection=None

echo "=== 6. Create Photo and B&W queues ==="
sudo lpadmin -p "${PRINTER_NAME}_Photo" -E \
  -v "${USB_URI:-usb://Canon/G1010%20series}" \
  -m "gutenprint.5.3://bjc-G1000-series/expert" \
  -D "Canon G1010 Photo" -L "Home Printer" \
  -o printer-is-shared=true -o printer-error-policy=retry-job \
  -o PageSize=A4 -o MediaType=PhotoPlusGloss2 -o StpDensity=None -o StpQuality=Standard \
  -o StpColorCorrection=None -o ColorModel=RGB
sudo lpadmin -p "${PRINTER_NAME}_BW" -E \
  -v "${USB_URI:-usb://Canon/G1010%20series}" \
  -m "gutenprint.5.3://bjc-G1000-series/expert" \
  -D "Canon G1010 B&W" -L "Home Printer" \
  -o printer-is-shared=true -o printer-error-policy=retry-job \
  -o PageSize=A4 -o MediaType=Plain -o StpDensity=700 -o StpQuality=Standard \
  -o StpColorCorrection=None -o ColorModel=Gray
# Remove the colour modes so no client can send this queue colour
BW_PPD=$(mktemp)
sudo cat "/etc/cups/ppd/${PRINTER_NAME}_BW.ppd" \
  | sed -E '/^\*ColorModel (RGB|CMY|CMYK|KCMY)\//d; s/^(\*ColorDevice:[[:space:]]*)True/\1False/' > "$BW_PPD"
sudo lpadmin -p "${PRINTER_NAME}_BW" -P "$BW_PPD" -o printer-is-shared=true
rm -f "$BW_PPD"

echo ""
echo "=== Done ==="
lpstat -p "${PRINTER_NAME}" -v
echo ""
echo "Print a test page with:"
echo "  lp -d ${PRINTER_NAME} /usr/share/cups/data/testprint"
