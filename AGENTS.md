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
  - **Audio:** `ES8311` (`0x18`, behind `PA_EN` `GPIO 42`) wired as **both** speaker DAC (feeding `NS4150B` mono amp, `PA_CTRL=GPIO 46`) **and** analog MEMS mic ADC (`MIC2` → `I2S_ASDOUT=GPIO 16`). Speaker playback is active (used for offline `sanoTTS` speech at 24 kHz mono); mic ADC uplift is deferred (see §7).
  - **Storage, UI & USB:** 1-bit SDMMC TF slot (`CLK=39`, `D0=40`, `CMD=41`), dual-die LED `L2` (Red = hardware-only `ETA6098 STAT` charging indicator, no GPIO; Green = `GPIO 3` active-LOW, OFF during offline wakes/deep sleep, blinks 1 Hz in `BOOT` Wi-Fi/OTA mode), `BOOT` button (`GPIO 0`), native USB Serial/JTAG (`GPIO 19/20` — no USB-UART bridge).
- **Full Hardware Reference:** See [`deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.md`](deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.md) and [`deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.hpp`](deps/halpp/src/halpp/boards/waveshare_epaper_154g_v2.hpp).

---

## 2. Repository Layout & Submodules

- `CMakeLists.txt` / `CMakePresets.json`: C++26 (`gnu++26`), `SDKCONFIG` inside `build/<preset>/sdkconfig`, `default` preset (`build/default`), and local `ota` target via `deps/happy/scripts/ota_push.py`.
- `partitions.csv`: 8 MB dual-OTA layout (`nvs` 24K, `otadata` 8K, `phy_init` 4K, `coredump` 64K, `ota_0` 2560K, `ota_1` 2560K, `espeak` 512K SPIFFS for `sanoTTS` phonemizer data, `storage` 2368K).
- `sdkconfig.defaults`: 8 MB QSPI Flash, 8 MB OPI PSRAM (`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`), native USB Serial/JTAG console (`CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y`), tickless idle + `PM_ENABLE`, multi-server SNTP (`CONFIG_LWIP_SNTP_MAX_SERVERS=3`, `CONFIG_LWIP_DHCP_MAX_NTP_SERVERS=1`, `CONFIG_LWIP_SNTP_STARTUP_DELAY=n`), LVGL v9.6 (`CONFIG_LV_DPI_DEF=184`, Montserrat 12/14/16/20/28/36, QR code enabled).
- `main/`:
  - `cardie.cpp` — `app_main()` lifecycle (VBAT latch → `delayed_pm_enable` with 1 s USB re-enumeration window → wake dispatch → sensor/clock card + async e-Paper refresh in parallel with `sanoTTS` temperature announcement → `wait_for_commit()` → RTC alarm → deep sleep).
  - `CMakeLists.txt` — globs `main/*.cpp`, `src/**/*.cpp`, and the used `deps/halpp/src/halpp/*/*.cpp` modules (including `audio/{i2s_master,speaker,es8311}.cpp`), requiring `sanotts`, `esp_driver_i2s`, and `esp_driver_usb_serial_jtag`. **Note:** `file(GLOB_RECURSE ...)` does not use `CONFIGURE_DEPENDS` — run `idf.py --preset default reconfigure` whenever adding or removing `.cpp` files.
  - `idf_component.yml` — `lvgl/lvgl ^9.6.*`, `espressif/mqtt ^1.0.*`, `joltwallet/littlefs ^1.21.*`, `stack_json`.
- `components/sanotts/`: Local ESP-IDF component wrapping `deps/sanoTTS` (`en_us_e12nano` 24 kHz mono neural TTS blobs + `espeak` SPIFFS partition). Compiles ESP32-S3 PIE SIMD kernels (`snt_kernels_esp32s3.c`, `snt_matvec_esp32s3.S`, `SNT_NANO_FAST_MATH`, `-O3`) with a Core-1 parallel worker (`snt_port_esp32s3.c`). Runs G2P in a short-lived 56 KB static internal-SRAM task freed before allocating a 160 KB internal-SRAM synthesis arena (falling back seamlessly to 256 KB PSRAM on OOM) for ~0.2–0.6× RTF at 240 MHz.
- `src/`:
  - `hal/board.hpp` — inherits `halpp::boards::WaveshareEpaper154gV2` and configures `Audio` for `sanoTTS` (`SAMPLE_RATE = 24000`, `DEFAULT_VOLUME = 75`).
  - `card_ui.{hpp,cpp}` — 200×200 4-color `lvly` views (`render_sensor_card`, `render_status_card`, `render_qr_card`).
  - `menu.{hpp,cpp}` — debounced single-button e-Paper menu (`lvly::EpdMenu`, triggered on `BOOT` wake): defaults to `Fast` + `120 Hz` + `Auto` PTL with `SpeechHandle::set_keep_warm(true)` for zero-lag spoken feedback. Short press wraps selection, interrupts any in-flight speech to speak the new item asynchronously, and defers async e-Paper redraw by 500 ms so rapid taps coalesce; long press (~650 ms) enters submenu or activates (`Exit`, `Wi-Fi / OTA`, `Voice Memo` stub, `Display Test` submenu with `Std 120 Hz` / `Fast 0x7F` / `PTL Gutter` / `Reset Mode`, `Power Off`).
  - `tts.{hpp,cpp}` — `SpeechHandle` (`speak_async`, `speak_blocking`, `cancel`, `cancel_and_wait`, `set_keep_warm`, `release_audio`) + `ScopedPmLock` (`CpuFreqMax` + `NoLightSleep`) driving `sanoTTS` → `halpp::Es8311` with 120 ms trailing silence flush. Standalone `speak_blocking()` powers `PA_EN` on/off per utterance so e-Paper waits use light sleep; interactive menus use `keep_warm` and explicitly call `release_audio()` before long refreshes, Wi-Fi, or exit.
  - `number_words.hpp` — `constexpr` integer/decimal-to-words formatter (with phonetic spellings `"fiive"`, `"niine"`, `"niineteen"`, `"niinety"` for `en_us_e12nano` G2P clarity) and quiet-hours helper (20:30–07:00, bypassed when woken via `PWR`).
  - `wifi_ota.{hpp,cpp}` — on-demand Wi-Fi / DPP QR provisioning / NTP→RTC sync / `happy` MQTT & OTA mode (3-minute idle timeout).
- `deps/` (git submodules):
  - `deps/espbase/` — `EspResult`/`EspError`, `GpioPin`/`GpioIsr`, `HeapBuffer`, `MainLoop`, `EspTimer`, `ShutdownRegistry`, boot helpers.
  - `deps/halpp/` — C++ HAL library (see [`deps/halpp/AGENTS.md`](deps/halpp/AGENTS.md) before modifying; keep `cardie`-specific logic out of `halpp`).
  - `deps/happy/` — Home Assistant MQTT Auto-Discovery & OTA tooling.
  - `deps/lvly/` — Zero-overhead C++26 LVGL v9.6 value-handle wrapper library.
  - `deps/sanoTTS/` — Offline neural text-to-speech engine (wrapped by `components/sanotts/`).

---

## 3. Power & Deep-Sleep Architecture (Critical Rules)

1. **Latch `BAT_Control` (`GPIO 17`) and enable USB-aware PM first thing in `app_main()`:**
   - Call `halpp::BoardPower::latch_vbat()` immediately at boot so battery-powered wakes stay energized after the user releases `PWR` (it also calls `gpio_hold_en(GPIO_NUM_17)` immediately so automatic light sleep cannot drop `VBAT`).
   - Immediately follow with `delayed_pm_enable({.boot_window_ms = 1000, .pin_boot = halpp::config::System::PIN_BOOT, .disable_sleep_on_gpio0_press = false, .light_sleep_enable = true})`.
     - **On battery:** DFS + automatic light sleep (~1 mA) engages after the 1 s window throughout the ~17–20 s e-Paper refresh wait (instead of ~25–35 mA active idle).
     - **On USB:** `CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y` holds `ESP_PM_NO_LIGHT_SLEEP` whenever a USB host is sending SOFs, and the 1 s boot window ensures Windows finishes USB re-enumeration after deep-sleep wake so `idf.py flash monitor` stays alive without manual download mode.
2. **Light-Sleep GPIO Hold Rule (`sleep_gpio` isolates unheld GPIOs!):**
   - ESP-IDF's automatic light sleep isolates all unheld GPIOs (`sleep_gpio`). Any pin that must retain its driven level across light sleep **must** be explicitly held with `gpio_hold_en()` while active and released with `gpio_hold_dis()` when turned off:
     - `BoardPower::latch_vbat()` holds `BAT_Control` (`GPIO 17`) HIGH.
     - `BoardPower::set_epd_power(true)` and `set_audio_power(true)` hold `EPD3V3_EN` (`GPIO 6`) and `PA_EN` (`GPIO 42`) LOW while ON (releasing hold when turned OFF) so `sleep_gpio` cannot float the P-ch MOSFET gates and cut 3.3 V mid-refresh.
     - `Jd79660::hw_reset()` holds `EPD_RST` (`GPIO 9`) HIGH during active refreshes and releases hold in `park_pins_low()`.
3. **Deep Sleep vs. Hard Power-Off:**
   - **Scheduled Deep Sleep (`BoardPower::enter_deep_sleep()`):** Holds **only** `GPIO 17` (`BAT_Control`) HIGH via `gpio_hold_en(GPIO_NUM_17)` (do **not** enable global `gpio_deep_sleep_hold_en()`, so digital SPI/I²C pins go cleanly high-Z). Arms `ESP_EXT1_WAKEUP_ANY_LOW` on the RTC-domain wake pins (`GPIO 5` `RTC_INT`, `GPIO 0` `BOOT`, `GPIO 18` `PWR`) and logs `EXT1 wake levels before sleep: rtc_int=X boot=Y pwr=Z`. **Critical hardware note:** `GPIO 5` (`RTC_INT`) has **no external pull-up resistor** on the PCB, so `enter_deep_sleep()` enables `rtc_gpio_pullup_en()` / `rtc_gpio_pulldown_dis()` on EXT1 wake pins and keeps `ESP_PD_DOMAIN_RTC_PERIPH` ON.
   - **Button release before sleep:** When exiting an interactive mode on a button press (e.g., `BOOT` in `wifi_ota.cpp`), wait for the button to return HIGH (+50 ms debounce) before calling `enter_deep_sleep()`, or the still-held LOW level will immediately re-trigger EXT1.
   - **Hard Power-Off (`BoardPower::power_off()`):** Triggered by holding `PWR` (~1.8 s) on wake. Releases `GPIO 17` hold and drives it LOW to disconnect `VBAT` from `VSYS` (~0 µA; `PCF85063ATL` retains time via `D1`/`D2`). If USB `VBUS` keeps the MCU powered, falls back to deep sleep waking only on `PWR`.
4. **Never back-power the e-Paper panel:**
   - `halpp::Jd79660::power_off_panel()` releases SPI handles, releases `EPD_RST` hold, and drives `SCK`, `MOSI`, `CS`, `DC`, `RST` LOW (and floats `BUSY_N`) **before** cutting `EPD3V3_EN` (`GPIO 6 = HIGH`). Never cut `EPD3V3_EN` while SPI/control pins are driven HIGH or current will leak through `JD79660AA` ESD diodes.
5. **`SHTC3` sleep & thermal offset:**
   - `halpp::sensors::Shtc3` uses an RAII `ScopedSleep` guard to issue `0xB098` (0.3 µA) after every `init()` and `read()`.
   - `SHTC3_TEMP_OFFSET_C` defaults to `0.0f` (accurate for deep-sleep duty cycles; override in `src/hal/board.hpp` only if running continuously awake where PCB self-heating matters).
6. **`PCF85063A` standby, alarms & I²C bus recovery:**
   - `halpp::Pcf85063A` disables unused `CLKOUT` (`COF = 0b111` in `RTC_CTRL_2`).
   - Always call `clear_alarm_flag()` on boot and `set_alarm_in_seconds(N)` before `enter_deep_sleep()` (uses pure modular time-of-day arithmetic so it works even before NTP sets the calendar date).
   - Because `PCF85063ATL` stays VBAT-backed across MCU resets, `I2CMaster::recover_if_stuck()` runs automatically at bus init and on `ESP_ERR_TIMEOUT` / `ESP_ERR_INVALID_RESPONSE` in `I2CDevice` to clock 9 SCL recovery pulses if SDA/SCL was left stuck LOW.
7. **Audio rail gating & warm menu sessions:**
   - `ES8311` (`0x18`) is unpowered until `BoardPower::set_audio_power(true)` drives `PA_EN` (`GPIO 42`) LOW.
   - Interactive menus enable `SpeechHandle::set_keep_warm(true)` to avoid the ~120 ms codec startup delay between button taps, and call `release_audio()` before long e-Paper benchmarks, Wi-Fi/OTA, power-off, or menu exit so automatic light sleep can engage.

---

## 4. Display (`Jd79660`) & LVGL / `lvly` Conventions

- **Render pipeline:** LVGL v9.6 `draw_sw` does not render widgets directly into 2-bpp indexed (`I2`) buffers. Instead, `WaveshareEpaper154gV2` configures a single full-frame 200×200 `RGB565` draw buffer (80 KB) in 8 MB Octal PSRAM (`USE_PSRAM_BUFFER = true`, `DOUBLE_BUFFERED = false`, `BUFFER_FRACTION = 1`).
- **Accumulate-then-commit (async coalescing worker + auto-diff PTL):**
  - `Jd79660::draw_bitmap()` quantizes incoming `RGB565` pixels into its 10,000-byte 2-bpp `staging_fb_` (`0=Black, 1=White, 2=Yellow, 3=Red`) using either `EpdDitherMode::Nearest` (chroma-aware so anti-aliased gray font edges snap cleanly to Black/White without yellow/red fringes) or `EpdDitherMode::FloydSteinberg`, then calls `notify_flush_ready()` immediately without touching SPI.
  - Physical refreshes run on a dedicated low-priority FreeRTOS worker task (`epd_commit`, 4096 B stack, priority 2) using 10 KB buffers: `staging_fb_`, `pending_fb_`, `inflight_fb_`, and `committed_fb_` (PSRAM/default heap) plus `tx_fb_` (10 KB internal DMA SRAM).
  - **`refresh_async()` / `commit_async()`** snapshot `staging_fb_` → `pending_fb_` and signal the worker without blocking `main_loop` or holding `Display::Guard`; rapid UI updates coalesce automatically into the latest pending frame.
  - **`refresh_now()` / `commit()`** remain synchronous (submit + `wait_for_commit()`). Always call `wait_for_commit()` (also done in `Jd79660::reset()` and `sleep_from_wifi_mode()`) before entering deep sleep so `EPD3V3_EN` is never cut mid-waveform.
  - **Auto-diff partial window (`R83H PTL`, default `EpdPartialMode::Auto`):** Before each commit, the worker diffs `inflight_fb_` against `committed_fb_` (the exact pixels physically on the glass) to compute the tightest 4-pixel-X-aligned bounding box (enforcing `HRED > HRST` and `VRED > VRST`) and sends only the compacted sub-rectangle via `0x10` with `R83H (PMODE=1, PTH_ENB=0)` and `EpdBorder::Floating` (`CDI=0x97`, Hi-Z bezel). Verified on hardware: untouched regions do not blank or ghost even across full `EPD3V3_EN` power-gating between commits (e.g., menu taps refresh only the 16 px radio-circle gutter while all text labels, header, and hint bar remain rock-solid). Cold boots, deep-sleep wakes (`!has_committed_fb_`), `force=true`, mirror/border changes, or full-screen diffs automatically fall back to a full-panel commit; only the refreshed region is synced into `committed_fb_`, keeping hashes exact.
  - **Deep-sleep hash skip:** `s_rtc_committed_hash` and `s_rtc_has_committed` live in `RTC_DATA_ATTR` (`jd79660.cpp`), persisting across deep sleep (auto-zeroed on cold boot/flash) so wakes with identical pixels (and identical mirror/border config) skip the physical e-Paper flash completely.
  - **Hardware mirroring, border, PLL & `0xE6` controls:** `Jd79660::mirror(mirror_x, mirror_y)` programs `R00H (PSR)` bits `SHL`/`UD`; `Jd79660::set_border(EpdBorder)` programs `R50H (CDI)` (`Black`/`White`/`Yellow`/`Red`/`Floating`); `set_pll_rate(EpdPllRate)` programs `R30H` (`Dynamic=0x08` default, `Hz120=0x07` cuts Fast refresh from **17.6 s → 11.1 s**); `set_fast_temp_code(uint8_t)` tunes `0xE6` TSSET (default `0x5D`); `set_partial_mode(EpdPartialMode)` / `set_partial_window()` select `Off`/`Auto`/`Manual` `R83H (PTL)`. Mirror and border settings are folded into the commit hash so changing them always triggers a full refresh.
  - **Built-in EPD temp sensor & pinout:** `JD79660AA` automatically reads its internal temperature sensor on reset (`PSR` `TS_AUTO=1`, `TSE=0`) to pick the MTP waveform; `TSCL`/`TSDA` on `J10` are NC, `BS` is tied to GND (4-wire SPI), and `SDI` is write-only (no MISO).
  - **Full power-gated refresh cycle:** `EPD3V3_EN` ON (held LOW) → SPI init → HW reset (`EPD_RST` held HIGH) → `JD79660AA` init (`Standard` ~20.6 s, `Fast Dynamic` ~17.6 s, `Fast 120 Hz` ~11.1 s) → SPI DMA (`0x10`, full 10 KB or compacted PTL bytes) → `DRF` (`0x12 0x00`) with **500 ms tickless `wait_busy()` slices** + `BUSY_N` edge IRQ (keeps automatic light sleep asleep ~99.99% of the refresh without level-ISR storms) → `POF` (`0x02 0x00`) → `DSLP` (`0x07 0xA5`) → pin isolation & hold release → `EPD3V3_EN` OFF.
  - **4-color e-Paper physics:** Total `DRF` duration is fixed by the factory MTP waveform phase count and `R30H` PLL clock (~11.1 s at 120 Hz regardless of `PTL` window size), because `JD79660AA` has a single 2-bpp RAM plane and no public MCU-writable LUTs. `R83H (PTL)` keeps everything outside the dirty rectangle visually untouched with zero ghosting, so a single bounding-box `DRF` is strictly faster than splitting disjoint rects into multiple `DRF`s.
  - **`lvly::EpdMenu` invalidation:** `select()` / `next()` only update `bg_color` on the previous and newly selected radio circles, minimizing LVGL software-render work on each tap.
- **`lvly` v9.6 API reminders:**
  - Clear a screen with `lv_obj_clean(scr.get_lv_obj())` and disable scrolling with `lv_obj_set_scrollable(scr.get_lv_obj(), false)` (LVGL v9.6 deprecates `lv_obj_remove_flag`).
  - Use `LV_OPA_COVER` (not `lvly::Opa::Cover`), `.text_str(...)` / `.text_fmt(...)` on `lvly::Label`, `.text_align(lvly::Align::Center)`, and `lvly::QrCode::create(parent).qr_size(sz).dark_color(...).light_color(...).update(payload)`.

---

## 5. On-Demand Wi-Fi, MQTT (`happy`) & Local Credentials

- Normal RTC wakes stay **100% offline** for minimal battery draw (no periodic Wi-Fi/MQTT telemetry yet; MQTT sensor entities are not yet registered in `cardie_device`).
- Waking via `BOOT` (`GPIO 0`) opens `cardie::run_menu_mode()`; selecting **`Wi-Fi / OTA`** (long press) enters `cardie::run_wifi_ota_mode()`:
  - Initializes NVS (`nvs_flash_init()` with `NO_FREE_PAGES` / `NEW_VERSION_FOUND` erase-and-retry) before starting Wi-Fi so STA/DPP credential storage works.
  - Blinks the green status LED (`GPIO 3`), starts `DefaultNetwork` (displays a DPP provisioning QR code on e-Paper if unprovisioned), syncs NTP time into `PCF85063A` (updating the e-Paper status card to `"NTP Synced"` with the synced time), starts the HTTP network logger, optionally connects `happy` MQTT + OTA, and returns to deep sleep on `BOOT` press (waiting for `BOOT` release + 50 ms debounce and `wait_for_commit()`) or 3-minute idle timeout.
- **Threading & backpressure rules in `wifi_ota.cpp`:**
  - `CardieNetwork::provision()` runs on `wifi_boot` (4 KB stack) and `network_ready()` runs on `sys_evt`. **Never** call LVGL or e-Paper APIs directly from those callbacks — dispatch to `main_loop` (12 KB stack) and use `refresh_async()`.
  - Use self-rescheduling `main_loop.post_delayed_func(250, ...)` for periodic UI/LED heartbeats instead of `EspTimer` → `push_func` (natural backpressure prevents overflowing `main_loop`'s 32-slot queue).
- **Multi-server SNTP & DHCP Option 42 fallback (`halpp::NtpClient`):**
  - `NtpClient` configures `server = "pool.ntp.org"` and `fallback_server = "time.cloudflare.com"`, and when `CONFIG_LWIP_SNTP_MAX_SERVERS >= 2` sets `renew_servers_after_new_IP = true` and `index_of_first_server = 1` (slot 0 reserved for DHCP Option 42, slots 1..2 for fallback servers) and logs active servers on `start()`.
- **Known upstream Android DPP quirk (`IDFGH-18503`):**
  - Android 10+ / Pixel displays `"Couldn't add device"` even when DPP provisioning succeeds, because ESP-IDF v6.1.1's `esp_dpp.c` does not send the DPP v2 `DPP_PA_CONFIGURATION_RESULT` / connection-status frame after `WIFI_EVENT_DPP_CFG_RECVD`. Purely cosmetic — credentials are still received, connected, and saved to NVS.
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
- **ESP-IDF v6.1 `gpio_config()` output reservation:** Re-calling `gpio_config()` with `GPIO_MODE_OUTPUT` on an already-configured pin logs `W gpio: conflict found for GPIO[x]`. `BoardPower` caches configured outputs in a `uint64_t` bitmask and uses `gpio_set_level()` thereafter.
- **100 Hz FreeRTOS tick rounding:** At default `CONFIG_FREERTOS_HZ = 100` (10 ms/tick), `pdMS_TO_TICKS(15)` truncates to `1` tick (0–10 ms actual wait), causing `SHTC3` reads to NACK (`ESP_ERR_INVALID_RESPONSE(0x108)`) before `t_MEAS = 12.1 ms`. Always use `pdMS_TO_TICKS(ms) + 1` (or `esp_rom_delay_us()` for sub-2 ms waits like SHTC3 LowPower).
- **USB Serial/JTAG host detection:** Use `usb_serial_jtag_is_connected()` (`#include <driver/usb_serial_jtag.h>`, `REQUIRES esp_driver_usb_serial_jtag`) to gate automatic light sleep so USB flashing stays responsive without losing battery light-sleep savings.
- **`I2CMaster` (`halpp/i2c/i2c_master.hpp`):** Lives in the **global namespace** (not `halpp::`) and auto-initializes on first `I2CMaster::instance()` call (no `init_default()` or `begin()`).
- **`EspTimer` (`espbase/esp_timer.hpp`):** Uses compile-time function pointers `create<&fn>("name")` and `start_periodic(period_ms)` takes **milliseconds**, not microseconds.
- **`EspResult<T>` is `[[nodiscard]]`:** Even `.log_error(...)` returns `EspResult<T>` when `T != void` — check the result or call `.strip().log_error(...)`.
- **`-Werror=format-truncation`:** Size `snprintf` buffers generously for integer `struct tm` fields (e.g., `char date_buf[40]`).

---

## 7. Current Status & Deferred Roadmap

- **Current state:** Hardware bring-up and interactive UX verified on the V2 board — 8 MB OPI PSRAM (80 MHz), I²C with automatic stuck-bus recovery, `PCF85063ATL` RTC, `SHTC3` (`ID=0x0887`), `Battery`, `JD79660AA` 4-color e-Paper (`~20.6 s` Standard / `~17.6 s` Fast Dynamic / `~11.1 s` Fast 120 Hz, async coalescing worker, auto-diff `R83H (PTL)` partial windowing with Hi-Z border, `RTC_DATA_ATTR` hash skip, hardware `mirror()` & `set_border()`), dual-core PIE SIMD offline `sanoTTS` speech over `ES8311` + `NS4150B` (interruptible async playback, warm menu codec, quiet hours 20:30–07:00), debounced single-button `lvly::EpdMenu`, DPP QR Wi-Fi provisioning + multi-server SNTP, HTTP NetworkLogger, USB-aware automatic light sleep, and deep sleep.
- **Immediate next steps:**
  1. Register Home Assistant MQTT sensor entities (temperature, humidity, battery) on `cardie_device` if periodic/on-demand telemetry is desired.
- **Deferred future modules:**
  - `halpp::Es8311` microphone ADC uplift (`MIC2` → `I2S_ASDOUT=GPIO 16`; speaker DAC + `PA_EN` gating already work).
  - `halpp` 1-bit SDMMC `SdCard` driver (`GPIO 39/40/41`).
  - Optional `sdlmain/` desktop emulator & Storybook for rapid 4-color e-Paper UI iteration.
