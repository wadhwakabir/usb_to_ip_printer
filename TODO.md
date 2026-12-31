# TODO — branch `main-v2`

## Prints dying mid-page (ESP32 restarted every 15 min)

Cause: ESPHome's default `api: reboot_timeout` restarts the board after 15 min with no API client.
Fixed in `airusb/printer.yaml` with `reboot_timeout: 0s`, flashed over USB 2026-12-31.

- [x] Build with ESPHome 2026.6.5 in a separate PlatformIO folder (command in README) and flash.
- [x] `airusb/secrets.yaml` holds the real values and is no longer tracked by git (staged, not committed).
- [x] Board stays up past 15 min (2026-12-31): no lost pings 12:09-12:29, when the Mac slept, and the Pi reached
  port 3240 on every attempt (about every 12 s) from 12:09 to 13:07. Tested on Mac USB power, printer not attached.
- [ ] Plug the board back into the printer and check that a long, high-quality page completes.

## Print queues

- [x] Pi queues `Canon_G1010_Photo` and `Canon_G1010_BW` created and added to the Mac.
- [x] `Canon_G1010_Smart` created and added to the Mac; sizes, border/borderless, paper types and B&W checked without paper.
- [x] Smart printed on plain A4 in colour and B&W.
- [ ] When glossy paper is available: print one 4x6 with Smart (photo paper stays at 100% ink until then). Check size,
  border, colour and drying. If good, remove the `Canon_G1010`, `_Photo` and `_BW` queues (Pi and Mac). Smart is already the Mac default.
- [ ] `Canon_G1010_Photo` uses full ink but not photo print mode (superseded by Smart).
- [x] `StpDensity` found to have no effect on this printer; Smart lightens plain paper itself.
- [x] Plain paper set to 90% for colour and B&W, chosen from printed samples (100% wet, 85% acceptable).
- [x] 30-40 s pause on the first page only happens after the printer sat idle; back to back: B&W 12 s, colour 25 s.
- [x] A4 is the default paper size on all queues (Pi, Mac and setup script).
- [ ] Test printing from Windows.

## Monitoring

- [x] Diagnostic sensors added, flashed over USB 2026-12-31, and read back over the encrypted API.
- [x] Board is built and updated from the ESPHome dashboard folder on the Pi (2026.12.3, ESP-IDF 5.5.6, encrypted OTA).
- [x] Pi reconnects by itself after the board restarts (TCP keepalive, tested 2026-12-31).
- [x] Printer reconnected 2026-12-31: "Printer USB" and "Print Server Link" are on. The board did not detect the
  printer until it was restarted from Home Assistant/API; cause unknown, watch for it.

## Raspberry Pi

- [x] `JobRetryInterval 30` and `JobRetryLimit 20` in `cupsd.conf`, and in the setup script.
- [ ] Run the updated setup script on the Pi once (only syntax-checked so far).
- [ ] Jukebox stickers (job 22, 2 sets): no longer in the Pi's queue on 2026-12-31. Send again if still needed.
