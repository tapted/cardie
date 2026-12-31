#pragma once

#include <cstdint>

#include "espbase/esp_result.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/config.hpp"
#include "lvly/composite/epd_menu.h"
#include "settings/settings.hpp"

namespace cardie {

// Stack-allocated context owned by run_menu_mode() and passed via EpdMenu's root context pointer
// so all EpdMenuItem tables can remain `static constexpr` in flash with zero global RAM buffers.
struct MenuContext {
  using DeferredAction = void (*)(MenuContext& ctx);

  lvly::EpdMenu* menu = nullptr;
  halpp::SpeechHandle* speech = nullptr;
  uint8_t volume_pct = halpp::config::Audio::DEFAULT_VOLUME;
  settings::TtsMode tts_mode = settings::TtsMode::Daytime;
  bool exited = false;
  bool needs_redraw = false;
  bool force_redraw = false;

  // Set by an item callback when the action takes over the full screen (e.g. Voice Memo or Wi-Fi)
  // and must run outside Display::Guard; menu.cpp invokes it, then remounts back to the same path.
  DeferredAction deferred_action = nullptr;
  char return_phrase[64] = {};

  EspResult<> speak_async(const char* text) const {
    return speech ? halpp::speak_async(*speech, text, volume_pct) : EspResult<>(ESP_OK);
  }

  EspResult<> speak_blocking(const char* text) const {
    return speech ? speech->speak_blocking(text, volume_pct) : EspResult<>(ESP_OK);
  }
};

}  // namespace cardie
