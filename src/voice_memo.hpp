#pragma once

#include <cstddef>

#include "halpp/audio/tts.hpp"

namespace cardie {

// Starts the event-driven Voice Memo submenu on `main_loop` (using MainLoopTask + DebouncedInput,
// with zero polling loops):
//   - "Back"        (returns to the root menu via `on_done(on_done_ctx)`)
//   - "Record New"  (records up to 60 s via ES8311Mic -> GMF Opus/Ogg -> PSRAM; BOOT to stop)
//   - "Memo N (Xs)" (plays back stored Ogg Opus snippet via GMF Ogg/Opus -> ES8311; BOOT to stop)
//
// Caller's `speech` handle is used for spoken menu navigation cues and released before hardware
// mic capture or memo playback.
void start_voice_memo_mode(halpp::SpeechHandle& speech, void (*on_done)(void*), void* on_done_ctx);

// Number of voice memos currently stored in PSRAM for this session.
size_t voice_memo_count();

}  // namespace cardie
