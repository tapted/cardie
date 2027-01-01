#include "voice_memo.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <memory>
#include <optional>
#include <vector>

#include "espbase/heap_buffer.hpp"
#include "espbase/main_loop.hpp"
#include "espbase/main_loop_task.hpp"
#include "halpp/audio/audio_sink.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/audio/es8311_mic.hpp"
#include "halpp/audio/ogg_reader.hpp"
#include "halpp/audio/ogg_writer.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/config.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/gpio/debounced_input.hpp"
#include "halpp/system/board_power.hpp"
#include "lvly/composite/epd_menu.h"
#include "lvly/screen.h"
#include "memo_store.hpp"
#include "settings/settings.hpp"

static constexpr char TAG[] = "cardie::memo";

namespace cardie {
namespace {

constexpr uint32_t kMaxRecordMs = 60000;
constexpr int kOpusBitrateBps = 40000;
constexpr size_t kMaxOggBytes = 512 * 1024;
constexpr uint32_t kPsramCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

// 200x200 e-Paper fits 6 rows @ 22 px:
//   - Root Voice Memo: Back + Record New + up to 4 memo slots (or 3 newest + "Older...")
//   - Older submenu pages: Back + up to 5 memo slots (or 4 + "Older...")
constexpr size_t kRootMemoSlots = 4;
constexpr size_t kOlderPageSlots = 5;

constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kRefreshDelayMs = 500;
constexpr uint32_t kIdleTimeoutMs = 60000;
constexpr uint32_t kRecordBlinkMs = 250;

class VoiceMemoController {
 public:
  VoiceMemoController(halpp::SpeechHandle& speech, void (*on_done)(void*), void* on_done_ctx)
      : speech_(speech),
        on_done_(on_done),
        on_done_ctx_(on_done_ctx),
        volume_pct_(settings::load_volume()),
        writer_(mic_),
        play_sink_(speaker_),
        reader_(play_sink_) {}

  void start() {
    if (auto mount = memo_store::StorageMount::acquire()) {
      storage_mount_ = std::move(*mount);
      memos_ = memo_store::list_memos();
    } else {
      mount.strip().log_error(TAG, "StorageMount::acquire failed");
    }

    ESP_LOGI(TAG, "Entering Voice Memo submenu (%zu stored memos on LittleFS)", memos_.size());
    {
      halpp::Display::Guard lock;
      auto scr = lvly::Screen::active();
      lv_obj_clean(scr.get_lv_obj());
      lv_obj_set_scrollable(scr.get_lv_obj(), false);

      menu_.emplace(scr, {
                             .bg_color = 0xFFFFFF,
                             .fg_color = 0x000000,
                             .title_font = &lv_font_montserrat_20,
                             .item_font = &lv_font_montserrat_16,
                             .hint_font = &lv_font_montserrat_12,
                             .exit_label = "Back",
                             .header_height = 28,
                             .row_height = 22,
                             .circle_size = 11,
                             .circle_border = 2,
                             .gap = 1,
                         });
    }

    // Default to "Record New" (index 1) on entry so one hold starts recording right away.
    rebuild_menu(/*select_index=*/1);

    last_activity_us_ = esp_timer_get_time();
    boot_btn_.emplace(halpp::config::System::PIN_BOOT);
    boot_btn_
        ->begin({
            .debounce_ms = kDebounceMs,
            .intr_type = GPIO_INTR_ANYEDGE,
            .pull_mode = GPIO_PULLUP_ONLY,
            .on_changed = &VoiceMemoController::on_boot_changed_timer,
            .ctx = this,
        })
        .log_error(TAG, "DebouncedInput begin failed");

    halpp::speak_async(speech_, "Voice memo. Record new.", volume_pct_)
        .log_error(TAG, "speak memo entry");
    schedule_refresh();

    task_
        .start({.name = "voice_memo"}, this, &VoiceMemoController::on_step,
               &VoiceMemoController::on_stop)
        .log_error(TAG, "VoiceMemoController task start failed");
  }

  void cleanup_before_destroy() {
    boot_btn_.reset();
    if (writer_.is_running()) {
      writer_.request_stop();
      (void)writer_.wait();
    }
    if (reader_.is_running()) {
      reader_.request_stop();
      (void)reader_.wait();
    }
    rec_buf_.reset();
    storage_mount_.release();
    halpp::BoardPower::set_status_led(false);
    speech_.cancel_and_wait();
  }

  void (*done_cb() const)(void*) { return on_done_; }
  void* done_ctx() const { return on_done_ctx_; }

 private:
  enum class Mode : uint8_t { Menu = 0, Recording, Playing };
  enum class PendingAction : uint8_t { None = 0, Record, Play };

  struct OlderPage {
    std::array<lvly::EpdMenuItem, kOlderPageSlots> items{};
    size_t count = 0;
  };

  static void on_memo_back(void* ctx) { static_cast<VoiceMemoController*>(ctx)->request_exit(); }

  static void on_record_new(void* ctx) {
    static_cast<VoiceMemoController*>(ctx)->pending_action_ = PendingAction::Record;
  }

  static void on_play_memo(const lvly::EpdMenuItem& item, void* ctx) {
    auto* self = static_cast<VoiceMemoController*>(ctx);
    self->pending_action_ = PendingAction::Play;
    self->pending_play_index_ = static_cast<size_t>(item.tag);
  }

  void rebuild_menu(size_t select_index) {
    older_pages_.clear();
    size_t root_count = 0;
    root_items_[root_count++] = {.label = "Record New", .on_activate = &on_record_new};

    auto make_memo_item = [&](size_t idx) -> lvly::EpdMenuItem {
      return {
          .label = memos_[idx].label,
          .on_item_activate = &on_play_memo,
          .tag = static_cast<int32_t>(idx),
      };
    };

    if (memos_.size() <= kRootMemoSlots) {
      for (size_t i = 0; i < memos_.size(); ++i) {
        root_items_[root_count++] = make_memo_item(i);
      }
    } else {
      for (size_t i = 0; i < kRootMemoSlots - 1U; ++i) {
        root_items_[root_count++] = make_memo_item(i);
      }

      const size_t first_older = kRootMemoSlots - 1U;
      const size_t rem_total = memos_.size() - first_older;
      const size_t page_count = (rem_total <= kOlderPageSlots)
                                    ? 1U
                                    : (1U + (rem_total - kOlderPageSlots + (kOlderPageSlots - 2U)) /
                                                (kOlderPageSlots - 1U));
      older_pages_.resize(page_count);

      size_t offset = first_older;
      for (size_t p = 0; p < page_count; ++p) {
        auto& page = older_pages_[p];
        const size_t rem = memos_.size() - offset;
        if (rem <= kOlderPageSlots) {
          for (size_t j = 0; j < rem; ++j) {
            page.items[page.count++] = make_memo_item(offset + j);
          }
          offset += rem;
        } else {
          for (size_t j = 0; j < kOlderPageSlots - 1U; ++j) {
            page.items[page.count++] = make_memo_item(offset + j);
          }
          offset += (kOlderPageSlots - 1U);
          auto& next_page = older_pages_[p + 1U];
          const size_t next_rem = memos_.size() - offset;
          const size_t next_count = std::min(next_rem, kOlderPageSlots);
          page.items[page.count++] = {
              .label = "Older...",
              .submenu = std::span<const lvly::EpdMenuItem>(next_page.items.data(), next_count),
          };
        }
      }

      root_items_[root_count++] = {
          .label = "Older...",
          .submenu = std::span<const lvly::EpdMenuItem>(older_pages_[0].items.data(),
                                                        older_pages_[0].count),
      };
    }

    halpp::Display::Guard lock;
    menu_.set_root("Voice Memo", std::span<const lvly::EpdMenuItem>(root_items_.data(), root_count),
                   &on_memo_back, this);
    if (select_index > 0 && select_index < menu_.item_count()) {
      menu_.select(select_index);
    }
  }

  void schedule_refresh() {
    pending_refresh_ = true;
    refresh_due_us_ = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
  }

  void request_exit() {
    if (stopping_) return;
    stopping_ = true;
    boot_btn_.reset();
    task_.politely_request_stop();
  }

  void begin_recording() {
    pending_refresh_ = false;
    halpp::default_display().wait_for_commit();

    speech_.speak_blocking("Recording. Press button to stop.", volume_pct_)
        .log_error(TAG, "speak record prompt");
    speech_.release_audio();

    rec_led_on_ = true;
    halpp::BoardPower::set_status_led(true);

    halpp::OggWriterConfig cfg{
        .max_duration_ms = kMaxRecordMs,
        .bitrate_bps = kOpusBitrateBps,
        .on_complete = &VoiceMemoController::on_record_complete_trampoline,
        .ctx = this,
    };
    if (EspError err = writer_.start_to_buffer(rec_buf_, kMaxOggBytes, kPsramCaps, cfg)) {
      err.log(TAG, "OggWriter start_to_buffer failed");
      halpp::BoardPower::set_status_led(false);
      rec_buf_.reset();
      speech_.speak_blocking("Recording failed.", volume_pct_).log_error(TAG, "speak record fail");
      last_activity_us_ = esp_timer_get_time();
      task_.notify();
      return;
    }

    mode_ = Mode::Recording;
    task_.notify();
  }

  void on_record_complete(EspResult<halpp::OggWriteStats> res) {
    mode_ = Mode::Menu;
    halpp::BoardPower::set_status_led(false);

    if (res && res->stopped_by_user && halpp::BoardPower::is_boot_button_pressed()) {
      ignore_next_release_ = true;
    }

    if (!res || !storage_mount_) {
      if (!res) res.strip().log_error(TAG, "Recording failed");
      rec_buf_.reset();
      speech_.speak_blocking("Recording failed.", volume_pct_).log_error(TAG, "speak record fail");
    } else {
      ESP_LOGI(TAG, "Recorded %.2f s (%zu B PCM -> %zu B Ogg Opus, %.1fx compression)",
               static_cast<double>(res->duration_ms) / 1000.0, res->pcm_bytes, res->ogg_bytes,
               static_cast<double>(res->pcm_bytes) / static_cast<double>(res->ogg_bytes));

      auto saved = memo_store::save_memo({rec_buf_.data(), res->ogg_bytes}, res->duration_ms);
      rec_buf_.reset();

      if (!saved) {
        saved.strip().log_error(TAG, "memo_store::save_memo failed");
        speech_.speak_blocking("Save failed.", volume_pct_).log_error(TAG, "speak save fail");
      } else {
        char confirm[48];
        if (saved->duration_s <= 1) {
          std::snprintf(confirm, sizeof(confirm), "Saved. 1 second.");
        } else {
          std::snprintf(confirm, sizeof(confirm), "Saved. %u seconds.",
                        static_cast<unsigned>(saved->duration_s));
        }
        speech_.speak_blocking(confirm, volume_pct_).log_error(TAG, "speak saved");

        memos_ = memo_store::list_memos();
        rebuild_menu(/*select_index=*/2);
        schedule_refresh();
      }
    }

    last_activity_us_ = esp_timer_get_time();
    if (!stopping_) task_.notify();
  }

  void begin_playback(size_t memo_index) {
    if (memo_index >= memos_.size() || !storage_mount_) return;

    char path[64] = {};
    if (!memo_store::build_memo_path(memos_[memo_index].filename, path, sizeof(path))) return;

    speech_.release_audio();
    halpp::BoardPower::set_status_led(true);

    halpp::OggReaderConfig cfg{
        .volume_pct = volume_pct_,
        .on_complete = &VoiceMemoController::on_play_complete_trampoline,
        .ctx = this,
    };
    if (EspError err = reader_.start_from_path(path, cfg)) {
      err.log(TAG, "OggReader start_from_path failed");
      halpp::BoardPower::set_status_led(false);
      speech_.speak_blocking("Playback failed.", volume_pct_).log_error(TAG, "speak play fail");
      last_activity_us_ = esp_timer_get_time();
      task_.notify();
      return;
    }

    mode_ = Mode::Playing;
    task_.notify();
  }

  void on_play_complete(EspResult<halpp::OggReadStats> res) {
    mode_ = Mode::Menu;
    halpp::BoardPower::set_status_led(false);

    if (res && res->stopped_by_user && halpp::BoardPower::is_boot_button_pressed()) {
      ignore_next_release_ = true;
    }
    if (!res) {
      res.strip().log_error(TAG, "Playback failed");
      speech_.speak_blocking("Playback failed.", volume_pct_).log_error(TAG, "speak play fail");
    } else {
      ESP_LOGI(TAG, "Playback complete (stopped=%d, pcm=%zu B)", res->stopped_by_user,
               res->pcm_bytes_written);
    }

    last_activity_us_ = esp_timer_get_time();
    if (!stopping_) task_.notify();
  }

  void on_boot_edge(bool level) {
    if (stopping_) return;
    const int64_t now_us = esp_timer_get_time();

    if (mode_ == Mode::Recording) {
      if (!level && writer_.is_running() && !writer_.stop_requested()) {
        ESP_LOGI(TAG, "BOOT pressed; stopping recording");
        writer_.request_stop();
        halpp::BoardPower::set_status_led(false);
      }
      return;
    }

    if (mode_ == Mode::Playing) {
      if (!level && reader_.is_running() && !reader_.stop_requested()) {
        ESP_LOGI(TAG, "BOOT pressed; stopping playback");
        reader_.request_stop();
      }
      return;
    }

    // Menu mode
    if (level) {
      if (ignore_next_release_) {
        ignore_next_release_ = false;
        return;
      }
      if (!press_active_) return;
      press_active_ = false;
      halpp::BoardPower::set_status_led(false);
      last_activity_us_ = now_us;

      if (long_triggered_) {
        long_triggered_ = false;
        speech_.cancel_and_wait();
        pending_action_ = PendingAction::None;
        lvly::EpdMenuActionResult res = lvly::EpdMenuActionResult::None;
        char new_label[32] = {};
        char new_title[32] = {};
        {
          halpp::Display::Guard lock;
          res = menu_.activate();
          std::snprintf(new_label, sizeof(new_label), "%s", menu_.current_label());
          std::snprintf(new_title, sizeof(new_title), "%s", menu_.current_title());
        }
        if (pending_action_ == PendingAction::Record) {
          pending_action_ = PendingAction::None;
          begin_recording();
        } else if (pending_action_ == PendingAction::Play) {
          pending_action_ = PendingAction::None;
          begin_playback(pending_play_index_);
        } else if (res == lvly::EpdMenuActionResult::EnteredSubmenu ||
                   res == lvly::EpdMenuActionResult::NavigatedBack) {
          char phrase[72];
          std::snprintf(phrase, sizeof(phrase), "%s. %s.", new_title, new_label);
          halpp::speak_async(speech_, phrase, volume_pct_).log_error(TAG, "speak memo submenu");
          schedule_refresh();
        }
      } else {
        char selected_label[32] = {};
        {
          halpp::Display::Guard lock;
          std::snprintf(selected_label, sizeof(selected_label), "%s", menu_.next());
        }
        ESP_LOGI(TAG, "Voice memo selection -> %s", selected_label);
        halpp::speak_async(speech_, selected_label, volume_pct_).log_error(TAG, "speak memo item");
        schedule_refresh();
      }

      if (!stopping_ && mode_ == Mode::Menu) {
        task_.notify();
      }
    } else {
      speech_.cancel();
      halpp::BoardPower::set_status_led(true);
      press_active_ = true;
      long_triggered_ = false;
      last_activity_us_ = now_us;
      long_press_due_us_ = now_us + static_cast<int64_t>(kLongPressMs) * 1000LL;
      task_.notify();
    }
  }

  static void on_record_complete_trampoline(EspResult<halpp::OggWriteStats> res, void* ctx) {
    if (ctx) static_cast<VoiceMemoController*>(ctx)->on_record_complete(res);
  }

  static void on_play_complete_trampoline(EspResult<halpp::OggReadStats> res, void* ctx) {
    if (ctx) static_cast<VoiceMemoController*>(ctx)->on_play_complete(res);
  }

  static void on_boot_changed_timer(bool level, void* ctx) {
    auto* self = static_cast<VoiceMemoController*>(ctx);
    if (!self) return;
    if (level) {
      main_loop.push<&VoiceMemoController::on_boot_released>(self);
    } else {
      main_loop.push<&VoiceMemoController::on_boot_pressed>(self);
    }
  }

  void on_boot_pressed() { on_boot_edge(false); }
  void on_boot_released() { on_boot_edge(true); }

  static std::optional<uint32_t> on_step(MainLoopTask<VoiceMemoController>& task) {
    auto* self = task.data();
    if (!self || self->stopping_) return std::nullopt;

    if (self->mode_ == Mode::Recording) {
      if (self->writer_.is_running() && !self->writer_.stop_requested()) {
        self->rec_led_on_ = !self->rec_led_on_;
        halpp::BoardPower::set_status_led(self->rec_led_on_);
        return kRecordBlinkMs;
      }
      return std::nullopt;
    }

    if (self->mode_ == Mode::Playing) {
      return std::nullopt;
    }

    const int64_t now_us = esp_timer_get_time();
    uint32_t next_delay_ms = kIdleTimeoutMs;

    auto update_delay = [&](int64_t due_us) {
      const int64_t rem_us = due_us - now_us;
      const uint32_t rem_ms = (rem_us <= 0) ? 1U : static_cast<uint32_t>((rem_us + 999LL) / 1000LL);
      next_delay_ms = std::min(next_delay_ms, rem_ms);
    };

    if (self->press_active_ && !self->long_triggered_) {
      if (now_us >= self->long_press_due_us_) {
        self->long_triggered_ = true;
        halpp::BoardPower::set_status_led(false);
      } else {
        update_delay(self->long_press_due_us_);
      }
    }

    if (self->pending_refresh_) {
      if (now_us >= self->refresh_due_us_) {
        self->pending_refresh_ = false;
        auto& epd = halpp::default_display();
        epd.refresh_async(epd.refresh_mode(), /*force=*/false)
            .log_error(TAG, "debounced memo menu refresh_async");
      } else {
        update_delay(self->refresh_due_us_);
      }
    }

    const int64_t idle_due_us =
        self->last_activity_us_ + static_cast<int64_t>(kIdleTimeoutMs) * 1000LL;
    if (!self->press_active_ && now_us >= idle_due_us) {
      ESP_LOGI(TAG, "Voice memo submenu idle timeout; returning to root menu");
      self->stopping_ = true;
      self->boot_btn_.reset();
      return std::nullopt;
    }
    update_delay(idle_due_us);

    return next_delay_ms;
  }

  static void on_stop(MainLoopTask<VoiceMemoController>& task) {
    auto* self = task.data();
    if (self && self->stopping_) {
      main_loop.push_func(&finish_exit_on_main_loop, nullptr);
    }
  }

  static void finish_exit_on_main_loop(void*);

  halpp::SpeechHandle& speech_;
  void (*on_done_)(void*) = nullptr;
  void* on_done_ctx_ = nullptr;
  uint8_t volume_pct_ = halpp::config::Audio::DEFAULT_VOLUME;

  memo_store::StorageMount storage_mount_;
  std::vector<memo_store::MemoEntry> memos_;
  lvly::EpdMenu menu_;
  std::array<lvly::EpdMenuItem, 1 + kRootMemoSlots> root_items_{};
  std::vector<OlderPage> older_pages_;
  MainLoopTask<VoiceMemoController> task_;
  std::optional<halpp::gpio::DebouncedInput> boot_btn_;

  halpp::Es8311Mic mic_;
  halpp::OggWriter writer_;
  HeapBuffer<uint8_t> rec_buf_;

  halpp::Es8311 speaker_;
  halpp::SpeakerAudioSink play_sink_;
  halpp::OggReader reader_;

  Mode mode_ = Mode::Menu;
  PendingAction pending_action_ = PendingAction::None;
  size_t pending_play_index_ = 0;

  bool stopping_ = false;
  bool press_active_ = false;
  bool long_triggered_ = false;
  bool ignore_next_release_ = false;
  bool pending_refresh_ = false;
  bool rec_led_on_ = false;

  int64_t last_activity_us_ = 0;
  int64_t long_press_due_us_ = 0;
  int64_t refresh_due_us_ = 0;
};

std::unique_ptr<VoiceMemoController> g_memo_controller;

void VoiceMemoController::finish_exit_on_main_loop(void*) {
  if (!g_memo_controller) return;
  auto on_done = g_memo_controller->done_cb();
  void* on_done_ctx = g_memo_controller->done_ctx();
  g_memo_controller->cleanup_before_destroy();
  g_memo_controller.reset();
  if (on_done) on_done(on_done_ctx);
}

}  // namespace

void start_voice_memo_mode(halpp::SpeechHandle& speech, void (*on_done)(void*), void* on_done_ctx) {
  g_memo_controller = std::make_unique<VoiceMemoController>(speech, on_done, on_done_ctx);
  g_memo_controller->start();
}

}  // namespace cardie
