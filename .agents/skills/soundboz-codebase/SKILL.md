---
name: soundboz-codebase
description: >-
  Project context, architecture map, and gotchas for the SoundBoz ESP32-C3 IoT
  firmware. Use before reading files or making changes to SoundBoz firmware,
  PlatformIO config, WiFi/MQTT modules, or audio features.
---

# SoundBoz Codebase Guide

Compact reference for working on the SoundBoz IoT firmware without re-scanning the repository.

## Hardware & Build Stack

- **Platform / Board**: PlatformIO (`espressif32`), board `esp32-c3-devkitm-1`, framework `arduino` (`framework-arduinoespressif32` v3.x / ESP-IDF v5.5.5).
- **Partitions & FS**: Custom partition table `partitions_custom.csv` (`factory` `0x1A0000` / 1.625 MB, `spiffs`/LittleFS `0x250000` / 2.31 MB), `board_build.filesystem = littlefs`.
- **Serial & Upload**: Monitor `115200` baud, upload `921600` baud; USB CDC enabled via `-D ARDUINO_USB_MODE=1` and `-D ARDUINO_USB_CDC_ON_BOOT=1`; optimization flag `-O1`.
- **Libraries**:
  - External (`lib_deps`): `knolleary/PubSubClient @ ^2.8`.
  - Built-in Arduino-ESP32 / ESP-IDF: `WiFi`, `WiFiClientSecure`, `ESP_I2S`, `cJSON` (`<cJSON.h>`), and Helix MP3 decoder (`<mp3dec.h>` from `chmorgan__esp-libhelix-mp3`).
- **Include Path**: `build_flags` includes `-Iinclude` so libraries under `lib/` can directly `#include "config.h"` and `#include "secrets.h"`.
- **MAX98357A I2S Wiring**: `I2S_BCLK = GPIO4`, `I2S_LRC = GPIO5`, `I2S_DIN = GPIO6` (32-bit, MONO, `I2S_STD_SLOT_LEFT`, 16-bit → 32-bit `× 131072` gain, 220-sample / 880-byte DMA chunks).
- **Verify builds**: Run `pio run` after firmware changes.

## File Map

| Path | Responsibility |
| :--- | :--- |
| `platformio.ini` | Target board (`esp32-c3-devkitm-1`), `partitions_custom.csv`, LittleFS, build flags (`-O1`, USB CDC), `lib_deps` |
| `partitions_custom.csv` | Custom flash layout: `factory` `1.625 MB`, `spiffs` `2.31 MB` |
| `src/main.cpp` | Entry point: `setup()` runs Serial, `initWiFi()`, `initAudio()`, `initMQTT()`; `loop()` runs `checkWiFiConnection()`, `checkMQTTConnection()`, `delay(10)` |
| `include/config.h` | Non-secret constants: Serial baud, WiFi interval, MQTT port/client ID/topics/buffer size (`512`), MAX98357A pins, `AUDIO_OUTPUT_SOURCE` selector (`MP3`/`TTS`/`BOTH`), & audio limits |
| `include/secrets.example.h` | Credential template for `WIFI_*` and `MQTT_*`; actual `include/secrets.h` is gitignored |
| `lib/wifi_manager/` | STA WiFi connect (`initWiFi` blocking on boot) with `WiFi.setSleep(true)` + `WIFI_POWER_8_5dBm`, periodic RSSI check & reconnect (`10s`) |
| `lib/audio_manager/` | MAX98357A I2S driver (`ESP_I2S`), beep generator, HTTP chunked-aware fetcher with Dynamic WiFi Sleep, Helix MP3 decoder (`<mp3dec.h>`), Google TTS, and FreeRTOS `audioQueue`/`audioTask` |
| `lib/mqtt_manager/` | MQTTS (TLS port `8883`) client, NTP sync, LWT/online status publishing, non-blocking reconnect (`5s`), and JSON command parser (`cJSON`) forwarding to `audio_manager` |

## Runtime Flow & MQTT Contract

1. **Boot (`setup`)**:
   - Opens Serial at `115200` baud.
   - `initWiFi()` connects in `WIFI_STA` mode with `WiFi.setSleep(true)` and `WiFi.setTxPower(WIFI_POWER_8_5dBm)`.
   - `initAudio()` initializes `ESP_I2S` (32-bit mono slot LEFT, `44100 Hz`) and starts `audioTask` (`24 KB` stack, priority `5`) reading from `audioQueue` (depth `8`). Initialized **before** `initMQTT()` so incoming retained commands never hit a null queue.
   - `initMQTT()` loads embedded Let's Encrypt `ISRG_ROOT_X1` CA cert into `WiFiClientSecure` (`15s` timeout), sets `PubSubClient` buffer to `512` bytes, and waits up to `10s` for NTP sync (`pool.ntp.org`, `time.nist.gov`).
2. **Main Loop (`loop`)**:
   - `checkWiFiConnection()` checks every `10s`; `checkMQTTConnection()` maintains MQTTS non-blockingly (`5s` retry); `delay(10)` yields CPU for power savings.
3. **MQTT Topics & JSON Command Schema**:
   - **Port**: `8883` (MQTTS/TLS only; broker port `1883` is localhost-only on the server).
   - **Client ID**: `soundboz-01`.
   - **Status (`soundboz/status`)**: LWT publishes `"offline"` (retained); successful connect publishes `"online"` (retained).
   - **Commands (`soundboz/cmd`)**: JSON object (plus plain `"beep"` test shortcut):
     ```json
     {
       "text": "seratus ribu rupiah",
       "rp": "100000",
       "url": "soundboz.sunandar.web.id/soundboz/001.mp3"
     }
     ```
     - Playback source is controlled by `AUDIO_OUTPUT_SOURCE` in `include/config.h`: `AUDIO_SOURCE_MP3` (`url` only), `AUDIO_SOURCE_TTS` (`text` only), or `AUDIO_SOURCE_BOTH` (`url` then `text`). Optional `"beep"` (`true` or `{"freq":1000,"ms":200}`) always runs when present; `"lang"` defaults to `"id"`.
     - `"url"` accepts `http://host[:port]/path`, scheme-less `host/path`, or relative `/path` (defaults to `AUDIO_DEFAULT_MP3_HOST`, currently `file-dev.sunandar.web.id`).
     - `"rp"` (string or number) is logged to Serial.

## Gotchas & Conventions

- **Use built-in `<mp3dec.h>`, NOT `ESP8266Audio`**: `earlephilhower/ESP8266Audio @ 1.9.9` fails to compile on ESP32-C3 RISC-V (`AudioGeneratorMIDI.cpp` breaks because `tsf.h` disables itself on `#if !defined(ESP32)`). Arduino-ESP32 v3.x already ships `chmorgan__esp-libhelix-mp3` (`<mp3dec.h>`) built-in.
- **HTTP port 80 for audio fetches**: `audio_manager` fetches MP3/TTS over plain HTTP (`WiFiClient`, port `80`) with `AUDIO_MAX_RAM_BYTES = 131072` and immediately frees `ramBuf` after decode to avoid OOM alongside the persistent MQTTS TLS session.
- **Arduino-ESP32 v3 `WiFiClient::setTimeout()` uses milliseconds**: `WiFiClient` (`NetworkClient`) inherits `Stream::setTimeout(unsigned long ms)` (and `setConnectionTimeout(uint32_t ms)`). Always pass milliseconds (e.g., `AUDIO_HTTP_TIMEOUT_MS`), never divide by `1000`.
- **Dynamic WiFi Sleep**: Standby runs with `WiFi.setSleep(true)`. `fetchURLToRam()` uses an RAII guard (`ScopedWiFiNoSleep`) to temporarily set `WiFi.setSleep(false)` during HTTP download and always restore `WiFi.setSleep(true)` on exit.
- **Stale ESP8266 docs**: `readme.md` and `diagram.json` (Wokwi + DHT22) still reference NodeMCU ESP8266 from before the ESP32-C3 board migration. Trust `platformio.ini` over those files.
- **Secrets hygiene**: Keep real credentials strictly in `include/secrets.h` (gitignored). When adding new secret macros, add matching placeholders to `include/secrets.example.h`.
- **`LED_BUILTIN` on ESP32-C3**: `lib/wifi_manager/wifi_manager.cpp` still uses `LED_BUILTIN` with active-low logic from ESP8266 (`HIGH` off, `LOW` on). Verify GPIO/RGB LED behavior on the actual `esp32-c3-devkitm-1` board before relying on it.
- **Keep this skill current**: Update this file when adding hardware peripherals, new modules under `lib/`, new MQTT topics/payload schemas, or changing board targets.
