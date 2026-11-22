# tamacode

A desk companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
An animated Codex pet lives in the middle; rings around it show your AI usage limits
(Codex / Claude) pulled from a local T3 Code server.

```
T3 Code  <--ws-->  bridge (Mac, Node)  --USB serial / Wi-Fi-->  ESP32-S3 round display
```

## Parts
- `bridge/` Node script: pairs with T3 Code (read-only token) and serves compact usage JSON.
- `firmware/` PlatformIO (Arduino) firmware: rings, pet animation, touch, sleep, buttons.
- `tools/` fetch a pet from codex-pets.net and convert its spritesheet to an RGB565 blob.

## Quick start
```sh
python3.12 -m venv .venv && .venv/bin/pip install pillow platformio "click<8.2"
tools/fetch_pet.sh maomao-kusuriya                 # third-party art, not committed
.venv/bin/python tools/convert_pet.py              # -> firmware/data/pet.bin
cd firmware && ../.venv/bin/pio run -t upload      # flash firmware
tools/flash_pet.sh                                 # flash pet.bin to the `pet` partition
node bridge/bridge.mjs --serial /dev/cu.usbmodemXXXX   # dev: feed over USB
```

Bridge pairing: create a pairing token in T3 Code, exchange it at `/oauth/token`
(scope `orchestration:read`) and save the result to `bridge/.token.json` (gitignored).

## Wi-Fi
Press PWR twice -> Settings -> Wi-Fi setup. The device opens a temporary Wi-Fi network
(name and password are shown on screen); join it from a phone, open 192.168.4.1 and fill in
your Wi-Fi and the bridge URL (the bridge prints `device URL: ...` on start). Settings also has
sleep time, brightness and "Forget Wi-Fi". Everything is stored in flash (NVS).

## Controls
- Touch: wake; ring = next limit, pet = jump, elsewhere = pet looks there. BOOT short press: next screen.
  BOOT hold: push-to-talk (not wired up yet). PWR once: screen off / on. PWR twice or hold: settings.
- Sleep time is configurable in Settings (dims 10 s before the screen turns off).
