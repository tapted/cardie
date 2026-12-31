#include "menu.hpp"

#include <array>
#include <cstdio>
#include <cstring>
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
#include "settings/audio_menu.hpp"
#include "settings/display_menu.hpp"
#include "settings/menu_context.hpp"
#include "settings/network_menu.hpp"
#include "settings/settings.hpp"
#include "voice_memo.hpp"

static constexpr char TAG[] = "cardie::menu";

namespace cardie {
namespace {

constexpr uint32_t kPollMs = 20;
constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kRefreshDelayMs = 500;   // Wait after last button tap before e-Paper refresh
constexpr uint32_t kIdleTimeoutMs = 60000;  // 60 s inactivity -> exit menu & sleep

void wait_for_boot_release() {
  while (halpp::BoardPower::is_boot_button_pressed()) {
    vTaskDelay(pdMS_TO_TICKS(20) + 1);
  }
  vTaskDelay(pdMS_TO_TICKS(50) + 1);
}

// Formats a menu label for TTS: strips a trailing '*' active marker and appends ", active"
// so sanoTTS never reads "asterisk" aloud.
void format_spoken_label(const char* label, char* out, size_t out_size) {
  if (!label || !out || out_size == 0) return;
  const size_t len = std::strlen(label);
  if (len > 0 && label[len - 1] == '*') {
    const size_t base_len = (len - 1 < out_size - 1) ? (len - 1) : (out_size - 1);
    std::snprintf(out, out_size, "%.*s, active", static_cast<int>(base_len), label);
  } else {
    std::snprintf(out, out_size, "%s", label);
  }
}

void on_exit(void* ctx) {
  static_cast<MenuContext*>(ctx)->exited = true;
}

void run_voice_memo_flow(MenuContext& state) {
  cardie::run_voice_memo_mode(*state.speech);
  std::snprintf(state.return_phrase, sizeof(state.return_phrase), "Menu. Voice Memo.");
}

void on_voice_memo(void* ctx) {
  static_cast<MenuContext*>(ctx)->deferred_action = &run_voice_memo_flow;
}

void on_power_off(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  auto& epd = halpp::default_display();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  state->speak_blocking("Powering off.").log_error(TAG, "speak power off");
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
  halpp::SpeakerSpeechSink sink{speaker};
  halpp::SpeechHandle speech(sink);
  speech.set_keep_warm(true);
  state.menu = &menu;
  state.speech = &speech;
  state.volume_pct = settings::load_volume();
  state.tts_mode = settings::load_tts_mode();

  // Stack-allocated top-level descriptors (submenus live in flash as static constexpr).
  std::array<lvly::EpdMenuItem, 3> settings_items{};
  std::array<lvly::EpdMenuItem, 3> root_items{};

  auto rebuild_menu_tree = [&]() {
    settings_items = {{
        {.label = "Audio", .submenu = settings::audio_menu_items()},
        {.label = "Network", .submenu = settings::network_menu_items()},
        {.label = "Display", .submenu = settings::display_menu_items()},
    }};

    root_items = {{
        {.label = "Voice Memo", .on_activate = &on_voice_memo},
        {.label = "Settings", .submenu = settings_items},
        {.label = "Power Off", .on_activate = &on_power_off},
    }};
  };

  auto mount_menu_at = [&](std::span<const size_t> path, size_t select_index) {
    rebuild_menu_tree();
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
    for (size_t idx : path) {
      if (idx > 0 && idx < menu.item_count()) {
        menu.select(idx);
        (void)menu.activate();
      }
    }
    if (select_index > 0 && select_index < menu.item_count()) {
      menu.select(select_index);
    }
  };
  mount_menu_at({}, 0);

  auto& epd = halpp::default_display();
  auto configure_menu_epd = [&]() {
    epd.set_refresh_mode(halpp::EpdRefreshMode::Fast);
    epd.set_pll_rate(halpp::EpdPllRate::Hz120);
    epd.set_fast_temp_code(0x5D);
    epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  };
  configure_menu_epd();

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

  // Tracks the submenu selection path so full-screen deferred actions can remount cleanly.
  std::array<size_t, 6> nav_path{};
  size_t nav_depth = 0;

  // Wait for the wake BOOT press to be released before reading menu input.
  wait_for_boot_release();
  state.speak_async("Menu. Exit.").log_error(TAG, "speak initial menu");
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

    // Button pressed: measure hold duration for short press vs long press.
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
      // Ensure audio rail is free before invoking blocking actions (Wi-Fi, benchmarks, power off).
      speech.cancel_and_wait();
      last_activity_us = esp_timer_get_time();

      lvly::EpdMenuActionResult res = lvly::EpdMenuActionResult::None;
      size_t pre_sel = 0;
      char new_label[40] = {};
      char new_title[32] = {};
      {
        halpp::Display::Guard lock;
        pre_sel = menu.selected_index();
        res = menu.activate();
        std::snprintf(new_label, sizeof(new_label), "%s", menu.current_label());
        std::snprintf(new_title, sizeof(new_title), "%s", menu.current_title());
      }

      if (res == lvly::EpdMenuActionResult::EnteredSubmenu && nav_depth < nav_path.size()) {
        nav_path[nav_depth++] = pre_sel;
      } else if (res == lvly::EpdMenuActionResult::NavigatedBack && nav_depth > 0) {
        --nav_depth;
      }

      if (state.deferred_action) {
        auto action = state.deferred_action;
        state.deferred_action = nullptr;
        state.return_phrase[0] = '\0';
        epd.wait_for_commit();
        pending_refresh = false;

        action(state);

        configure_menu_epd();
        // Remount back to the exact submenu path (highlighting the activated item if at root).
        const size_t restore_sel = (nav_depth == 0) ? pre_sel : 0;
        mount_menu_at(std::span<const size_t>(nav_path.data(), nav_depth), restore_sel);
        if (state.return_phrase[0] != '\0') {
          state.speak_async(state.return_phrase).log_error(TAG, "speak return");
        }
        schedule_refresh(epd.refresh_mode());
        last_activity_us = esp_timer_get_time();
      } else if (res == lvly::EpdMenuActionResult::EnteredSubmenu ||
                 res == lvly::EpdMenuActionResult::NavigatedBack) {
        char spoken_label[48];
        format_spoken_label(new_label, spoken_label, sizeof(spoken_label));
        char phrase[88];
        std::snprintf(phrase, sizeof(phrase), "%s. %s.", new_title, spoken_label);
        state.speak_async(phrase).log_error(TAG, "speak submenu");
        schedule_refresh(epd.refresh_mode());
      } else if (state.needs_redraw) {
        schedule_refresh(epd.refresh_mode(), state.force_redraw);
        state.needs_redraw = false;
        state.force_redraw = false;
      } else if (pending_refresh && !state.exited) {
        // Preserve any pending selection highlight refresh from a tap right before long-press.
        refresh_due_us = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
      }
    } else if (held_ms >= kDebounceMs) {
      last_activity_us = esp_timer_get_time();
      char selected_label[40] = {};
      {
        halpp::Display::Guard lock;
        std::snprintf(selected_label, sizeof(selected_label), "%s", menu.next());
      }
      ESP_LOGI(TAG, "Menu selection -> %s", selected_label);
      // Interruptible spoken feedback now; defer e-Paper refresh until taps settle.
      char spoken_label[48];
      format_spoken_label(selected_label, spoken_label, sizeof(spoken_label));
      state.speak_async(spoken_label).log_error(TAG, "speak menu item");
      schedule_refresh(epd.refresh_mode());
    }
  }

  // Stop any in-flight announcement, power down the warm audio rail, and restore standard display
  // settings before returning to the Sensor & Clock Card.
  halpp::BoardPower::set_status_led(false);
  speech.release_audio();
  epd.wait_for_commit();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
}

}  // namespace cardie
