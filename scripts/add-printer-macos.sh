#!/usr/bin/env bash
# add-printer-macos.sh — Register the Canon G1010 against the ESP32 print bridge
#
# Prerequisites:
#   1. Canon G1000 series CUPS driver installed
#      (mcpd-mac-g1000-16_91_0_0-ea21_3.dmg from Canon support site)
#   2. ESP32 print bridge on the same LAN, reachable as esp32-printer.local
#
# Usage:
#   scripts/add-printer-macos.sh [<hostname-or-ip>] [<queue-name>]
#
# Defaults:
#   hostname : esp32-printer.local
#   queue    : CanonG1010

set -euo pipefail

PRINTER_HOST="${1:-esp32-printer.local}"
QUEUE_NAME="${2:-CanonG1010}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PPD="$SCRIPT_DIR/../CanonIJG1000series.ppd"
CANON_FILTER="/Library/Printers/Canon/BJPrinter/Filters/Raster2CanonIJ/Raster2CanonIJS.bundle/Contents/MacOS/Raster2CanonIJS"

# ── Preflight checks ────────────────────────────────────────────────────────

if [[ "$(uname)" != "Darwin" ]]; then
  echo "ERROR: This script is for macOS only." >&2
  exit 1
fi

if [[ ! -f "$PPD" ]]; then
  echo "ERROR: PPD not found at $PPD" >&2
  echo "       Run this script from the repo root, or pass the path explicitly." >&2
  exit 1
fi

if [[ ! -f "$CANON_FILTER" ]]; then
  echo "ERROR: Canon G1000 CUPS filter not found." >&2
  echo ""
  echo "  Install the Canon G1000 series CUPS driver DMG first:"
  echo "  Search 'Canon G1000 CUPS Printer Driver Mac' on the Canon support site."
  echo "  File: mcpd-mac-g1000-16_91_0_0-ea21_3.dmg (or later)"
  echo ""
  exit 1
fi

# ── Reachability check ───────────────────────────────────────────────────────

echo "Checking $PRINTER_HOST is reachable on port 9100 ..."
if ! nc -z -w 3 "$PRINTER_HOST" 9100 2>/dev/null; then
  echo "WARNING: Cannot reach $PRINTER_HOST:9100 right now." >&2
  echo "         Make sure the bridge is powered and on the same Wi-Fi." >&2
  echo "         Continuing anyway — you can add the printer now and print later." >&2
fi

# ── Remove existing queue of the same name ───────────────────────────────────

if lpstat -p "$QUEUE_NAME" &>/dev/null; then
  echo "Removing existing queue '$QUEUE_NAME' ..."
  sudo lpadmin -x "$QUEUE_NAME"
fi

# ── Register the printer ─────────────────────────────────────────────────────

echo "Adding printer queue '$QUEUE_NAME' -> socket://$PRINTER_HOST:9100 ..."
sudo lpadmin -p "$QUEUE_NAME" \
  -E \
  -v "socket://$PRINTER_HOST:9100" \
  -P "$PPD" \
  -D "Canon G1010 (WiFi Bridge)" \
  -L "esp32-printer.local"

# Make it the default queue
lpoptions -d "$QUEUE_NAME"

echo ""
echo "Done. Printer added:"
lpstat -p "$QUEUE_NAME" -l | grep -E "printer|Description|Location|interface"
echo ""
echo "Test print:"
echo "  echo 'Hello from ESP32 bridge' | lp -d $QUEUE_NAME"
