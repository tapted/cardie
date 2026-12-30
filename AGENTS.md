# `cardie` — Project Guide for AI Agents

This document captures the architecture, hardware quirks, conventions, and lessons learned for `cardie` so future agent sessions can work safely and efficiently.

---

## 1. Project Overview & Target Hardware

- **Goal:** Ultra-low-power, battery-operated smart e-Paper card built on **ESP-IDF v6.1+** (**C++26** / `gnu++26`), **LVGL v9.6**, and the shared `espbase` / `halpp` / `happy` / `lvly` libraries.
- **Target Board:** **Waveshare ESP32-S3-ePaper-1.54G V2** (identified by a "V2" sticker/silkscreen — **not** binary-compatible with V1!):
  - **MCU (`U9`):** `ESP32-S3-PICO-1-N8R8` — **8 MB QSPI Flash**, **8 MB Octal PSRAM** (V1 had 4 MB / 2 MB `ESP32-S3FH4R2`).
  - **Display:** 1.54″ 200×200 **4-color (Black / White / Yellow / Red)** e-Paper (`JD79660AA`, 4-wire SPI, 2 bpp = 10,000 bytes). No touch panel on the standard 1.54G SKU.
  - **Sensors & RTC (Shared I²C `SDA=47`, `SCL=48`, 4.7 kΩ pull-ups):**
    - `PCF85063ATL` RTC (`0x51`, `INT=GPIO 5`, VBAT-backed through dual Schottky diodes `D1`/`D2`).
    - `SHTC3` Temperature & Humidity sensor (`0x70`, 0.3 µA sleep vs. 45 µA idle).
  - **Power & Battery:**
    - `ETA6098` standalone LiPo charger (**no I²C**; `STAT` drives the red die of dual LED `L2`).
    - Battery voltage ADC on `GPIO 4` (`ADC1_CH3`, 200 kΩ / 200 kΩ 2:1 divider).
    - Soft-power VBAT latch (`Q4` AO3401 + `T2` NPN) controlled by `GPIO 17` (`BAT_Control`, active-HIGH) and `GPIO 18` (`BAT_KEY` / `PWR` button, active-LOW).
    - Switched peripheral 3.3 V rails (`AO3401` P-ch MOSFETs, active-LOW): `GPIO 6` (`EPD3V3_EN`) and `GPIO 42` (`PA_EN`).
  - **Audio:** `ES8311` (`0x18`, behind `PA_EN` `GPIO 42`) wired as **both** speaker DAC (feeding `NS4150B` mono amp, `PA_CTRL=GPIO 46`) **and** analog MEMS mic ADC (`MIC2` → `I2S_ASDOUT=GPIO 16`). *(Driver uplift deferred — see §7.)*
  - **Storage, UI & USB:** 1-bit SDMMC TF slot (`CLK=39`, `D0=40`, `CMD=41`), active-LOW green status LED (`GPIO 3`), `BOOT` button (`GPIO 0`), native USB Serial/JTAG (`GPIO 19/20` — no USB-UART bridge).
- **Full Hardware Reference:** See [`deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.md`](deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.md) and [`deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.hpp`](deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.hpp).

---

## 2. Repository Layout & Submodules

- `CMakeLists.txt` / `CMakePresets.json`: C++26 (`gnu++26`), `SDKCONFIG` inside `build/<preset>/sdkconfig`, `default` preset (`build/default`), and local `ota` target via `deps/happy/scripts/ota_push.py`.
- `partitions.csv`: 8 MB dual-OTA layout (`nvs` 24K, `otadata` 8K, `phy_init` 4K, `coredump` 64K, `ota_0` 2560K, `ota_1` 2560K, `storage` 2944K).
- `sdkconfig.defaults`: 8 MB QSPI Flash, 8 MB OPI PSRAM, native USB Serial/JTAG console, tickless idle + `PM_ENABLE`, LVGL v9.6 (`CONFIG_LV_DPI_DEF=184`, Montserrat 12/14/16/20/28/36, QR code enabled).
- `main/`:
  - `cardie.cpp` — `app_main()` lifecycle (VBAT latch → wake dispatch → sensor/clock card → RTC alarm → deep sleep).
  - `CMakeLists.txt` — globs `main/*.cpp`, `src/**/*.cpp`, and the used `deps/halpp/src/halpp/*/*.cpp` modules. **Note:** `file(GLOB_RECURSE ...)` does not use `CONFIGURE_DEPENDS` — run `idf.py --preset default reconfigure` whenever adding or removing `.cpp` files.
  - `idf_component.yml` — `lvgl/lvgl ^9.6.*`, `espressif/mqtt ^1.0.*`, `joltwallet/littlefs ^1.21.*`, `stack_json`.
- `src/`:
  - `hal/board.hpp` — inherits `halpp::boards::WaveshareEpaper154gV2` (place project-specific overrides here).
  - `card_ui.{hpp,cpp}` — 200×200 4-color `lvly` views (`render_sensor_card`, `render_status_card`, `render_qr_card`).
  - `wifi_ota.{hpp,cpp}` — on-demand Wi-Fi / DPP QR provisioning / NTP→RTC sync / `happy` MQTT & OTA mode.
- `deps/` (git submodules):
  - `deps/espbase/` — `EspResult`/`EspError`, `GpioPin`/`GpioIsr`, `HeapBuffer`, `MainLoop`, `EspTimer`, `ShutdownRegistry`, boot helpers.
  - `deps/halpp/` — C++ HAL library (see [`deps/halpp/AGENTS.md`](deps/halpp/AGENTS.md) before modifying; keep `cardie`-specific logic out of `halpp`).
  - `deps/happy/` — Home Assistant MQTT Auto-Discovery & OTA tooling.
  - `deps/lvly/` — Zero-overhead C++26 LVGL v9.6 value-handle wrapper library.

---

## 3. Power & Deep-Sleep Architecture (Critical Rules)

1. **Latch `BAT_Control` (`GPIO 17`) first thing in `app_main()`:**
   - Call `halpp::BoardPower::latch_vbat()` immediately at boot so battery-powered wakes stay energized after the user releases `PWR`.
2. **Deep Sleep vs. Hard Power-Off:**
   - **Scheduled Deep Sleep (`BoardPower::enter_deep_sleep()`):** Holds **only** `GPIO 17` (`BAT_Control`) HIGH via `gpio_hold_en(GPIO_NUM_17)` (do **not** enable global `gpio_deep_sleep_hold_en()`, so digital SPI/I²C pins go cleanly high-Z). Arms `ESP_EXT1_WAKEUP_ANY_LOW` on the RTC-domain wake pins (`GPIO 5` `RTC_INT`, `GPIO 0` `BOOT`, `GPIO 18` `PWR`). **Critical hardware note:** `GPIO 5` (`RTC_INT`) has **no external pull-up resistor** on the PCB, so `enter_deep_sleep()` enables `rtc_gpio_pullup_en()` and keeps `ESP_PD_DOMAIN_RTC_PERIPH` ON.
   - **Hard Power-Off (`BoardPower::power_off()`):** Triggered by holding `PWR` (~1.8 s) on wake. Releases `GPIO 17` hold and drives it LOW to disconnect `VBAT` from `VSYS` (~0 µA; `PCF85063ATL` retains time via `D1`/`D2`). If USB `VBUS` keeps the MCU powered, falls back to deep sleep waking only on `PWR`.
3. **Never back-power the e-Paper panel:**
   - `halpp::Jd79660::power_off_panel()` releases SPI handles and drives `SCK`, `MOSI`, `CS`, `DC`, `RST` LOW (and floats `BUSY_N`) **before** cutting `EPD3V3_EN` (`GPIO 6 = HIGH`). Never cut `EPD3V3_EN` while SPI/control pins are driven HIGH or current will leak through `JD79660AA` ESD diodes.
4. **`SHTC3` sleep & thermal offset:**
   - `halpp::sensors::Shtc3` uses an RAII `ScopedSleep` guard to issue `0xB098` (0.3 µA) after every `init()` and `read()`.
   - `SHTC3_TEMP_OFFSET_C` defaults to `0.0f` (accurate for deep-sleep duty cycles; override in `src/hal/board.hpp` only if running continuously awake where PCB self-heating matters).
5. **`PCF85063A` standby & alarms:**
   - `halpp::Pcf85063A` disables unused `CLKOUT` (`COF = 0b111` in `RTC_CTRL_2`).
   - Always call `clear_alarm_flag()` on boot and `set_alarm_in_seconds(N)` before `enter_deep_sleep()` (uses pure modular time-of-day arithmetic so it works even before NTP sets the calendar date).
6. **Audio rail gating:**
   - `ES8311` (`0x18`) is unpowered until `BoardPower::set_audio_power(true)` drives `PA_EN` (`GPIO 42`) LOW.

---

## 4. Display (`Jd79660`) & LVGL / `lvly` Conventions

- **Render pipeline:** LVGL v9.6 `draw_sw` does not render widgets directly into 2-bpp indexed (`I2`) buffers. Instead, `WaveshareEpaper154gV2` configures a single full-frame 200×200 `RGB565` draw buffer (80 KB) in 8 MB Octal PSRAM (`USE_PSRAM_BUFFER = true`, `DOUBLE_BUFFERED = false`, `BUFFER_FRACTION = 1`).
- **Accumulate-then-commit:**
  - `Jd79660::draw_bitmap()` quantizes incoming `RGB565` pixels into its 10,000-byte internal DMA 2-bpp framebuffer (`0=Black, 1=White, 2=Yellow, 3=Red`) using either `EpdDitherMode::Nearest` (chroma-aware so anti-aliased gray font edges snap cleanly to Black/White without yellow/red fringes) or `EpdDitherMode::FloydSteinberg`, then calls `notify_flush_ready()` immediately without touching SPI.
  - `Jd79660::commit()` (also invoked by `Display::instance().refresh_now()` when pixels changed) runs the full power-gated cycle: `EPD3V3_EN` ON → SPI init → HW reset → `JD79660AA` init (`Standard` ~20 s or `Fast` ~12 s) → 10 KB SPI DMA (`0x10`) → `DRF` (`0x12 0x00`) with **interrupt-driven tickless `BUSY_N` wait** → `POF` (`0x02 0x00`) → `DSLP` (`0x07 0xA5`) → pin isolation → `EPD3V3_EN` OFF.
- **`lvly` v9.6 API reminders:**
  - Clear a screen with `lv_obj_clean(scr.get_lv_obj())` and disable scrolling with `lv_obj_set_scrollable(scr.get_lv_obj(), false)` (LVGL v9.6 deprecates `lv_obj_remove_flag`).
  - Use `LV_OPA_COVER` (not `lvly::Opa::Cover`), `.text_str(...)` / `.text_fmt(...)` on `lvly::Label`, `.text_align(lvly::Align::Center)`, and `lvly::QrCode::create(parent).qr_size(sz).dark_color(...).light_color(...).update(payload)`.

---

## 5. On-Demand Wi-Fi, MQTT (`happy`) & Local Credentials

- Normal RTC wakes stay **100% offline** for minimal battery draw.
- Waking via `BOOT` (`GPIO 0`) enters `cardie::run_wifi_ota_mode()`:
  - Blinks the green status LED (`GPIO 3`), starts `DefaultNetwork` (displays a DPP provisioning QR code on e-Paper if unprovisioned), syncs NTP time into `PCF85063A`, starts the HTTP network logger, optionally connects `happy` MQTT + OTA, and returns to deep sleep on `BOOT` press or 2-minute idle timeout.
- **Optional gitignored local credentials:**
  - `src/network/ssid.h` — static Wi-Fi fallback (consumed by `halpp::WifiSta` if present).
  - `src/network/mqtt_config.h` — define `CARDIE_MQTT_URI`, `CARDIE_MQTT_USER`, `CARDIE_MQTT_PASS` to enable `happy` MQTT/OTA in `wifi_ota.cpp`.
- **`HAPPY_DEFINE_DEVICE` macro rule:** Always place `HAPPY_DEFINE_DEVICE(...)` at **global scope** (never inside a nested or anonymous namespace).

---

## 6. Build, Flash & ESP-IDF v6.1 Gotchas

### Building on Windows (EIM)
- Activate via the EIM PowerShell profile (**not** `esp-idf\export.ps1`), selecting the **highest semantic version** (note: plain lexicographic sort puts `v6.1` before `v6.1.1` because `.` < `1` — always parse `[version]`!):
  ```powershell
  Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass
  $prof = (Get-ChildItem 'C:\Espressif\tools\Microsoft.v*.PowerShell_profile.ps1' |
           Sort-Object { [version]($_.Name -replace '^Microsoft\.v|\.PowerShell_profile\.ps1$','') } -Descending |
           Select-Object -First 1).FullName
  . $prof > $null
  idf.py --preset default build
  ```
- **Windows sandbox note:** Run `idf.py` / Ninja builds outside the sandbox (`BypassSandbox: true`) with `NotificationTimeoutSeconds` set.
- **`sdkconfig.defaults` cache rule:** Editing `sdkconfig.defaults` will **not** overwrite keys already saved in `build/default/sdkconfig`. Delete `build/default/sdkconfig` (or run `idf.py --preset default fullclean`) after changing defaults.
- **Flash & monitor (native USB-C):**
  ```powershell
  idf.py --preset default -p COMxx flash monitor
  ```
- **Local OTA push:** `idf.py --preset default ota` (while device is in `BOOT` Wi-Fi/OTA mode).

### Code & API Gotchas Learned During Bring-Up
- **ESP-IDF v6.1 sleep API:** Use `esp_sleep_get_wakeup_causes()` (bitmask) on ESP-IDF ≥ 6.0; `esp_sleep_get_wakeup_cause()` is deprecated (`-Wdeprecated-declarations`).
- **`I2CMaster` (`halpp/i2c/i2c_master.hpp`):** Lives in the **global namespace** (not `halpp::`) and auto-initializes on first `I2CMaster::instance()` call (no `init_default()` or `begin()`).
- **`EspTimer` (`espbase/esp_timer.hpp`):** Uses compile-time function pointers `create<&fn>("name")` and `start_periodic(period_ms)` takes **milliseconds**, not microseconds.
- **`EspResult<T>` is `[[nodiscard]]`:** Even `.log_error(...)` returns `EspResult<T>` when `T != void` — check the result or call `.strip().log_error(...)`.
- **`-Werror=format-truncation`:** Size `snprintf` buffers generously for integer `struct tm` fields (e.g., `char date_buf[40]`).

---

## 7. Current Status & Deferred Roadmap

- **Current state:** Full `cardie` skeleton, `WaveshareEpaper154gV2` preset/docs, `BoardPower`, `Shtc3`, `Pcf85063A` updates, `Jd79660` + LVGL hooks, and the Sensor & Clock Card bring-up firmware **compile cleanly** (`0x144b00` bytes, 49% free in `ota_0`), but have **not yet been flashed/verified on physical hardware** or committed/pushed to git.
- **Immediate next steps:**
  1. Flash onto the V2 board over USB-C and verify serial logs (`SHTC3` ID/reading, `PCF85063A`, `Battery`, `JD79660` 4-color rendering & `BUSY_N` IRQ).
  2. Test battery-only boot (`BAT_Control` latch), RTC deep-sleep wake, `PWR` long-press hard power-off, and `BOOT` Wi-Fi/NTP/OTA mode.
  3. Commit and push `deps/halpp` changes, then commit the initial `cardie` repository.
- **Deferred future modules:**
  - `halpp::Es8311` microphone ADC uplift + `PA_EN` (`GPIO 42`) audio rail gating.
  - `halpp` 1-bit SDMMC `SdCard` driver (`GPIO 39/40/41`).
  - Optional `sdlmain/` desktop emulator & Storybook for rapid 4-color e-Paper UI iteration.
