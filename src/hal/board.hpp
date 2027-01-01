#pragma once

#include "halpp/boards/waveshare_epaper_154g_v2.hpp"

namespace halpp::board {

struct config : boards::WaveshareEpaper154gV2 {
  struct Audio : boards::WaveshareEpaper154gV2::Audio {
    // Match sanoTTS en_us_e12nano native sample rate (24 kHz mono, 16-bit).
    static constexpr uint32_t SAMPLE_RATE = 24000;
    static constexpr uint32_t MIC_SAMPLE_RATE = 24000;
    static constexpr uint8_t DEFAULT_VOLUME = 100;
  };
};

}  // namespace halpp::board
