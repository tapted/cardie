#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "espbase/esp_result.hpp"
#include "halpp/audio/es8311.hpp"

namespace cardie {

// Returns true during quiet hours [20:30, 07:00) local RTC time.
// If rtc_valid is false (e.g. cold boot before NTP sync), returns false so testing works.
bool is_quiet_hours(const struct tm& rtc_time, bool rtc_valid);

// Constinit-able handle owning the state of an interruptible async TTS utterance.
// Passing an already-running handle to speak_async() cancels and joins the previous utterance
// before starting the new one. When keep_warm is enabled, the PA_EN rail and ES8311 codec stay
// powered between utterances to avoid the ~120 ms codec startup delay on interactive menus.
// Destroying the handle cancels any running utterance and powers the audio rail off.
class SpeechHandle {
 public:
  constexpr SpeechHandle() = default;
  ~SpeechHandle() { release_audio(); }

  SpeechHandle(const SpeechHandle&) = delete;
  SpeechHandle& operator=(const SpeechHandle&) = delete;

  // Keeps PA_EN and ES8311 powered on between utterances on this handle. Disabling powers off
  // any warm audio session once idle.
  void set_keep_warm(bool enable);

  // Non-blocking cancellation request for any utterance running on this handle.
  void cancel() { cancel_requested_.store(true, std::memory_order_release); }

  // Blocks until any running utterance on this handle completes (or finishes aborting).
  EspResult<> wait();

  // Cancels any running utterance on this handle and waits for it to stop.
  void cancel_and_wait() {
    cancel();
    (void)wait();
  }

  // Cancels any running utterance and powers down ES8311 + PA_EN if held warm.
  void release_audio();

  // Speaks synchronously on this handle, reusing the warm codec if enabled (and keeping it warm
  // afterward when keep_warm is true).
  EspResult<> speak_blocking(const char* text, uint8_t volume_pct = 75);

  bool is_running() const;

 private:
  friend EspResult<> speak_async(SpeechHandle& handle, const char* text, uint8_t volume_pct);
  static void worker_entry(void* arg);

  EspResult<> speak_on_handle(const char* text, uint8_t volume_pct,
                              const std::atomic<bool>* cancel_flag);
  EspResult<> ensure_audio_ready(uint8_t volume_pct, const std::atomic<bool>* cancel_flag);
  void teardown_audio();

  halpp::Es8311 speaker_{};
  bool keep_warm_ = false;
  bool audio_powered_ = false;
  uint8_t last_volume_pct_ = 0;

  std::atomic<bool> cancel_requested_{false};
  SemaphoreHandle_t done_sem_ = nullptr;
  esp_err_t result_ = ESP_OK;
  uint8_t volume_pct_ = 75;
  char text_[96] = {};
};

// Powers up the audio rail (PA_EN -> ES8311 + NS4150B), synthesizes and streams the English
// utterance at 24 kHz mono via sanoTTS en_us_e12nano, then powers the audio rail back off.
EspResult<> speak_blocking(const char* text, uint8_t volume_pct = 75);

// Starts speaking the utterance asynchronously on `handle`. If `handle` already has an utterance
// running, it is cancelled and joined before starting the new utterance.
EspResult<> speak_async(SpeechHandle& handle, const char* text, uint8_t volume_pct = 75);

}  // namespace cardie
