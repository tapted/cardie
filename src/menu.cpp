#include "menu.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <memory>
#include <optional>
#include <span>

#include "card_ui.hpp"
#include "espbase/main_loop.hpp"
#include "espbase/main_loop_task.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/config.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/gpio/debounced_input.hpp"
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

constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kRefreshDelayMs = 500;   // Wait after last button tap before e-Paper refresh
constexpr uint32_t kIdleTimeoutMs = 60000;  // 60 s inactivity -> exit menu & sleep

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

void on_exit_item(void* ctx) {
  static_cast<MenuContext*>(ctx)->exited = true;
}

void on_voice_memo_done(void* ctx) {
  static_cast<MenuContext*>(ctx)->finish_submode("Menu. Voice Memo.");
}

void launch_voice_memo(MenuContext& state) {
  cardie::start_voice_memo_mode(*state.speech, &on_voice_memo_done, &state);
}

void on_voice_memo(void* ctx) {
  static_cast<MenuContext*>(ctx)->launch_submode = &launch_voice_memo;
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

// Entire menu hierarchy lives in flash (.rodata) with zero RAM buffers.
constexpr std::array<lvly::EpdMenuItem, 3> kSettingsItems = {{
    {.label = "Audio", .submenu = settings::kAudioMenuItems},
    {.label = "Network", .submenu = settings::kNetworkMenuItems},
    {.label = "Display", .submenu = settings::kDisplayMenuItems},
}};

constexpr std::array<lvly::EpdMenuItem, 3> kRootItems = {{
    {.label = "Voice Memo", .on_activate = &on_voice_memo},
    {.label = "Settings", .submenu = kSettingsItems},
    {.label = "Power Off", .on_activate = &on_power_off},
}};

class MenuController {
 public:
  explicit MenuController(void (*on_exit_cb)())
      : sink_(speaker_), speech_(sink_), on_exit_cb_(on_exit_cb) {
    speech_.set_keep_warm(true);
    state_.menu = &menu_;
    state_.speech = &speech_;
    state_.volume_pct = settings::load_volume();
    state_.tts_mode = settings::load_tts_mode();
    state_.on_submode_done = &MenuController::on_submode_done_trampoline;
    state_.host = this;
  }

  void start() {
    mount_menu_at({}, 0);
    configure_menu_epd();
    last_activity_us_ = esp_timer_get_time();

    waiting_initial_release_ = halpp::BoardPower::is_boot_button_pressed();
    attach_boot_button();

    if (!waiting_initial_release_) {
      state_.speak_async("Menu. Exit.").log_error(TAG, "speak initial menu");
      schedule_refresh(halpp::default_display().refresh_mode());
    }

    task_.start({.name = "epd_menu"}, this, &MenuController::on_step, &MenuController::on_stop)
        .log_error(TAG, "MenuController task start failed");
  }

  void cleanup_before_destroy() {
    boot_btn_.reset();
    halpp::BoardPower::set_status_led(false);
    speech_.release_audio();
    auto& epd = halpp::default_display();
    epd.wait_for_commit();
    epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
    epd.set_fast_temp_code(0x5D);
    epd.set_partial_mode(halpp::EpdPartialMode::Auto);
    epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
  }

  void (*exit_callback() const)() { return on_exit_cb_; }

 private:
  static void configure_menu_epd() {
    auto& epd = halpp::default_display();
    epd.set_refresh_mode(halpp::EpdRefreshMode::Fast);
    epd.set_pll_rate(halpp::EpdPllRate::Hz120);
    epd.set_fast_temp_code(0x5D);
    epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  }

  void attach_boot_button() {
    boot_btn_.emplace(halpp::config::System::PIN_BOOT);
    boot_btn_
        ->begin({
            .debounce_ms = kDebounceMs,
            .intr_type = GPIO_INTR_ANYEDGE,
            .pull_mode = GPIO_PULLUP_ONLY,
            .on_changed = &MenuController::on_boot_changed_timer,
            .ctx = this,
        })
        .log_error(TAG, "DebouncedInput begin failed");
  }

  void mount_menu_at(std::span<const size_t> path, size_t select_index) {
    halpp::Display::Guard lock;
    auto scr = lvly::Screen::active();
    lv_obj_clean(scr.get_lv_obj());
    lv_obj_set_scrollable(scr.get_lv_obj(), false);

    menu_.emplace(scr, {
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
    menu_.set_root("Menu", kRootItems, &on_exit_item, &state_);
    for (size_t idx : path) {
      if (idx > 0 && idx < menu_.item_count()) {
        menu_.select(idx);
        (void)menu_.activate();
      }
    }
    if (select_index > 0 && select_index < menu_.item_count()) {
      menu_.select(select_index);
    }
  }

  void schedule_refresh(halpp::EpdRefreshMode mode, bool force = false) {
    pending_refresh_ = true;
    pending_refresh_mode_ = mode;
    pending_refresh_force_ = pending_refresh_force_ || force;
    refresh_due_us_ = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
  }

  void request_exit() {
    if (stopping_) return;
    stopping_ = true;
    boot_btn_.reset();
    task_.politely_request_stop();
  }

  void handle_short_press() {
    char selected_label[40] = {};
    {
      halpp::Display::Guard lock;
      std::snprintf(selected_label, sizeof(selected_label), "%s", menu_.next());
    }
    ESP_LOGI(TAG, "Menu selection -> %s", selected_label);
    char spoken_label[48];
    format_spoken_label(selected_label, spoken_label, sizeof(spoken_label));
    state_.speak_async(spoken_label).log_error(TAG, "speak menu item");
    schedule_refresh(halpp::default_display().refresh_mode());
  }

  void handle_long_press() {
    speech_.cancel_and_wait();

    lvly::EpdMenuActionResult res = lvly::EpdMenuActionResult::None;
    char new_label[40] = {};
    char new_title[32] = {};
    {
      halpp::Display::Guard lock;
      last_pre_sel_ = menu_.selected_index();
      res = menu_.activate();
      std::snprintf(new_label, sizeof(new_label), "%s", menu_.current_label());
      std::snprintf(new_title, sizeof(new_title), "%s", menu_.current_title());
    }

    if (res == lvly::EpdMenuActionResult::EnteredSubmenu && nav_depth_ < nav_path_.size()) {
      nav_path_[nav_depth_++] = last_pre_sel_;
    } else if (res == lvly::EpdMenuActionResult::NavigatedBack && nav_depth_ > 0) {
      --nav_depth_;
    }

    if (state_.exited) {
      request_exit();
      return;
    }

    if (state_.launch_submode) {
      auto launcher = state_.launch_submode;
      state_.launch_submode = nullptr;
      suspended_ = true;
      pending_refresh_ = false;
      press_active_ = false;
      long_triggered_ = false;
      boot_btn_.reset();
      halpp::default_display().wait_for_commit();
      launcher(state_);
      return;
    }

    auto& epd = halpp::default_display();
    if (res == lvly::EpdMenuActionResult::EnteredSubmenu ||
        res == lvly::EpdMenuActionResult::NavigatedBack) {
      char spoken_label[48];
      format_spoken_label(new_label, spoken_label, sizeof(spoken_label));
      char phrase[88];
      std::snprintf(phrase, sizeof(phrase), "%s. %s.", new_title, spoken_label);
      state_.speak_async(phrase).log_error(TAG, "speak submenu");
      schedule_refresh(epd.refresh_mode());
    } else if (state_.needs_redraw) {
      schedule_refresh(epd.refresh_mode(), state_.force_redraw);
      state_.needs_redraw = false;
      state_.force_redraw = false;
    } else if (pending_refresh_) {
      refresh_due_us_ = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
    }
  }

  void on_submode_done(const char* return_phrase) {
    if (stopping_) return;
    suspended_ = false;
    configure_menu_epd();
    const size_t restore_sel = (nav_depth_ == 0) ? last_pre_sel_ : 0;
    mount_menu_at(std::span<const size_t>(nav_path_.data(), nav_depth_), restore_sel);
    attach_boot_button();

    if (return_phrase && return_phrase[0] != '\0') {
      state_.speak_async(return_phrase).log_error(TAG, "speak return");
    }
    schedule_refresh(halpp::default_display().refresh_mode());
    last_activity_us_ = esp_timer_get_time();
    task_.notify();
  }

  void on_boot_edge(bool level) {
    if (stopping_ || suspended_) return;
    const int64_t now_us = esp_timer_get_time();

    if (level) {
      // Released (HIGH).
      if (waiting_initial_release_) {
        waiting_initial_release_ = false;
        last_activity_us_ = now_us;
        state_.speak_async("Menu. Exit.").log_error(TAG, "speak initial menu");
        schedule_refresh(halpp::default_display().refresh_mode());
        task_.notify();
        return;
      }
      if (!press_active_) return;
      press_active_ = false;
      halpp::BoardPower::set_status_led(false);
      last_activity_us_ = now_us;

      if (long_triggered_) {
        long_triggered_ = false;
        handle_long_press();
      } else {
        handle_short_press();
      }
      if (!stopping_ && !suspended_) {
        task_.notify();
      }
    } else {
      // Pressed (LOW).
      if (waiting_initial_release_) return;
      speech_.cancel();
      halpp::BoardPower::set_status_led(true);
      press_active_ = true;
      long_triggered_ = false;
      last_activity_us_ = now_us;
      long_press_due_us_ = now_us + static_cast<int64_t>(kLongPressMs) * 1000LL;
      task_.notify();
    }
  }

  static void on_submode_done_trampoline(void* host, const char* return_phrase) {
    if (host) static_cast<MenuController*>(host)->on_submode_done(return_phrase);
  }

  static void on_boot_changed_timer(bool level, void* ctx) {
    auto* self = static_cast<MenuController*>(ctx);
    if (!self) return;
    if (level) {
      main_loop.push<&MenuController::on_boot_released>(self);
    } else {
      main_loop.push<&MenuController::on_boot_pressed>(self);
    }
  }

  void on_boot_pressed() { on_boot_edge(false); }
  void on_boot_released() { on_boot_edge(true); }

  static std::optional<uint32_t> on_step(MainLoopTask<MenuController>& task) {
    auto* self = task.data();
    if (!self || self->stopping_) return std::nullopt;
    if (self->suspended_) return std::nullopt;

    const int64_t now_us = esp_timer_get_time();
    uint32_t next_delay_ms = kIdleTimeoutMs;

    auto update_delay = [&](int64_t due_us) {
      const int64_t rem_us = due_us - now_us;
      const uint32_t rem_ms = (rem_us <= 0) ? 1U : static_cast<uint32_t>((rem_us + 999LL) / 1000LL);
      next_delay_ms = std::min(next_delay_ms, rem_ms);
    };

    // 1. Long-press threshold notification (LED turns off to signal release).
    if (self->press_active_ && !self->long_triggered_) {
      if (now_us >= self->long_press_due_us_) {
        self->long_triggered_ = true;
        halpp::BoardPower::set_status_led(false);
      } else {
        update_delay(self->long_press_due_us_);
      }
    }

    // 2. Debounced async e-Paper refresh.
    if (self->pending_refresh_) {
      if (now_us >= self->refresh_due_us_) {
        self->pending_refresh_ = false;
        const bool force = self->pending_refresh_force_;
        self->pending_refresh_force_ = false;
        halpp::default_display()
            .refresh_async(self->pending_refresh_mode_, force)
            .log_error(TAG, "debounced menu refresh_async");
      } else {
        update_delay(self->refresh_due_us_);
      }
    }

    // 3. Inactivity timeout -> exit menu.
    const int64_t idle_due_us =
        self->last_activity_us_ + static_cast<int64_t>(kIdleTimeoutMs) * 1000LL;
    if (!self->press_active_ && now_us >= idle_due_us) {
      ESP_LOGI(TAG, "Menu idle timeout; exiting");
      self->stopping_ = true;
      self->boot_btn_.reset();
      return std::nullopt;
    }
    update_delay(idle_due_us);

    return next_delay_ms;
  }

  static void on_stop(MainLoopTask<MenuController>& task) {
    auto* self = task.data();
    // Ignore natural stop caused by suspending for a submode; only tear down on actual exit.
    if (self && self->stopping_) {
      main_loop.push_func(&finish_exit_on_main_loop, nullptr);
    }
  }

  static void finish_exit_on_main_loop(void*);

  halpp::Es8311 speaker_;
  halpp::SpeakerSpeechSink sink_;
  halpp::SpeechHandle speech_;
  lvly::EpdMenu menu_;
  MenuContext state_{};
  MainLoopTask<MenuController> task_;
  std::optional<halpp::gpio::DebouncedInput> boot_btn_;

  void (*on_exit_cb_)() = nullptr;
  std::array<size_t, 6> nav_path_{};
  size_t nav_depth_ = 0;
  size_t last_pre_sel_ = 0;

  bool waiting_initial_release_ = false;
  bool press_active_ = false;
  bool long_triggered_ = false;
  bool suspended_ = false;
  bool stopping_ = false;

  bool pending_refresh_ = false;
  halpp::EpdRefreshMode pending_refresh_mode_ = halpp::EpdRefreshMode::Fast;
  bool pending_refresh_force_ = false;

  int64_t last_activity_us_ = 0;
  int64_t long_press_due_us_ = 0;
  int64_t refresh_due_us_ = 0;
};

std::unique_ptr<MenuController> g_controller;

void MenuController::finish_exit_on_main_loop(void*) {
  if (!g_controller) return;
  auto on_exit = g_controller->exit_callback();
  g_controller->cleanup_before_destroy();
  // `task_` has stopped (inflight_count == 0), so destroying `g_controller` is immediate.
  g_controller.reset();
  if (on_exit) on_exit();
}

}  // namespace

void start_menu_mode(void (*on_exit)()) {
  ESP_LOGI(TAG, "Starting event-driven e-Paper menu on main_loop");
  g_controller = std::make_unique<MenuController>(on_exit);
  g_controller->start();
}

}  // namespace cardie
