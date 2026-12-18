# Muse Gadget on 立创·实战派 ESP32-S3 (lichuang-dev)

Community port of Meta's [muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk)
for the LCKFB 立创·实战派 / Szpi ESP32-S3 development board (board ID
`lichuang_dev`). It targets the ESP32-S3R8 module with 16 MiB Flash and 8 MiB
PSRAM.

## Board support

- 320×240 landscape ST7789 display, FT6336 touch and PCA9557 expander.
- ES8311 speaker codec and ES7210 dual MEMS microphone codec.
- BOOT / GPIO0 talk and pairing-confirm button.
- GC0308 camera support for photo notes, plus a TF-card tile with browser,
  media viewer/player and local file server.
- Home/weather, Komari status and Xiaozhi voice-agent tiles are optional parts
  of this profile. Private service URLs are entered locally in Settings and
  stored in device NVS; none are included in this repository.

## Reply voices

**Settings → Muse reply voice** offers two reply engines:

- **ESP32 local Chinese** — offline ESP-SR `xiaole` Chinese synthesis. The
  2.8 MiB voice corpus is flashed to the dedicated `voice_data` partition and
  uses the existing reply PCM/audio path.
- **Volcano TTS** — Doubao / Volcano `seed-tts-2.0` streamed synthesis, using
  the currently fixed `zh_female_xiaohe_uranus_bigtts` speaker. The API key is
  entered with the password-style editor in Settings and stored only in the
  board's NVS. It is never part of the source tree, build configuration or
  serial log. If no key is saved, reply speech falls back to the local voice.

## Flash layout

The 16 MiB device uses a USB-flash-only layout:

- 12 MiB `ota_0` application partition;
- 3 MiB `voice_data` FAT partition for the local voice corpus;
- preserved NVS, OTA-data and PHY partitions before the application.

There is no second application slot and therefore no OTA rollback. Do not use
`erase-flash` when updating an existing device: NVS holds its pairing, Wi-Fi,
settings and optional Volcano API key.

## Build and flash

Requires **ESP-IDF v6.0.3**.

```sh
cd esp32
tools/muse/board.sh build lichuang
idf.py -B build-muse-lichuang-dev -p /dev/cu.usbmodem31301 flash
```

The serial device varies. The board's native USB Serial/JTAG interface is the
preferred console/flash port. Pair from the Muse app and confirm with BOOT.
Set the Muse SDK token through the supported serial command after flashing, or
in the ignored build-directory configuration; never commit it.

## Version record

- **2026-12-18 — v1.3.0:** public baseline release of the Lichuang port;
  documents the 12 MiB single-app layout and local/Volcano selectable reply
  TTS. Brightness is a top-level setting, and reply-voice selection has a
  dedicated submenu with its current choice marked.
- **2026-12-08:** hardware boot verification: display, touch, Wi-Fi, TF card,
  dual-codec audio and ESP-SR local Chinese TTS initialized successfully.

## Known limitations

- The voice corpus is offline and compact; it is less natural than cloud TTS.
- The board uses a single USB-flashed application slot, so OTA rollback is not
  available.
- Muse VM availability and account access are cloud-side concerns; an HTTP 502
  during the `/v1/noise` WebSocket upgrade is not a board audio/display fault.

