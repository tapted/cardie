#include "menu.hpp"

#include <array>
#include <cstdio>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "card_ui.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/system/board_power.hpp"
#include "lvly/composite/epd_menu.h"
#include "lvly/screen.h"
#include "voice_memo.hpp"
#include "wifi_ota.hpp"

static constexpr char TAG[] = "cardie::menu";

namespace cardie {
namespace {

constexpr uint32_t kPollMs = 20;
constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kRefreshDelayMs = 500;   // Wait after last button tap before e-Paper refresh
constexpr uint32_t kIdleTimeoutMs = 60000;  // 60 s inactivity -> exit menu & sleep

struct MenuContext {
  lvly::EpdMenu* menu = nullptr;
  halpp::SpeechHandle* speech = nullptr;
  bool exited = false;
  bool enter_voice_memo = false;
  bool needs_redraw = false;
  bool force_redraw = false;
};

void wait_for_boot_release() {
  while (halpp::BoardPower::is_boot_button_pressed()) {
    vTaskDelay(pdMS_TO_TICKS(20) + 1);
  }
  vTaskDelay(pdMS_TO_TICKS(50) + 1);
}

void run_refresh_benchmark(MenuContext& state, const char* label, halpp::EpdRefreshMode mode,
                           halpp::EpdPllRate pll, uint8_t fast_temp_code, bool narrow_ptl) {
  auto& epd = halpp::default_display();
  epd.wait_for_commit();
  epd.set_refresh_mode(mode);
  epd.set_pll_rate(pll);
  epd.set_fast_temp_code(fast_temp_code);
  if (narrow_ptl) {
    // Narrow 16 px wide strip covering only the top two radio-circle indicators (x=8..23).
    epd.set_partial_window(8, 36, 16, 60);
  } else {
    epd.set_partial_mode(halpp::EpdPartialMode::Off);
  }

  ESP_LOGI(TAG, "Benchmarking %s...", label);
  state.speech->speak_blocking(label).log_error(TAG, "speak benchmark label");
  // Cut the audio rail during the ~17-20 s e-Paper refresh so light sleep can engage.
  state.speech->release_audio();

  epd.commit(mode, /*force=*/true).log_error(TAG, "benchmark commit failed");
  const uint32_t ms = epd.last_commit_duration_ms();
  const float secs = static_cast<float>(ms) / 1000.0f;
  ESP_LOGI(TAG, "Benchmark [%s] completed in %lu ms (%.1f s)", label,
           static_cast<unsigned long>(ms), static_cast<double>(secs));

  // Restore Auto-PTL after the benchmark so subsequent menu taps diff cleanly.
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);

  char msg[64];
  std::snprintf(msg, sizeof(msg), "%.1f seconds.", static_cast<double>(secs));
  state.speech->speak_blocking(msg).log_error(TAG, "speak benchmark result");
}

void on_exit(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  state->exited = true;
}

void on_wifi_ota(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  auto& epd = halpp::default_display();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  state->speech->speak_blocking("Starting Wi-Fi.").log_error(TAG, "speak wifi");
  state->speech->release_audio();
  cardie::run_wifi_ota_mode();
}

void on_voice_memo(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  state->enter_voice_memo = true;
}

void on_bench_std_120(void* ctx) {
  run_refresh_benchmark(*static_cast<MenuContext*>(ctx), "Standard one twenty hertz",
                        halpp::EpdRefreshMode::Standard, halpp::EpdPllRate::Hz120, 0x5D, false);
}

void on_bench_fast_7f(void* ctx) {
  run_refresh_benchmark(*static_cast<MenuContext*>(ctx), "Fast seven F",
                        halpp::EpdRefreshMode::Fast, halpp::EpdPllRate::Hz120, 0x7F, false);
}

void on_bench_ptl_gutter(void* ctx) {
  run_refresh_benchmark(*static_cast<MenuContext*>(ctx), "Partial gutter",
                        halpp::EpdRefreshMode::Fast, halpp::EpdPllRate::Hz120, 0x5D, true);
}

void on_reset_display_mode(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  auto& epd = halpp::default_display();
  epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  state->force_redraw = true;
  state->needs_redraw = true;
  state->speech->speak_blocking("Reset to standard.").log_error(TAG, "speak reset");
}

void on_power_off(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  auto& epd = halpp::default_display();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  state->speech->speak_blocking("Powering off.").log_error(TAG, "speak power off");
  state->speech->release_audio();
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
  halpp::Es8311 speaker;
  halpp::SpeechHandle speech(speaker);
  speech.set_keep_warm(true);
  state.menu = &menu;
  state.speech = &speech;

  const std::array<lvly::EpdMenuItem, 4> display_test_items = {{
      {.label = "Std 120 Hz", .on_activate = &on_bench_std_120, .ctx = &state},
      {.label = "Fast 0x7F", .on_activate = &on_bench_fast_7f, .ctx = &state},
      {.label = "PTL Gutter", .on_activate = &on_bench_ptl_gutter, .ctx = &state},
      {.label = "Reset Mode", .on_activate = &on_reset_display_mode, .ctx = &state},
  }};

  const std::array<lvly::EpdMenuItem, 4> root_items = {{
      {.label = "Wi-Fi / OTA", .on_activate = &on_wifi_ota, .ctx = &state},
      {.label = "Voice Memo", .on_activate = &on_voice_memo, .ctx = &state},
      {.label = "Display Test", .submenu = display_test_items},
      {.label = "Power Off", .on_activate = &on_power_off, .ctx = &state},
  }};

  auto mount_root_menu = [&](size_t select_index) {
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
    if (select_index > 0 && select_index < menu.item_count()) {
      menu.select(select_index);
    }
  };
  mount_root_menu(0);

  auto& epd = halpp::default_display();
  epd.set_refresh_mode(halpp::EpdRefreshMode::Fast);
  epd.set_pll_rate(halpp::EpdPllRate::Hz120);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);

  bool pending_refresh = false;
  halpp::EpdRefreshMode pending_refresh_mode = halpp::EpdRefreshMode::Fast;
  bool pending_refresh_force = false;
  int64_t refresh_due_us = 0;

  auto schedule_refresh = [&](halpp::EpdRefreshMode mode, bool force = false) {
    pending_refresh = true;
    pending_refresh_mode = mode;
    pending_refresh_force = pending_refresh_force || force;
    refresh_due_us = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
  };

  // Wait for the wake BOOT press to be released before reading
  // menu input.
  wait_for_boot_release();
  halpp::speak_async(speech, "Menu. Exit.").log_error(TAG, "speak initial menu");
  schedule_refresh(epd.refresh_mode());

  int64_t last_activity_us = esp_timer_get_time();

  while (!state.exited) {
    const int64_t now_us = esp_timer_get_time();
    if ((now_us - last_activity_us) >= static_cast<int64_t>(kIdleTimeoutMs) * 1000LL) {
      ESP_LOGI(TAG, "Menu idle timeout; exiting");
      break;
    }

    if (!halpp::BoardPower::is_boot_button_pressed()) {
      if (pending_refresh && now_us >= refresh_due_us) {
        pending_refresh = false;
        const bool force = pending_refresh_force;
        pending_refresh_force = false;
        epd.refresh_async(pending_refresh_mode, force)
            .log_error(TAG, "debounced menu refresh_async");
      }
      vTaskDelay(pdMS_TO_TICKS(kPollMs) + 1);
      continue;
    }

    // Button pressed: measure hold duration for short press vs
    // long press.
    halpp::BoardPower::set_status_led(true);
    const int64_t press_start_us = esp_timer_get_time();
    bool long_triggered = false;
    bool cancelled_speech = false;

    while (halpp::BoardPower::is_boot_button_pressed()) {
      const uint32_t held_ms =
          static_cast<uint32_t>((esp_timer_get_time() - press_start_us) / 1000LL);
      if (!cancelled_speech && held_ms >= kDebounceMs) {
        speech.cancel();
        cancelled_speech = true;
      }
      if (held_ms >= kLongPressMs) {
        long_triggered = true;
        // Brief LED off-pulse signals long-press accepted so the
        // user can release.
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
      // Ensure audio rail is free before invoking blocking actions
      // (Wi-Fi, benchmarks, power off).
      speech.cancel_and_wait();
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

      if (state.enter_voice_memo) {
        state.enter_voice_memo = false;
        epd.wait_for_commit();
        pending_refresh = false;
        cardie::run_voice_memo_mode(speech);
        // Restore root menu screen with "Voice Memo" (index 2) highlighted.
        mount_root_menu(2);
        halpp::speak_async(speech, "Menu. Voice Memo.").log_error(TAG, "speak return root");
        schedule_refresh(epd.refresh_mode());
        last_activity_us = esp_timer_get_time();
      } else if (res == lvly::EpdMenuActionResult::EnteredSubmenu ||
          res == lvly::EpdMenuActionResult::NavigatedBack) {
        char phrase[64];
        std::snprintf(phrase, sizeof(phrase), "%s. %s.", new_title, new_label);
        halpp::speak_async(speech, phrase).log_error(TAG, "speak submenu");
        schedule_refresh(epd.refresh_mode());
      } else if (state.needs_redraw) {
        schedule_refresh(epd.refresh_mode(), state.force_redraw);
        state.needs_redraw = false;
        state.force_redraw = false;
      } else if (pending_refresh && !state.exited) {
        // Preserve any pending selection highlight refresh from a
        // tap right before long-press.
        refresh_due_us = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
      }
    } else if (held_ms >= kDebounceMs) {
      last_activity_us = esp_timer_get_time();
      const char* selected_label = "";
      {
        halpp::Display::Guard lock;
        selected_label = menu.next();
      }
      ESP_LOGI(TAG, "Menu selection -> %s", selected_label);
      // Interruptible spoken feedback now; defer e-Paper refresh
      // until taps settle.
      halpp::speak_async(speech, selected_label).log_error(TAG, "speak menu item");
      schedule_refresh(epd.refresh_mode());
    }
  }

  // Stop any in-flight announcement, power down the warm audio
  // rail, and restore standard display settings before returning
  // to the Sensor & Clock Card.
  halpp::BoardPower::set_status_led(false);
  speech.release_audio();
  epd.wait_for_commit();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
}

}  // namespace cardie
