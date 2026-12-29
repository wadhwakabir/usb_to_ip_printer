#!/usr/bin/env bash
# add-printer-macos.sh — Wire up the Canon G1010 on macOS via the Docker print server
#
# macOS 27+ hardcodes a CUPS filter sandbox that blocks Canon's Raster2CanonIJS
# filter from opening TCP sockets, producing 0 bytes of output.  The Docker
# container runs Linux CUPS + Gutenprint outside that sandbox.
#
# Prerequisites:
#   1. Docker Desktop running
#   2. Print server container up:  docker compose up -d print-server
#
# Usage:
#   scripts/add-printer-macos.sh [<queue-name>]
#
# Defaults:
#   queue : CanonG1010-Docker

set -euo pipefail

QUEUE_NAME="${1:-CanonG1010-Docker}"
CONTAINER_IPP="ipp://localhost:6310/printers/CanonG1010"

if [[ "$(uname)" != "Darwin" ]]; then
  echo "ERROR: This script is for macOS only." >&2
  exit 1
fi

# ── Check the container is up ───────────────────────────────────────────────
if ! curl -sf "http://localhost:6310/" >/dev/null 2>&1; then
  echo "ERROR: Docker print server is not reachable on port 6310."
  echo "       Run:  docker compose up -d print-server"
  exit 1
fi

# ── Remove stale queue if it exists ─────────────────────────────────────────
if lpstat -p "$QUEUE_NAME" >/dev/null 2>&1; then
  echo "Removing existing queue '$QUEUE_NAME' ..."
  lpadmin -x "$QUEUE_NAME"
fi

# ── Add printer ──────────────────────────────────────────────────────────────
echo "Adding printer '$QUEUE_NAME' → $CONTAINER_IPP ..."
lpadmin -p "$QUEUE_NAME" -E \
  -v "$CONTAINER_IPP" \
  -m everywhere \
  -D "Canon G1010 (WiFi Bridge)" \
  -L "esp32-printer.local"

lpoptions -d "$QUEUE_NAME"

echo ""
echo "Done. Default printer set to '$QUEUE_NAME'."
echo "Test: echo 'hello' | lp -d $QUEUE_NAME"
