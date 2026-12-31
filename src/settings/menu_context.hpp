#pragma once

#include <cstdint>

#include "espbase/esp_result.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/config.hpp"
#include "lvly/composite/epd_menu.h"
#include "settings/settings.hpp"

namespace cardie {

// Session context owned by MenuController and passed via EpdMenu's root context pointer
// so all EpdMenuItem tables stay `constexpr` / `.rodata` in flash with zero global RAM buffers.
struct MenuContext {
  using SubmodeLauncher = void (*)(MenuContext& ctx);

  lvly::EpdMenu* menu = nullptr;
  halpp::SpeechHandle* speech = nullptr;
  uint8_t volume_pct = halpp::config::Audio::DEFAULT_VOLUME;
  settings::TtsMode tts_mode = settings::TtsMode::Daytime;
  bool exited = false;
  bool needs_redraw = false;
  bool force_redraw = false;

  // Set by an item callback to launch a full-screen submode (e.g., Voice Memo or Wi-Fi/OTA).
  // MenuController pauses its button ISR/timer, invokes `launch_submode(*this)` outside
  // Display::Guard, and remains suspended until the submode calls `finish_submode(...)`.
  SubmodeLauncher launch_submode = nullptr;
  void (*on_submode_done)(void* host, const char* return_phrase) = nullptr;
  void* host = nullptr;

  void finish_submode(const char* return_phrase = nullptr) const {
    if (on_submode_done) on_submode_done(host, return_phrase);
  }

  EspResult<> speak_async(const char* text) const {
    return speech ? halpp::speak_async(*speech, text, volume_pct) : EspResult<>(ESP_OK);
  }

  EspResult<> speak_blocking(const char* text) const {
    return speech ? speech->speak_blocking(text, volume_pct) : EspResult<>(ESP_OK);
  }
};

}  // namespace cardie
