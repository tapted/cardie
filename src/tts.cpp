#include "tts.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "cardie_sanotts.hpp"
#include "espbase/pm_lock.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/system/board_power.hpp"

static constexpr char TAG[] = "cardie::tts";

namespace cardie {
namespace {

constexpr int kQuietStartMinutes = 20 * 60 + 30;  // 20:30 (8:30 PM)
constexpr int kQuietEndMinutes = 7 * 60;          // 07:00 (7:00 AM)
constexpr uint32_t kAsyncTaskStackBytes = 4096;

struct SinkCtx {
  halpp::Es8311* speaker = nullptr;
  const std::atomic<bool>* cancel_flag = nullptr;

  bool cancelled() const {
    return cancel_flag && cancel_flag->load(std::memory_order_acquire);
  }
};

int speaker_pcm_sink(const int16_t* samples, size_t count, void* user) {
  auto* ctx = static_cast<SinkCtx*>(user);
  if (!ctx || !ctx->speaker || !samples || count == 0) return 0;
  if (ctx->cancelled()) return 1;

  const size_t bytes = count * sizeof(int16_t);
  auto written = ctx->speaker->write(samples, bytes, ctx->cancel_flag ? 200 : 2000);
  if (!written) {
    written.strip().log_error(TAG, "speaker.write failed");
    return 1;
  }
  return ctx->cancelled() ? 1 : 0;
}

EspResult<> speak_impl(const char* text, uint8_t volume_pct,
                       const std::atomic<bool>* cancel_flag) {
  if (!text || !*text) return ESP_ERR_INVALID_ARG;
  auto cancelled = [&]() {
    return cancel_flag && cancel_flag->load(std::memory_order_acquire);
  };
  if (cancelled()) return ESP_ERR_NOT_FINISHED;

  // Keep CPU at max freq and disable light sleep while synthesizing & streaming I2S DMA.
  ScopedPmLock pm_cpu(PmLock::CpuFreqMax);
  ScopedPmLock pm_no_ls(PmLock::NoLightSleep);

  // Power up the audio island (Q6 AO3401 via PA_EN GPIO 42) and wait for ES8311 rail settle.
  halpp::BoardPower::set_audio_power(true);
  vTaskDelay(pdMS_TO_TICKS(25) + 1);

  struct AudioRailGuard {
    ~AudioRailGuard() { halpp::BoardPower::set_audio_power(false); }
  } rail_guard;

  if (cancelled()) return ESP_ERR_NOT_FINISHED;

  halpp::Es8311 speaker;
  if (EspError err = speaker.start_tx()) {
    return err.log(TAG, "ES8311 start_tx failed");
  }
  speaker.set_hardware_volume(volume_pct).log_error(TAG, "set_hardware_volume");

  ESP_LOGI(TAG, "Speaking: \"%s\" (vol=%u%%)", text, static_cast<unsigned>(volume_pct));
  SinkCtx ctx{.speaker = &speaker, .cancel_flag = cancel_flag};
  esp_err_t synth_err = cardie::sanotts::synthesize_blocking(text, &speaker_pcm_sink, &ctx);

  // Flush ~120 ms of trailing silence so I2S DMA plays the final syllable before muting PA_CTRL.
  if (synth_err == ESP_OK && !cancelled()) {
    std::array<int16_t, 512> silence{};
    for (int i = 0; i < 6 && !cancelled(); ++i) {
      (void)speaker.write(silence.data(), silence.size() * sizeof(int16_t), 200);
    }
  }

  speaker.end_tx(true).log_error(TAG, "ES8311 end_tx(powerdown) failed");
  return synth_err;
}

}  // namespace

bool is_quiet_hours(const struct tm& rtc_time, bool rtc_valid) {
  if (!rtc_valid) return false;
  const int mins = rtc_time.tm_hour * 60 + rtc_time.tm_min;
  return (mins >= kQuietStartMinutes) || (mins < kQuietEndMinutes);
}

bool SpeechHandle::is_running() const {
  return done_sem_ != nullptr && uxSemaphoreGetCount(done_sem_) == 0;
}

EspResult<> SpeechHandle::wait() {
  if (done_sem_) {
    xSemaphoreTake(done_sem_, portMAX_DELAY);
    vSemaphoreDelete(done_sem_);
    done_sem_ = nullptr;
  }
  return result_;
}

void SpeechHandle::worker_entry(void* arg) {
  auto* self = static_cast<SpeechHandle*>(arg);
  SemaphoreHandle_t sem = self->done_sem_;
  self->result_ = speak_impl(self->text_, self->volume_pct_, &self->cancel_requested_).error();
  xSemaphoreGive(sem);
  vTaskDelete(nullptr);
}

EspResult<> speak_blocking(const char* text, uint8_t volume_pct) {
  return speak_impl(text, volume_pct, nullptr);
}

EspResult<> speak_async(SpeechHandle& handle, const char* text, uint8_t volume_pct) {
  if (!text || !*text) return ESP_ERR_INVALID_ARG;

  handle.cancel_and_wait();

  handle.done_sem_ = xSemaphoreCreateBinary();
  if (!handle.done_sem_) return ESP_ERR_NO_MEM;

  const size_t len = std::min(std::strlen(text), sizeof(handle.text_) - 1);
  std::memcpy(handle.text_, text, len);
  handle.text_[len] = '\0';
  handle.volume_pct_ = volume_pct;
  handle.result_ = ESP_OK;
  handle.cancel_requested_.store(false, std::memory_order_release);

  BaseType_t ok = xTaskCreate(&SpeechHandle::worker_entry, "tts_async", kAsyncTaskStackBytes,
                              &handle, 3, nullptr);
  if (ok != pdPASS) {
    vSemaphoreDelete(handle.done_sem_);
    handle.done_sem_ = nullptr;
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

}  // namespace cardie
