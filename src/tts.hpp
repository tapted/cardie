#pragma once

#include <cstdint>
#include <ctime>

#include "espbase/esp_result.hpp"

namespace cardie {

// Returns true during quiet hours [20:30, 07:00) local RTC time.
// If rtc_valid is false (e.g. cold boot before NTP sync), returns false so testing works.
bool is_quiet_hours(const struct tm& rtc_time, bool rtc_valid);

// Powers up the audio rail (PA_EN -> ES8311 + NS4150B), synthesizes and streams the English
// utterance at 24 kHz mono via sanoTTS en_us_e12nano, then powers the audio rail back off.
EspResult<> speak_blocking(const char* text, uint8_t volume_pct = 75);

}  // namespace cardie
