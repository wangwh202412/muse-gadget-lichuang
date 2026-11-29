# Muse Gadget on 立创·实战派 ESP32-S3 (lichuang-dev)

A board port of Meta's [muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk)
(ESP32 Device SDK, Apache-2.0) for the LCKFB 立创·实战派 ESP32-S3 development
board (xiaozhi board name `lichuang-dev`, board id `lichuang_dev`), plus a
spoken-reply TTS wiring. Everything else is upstream.

## Live photos

<p align="center">
  <img src="docs/images/live-home.jpg" width="250" alt="Home page: weather and clock">
  <img src="docs/images/live-komari.jpg" width="250" alt="Komari server page">
  <img src="docs/images/live-xiaozhi.jpg" width="250" alt="Xiaozhi page">
  <img src="docs/images/live-muse.jpg" width="250" alt="Muse page: call ended">
  <img src="docs/images/live-settings.jpg" width="250" alt="Settings page">
</p>
<p align="center"><sub>The board running v1.1.0: home (weather clock), Komari, Xiaozhi, Muse, Settings.</sub></p>

## Board

ESP32-S3R8 (16 MB flash, 8 MB octal PSRAM), 320x240 ST7789 LCD (CS on a
PCA9557 expander, backlight GPIO42 inverted), FT6336 touch, ES8311 playback
codec + ES7210 dual mic, GC2145 camera (wired in, see Status; the board
docs say GC0308, but the hardware PID reads 0x2145).

## Changes vs upstream

- `esp32/components/muse/boards/board_lichuang_dev.c` — the board port
  (display, touch, dual-codec audio, BOOT button), registered as
  `MUSE_BOARD_LICHUANG_DEV` in Kconfig/CMakeLists, the esp_lvgl_adapter
  component rule, and the `tools/muse/` helper maps.
- `esp32/devices/sdkconfig.muse-lichuang-dev` — build profile
  (`tools/muse/board.sh build lichuang`), with realtime voice enabled.
- `esp32/components/muse/muse_chat_session.cpp` — `start_tts` wired to
  Volcano Engine Doubao TTS (v3 unidirectional HTTP, MP3 streamed into the
  stock decoder): voice-note replies are spoken aloud. Configured by
  `MUSE_TTS_VOLCANO_API_KEY` / `_RESOURCE_ID` / `_SPEAKER` in Kconfig.
- `esp32/components/muse/boards/lichuang_camera.c` / `.h` — the camera
  (GC2145, see Status): QVGA capture, software JPEG encoding, big-endian
  RGB565 byte-swap; shared by Muse photo notes, the `camera.capture`
  command, and the Xiaozhi MCP vision tool.

## Secrets — read before committing

- The committed overlay ships with `CONFIG_MUSE_TTS_VOLCANO_API_KEY=""`.
  Fill the key only in your local copy; never commit a filled value.
- The Gadget SDK token is never in this tree: send it over serial after
  flashing (`>sdk_token=...`), or set it in the build dir's sdkconfig
  (build dirs are gitignored).

## Build & flash

Requires ESP-IDF **v6.0.3** exactly.

```sh
cd esp32
tools/muse/board.sh build lichuang
tools/muse/board.sh flash lichuang /dev/cu.usbmodem112301   # port varies
```

Pairing: Muse app → Settings → Devices → Developer mode → Add Device →
`MuseGadget-XXXXXX`, confirm with a BOOT press. The board talks to the
Muse account it is paired with.

## Status (2026-11-26)

- Working: display, touch, voice notes with spoken replies (Volcano
  seed-tts-2.0, speaker 小何2.0), settings, Wi-Fi provisioning via the
  app, realtime voice calls, photos (see below).
- Home page (added 2026-11-23): the default boot/idle tile shows the
  time and date plus Open-Meteo weather (current temperature, humidity,
  high/low, 3-day forecast) and air quality (US AQI); the avatar tile
  auto-slides back to it after 45 s idle. Chinese text uses Noto Sans SC.
  A 36x36 weather icon sits left of the temperature (added 2026-11-25:
  clear/partly cloudy/cloudy/fog/rain/snow/thunder, mapped from the
  weather code). A row of status icons sits left of the clock (added
  2026-11-25): Wi-Fi, Bluetooth, speaker, microphone, camera, SD card —
  lit when available, greyed out when off or not yet available; camera
  and SD card are placeholders for now. The icons are pre-rendered
  bitmaps (LVGL symbol glyphs do not render in this build's font); lit
  and faint are separate bitmaps. The icons are 20x20 and share the
  clock/city centre line.
- The weather city is switchable in Settings → City (20 cities,
  persisted in NVS); Shanghai is the default.
- Komari server page (added 2026-11-24): a tile between the home page
  and the avatar that rotates through the servers of a Komari panel:
  country flag, online state, CPU/memory/disk bars, up/down rates,
  load, and plan days left. It rotates every 10 s by default; tap for
  the next node. The panel URL and rotation interval are configurable
  in Settings → Komari (persisted in NVS). Flags are pre-rendered
  bitmaps (58 countries); the rate arrows are drawn red/green bitmaps
  (no available font carries arrow glyphs).
- Xiaozhi page (added 2026-11-24): a tile between Komari and the
  avatar that runs a Xiaozhi voice-agent session (protocol v1) against
  the official service by default; Settings → Xiaozhi can point it at
  a self-hosted server. BOOT starts/ends the conversation while the
  tile is showing — the talk-button hooks form a chain, one per page.
  An unbound device shows its activation code on the tile and keeps
  re-polling until it is bound in the Xiaozhi console. The page
  shares the avatar page's vertical volume swipe.
- Komari page updates: BOOT on the tile forces an immediate refresh
  (state line shows it is refreshing); a fetch cycle now reuses one
  keep-alive connection, fetches the on-screen node first, and
  renders each node as its data lands.
- Muse link and memory work: the setup/helper tasks and the page
  fetch tasks run on PSRAM stacks, mbedTLS allocates in PSRAM with
  dynamic record buffers, and the LVGL draw buffer is halved so the
  link registration clears its DMA headroom gate — the device now
  registers fully and the raw tunnel comes up. First page fetches
  are staggered at boot, and the avatar tile shows a
  "Server asleep, reconnecting..." hint (in English since 2026-11-25)
  when Wi-Fi is up but the Muse link stays down (the account's
  VM suspends when idle; the board reconnects on its own once it is
  back).
- Photos (added 2026-11-25, working in v1.1.0): the on-board camera is
  a GC2145 (hardware PID 0x2145; the board docs say GC0308, which is
  wrong) with no JPEG encoder; frames are captured as RGB565 and
  software-encoded to JPEG with esp_new_jpeg, QVGA 320x240. The GC2145
  sends RGB565 big-endian on the DVP bus while the encoder expects
  little-endian, so every pixel is byte-swapped first — without it,
  dark neutrals turn magenta and bright areas go green. Datasheet:
  `docs/GC2145-CSP-Datasheet-V1.0-20141215.pdf`. One capture path serves
  three callers: Muse photo notes (Settings → Sound → Photo with voice
  notes ON, hold BOOT and speak, the photo rides on the voice note and
  Muse replies with a description), the `camera.capture` command (sent
  by the server-side chat Muse, returns one base64 JPEG), and the
  Xiaozhi MCP vision tool (Xiaozhi calls `camera.capture`, the board
  captures and POSTs the JPEG to the vision endpoint, returning its
  text answer). Note: the realtime voice model cannot call
  `camera.capture` (proven from logs) — use photo notes to let Muse see.
  A photo lives in PSRAM for ~1-3 s only and is never stored on the
  device. Fixed in v1.1.0: truncated VGA frames (switched to QVGA),
  every second capture repeating the previous image (two buffers +
  GRAB_LATEST), magenta/green noise (copy to a private buffer and
  encode that, so the encoder only reads memory the DMA cannot reach).

## Version history

### v1.2.0 (2026-11-29)

Added:
- TF card: SD mount (FAT32), on-device file browser + HTTP file server
  (:8080, full web file manager: create / delete / rename / text edit /
  format)
- TF image viewer: JPEG fullscreen (S3 ROM decoder, aspect-fit); PNG
  streaming decode (zlib inflate, row-by-row to RGB565)
- TF MP3 player: minimp3, playlist (same directory), prev / next /
  pause, progress bar, volume shared with the system volume; long
  song names scroll circularly (list and player)
- Web multi-file upload: select several files at once, progress bar
  (bytes / total / percent) + file list
- Song-name glyphs: 36 extra glyphs (traditional / rare hanzi,
  Cyrillic, Greek), all 162 song names render

Fixed:
- PNG open crash: miniz tinfl's Huffman decoding corrupted the PSRAM
  heap; switched to espressif/zlib inflate; the original and two more
  PNGs open
- HTTP page first-load stack overflow reboot: h_browse's 5.9 KB of
  locals moved to PSRAM
- Batch upload HTTP 500: SD DMA buffer halved (TF_CHUNK 4096 -> 2048)
- Duplicate upload card on the web page: removed a stray re-send
- Muse realtime calls: echo-guard timings relaxed; 5 complete turns,
  0 cancelled
- Long song names squeezed together: list row width constrained +
  circular scroll; player name scroll fixed

### v1.1.0 (2026-11-26)

Added:
- Photos (GC2145): QVGA software JPEG, shared by Muse photo notes, the
  `camera.capture` command and the Xiaozhi MCP vision tool; datasheet in
  `docs/GC2145-CSP-Datasheet-V1.0-20141215.pdf`
- Home page 36x36 weather icon (clear / partly cloudy / cloudy / fog /
  rain / snow / thunder, 7 types)
- Top-bar status icons (Wi-Fi, Bluetooth, speaker, microphone, camera,
  SD card), 20x20, aligned with the clock/city centre line
- Live photo gallery (`docs/images/`, 5 photos)

Fixed:
- Truncated VGA camera frames -> QVGA, 5 of 5 captures succeed
- Every second capture repeating the previous image -> two buffers +
  GRAB_LATEST, the queue always holds the newest frame
- Magenta/green camera noise -> per-pixel byte-swap + private-buffer encode
- Camera deinit double-free crash -> initialise once, never deinit

### v1.0.0 (2026-11-24)

First release (source only, no firmware binaries).
- Board port: display, touch, dual-codec audio, BOOT button
- Volcano Doubao TTS spoken replies for voice notes (seed-tts-2.0,
  speaker 小何2.0)
- Home page: weather, time, date, AQI, 20-city picker
- Komari server page: rotating 11 servers
- Xiaozhi page: protocol v1 voice sessions, official service by default
- Muse link and memory work: PSRAM stacks, halved LVGL draw buffer,
  staggered first fetches
- Avatar freeze fix (hardcoded tile position 0)
- Privacy: overlay ships with an empty Volcano key and no Komari URL
