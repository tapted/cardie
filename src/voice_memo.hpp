#pragma once

#include <cstddef>

#include "halpp/audio/tts.hpp"

namespace cardie {

// Runs the interactive Voice Memo submenu inside lvly::EpdMenu:
//   - "Back"        (returns to the root menu)
//   - "Record New"  (records up to 60 s via ES8311Mic -> GMF Opus/Ogg -> PSRAM; press BOOT to stop)
//   - "Memo N (Xs)" (plays back stored Ogg Opus snippet via GMF Ogg/Opus -> ES8311; BOOT to stop)
//
// Memos are stored in PSRAM for the current awake session and wiped on reboot / deep sleep.
// Caller's `speech` handle is used for spoken menu navigation cues and released before hardware
// mic capture or memo playback.
void run_voice_memo_mode(halpp::SpeechHandle& speech);

// Number of voice memos currently stored in PSRAM for this session.
size_t voice_memo_count();

}  // namespace cardie
