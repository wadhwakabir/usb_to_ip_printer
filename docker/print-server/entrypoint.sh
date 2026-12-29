#!/usr/bin/env bash
# Gutenprint-based Canon G1010 CUPS print server.
#
# First run: set PRINTER_MODEL="" (default) → prints every available Canon
#   model and sleeps so you can pick one:
#     docker compose exec print-server lpinfo -m | grep -i canon
#
# Production: set PRINTER_MODEL to the model string from the discovery run,
#   e.g.:  PRINTER_MODEL=gutenprint52+Canon/canonCNBJMG7500ZJ.5.3.ppd.gz
set -euo pipefail

PRINTER_URI="${PRINTER_URI:-socket://192.168.10.103:9100}"
PRINTER_NAME="${PRINTER_NAME:-CanonG1010}"
PRINTER_MODEL="${PRINTER_MODEL:-}"   # empty = discovery mode

# ── 1. Start cupsd ────────────────────────────────────────────────
echo "[cups] Starting cupsd ..."
/usr/sbin/cupsd
for i in $(seq 1 20); do [ -S /run/cups/cups.sock ] && break; sleep 0.5; done
[ -S /run/cups/cups.sock ] || { echo "[cups] ERROR: socket never appeared"; exit 1; }
echo "[cups] Ready."

# ── 2. Discovery mode ─────────────────────────────────────────────
if [ -z "$PRINTER_MODEL" ]; then
    echo ""
    echo "========================================================"
    echo " DISCOVERY MODE — no PRINTER_MODEL set"
    echo " Available Canon models in Gutenprint:"
    echo "========================================================"
    lpinfo -m 2>/dev/null | grep -i "canon" || echo " (none found)"
    echo "========================================================"
    echo ""
    echo " Pick the closest match for G1010, then set it in"
    echo " docker-compose.yml under print-server → environment:"
    echo "   PRINTER_MODEL=<paste the first column here>"
    echo ""
    echo " Sleeping — exec in if you need a shell:"
    echo "   docker compose exec print-server bash"
    sleep infinity
fi

# ── 3. Add printer ────────────────────────────────────────────────
echo "[cups] Adding printer '$PRINTER_NAME' ..."
echo "[cups]   Model : $PRINTER_MODEL"
echo "[cups]   URI   : $PRINTER_URI"

lpadmin -x "$PRINTER_NAME" 2>/dev/null || true
lpadmin -p "$PRINTER_NAME" -E \
    -v "$PRINTER_URI" \
    -m "$PRINTER_MODEL" \
    -D "Canon PIXMA G1010" \
    -L "ESP32 WiFi Bridge"

lpoptions -d "$PRINTER_NAME"
echo "[cups] Printer ready."
echo "[cups] macOS queue: ipp://localhost:6310/printers/$PRINTER_NAME"

# ── 4. Stay alive ─────────────────────────────────────────────────
touch /var/log/cups/error_log
exec tail -f /var/log/cups/error_log
