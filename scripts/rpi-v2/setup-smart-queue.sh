#!/usr/bin/env bash
# Create "Canon G1010 Smart", the only printer. Black & white always prints
# as plain paper; colour follows the paper type. Borderless only when a Borderless size is chosen.
# Run on the Pi after setup-usbip-cups.sh, from the folder that also holds rastertog1010smart and
# make-smart-ppd.py. Safe to re-run.
set -euo pipefail
export PATH=$PATH:/usr/sbin
BASE=Canon_G1010
QUEUE=Canon_G1010_Smart
HERE=$(cd "$(dirname "$0")" && pwd)

URI=${1:-$( (lpstat -v "$BASE" || lpstat -v "$QUEUE") 2>/dev/null | sed 's/^[^:]*: //')}
sudo install -o root -g root -m 755 "$HERE/rastertog1010smart" /usr/lib/cups/filter/rastertog1010smart
SAVED=/usr/local/share/g1010smart/gutenprint.ppd
if sudo test -f "/etc/cups/ppd/$BASE.ppd"; then
  sudo install -D -o root -g root -m 644 "/etc/cups/ppd/$BASE.ppd" "$SAVED"
fi
PPD=$(mktemp)
trap 'rm -f "$PPD"' EXIT
/usr/bin/python3 -I "$HERE/make-smart-ppd.py" < "$SAVED" > "$PPD"
sudo lpadmin -p "$QUEUE" -E -v "$URI" -P "$PPD" -D "Canon G1010 Smart" -L "Home Printer" \
  -o printer-is-shared=true -o printer-error-policy=retry-job -o PageSize=A4 -o MediaType=Stationery
# Smart is the only printer: the base queue is not needed once its driver file is saved
if lpstat -p "$BASE" >/dev/null 2>&1; then sudo lpadmin -x "$BASE"; fi
lpstat -v
