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

- [x] One printer everywhere, `Canon_G1010_Smart`; all others removed from the Pi and the Mac. Checked without paper.
- [x] Plain paper at 90% for colour and B&W, chosen from printed samples (100% wet, 85% acceptable).
- [x] 30-40 s pause on the first page only seen after the printer sat idle; back to back: B&W 12 s, colour 25 s.
- [x] Phone picture in B&W: sent in 8 s (was 3 min 19 s when the phone's "glossy" was obeyed).
- [ ] When glossy paper is available: print one 4x6 colour photo (100% ink). Check size, border, colour, drying.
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
