#pragma once

#include <cstdint>

#include "espbase/esp_result.hpp"
#include "espbase/nvs_store.hpp"
#include "halpp/config.hpp"

namespace cardie::settings {

enum class TtsMode : uint8_t {
  Daytime = 0,
  Always = 1,
  Never = 2,
};

using TtsModeSetting = NvsValue<"cardie", "tts_mode", TtsMode, TtsMode::Daytime>;
using VolumeSetting = NvsValue<"cardie", "volume", uint8_t, halpp::config::Audio::DEFAULT_VOLUME>;

inline TtsMode load_tts_mode() {
  const TtsMode mode = TtsModeSetting::load();
  switch (mode) {
    case TtsMode::Daytime:
    case TtsMode::Always:
    case TtsMode::Never:
      return mode;
  }
  return TtsMode::Daytime;
}

inline EspResult<void> save_tts_mode(TtsMode mode) {
  return TtsModeSetting::save(mode);
}

inline uint8_t load_volume() {
  const uint8_t vol = VolumeSetting::load();
  return (vol > 100) ? halpp::config::Audio::DEFAULT_VOLUME : vol;
}

inline EspResult<void> save_volume(uint8_t volume_pct) {
  const uint8_t clamped = (volume_pct > 100) ? 100 : volume_pct;
  return VolumeSetting::save(clamped);
}

inline const char* tts_mode_name(TtsMode mode) {
  switch (mode) {
    case TtsMode::Daytime:
      return "Daytime";
    case TtsMode::Always:
      return "Always";
    case TtsMode::Never:
      return "Never";
  }
  return "Daytime";
}

}  // namespace cardie::settings
