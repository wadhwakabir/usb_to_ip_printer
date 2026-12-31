#!/usr/bin/env bash
# Create "Canon G1010 Smart": one queue that picks ink and print mode from the paper type and
# quality chosen on any device. Borderless only when a borderless paper size is chosen. Run on the Pi after setup-usbip-cups.sh, from
# the folder that also holds rastertog1010smart and make-smart-ppd.py. Safe to re-run.
set -euo pipefail
export PATH=$PATH:/usr/sbin
BASE=Canon_G1010
QUEUE=${QUEUE:-Canon_G1010_Smart}
HERE=$(cd "$(dirname "$0")" && pwd)

URI=${1:-$(lpstat -v "$BASE" | sed 's/^[^:]*: //')}
sudo install -o root -g root -m 755 "$HERE/rastertog1010smart" /usr/lib/cups/filter/rastertog1010smart
SAVED=/usr/local/share/g1010smart/gutenprint.ppd
if sudo test -f "/etc/cups/ppd/$BASE.ppd"; then
  sudo install -D -o root -g root -m 644 "/etc/cups/ppd/$BASE.ppd" "$SAVED"
fi
PPD=$(mktemp)
cat "$SAVED" | /usr/bin/python3 -I "$HERE/make-smart-ppd.py" > "$PPD"
sudo lpadmin -p "$QUEUE" -E -v "$URI" -P "$PPD" -D "Canon G1010 Smart" -L "Home Printer" \
  -o printer-is-shared=true -o printer-error-policy=retry-job -o PageSize=A4 -o MediaType=Stationery -o StpDensity=700
rm -f "$PPD"
lpstat -p "$QUEUE" -v "$QUEUE"
