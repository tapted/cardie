#include "menu.hpp"

#include <array>
#include <cstdio>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "card_ui.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/system/board_power.hpp"
#include "lvly/composite/epd_menu.h"
#include "lvly/screen.h"
#include "number_words.hpp"
#include "tts.hpp"
#include "wifi_ota.hpp"

static constexpr char TAG[] = "cardie::menu";

namespace cardie {
namespace {

constexpr uint32_t kPollMs = 25;
constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kIdleTimeoutMs = 60000;  // 60 s inactivity -> exit menu & sleep

struct MenuContext {
  lvly::EpdMenu* menu = nullptr;
  bool exited = false;
  bool needs_redraw = false;
  bool force_redraw = false;
  const char* speak_next = nullptr;
};

void wait_for_boot_release() {
  while (halpp::BoardPower::is_boot_button_pressed()) {
    vTaskDelay(pdMS_TO_TICKS(20) + 1);
  }
  vTaskDelay(pdMS_TO_TICKS(50) + 1);
}

void run_refresh_benchmark(const char* label, halpp::EpdRefreshMode mode, halpp::EpdPllRate pll,
                           bool use_ptl) {
  auto& epd = halpp::default_display();
  epd.wait_for_commit();
  epd.set_refresh_mode(mode);
  epd.set_pll_rate(pll);
  if (use_ptl) {
    epd.set_partial_window(0, 30, 200, 148);
  } else {
    epd.clear_partial_window();
  }

  ESP_LOGI(TAG, "Benchmarking %s...", label);
  cardie::speak_blocking(label).log_error(TAG, "speak benchmark label");

  epd.commit(mode, /*force=*/true).log_error(TAG, "benchmark commit failed");
  const uint32_t ms = epd.last_commit_duration_ms();
  const float secs = static_cast<float>(ms) / 1000.0f;
  ESP_LOGI(TAG, "Benchmark [%s] completed in %lu ms (%.1f s)", label,
           static_cast<unsigned long>(ms), static_cast<double>(secs));

  const std::string sec_words = cardie::decimal_to_words(secs);
  char msg[64];
  std::snprintf(msg, sizeof(msg), "%s seconds.", sec_words.c_str());
  cardie::speak_blocking(msg).log_error(TAG, "speak benchmark result");
}

void on_exit(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  state->exited = true;
}

void on_wifi_ota(void* /*ctx*/) {
  auto& epd = halpp::default_display();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.clear_partial_window();
  cardie::speak_blocking("Starting Wi-Fi.").log_error(TAG, "speak wifi");
  cardie::run_wifi_ota_mode();
}

void on_voice_memo(void* /*ctx*/) {
  ESP_LOGI(TAG, "Voice memo selected (stub)");
  cardie::speak_blocking("Voice memo coming soon.").log_error(TAG, "speak memo");
}

void on_bench_fast_dyn(void* /*ctx*/) {
  run_refresh_benchmark("Fast dynamic", halpp::EpdRefreshMode::Fast, halpp::EpdPllRate::Dynamic,
                        false);
}

void on_bench_fast_120(void* /*ctx*/) {
  run_refresh_benchmark("Fast one twenty hertz", halpp::EpdRefreshMode::Fast,
                        halpp::EpdPllRate::Hz120, false);
}

void on_bench_fast_ptl_120(void* /*ctx*/) {
  run_refresh_benchmark("Partial one twenty hertz", halpp::EpdRefreshMode::Fast,
                        halpp::EpdPllRate::Hz120, true);
}

void on_reset_display_mode(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  auto& epd = halpp::default_display();
  epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.clear_partial_window();
  state->force_redraw = true;
  state->needs_redraw = true;
  cardie::speak_blocking("Reset to standard.").log_error(TAG, "speak reset");
}

void on_power_off(void* /*ctx*/) {
  auto& epd = halpp::default_display();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.clear_partial_window();
  cardie::speak_blocking("Powering off.").log_error(TAG, "speak power off");
  cardie::render_status_card("Power Off", "Press PWR to wake.\nRTC remains active.", 0xDC1414);
  epd.set_refresh_mode(halpp::EpdRefreshMode::Fast);
  halpp::Display::instance().refresh_now();
  halpp::BoardPower::power_off();
}

}  // namespace

void run_menu_mode() {
  ESP_LOGI(TAG, "Entering single-button e-Paper menu");

  MenuContext state{};
  lvly::EpdMenu menu;
  state.menu = &menu;

  const std::array<lvly::EpdMenuItem, 4> display_test_items = {{
      {.label = "Fast Dynamic", .on_activate = &on_bench_fast_dyn, .ctx = &state},
      {.label = "Fast 120 Hz", .on_activate = &on_bench_fast_120, .ctx = &state},
      {.label = "PTL 120 Hz", .on_activate = &on_bench_fast_ptl_120, .ctx = &state},
      {.label = "Reset Mode", .on_activate = &on_reset_display_mode, .ctx = &state},
  }};

  const std::array<lvly::EpdMenuItem, 4> root_items = {{
      {.label = "Wi-Fi / OTA", .on_activate = &on_wifi_ota, .ctx = &state},
      {.label = "Voice Memo", .on_activate = &on_voice_memo, .ctx = &state},
      {.label = "Display Test", .submenu = display_test_items},
      {.label = "Power Off", .on_activate = &on_power_off, .ctx = &state},
  }};

  {
    halpp::Display::Guard lock;
    auto scr = lvly::Screen::active();
    lv_obj_clean(scr.get_lv_obj());
    lv_obj_set_scrollable(scr.get_lv_obj(), false);

    menu.emplace(scr, {
                          .bg_color = 0xFFFFFF,
                          .fg_color = 0x000000,
                          .title_font = &lv_font_montserrat_20,
                          .item_font = &lv_font_montserrat_20,
                          .hint_font = &lv_font_montserrat_12,
                          .header_height = 30,
                          .row_height = 28,
                          .circle_size = 13,
                          .circle_border = 2,
                          .gap = 1,
                      });
    menu.set_root("Menu", root_items, &on_exit, &state);
  }

  auto& epd = halpp::default_display();
  epd.set_refresh_mode(halpp::EpdRefreshMode::Fast);
  epd.refresh_async(halpp::EpdRefreshMode::Fast).log_error(TAG, "initial menu refresh_async");

  // Wait for the wake BOOT press to be released before reading menu input.
  wait_for_boot_release();
  cardie::speak_blocking("Menu. Exit.").log_error(TAG, "speak initial menu");

  int64_t last_activity_us = esp_timer_get_time();

  while (!state.exited) {
    if ((esp_timer_get_time() - last_activity_us) >=
        static_cast<int64_t>(kIdleTimeoutMs) * 1000LL) {
      ESP_LOGI(TAG, "Menu idle timeout; exiting");
      break;
    }

    if (!halpp::BoardPower::is_boot_button_pressed()) {
      vTaskDelay(pdMS_TO_TICKS(kPollMs) + 1);
      continue;
    }

    // Button pressed: measure hold duration for short press vs long press.
    halpp::BoardPower::set_status_led(true);
    const int64_t press_start_us = esp_timer_get_time();
    bool long_triggered = false;

    while (halpp::BoardPower::is_boot_button_pressed()) {
      const uint32_t held_ms =
          static_cast<uint32_t>((esp_timer_get_time() - press_start_us) / 1000LL);
      if (held_ms >= kLongPressMs) {
        long_triggered = true;
        // Brief LED off-pulse signals long-press accepted so the user can release.
        halpp::BoardPower::set_status_led(false);
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(kPollMs) + 1);
    }

    const uint32_t held_ms =
        static_cast<uint32_t>((esp_timer_get_time() - press_start_us) / 1000LL);
    halpp::BoardPower::set_status_led(false);

    if (long_triggered) {
      wait_for_boot_release();
      last_activity_us = esp_timer_get_time();

      lvly::EpdMenuActionResult res = lvly::EpdMenuActionResult::None;
      const char* new_label = "";
      const char* new_title = "";
      {
        halpp::Display::Guard lock;
        res = menu.activate();
        new_label = menu.current_label();
        new_title = menu.current_title();
      }

      if (res == lvly::EpdMenuActionResult::EnteredSubmenu ||
          res == lvly::EpdMenuActionResult::NavigatedBack) {
        epd.refresh_async(halpp::EpdRefreshMode::Fast).log_error(TAG, "submenu refresh_async");
        char phrase[64];
        std::snprintf(phrase, sizeof(phrase), "%s. %s.", new_title, new_label);
        cardie::speak_blocking(phrase).log_error(TAG, "speak submenu");
      } else if (state.needs_redraw) {
        epd.refresh_async(epd.refresh_mode(), state.force_redraw)
            .log_error(TAG, "action refresh_async");
        state.needs_redraw = false;
        state.force_redraw = false;
      }
    } else if (held_ms >= kDebounceMs) {
      last_activity_us = esp_timer_get_time();
      const char* selected_label = "";
      {
        halpp::Display::Guard lock;
        selected_label = menu.next();
      }
      ESP_LOGI(TAG, "Menu selection -> %s", selected_label);
      // Coalesced async redraw + immediate spoken feedback so rapid taps stay snappy.
      epd.refresh_async(halpp::EpdRefreshMode::Fast).log_error(TAG, "menu next refresh_async");
      cardie::speak_blocking(selected_label).log_error(TAG, "speak menu item");
    }
  }

  // Restore standard display settings before returning to the Sensor & Clock Card.
  halpp::BoardPower::set_status_led(false);
  epd.wait_for_commit();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.clear_partial_window();
  epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
}

}  // namespace cardie
