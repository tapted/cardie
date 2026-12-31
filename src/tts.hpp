#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "espbase/esp_result.hpp"

namespace cardie {

// Returns true during quiet hours [20:30, 07:00) local RTC time.
// If rtc_valid is false (e.g. cold boot before NTP sync), returns false so testing works.
bool is_quiet_hours(const struct tm& rtc_time, bool rtc_valid);

// Constinit-able handle owning the state of an interruptible async TTS utterance.
// Passing an already-running handle to speak_async() cancels and joins the previous utterance
// before starting the new one. Destroying the handle cancels and waits for clean audio teardown.
class SpeechHandle {
 public:
  constexpr SpeechHandle() = default;
  ~SpeechHandle() { cancel_and_wait(); }

  SpeechHandle(const SpeechHandle&) = delete;
  SpeechHandle& operator=(const SpeechHandle&) = delete;

  // Non-blocking cancellation request for any utterance running on this handle.
  void cancel() { cancel_requested_.store(true, std::memory_order_release); }

  // Blocks until any running utterance on this handle completes (or finishes aborting).
  EspResult<> wait();

  // Cancels any running utterance on this handle and waits for audio teardown.
  void cancel_and_wait() {
    cancel();
    (void)wait();
  }

  bool is_running() const;

 private:
  friend EspResult<> speak_async(SpeechHandle& handle, const char* text, uint8_t volume_pct);
  static void worker_entry(void* arg);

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
