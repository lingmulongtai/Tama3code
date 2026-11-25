# tamacode

A desk companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
An animated Codex pet lives in the middle; rings around it show your AI usage limits
(Codex / Claude) pulled from a local T3 Code server.

```
T3 Code  <--ws-->  bridge (Node)  --USB serial / Wi-Fi-->  ESP32-S3 round display
```

## Parts
- `bridge/` Node script: pairs with T3 Code (read-only token) and serves compact usage JSON.
- `firmware/` PlatformIO (Arduino) firmware: rings, pet animation, touch, sleep, buttons.
- `tools/` fetch pets from codex-pets.net and pack their spritesheets (zlib RGB565) for the pet partition.

## Quick start
```sh
python3.12 -m venv .venv && .venv/bin/pip install pillow platformio "click<8.2"
tools/fetch_pet.sh maomao-kusuriya xiaoba          # third-party art, not committed
.venv/bin/python tools/convert_pet.py maomao-kusuriya xiaoba   # -> firmware/data/pet.bin
cd firmware && ../.venv/bin/pio run -t upload      # flash firmware
tools/flash_pet.sh                                 # flash pet.bin to the `pet` partition
node bridge/bridge.mjs --serial /dev/cu.usbmodemXXXX   # dev: feed over USB
```

Bridge pairing: `node bridge/pair.mjs` mints a pairing token with the local `t3` CLI and
saves a 30-day access token (`orchestration:read` + `operate`) to `bridge/.token.json`
(gitignored). A running bridge renews it on its own a week before it expires.

The bridge has no npm dependencies (Node 22+). On an always-on machine (macOS, Linux or
Windows) run `node bridge/bridge.mjs` without `--serial` and point the device at it over Wi-Fi.

## Wi-Fi
Hold PWR -> Settings -> Wi-Fi setup. The device opens a temporary Wi-Fi network and shows a QR
code for it: scan it with the phone camera to join, and the setup page opens by itself (otherwise
open 192.168.4.1). Tap a nearby network (or type its name), enter the password and the bridge URL
(the bridge prints `device URL: ...` on start).

Up to five networks are saved, each with its own bridge URL (left empty, it borrows another saved
network's). The device first rejoins the network it used last; if that fails it scans and joins the
strongest saved one in range. The setup page lists the saved networks with a Forget button each;
Settings -> "Forget all Wi-Fi" clears them. Everything is stored in flash (NVS).

Phone hotspot: the device is 2.4 GHz only, so on iPhone turn on "Maximize Compatibility". An
iPhone usually can't run its hotspot while it is joined to the device's setup network, so its
hotspot may not be in the nearby list: type its name (Settings > General > About > Name). The
bridge has to be reachable from the hotspot too, e.g. a bridge on a laptop joined to the same
hotspot, with that URL saved for the hotspot entry.

## Controls
- Touch: wake; pet = jump; the info lines at the bottom (reset time / battery / link) = next limit;
  elsewhere the pet looks where you touch.
- Pull a page in from an edge (it follows the finger; let go past a third, or flick, to switch):
  top = settings, right = chats, left = open pull requests, bottom = usage bars. Pull from the
  opposite edge (or press BOOT) to go back. Lists scroll with a vertical drag.
- Chats: tap one to read its latest messages; hold BOOT there to talk to that chat.
- BOOT short press: usage bars / next page / back. BOOT hold: voice input (approve with SEND, or
  QUEUE / STEER when the chat is busy). PWR once: screen off / on. PWR hold (~1 s): settings.
- Sleep time is configurable in Settings (dims 10 s before the screen turns off).
- Settings -> Pet: switch between the pets in the pack (any codex-pets.net slugs; about 4-6 fit in
  the 7 MB partition). Older 9-row pets have no look-around frames, so they don't follow touches.
- Battery: with the screen off and no USB power, Wi-Fi is switched off, touch is not read (wake with
  PWR or BOOT) and the CPU light-sleeps; the mic codec only runs around push-to-talk.
