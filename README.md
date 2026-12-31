# `cardie`

**An ultra-low-power, talking 4-color e-Paper smart card on ESP32-S3 — 100% offline neural speech, auto-diff partial e-Paper updates, and deep-sleep battery life.**

![C++26](https://img.shields.io/badge/C%2B%2B-26-blue?logo=cplusplus)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1%2B-E7352C?logo=espressif)
![LVGL](https://img.shields.io/badge/LVGL-v9.6%2B-orange)
![Board](https://img.shields.io/badge/Waveshare-1.54G%20V2-1F2937)
![TTS](https://img.shields.io/badge/TTS-sanoTTS%20Offline%20Neural-7C3AED)

`cardie` turns the pocket-sized **Waveshare ESP32-S3-ePaper-1.54G V2** into an ambient, battery-powered desktop companion that stays completely offline during everyday operation. Every 5 minutes it wakes from deep sleep via a VBAT-backed RTC, samples temperature, humidity, and battery state, refreshes a crisp 200×200 **Black / White / Yellow / Red** LVGL card, **speaks the temperature aloud in real time with an on-device neural TTS voice (`sanoTTS`) while the e-Paper updates in parallel**, and drops straight back into deep sleep.

No cloud APIs. No always-on Wi-Fi. When you want to change settings, sync the clock, or push an OTA update, a single tap of the `BOOT` button opens a **talking single-button e-Paper menu** whose radio-button selections update via pixel-diffed partial refreshes without blanking the menu text.

---

## How It Works

```mermaid
flowchart LR
    DS["Deep Sleep<br/>VBAT latched, rails OFF"] -->|RTC Alarm 5m / PWR| SENSE["Sample RTC, SHTC3, Battery<br/>Render 4-Color LVGL Card"]
    SENSE --> PAR["Async e-Paper Refresh<br/>+ Parallel sanoTTS Speech<br/>(quiet 20:30–07:00)"]
    PAR -->|Auto Light Sleep ~1 mA| DS

    DS -->|Hold PWR 1.8s| OFF["Hard Power Off (~0 µA)<br/>VBAT MOSFET cut, RTC on VBAT"]

    DS -->|BOOT Press| MENU["Single-Button Talking Menu<br/>120 Hz + Auto-Diff PTL + Warm Codec"]
    MENU -->|Wi-Fi / OTA| WIFI["On-Demand Wi-Fi<br/>DPP QR -> SNTP RTC -> MQTT / OTA"]
    WIFI -->|BOOT or 3m idle| DS
    MENU -->|Exit or 60s idle| SENSE
```

---

## Key Features

- **4-Color e-Paper with Auto-Diff Partial Refresh (`JD79660AA`):**
  - Renders full 200×200 **Black / White / Yellow / Red** LVGL v9.6 screens in 8 MB Octal PSRAM with chroma-aware nearest quantization (zero yellow/red fringes on anti-aliased text) or Floyd-Steinberg dithering.
  - **120 Hz PLL Fast Mode (`R30H = 0x07`):** Cuts fast refresh time from `17.6 s` down to **`11.1 s`** (37% faster) with zero ghosting.
  - **Automatic Pixel-Diff `R83H (PTL)`:** Compares each frame against a 10 KB glass mirror (`committed_fb_`) and updates only the tightest 4-pixel-aligned bounding box with a Hi-Z border (`EpdBorder::Floating`). On menu taps, only the 16 px radio-circle gutter refreshes — **the header, hint bar, and menu text never blank**.
  - **Deep-Sleep Deduplication:** Persists the committed framebuffer hash in `RTC_DATA_ATTR` so unchanged wakes skip the physical refresh completely.
- **100% Offline Neural Text-to-Speech (`sanoTTS`):**
  - Synthesizes 24 kHz mono English speech on-device (`en_us_e12nano` + `eSpeak NG` in a 512 KB SPIFFS partition) using **dual-core ESP32-S3 PIE SIMD kernels** (~0.2–0.6× RTF at 240 MHz).
  - Runs G2P in a short-lived static task before claiming a fast internal-SRAM synthesis arena (falling back seamlessly to PSRAM for long phrases).
  - **Interruptible Async Playback & Warm Menu Codec:** Stepping through menu items cancels previous speech immediately and keeps the `ES8311` codec warm between taps to eliminate ~120 ms startup lag, cutting the audio rail (`PA_EN`) as soon as idle so light sleep engages.
  - **Quiet Hours (`20:30–07:00`):** Automatically mutes periodic announcements overnight while still speaking immediately when woken by the `PWR` button.
- **Battery-First Power Architecture:**
  - **Hard Power-Off (`~0 µA`):** Holding `PWR` for ~1.8 s drops the soft-power `BAT_Control` MOSFET latch (`GPIO 17`), disconnecting `VBAT` while `PCF85063ATL` keeps time via dual Schottky diodes.
  - **Switched Peripheral Rails & ESD Safety:** Independently gates 3.3 V to the e-Paper (`EPD3V3_EN`) and audio island (`PA_EN`), parking all SPI/control pins LOW before cutting power so zero current leaks through ESD diodes.
  - **USB-Aware Automatic Light Sleep:** Engages tickless light sleep (~1 mA) throughout the 11–20 s e-Paper refresh wait on battery, while holding `ESP_PM_NO_LIGHT_SLEEP` whenever a USB host is connected so native USB flashing stays seamless.
  - **Resilient I²C:** `SHTC3` automatically returns to `0.3 µA` sleep on every read, and `I2CMaster` automatically clocks 9-pulse bus recovery if a reset interrupts a VBAT-backed RTC transaction.
- **Zero-Touch On-Demand Wi-Fi, NTP & OTA:**
  - Normal wakes never turn on the radio. Selecting **Wi-Fi / OTA** from the menu starts Wi-Fi Easy Connect (**DPP QR code** rendered directly on the e-Paper if unprovisioned), syncs multi-server SNTP (DHCP Option 42 + `pool.ntp.org` + `time.cloudflare.com`) straight into the hardware RTC, launches an HTTP network log viewer, and enables local HTTP OTA (`idf.py --preset default ota`) and optional Home Assistant MQTT via `happy`.

---

## Controls & Modes

| Input | From Deep Sleep / Off | Inside Menu | Inside Wi-Fi / OTA |
| :--- | :--- | :--- | :--- |
| **`PWR` short press** | Wake, refresh Sensor Card & speak temperature (bypasses quiet hours) | — | — |
| **`PWR` long press (~1.8 s)** | Show *Power Off* badge & cut VBAT latch (~0 µA) | — | — |
| **`BOOT` short press** | Open single-button talking menu | Advance selection, speak item, debounce redraw (500 ms) | Exit & return to deep sleep |
| **`BOOT` long press (~650 ms)** | Open single-button talking menu | Activate item / enter submenu | — |
| **RTC Alarm (every 5 min)** | Offline sensor update + spoken temp (outside quiet hours) | 60 s idle → exit to Sensor Card | 3 min idle → deep sleep |

---

## Refresh Benchmarks (`JD79660AA`, 200×200 4-Color)

Measured on-device via the built-in **Display Test** menu (`BOOT` → *Display Test*):

| Mode | PLL (`R30H`) | Partial (`R83H`) | Commit Time | Notes |
| :--- | :--- | :--- | :---: | :--- |
| **Standard** | Dynamic (`0x08`) | Off | ~20.6 s | Best 4-color saturation (used for Sensor Card) |
| **Fast Dynamic** | Dynamic (`0x08`) | Off | 17.6 s | Shorter temperature-indexed MTP waveform (`0xE6=0x5D`) |
| **Fast 120 Hz** | 120 Hz (`0x07`) | Off | **11.1 s** | 37% faster than Fast Dynamic, clean B&W contrast |
| **Auto-PTL 120 Hz** | 120 Hz (`0x07`) | Auto pixel diff | **11.1 s** | Only dirty bounding box drives; untouched text/banners never blank |

> The **Display Test** submenu also includes **`Std 120 Hz`**, **`Fast 0x7F`** (higher `0xE6` MTP slot), **`PTL Gutter`** (narrow 16×60 px X-window test), and **`Reset Mode`** for experimenting directly on hardware.

---

## Target Hardware

Built for the **Waveshare ESP32-S3-ePaper-1.54G V2** *(V2 silkscreen/sticker — not binary-compatible with V1's 4 MB/2 MB module)*:

| Subsystem | Hardware | Notes |
| :--- | :--- | :--- |
| **MCU** | `ESP32-S3-PICO-1-N8R8` | Dual-core 240 MHz, 8 MB QSPI Flash, 8 MB Octal PSRAM (80 MHz) |
| **Display** | 1.54″ 200×200 4-Color e-Paper (`JD79660AA`) | 4-wire SPI, 2 bpp BWRY (`10 KB`), `EPD3V3_EN` MOSFET (`GPIO 6`) |
| **RTC & Sensors** | `PCF85063ATL` (`0x51`, `INT=5`) + `SHTC3` (`0x70`) | Shared I²C (`SDA=47`, `SCL=48`); RTC VBAT-backed |
| **Audio** | `ES8311` (`0x18`) + `NS4150B` mono amp (`PA_CTRL=46`) + MEMS mic | Gated behind `PA_EN` MOSFET (`GPIO 42`) |
| **Power** | `ETA6098` charger + `AO3401` VBAT latch (`GPIO 17`) + ADC (`GPIO 4`) | 2:1 battery divider; native USB-C Serial/JTAG (`GPIO 19/20`) |
| **UI & Storage** | `BOOT` (`GPIO 0`), `PWR` (`GPIO 18`), Green LED (`GPIO 3`), 1-bit MicroSD (`39/40/41`) | Dual-die LED `L2` (Red = hardware charger `STAT`) |

Full pinout and schematic notes live in [`deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.md`](deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.md).

---

## Architecture & Repository Layout

```text
cardie/
├── main/
│   ├── cardie.cpp             # Boot latch, USB-aware PM, wake dispatch, parallel EPD + TTS, deep sleep
│   └── idf_component.yml      # LVGL 9.6, esp-mqtt, LittleFS, stack_json
├── src/
│   ├── hal/board.hpp          # Inherits WaveshareEpaper154gV2 + 24 kHz sanoTTS audio config
│   ├── card_ui.{hpp,cpp}      # 200x200 4-color LVGL views (Sensor Card, Status Card, DPP QR Card)
│   ├── menu.{hpp,cpp}         # Debounced single-button talking menu & Display Test benchmarks
│   ├── tts.{hpp,cpp}          # Interruptible async SpeechHandle, warm ES8311 rail, quiet hours
│   ├── number_words.hpp       # Constexpr decimal-to-English-words converter for natural TTS
│   └── wifi_ota.{hpp,cpp}     # On-demand Wi-Fi, DPP QR provisioning, SNTP->RTC, HTTP logger & OTA
├── components/sanotts/        # Dual-core ESP32-S3 PIE SIMD sanoTTS + eSpeak NG integration
├── deps/                      # Modular C++26 submodules: espbase, halpp, happy, lvly, sanoTTS
├── partitions.csv             # 8 MB dual-OTA layout (2×2.5 MB OTA, 512 KB espeak SPIFFS, 2.3 MB storage)
└── sdkconfig.defaults         # 8 MB QIO flash, 8 MB OPI PSRAM, tickless PM, USB Serial/JTAG, LVGL 9.6
```

---

## Quick Start

### Prerequisites

- **ESP-IDF v6.1+** with ESP32-S3 toolchain (C++26 / `gnu++26`)
- **Waveshare ESP32-S3-ePaper-1.54G V2** connected via USB-C

### 1. Clone with Submodules

```bash
git clone --recursive https://github.com/tapted/cardie.git
cd cardie
```

### 2. Optional Local Credentials (Gitignored)

- **`src/network/ssid.h`** — optional static Wi-Fi fallback if you prefer not to use DPP QR provisioning.
- **`src/network/mqtt_config.h`** — define `CARDIE_MQTT_URI`, `CARDIE_MQTT_USER`, and `CARDIE_MQTT_PASS` to enable `happy` Home Assistant MQTT & OTA.

### 3. Build, Flash & Monitor

```bash
idf.py --preset default build
idf.py --preset default -p PORT flash monitor
```

### 4. Over-the-Air Updates

Wake the card with **`BOOT`**, select **`Wi-Fi / OTA`**, and push directly from your workstation:

```bash
idf.py --preset default ota
```

---

## Roadmap

- [ ] **Home Assistant MQTT telemetry:** Publish temperature, humidity, and battery entities on `cardie_device` (periodic or on-demand).
- [ ] **Voice Memos:** Uplift `halpp::Es8311` analog MEMS microphone ADC (`MIC2` → `GPIO 16`) and wire up the `Voice Memo` menu entry.
- [ ] **MicroSD Storage:** Add 1-bit SDMMC `SdCard` driver (`GPIO 39/40/41`) for offline logs and audio memos.
- [ ] **Desktop SDL Emulator:** Optional `sdlmain/` 4-color e-Paper previewer for rapid UI iteration.
