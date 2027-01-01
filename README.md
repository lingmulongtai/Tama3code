# Tama3code

A Bluetooth (BLE) desk & pocket companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
An animated Codex pet lives in the middle; rings around it show your AI usage limits, recent chats,
and open pull requests synced directly from [trine](https://github.com/lingmulongtai/GlassCode) over BLE
(no Wi-Fi hotspot or PC bridge required).

```
T3 Code Server(s)  <--WS/RPC-->  trine (Mobile)  <--BLE GATT-->  Tama3code (ESP32-S3)
```

## Parts
- `firmware/` PlatformIO (Arduino + NimBLE-Arduino) firmware:
  - **Liquid Glass UI** (default, ~60 FPS partial-update bevel renderer): precomputed polar edge-refraction + RGB chromatic aberration LUT, 4-bit antialiased Inter typography, SDF vector icons, luminous aurora waveform, and smooth edge-refracting swipe transitions
  - **Pixel Pet UI** (optional theme via `Settings -> Theme: Pixel`): classic animated Codex pet display
  - BLE GATT server (`Tama3code-XXXX`, MTU 517, service `7a6d0001-3c0d-4e5a-9b1f-54616d613301`) with **wireless BLE OTA** (`7a6d0005-...`, dual `ota_0`/`ota_1` partitions, SHA-256 verification, and automatic bootloader rollback)
  - Stabilized AXP2101 battery monitor (LiPo OCV curve + charging/display load compensation + median/EMA + monotonic clamp + NVS persistence)
- `bridge/` Optional Node script for USB serial development (`node bridge/bridge.mjs --serial /dev/cu.usbmodemXXXX`).
- `tools/` Font rasterizer (`gen_glass_fonts.py`), macOS/Linux Liquid Glass host simulator (`glass_sim.cpp`), and Codex pet asset packer for Pixel mode.

## Quick start
```sh
python3.12 -m venv .venv && .venv/bin/pip install pillow platformio "click<8.2"
tools/fetch_pet.sh maomao-kusuriya xiaoba          # third-party art, not committed
.venv/bin/python tools/convert_pet.py maomao-kusuriya xiaoba   # -> firmware/data/pet.bin
cd firmware && ../.venv/bin/pio run -t upload      # flash firmware
tools/flash_pet.sh                                 # flash pet.bin to the `pet` partition
```

## Pairing & Wireless Firmware Updates with trine (BLE)
1. On Tama3code, hold PWR (or swipe from top) -> `Settings` -> `Bluetooth setup` (or simply power on; it advertises as `Tama3code-XXXX`).
2. On your phone, open **trine** -> `Settings` -> `Tama3code`.
3. Tap **Scan Nearby**, tap your `Tama3code-XXXX` device, and pick either **All connected environments (Auto)** or a specific T3 Code environment.
4. Keep **Auto-reconnect** and **Keep connected in background** enabled so trine keeps syncing usage limits, chats, PRs, wake alerts, and automatic firmware update checks over BLE without tethering.
5. **Wireless BLE OTA**: Once Tama3code has been flashed at least once over USB with the dual-OTA partition table (`v0.2.0+`), trine automatically checks GitHub Releases on connect, notifies you when new firmware is available, and flashes it wirelessly over BLE with SHA-256 verification.

## USB serial dev commands
When connected over USB (`115200` baud):
- `@@BAT` — print raw/median/compensated voltage, AXP2101 gauge %, stabilized %, and charger flags
- `@@BLE` — print BLE device name, connection/subscription state, negotiated MTU, and RX/TX byte counts
- `@@INFO` — print firmware version, hardware variant, OTA support flag, and active OTA slot
- `@@THEME glass|pixel` — switch between Liquid Glass minimal UI and classic Pixel Pet UI
- `@@MEM`, `@@PERF`, `@@GO home|bars|settings|setup|battery|tlist|prs`, `@@PET <index>`, `@@NAP <sec>`

## Controls
- Touch: wake; pet = jump; the info lines at the bottom (reset time / battery / link) = next limit;
  elsewhere the pet looks where you touch.
- Pull a page in from an edge (it follows the finger; let go past a third, or flick, to switch):
  top = settings, right = chats, left = open pull requests, bottom = usage bars. Pull from the
  opposite edge (or press BOOT) to go back. Lists scroll with a vertical drag.
- Chats: tap one to read its latest messages (requested live from GlassCode over BLE).
- BOOT short press: usage bars / next page / back. PWR once: screen off / on. PWR hold (~1 s): settings.
- Battery: while linked over BLE, screen-off keeps the BLE link alive so `waiting` / `done` agent states
  wake the screen; when disconnected on battery, advertising stops and the CPU light-sleeps.
