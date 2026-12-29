#!/usr/bin/env bash
# Install and configure CUPS + Gutenprint on Raspberry Pi for wireless Canon G1010 printing.
# Printer jobs are forwarded via socket to the ESP32 USB bridge.
#
# Usage:
#   chmod +x rpi-cups-setup.sh
#   sudo ./rpi-cups-setup.sh [ESP32_IP]
#
# Default ESP32 IP: 192.168.10.102
# Printer is advertised via Bonjour/AirPrint — any device on the LAN discovers it automatically.

set -euo pipefail

ESP32_IP="${1:-192.168.10.102}"
PRINTER_NAME="CanonG1010"
PRINTER_MODEL="gutenprint.5.3://bjc-G1000-series/expert"
PRINTER_DESC="Canon PIXMA G1010"
PRINTER_LOC="ESP32 WiFi Bridge"

echo "[setup] Installing CUPS + Gutenprint ..."
apt-get update -qq
apt-get install -y --no-install-recommends \
    cups \
    cups-bsd \
    cups-filters \
    printer-driver-gutenprint \
    avahi-daemon

# Add the invoking user (and 'pi' if present) to lpadmin so CUPS admin works without root
for u in "${SUDO_USER:-}" pi; do
    [ -n "$u" ] && id "$u" &>/dev/null && usermod -aG lpadmin "$u" && echo "[setup] Added $u to lpadmin"
done

echo "[setup] Writing /etc/cups/cupsd.conf ..."
cat > /etc/cups/cupsd.conf <<'EOF'
# CUPS config for Raspberry Pi LAN print server.
# Listens on all interfaces; advertises via Bonjour so macOS/iOS/Android
# see the printer as AirPrint without any manual configuration.

Port 631
Listen /run/cups/cups.sock
ServerName rpi.local
ServerAlias *

# Bonjour/AirPrint advertisement via Avahi
Browsing Yes
BrowseLocalProtocols dnssd

DefaultEncryption Never
LogLevel warn

# Allow any host on 192.168.x.x to browse, print, and admin
<Location />
  Order allow,deny
  Allow localhost
  Allow 192.168.0.0/16
</Location>

<Location /admin>
  Order allow,deny
  Allow localhost
  Allow 192.168.0.0/16
</Location>

<Location /admin/conf>
  AuthType Default
  Require user @SYSTEM
  Order allow,deny
  Allow localhost
  Allow 192.168.0.0/16
</Location>

MaxJobs 50
MaxJobsPerUser 0
MaxJobsPerPrinter 0
EOF

echo "[setup] Starting CUPS ..."
systemctl enable cups
systemctl restart cups

# Wait for CUPS socket
for i in $(seq 1 20); do [ -S /run/cups/cups.sock ] && break; sleep 0.5; done
[ -S /run/cups/cups.sock ] || { echo "[setup] ERROR: CUPS socket never appeared"; exit 1; }

echo "[setup] Adding printer '$PRINTER_NAME' → socket://${ESP32_IP}:9100 ..."
lpadmin -x "$PRINTER_NAME" 2>/dev/null || true
lpadmin -p "$PRINTER_NAME" -E \
    -v "socket://${ESP32_IP}:9100" \
    -m "$PRINTER_MODEL" \
    -D "$PRINTER_DESC" \
    -L "$PRINTER_LOC"

lpoptions -d "$PRINTER_NAME"

echo "[setup] Ensuring Avahi is running (for mDNS/AirPrint) ..."
systemctl enable avahi-daemon
systemctl restart avahi-daemon

echo ""
echo "============================================================"
echo " Done. Canon G1010 is live at:"
echo "   ipp://rpi.local:631/printers/$PRINTER_NAME"
echo ""
echo " macOS/iOS/Android: printer appears automatically via AirPrint."
echo ""
echo " Manual macOS add (if Bonjour is blocked):"
echo "   lpadmin -p CanonG1010-RPi -E \\"
echo "     -v ipp://192.168.10.172:631/printers/$PRINTER_NAME \\"
echo "     -m everywhere"
echo ""
echo " Verify CUPS web UI:  http://rpi.local:631"
echo " ESP32 target:        socket://${ESP32_IP}:9100"
echo "============================================================"
