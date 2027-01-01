#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <driver/usb_serial_jtag.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "card_ui.hpp"
#include "espbase/boot/delayed_pm_enable.hpp"
#include "espbase/main_loop.hpp"
#include "espbase/nvs_store.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/battery/battery.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/i2c/i2c_master.hpp"
#include "halpp/rtc/pcf85063.hpp"
#include "halpp/sensors/shtc3.hpp"
#include "halpp/system/board_power.hpp"
#include "menu.hpp"
#include "settings/settings.hpp"
#include "wifi_ota.hpp"

static constexpr char TAG[] = "cardie";
static constexpr uint32_t kSleepIntervalSec = 300;  // 5-minute periodic RTC wake
static constexpr uint32_t kPwrLongPressMs = 1800;   // Hold PWR ~1.8 s to hard power off

// Persists across ESP32 deep sleep (reset on cold boot / hard power-off).
static RTC_DATA_ATTR uint32_t s_wake_count = 0;

namespace {

halpp::WakeSource g_wake_source = halpp::WakeSource::ColdBoot;

constexpr int kQuietStartMinutes = 20 * 60 + 30;  // 20:30 (8:30 PM)
constexpr int kQuietEndMinutes = 7 * 60;          // 07:00 (7:00 AM)

bool is_quiet_hours(const struct tm& rtc_time, bool rtc_valid) {
  if (!rtc_valid) return false;
  const int mins = rtc_time.tm_hour * 60 + rtc_time.tm_min;
  return (mins >= kQuietStartMinutes) || (mins < kQuietEndMinutes);
}

bool check_pwr_long_press() {
  if (!halpp::BoardPower::is_pwr_button_pressed()) return false;
  uint32_t held_ms = 0;
  while (halpp::BoardPower::is_pwr_button_pressed() && held_ms < kPwrLongPressMs) {
    vTaskDelay(pdMS_TO_TICKS(50));
    held_ms += 50;
  }
  return held_ms >= kPwrLongPressMs;
}

[[noreturn]] void run_sensor_card_and_sleep(halpp::WakeSource wake) {
  // Normal offline Sensor & Clock Card cycle: sample sensors -> commit e-Paper -> deep sleep.
  cardie::CardData data;
  data.wake_count = s_wake_count;
  data.wake_source = wake;

  if (halpp::Pcf85063A::has_default_instance()) {
    if (halpp::Pcf85063A::default_instance().read_datetime(&data.rtc_time)) {
      data.rtc_valid = true;
      ESP_LOGI(TAG, "RTC: %04d-%02d-%02d %02d:%02d:%02d", data.rtc_time.tm_year + 1900,
               data.rtc_time.tm_mon + 1, data.rtc_time.tm_mday, data.rtc_time.tm_hour,
               data.rtc_time.tm_min, data.rtc_time.tm_sec);
    }
  }

  if (halpp::sensors::Shtc3::has_default_instance()) {
    if (auto reading = halpp::sensors::Shtc3::default_instance().read()) {
      data.temp_c = reading->temperature_c;
      data.humidity_pct = reading->humidity_pct;
      ESP_LOGI(TAG, "SHTC3: %.2f C, %.1f %%RH", reading->temperature_c, reading->humidity_pct);
    }
  }

  if (halpp::Battery::has_default_instance()) {
    if (auto volts = halpp::Battery::default_instance().read_voltage()) {
      data.battery_v = *volts;
      data.battery_pct = halpp::Battery::voltage_to_level(*volts);
      ESP_LOGI(TAG, "Battery: %.2f V (%u%%)", *volts, static_cast<unsigned>(*data.battery_pct));
    }
  }

  cardie::render_sensor_card(data);
  halpp::default_display().set_refresh_mode(halpp::EpdRefreshMode::Standard);
  halpp::default_display().refresh_async().log_error(TAG, "refresh_async failed");

  // Speak the temperature in parallel with the ~20 s e-Paper refresh according to the persisted
  // TTS mode and volume settings, then power down the audio rail so the remaining refresh wait
  // uses light sleep.
  if (data.temp_c.has_value()) {
    const auto tts_mode = cardie::settings::load_tts_mode();
    const uint8_t volume_pct = cardie::settings::load_volume();
    bool should_speak = false;
    switch (tts_mode) {
      case cardie::settings::TtsMode::Always:
        should_speak = true;
        break;
      case cardie::settings::TtsMode::Daytime:
        should_speak = (wake == halpp::WakeSource::PwrButton) ||
                       !is_quiet_hours(data.rtc_time, data.rtc_valid);
        break;
      case cardie::settings::TtsMode::Never:
        should_speak = false;
        break;
    }

    if (!should_speak) {
      ESP_LOGI(TAG, "TTS skipped (mode=%s)", cardie::settings::tts_mode_name(tts_mode));
    } else {
      char phrase[64];
      std::snprintf(phrase, sizeof(phrase), "The temperature is %.1f degrees.", *data.temp_c);
      halpp::Es8311 speaker;
      halpp::speak_blocking(speaker, phrase, volume_pct).log_error(TAG, "speak_blocking failed");
    }
  }

  halpp::default_display().wait_for_commit();

  // Schedule next RTC alarm and enter deep sleep (holding BAT_Control HIGH for RTC_INT wake).
  if (halpp::Pcf85063A::has_default_instance()) {
    if (EspError err =
            halpp::Pcf85063A::default_instance().set_alarm_in_seconds(kSleepIntervalSec)) {
      err.log(TAG, "Failed to arm PCF85063A alarm; falling back to ESP32 timer wakeup");
      halpp::BoardPower::enter_deep_sleep({
          .timer_wakeup_us = static_cast<uint64_t>(kSleepIntervalSec) * 1000000ULL,
      });
    }
  }

  halpp::BoardPower::enter_deep_sleep();
}

void on_menu_exit() { run_sensor_card_and_sleep(g_wake_source); }

}  // namespace

extern "C" void app_main(void) {
  // 1. Latch VBAT MOSFET immediately so battery-powered boots stay energized.
  halpp::BoardPower::latch_vbat();

  const halpp::WakeSource wake = halpp::BoardPower::wakeup_source();
  ++s_wake_count;

  // On cold boots (including esptool flash resets), explicitly cut switched peripheral rails
  // (EPD3V3_EN and PA_EN) and release any gpio_hold_en() left active if the previous session
  // was interrupted mid-refresh or mid-audio. Power-cycling ES8311 and JD79660AA prevents a
  // wedged codec from holding I2C SDA LOW or a mid-waveform EPD from timing out BUSY_N.
  if (wake == halpp::WakeSource::ColdBoot) {
    halpp::BoardPower::set_epd_power(false);
    halpp::BoardPower::set_audio_power(false);
    vTaskDelay(pdMS_TO_TICKS(50) + 1);
  }

  // Enable DFS + automatic light sleep so the ~17-20 s e-Paper refresh wait runs at ~1 mA on
  // battery. CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=y holds ESP_PM_NO_LIGHT_SLEEP whenever a USB
  // host is sending SOFs, and a 1 s boot window ensures Windows finishes USB re-enumeration after
  // any deep-sleep wake before light sleep can engage.
  delayed_pm_enable({
      .boot_window_ms = 1000,
      .pin_boot = halpp::config::System::PIN_BOOT,
      .disable_sleep_on_gpio0_press = false,
      .light_sleep_enable = true,
      .max_freq_mhz = 240,
  });

  ESP_LOGI(TAG, "Cardie boot #%lu (wake=%s, usb=%s)", static_cast<unsigned long>(s_wake_count),
           halpp::wake_source_name(wake), usb_serial_jtag_is_connected() ? "yes" : "no");

  // 2. Initialize NVS and low-power peripherals (I2C, RTC, SHTC3, Battery ADC, e-Paper + LVGL).
  NvsStore::init_flash().log_error(TAG, "NvsStore::init_flash failed");
  (void)I2CMaster::instance();
  if (EspError err = halpp::Pcf85063A::init_default()) {
    err.log(TAG, "PCF85063A init failed");
  } else {
    halpp::Pcf85063A::default_instance().clear_alarm_flag().log_error(TAG, "clear_alarm_flag");
  }
  if (EspError err = halpp::sensors::Shtc3::init_default()) {
    err.log(TAG, "SHTC3 init failed");
  }
  if (EspError err = halpp::Battery::init_default()) {
    err.log(TAG, "Battery init failed");
  }
  if (EspError err = halpp::Display::init_default()) {
    err.log(TAG, "Display init failed");
  } else if (EspError lv_err = halpp::Display::instance().init_lvgl()) {
    lv_err.log(TAG, "LVGL init failed");
  }

  // 3. Long-press PWR -> render Powered Off badge and cut VBAT latch (~0 uA).
  if (wake == halpp::WakeSource::PwrButton && check_pwr_long_press()) {
    ESP_LOGI(TAG, "PWR long-press detected; powering off");
    cardie::render_status_card("Power Off", "Press PWR to wake.\nRTC remains active.", 0xDC1414);
    halpp::default_display().set_refresh_mode(halpp::EpdRefreshMode::Fast);
    halpp::Display::instance().refresh_now();
    halpp::BoardPower::power_off();
  }

  // 4. BOOT button wake (or BOOT held on cold boot) -> run event-driven menu on main_loop.
  g_wake_source = wake;
  if (wake == halpp::WakeSource::BootButton || halpp::BoardPower::is_boot_button_pressed()) {
    cardie::start_menu_mode(&on_menu_exit);
    main_loop.run_forever();
  }

  // 5. Normal offline Sensor & Clock Card cycle: sample sensors -> commit e-Paper -> deep sleep.
  run_sensor_card_and_sleep(wake);
}
