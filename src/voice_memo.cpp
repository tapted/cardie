#include "voice_memo.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <vector>

#include "decoder/esp_audio_dec_default.h"
#include "encoder/esp_audio_enc_default.h"
#include "encoder/impl/esp_opus_enc.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_gmf_audio_dec.h"
#include "esp_gmf_audio_enc.h"
#include "esp_gmf_audio_muxer.h"
#include "esp_gmf_element.h"
#include "esp_gmf_pipeline.h"
#include "esp_gmf_pool.h"
#include "esp_gmf_port.h"
#include "esp_gmf_rate_cvt.h"
#include "esp_gmf_task.h"
#include "esp_muxer.h"
#include "espbase/esp_result.hpp"
#include "espbase/heap_buffer.hpp"
#include "espbase/pm_lock.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/audio/es8311_mic.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/config.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/system/board_power.hpp"
#include "impl/ogg_muxer.h"
#include "lvly/composite/epd_menu.h"
#include "lvly/screen.h"
#include "settings/settings.hpp"

static constexpr char TAG[] = "cardie::memo";

namespace cardie {
namespace {

constexpr uint32_t kSampleRate = halpp::config::Audio::SAMPLE_RATE;  // 24000 Hz mono 16-bit
constexpr uint32_t kBytesPerSecond = kSampleRate * sizeof(int16_t);
constexpr uint32_t kMaxRecordSeconds = 60;
constexpr size_t kMaxRecordPcmBytes = static_cast<size_t>(kBytesPerSecond) * kMaxRecordSeconds;

// Valid Opus bitrate range at 24 kHz in esp_opus_enc is [40000, 384000] bps.
// At 40 kbps VBR, 60 s of Ogg Opus uses ~300 KiB of PSRAM.
constexpr int kOpusBitrateBps = 40000;
constexpr size_t kInitialOggReserveBytes = 32 * 1024;
constexpr size_t kMaxOggBytes = 512 * 1024;

// Prebuilt libopus inside esp_audio_codec uses stack alloca; give the GMF task generous headroom.
constexpr int kGmfTaskStackBytes = 40 * 1024;
constexpr int kGmfTaskPrio = 5;
constexpr uint32_t kAudioRailSettleMs = 15;

// Menu fits cleanly on 200x200 e-Paper: Back + Record New + up to 4 stored memos (6 rows @ 22 px).
constexpr size_t kMaxStoredMemos = 4;

constexpr uint32_t kPollMs = 20;
constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kRefreshDelayMs = 500;
constexpr uint32_t kIdleTimeoutMs = 60000;
constexpr uint32_t kPsramCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

struct VoiceMemo {
  uint32_t id = 0;
  uint32_t duration_ms = 0;
  HeapBuffer<uint8_t> ogg_data;
  size_t ogg_size = 0;
  char label[28] = {};
};

std::vector<VoiceMemo> g_memos;
uint32_t g_next_memo_id = 1;

void wait_for_boot_release() {
  while (halpp::BoardPower::is_boot_button_pressed()) {
    vTaskDelay(pdMS_TO_TICKS(20) + 1);
  }
  vTaskDelay(pdMS_TO_TICKS(50) + 1);
}

EspResult<> ensure_gmf_codecs_registered() {
  static bool registered = false;
  if (registered) return ESP_OK;

  if (esp_audio_err_t err = esp_audio_enc_register_default(); err != ESP_AUDIO_ERR_OK) {
    ESP_LOGE(TAG, "esp_audio_enc_register_default failed: %d", static_cast<int>(err));
    return ESP_FAIL;
  }
  if (esp_audio_err_t err = esp_audio_dec_register_default(); err != ESP_AUDIO_ERR_OK) {
    ESP_LOGE(TAG, "esp_audio_dec_register_default failed: %d", static_cast<int>(err));
    return ESP_FAIL;
  }
  if (esp_audio_err_t err = esp_audio_simple_dec_register_default(); err != ESP_AUDIO_ERR_OK) {
    ESP_LOGE(TAG, "esp_audio_simple_dec_register_default failed: %d", static_cast<int>(err));
    return ESP_FAIL;
  }
  if (esp_muxer_err_t err = ogg_muxer_register(); err != ESP_MUXER_ERR_OK) {
    ESP_LOGE(TAG, "ogg_muxer_register failed: %d", static_cast<int>(err));
    return ESP_FAIL;
  }

  registered = true;
  return ESP_OK;
}

struct PipelineWaitState {
  SemaphoreHandle_t done_sem = nullptr;
  std::atomic<bool> failed{false};
};

esp_gmf_err_t pipeline_event_cb(esp_gmf_event_pkt_t* event, void* ctx) {
  if (!event || !ctx) return ESP_GMF_ERR_OK;
  auto* wait = static_cast<PipelineWaitState*>(ctx);
  if (event->type == ESP_GMF_EVT_TYPE_CHANGE_STATE) {
    const auto st = static_cast<esp_gmf_event_state_t>(event->sub);
    if (st == ESP_GMF_EVENT_STATE_ERROR) {
      ESP_LOGE(TAG, "GMF pipeline error event");
      wait->failed.store(true, std::memory_order_release);
      if (wait->done_sem) xSemaphoreGive(wait->done_sem);
    } else if (st == ESP_GMF_EVENT_STATE_FINISHED || st == ESP_GMF_EVENT_STATE_STOPPED) {
      if (wait->done_sem) xSemaphoreGive(wait->done_sem);
    }
  }
  return ESP_GMF_ERR_OK;
}

// ============================================================================
// GMF Record Pipeline: Es8311Mic -> aud_enc (OPUS) -> aud_muxer (OGG) -> PSRAM
// ============================================================================

struct RecordIoCtx {
  halpp::Es8311Mic* mic = nullptr;
  HeapBuffer<uint8_t>* out_ogg = nullptr;
  size_t ogg_len = 0;
  std::atomic<bool> stop_requested{false};
  std::atomic<size_t> pcm_bytes_read{0};
  std::atomic<bool> oom_error{false};
};

esp_gmf_err_io_t record_in_acquire(void* handle, esp_gmf_payload_t* load, uint32_t wanted_size,
                                   int /*wait_ticks*/) {
  auto* ctx = static_cast<RecordIoCtx*>(handle);
  if (!ctx || !ctx->mic || !load || !load->buf) return ESP_GMF_IO_FAIL;

  const size_t already = ctx->pcm_bytes_read.load(std::memory_order_relaxed);
  if (ctx->stop_requested.load(std::memory_order_acquire) || already >= kMaxRecordPcmBytes) {
    load->valid_size = 0;
    load->is_done = true;
    return ESP_GMF_IO_OK;
  }

  const size_t remaining = kMaxRecordPcmBytes - already;
  const size_t target = std::min<size_t>(wanted_size, remaining);
  size_t filled = 0;

  while (filled < target) {
    if (ctx->stop_requested.load(std::memory_order_acquire)) {
      break;
    }
    auto res = ctx->mic->read(load->buf + filled, target - filled, /*timeout_ms=*/60);
    if (!res) {
      ESP_LOGE(TAG, "Mic read error: %s", esp_err_to_name(res.error()));
      return ESP_GMF_IO_FAIL;
    }
    filled += *res;
  }

  const size_t total = already + filled;
  ctx->pcm_bytes_read.store(total, std::memory_order_release);

  // If stop was requested before we captured a complete Opus frame, emit an empty EOS frame now.
  // Never combine valid_size > 0 with is_done = true: esp_gmf_audio_muxer only flushes and closes
  // the Ogg muxer reliably on an explicit {valid_size = 0, is_done = true} EOS handoff (if the
  // last packet didn't cross an Ogg page boundary, a combined frame leaves muxer waiting for
  // another input after aud_enc has already exited).
  if (filled < target && ctx->stop_requested.load(std::memory_order_acquire)) {
    load->valid_size = 0;
    load->is_done = true;
    return ESP_GMF_IO_OK;
  }

  load->valid_size = static_cast<int>(filled);
  load->is_done = false;
  return ESP_GMF_IO_OK;
}

esp_gmf_err_io_t noop_port_acquire(void* /*handle*/, esp_gmf_payload_t* /*load*/,
                                   uint32_t /*wanted_size*/, int /*wait_ticks*/) {
  return ESP_GMF_IO_OK;
}

esp_gmf_err_io_t noop_port_release(void* /*handle*/, esp_gmf_payload_t* /*load*/,
                                   int /*wait_ticks*/) {
  return ESP_GMF_IO_OK;
}

esp_gmf_err_io_t record_out_release(void* handle, esp_gmf_payload_t* load, int /*wait_ticks*/) {
  auto* ctx = static_cast<RecordIoCtx*>(handle);
  if (!ctx || !ctx->out_ogg || !load) return ESP_GMF_IO_FAIL;
  if (load->valid_size > 0 && load->buf) {
    const size_t chunk = static_cast<size_t>(load->valid_size);
    const size_t needed = ctx->ogg_len + chunk;
    if (needed > kMaxOggBytes) {
      ESP_LOGE(TAG, "PSRAM Ogg buffer limit exceeded at %zu bytes", ctx->ogg_len);
      ctx->oom_error.store(true, std::memory_order_release);
      ctx->stop_requested.store(true, std::memory_order_release);
      return ESP_GMF_IO_FAIL;
    }
    if (needed > ctx->out_ogg->size()) {
      size_t new_cap = ctx->out_ogg->empty() ? kInitialOggReserveBytes : ctx->out_ogg->size();
      while (new_cap < needed) {
        new_cap = std::min(new_cap * 2, kMaxOggBytes);
      }
      if (!ctx->out_ogg->reallocate(new_cap, kPsramCaps)) {
        ESP_LOGE(TAG, "PSRAM Ogg realloc failed at %zu bytes", new_cap);
        ctx->oom_error.store(true, std::memory_order_release);
        ctx->stop_requested.store(true, std::memory_order_release);
        return ESP_GMF_IO_FAIL;
      }
    }
    std::memcpy(ctx->out_ogg->data() + ctx->ogg_len, load->buf, chunk);
    ctx->ogg_len = needed;
  }
  return ESP_GMF_IO_OK;
}

EspResult<VoiceMemo> record_voice_memo() {
  if (EspError err = ensure_gmf_codecs_registered()) return err;

  VoiceMemo memo{};
  if (!memo.ogg_data.allocate(kInitialOggReserveBytes, kPsramCaps)) {
    ESP_LOGE(TAG, "Failed to reserve %zu B PSRAM for recording", kInitialOggReserveBytes);
    return ESP_ERR_NO_MEM;
  }

  ScopedPmLock pm_cpu(PmLock::CpuFreqMax);
  ScopedPmLock pm_ls(PmLock::NoLightSleep);

  // Power up the audio island (ES8311 + MIC2). NS4150B amp PA_CTRL stays LOW during RX-only.
  halpp::BoardPower::set_audio_power(true);
  vTaskDelay(pdMS_TO_TICKS(kAudioRailSettleMs));

  halpp::Es8311Mic mic;
  if (EspError err = mic.start_rx()) {
    halpp::BoardPower::set_audio_power(false);
    return err.log(TAG, "Es8311Mic start_rx failed");
  }

  esp_gmf_pool_handle_t pool = nullptr;
  esp_gmf_pipeline_handle_t pipe = nullptr;
  esp_gmf_task_handle_t task = nullptr;
  PipelineWaitState wait{};
  wait.done_sem = xSemaphoreCreateBinary();
  RecordIoCtx io_ctx{.mic = &mic, .out_ogg = &memo.ogg_data};

  auto cleanup = [&]() {
    if (pipe) {
      esp_gmf_pipeline_stop(pipe);
      esp_gmf_pipeline_destroy(pipe);
      pipe = nullptr;
    }
    if (task) {
      esp_gmf_task_deinit(task);
      task = nullptr;
    }
    if (pool) {
      esp_gmf_pool_deinit(pool);
      pool = nullptr;
    }
    if (wait.done_sem) {
      vSemaphoreDelete(wait.done_sem);
      wait.done_sem = nullptr;
    }
    mic.end_rx(/*powerdown=*/true).log_error(TAG, "mic end_rx");
    halpp::BoardPower::set_audio_power(false);
    halpp::BoardPower::set_status_led(false);
  };

  if (!wait.done_sem) {
    cleanup();
    return ESP_ERR_NO_MEM;
  }

  if (esp_gmf_pool_init(&pool) != ESP_GMF_ERR_OK) {
    cleanup();
    return ESP_ERR_NO_MEM;
  }

  esp_opus_enc_config_t opus_cfg = {
      .sample_rate = static_cast<int>(kSampleRate),
      .channel = 1,
      .bits_per_sample = 16,
      .bitrate = kOpusBitrateBps,
      .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS,
      .application_mode = ESP_OPUS_ENC_APPLICATION_VOIP,
      .complexity = 1,
      .enable_fec = false,
      .enable_dtx = false,
      .enable_vbr = true,
  };
  esp_audio_enc_config_t enc_cfg = {
      .type = ESP_AUDIO_TYPE_OPUS,
      .cfg = &opus_cfg,
      .cfg_sz = sizeof(opus_cfg),
  };
  esp_gmf_element_handle_t enc_proto = nullptr;
  if (esp_gmf_audio_enc_init(&enc_cfg, &enc_proto) != ESP_GMF_ERR_OK ||
      esp_gmf_pool_register_element(pool, enc_proto, nullptr) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to register GMF aud_enc");
    cleanup();
    return ESP_FAIL;
  }

  esp_gmf_audio_muxer_cfg_t mux_cfg = {
      .muxer_type = ESP_MUXER_TYPE_OGG,
      .codec = ESP_MUXER_ADEC_OPUS,
      .output_type = ESP_GMF_AUDIO_MUXER_OUTPUT_STREAMING,
      .slice_duration = 0,
      .url_pattern = nullptr,
      .url_ctx = nullptr,
      .get_codec_spec_info_cb = nullptr,
      .get_codec_spec_info_ctx = nullptr,
  };
  esp_gmf_element_handle_t mux_proto = nullptr;
  if (esp_gmf_audio_muxer_init(&mux_cfg, &mux_proto) != ESP_GMF_ERR_OK ||
      esp_gmf_pool_register_element(pool, mux_proto, nullptr) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to register GMF aud_muxer");
    cleanup();
    return ESP_FAIL;
  }

  const char* elements[] = {"aud_enc", "aud_muxer"};
  if (esp_gmf_pool_new_pipeline(pool, nullptr, elements, 2, nullptr, &pipe) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to create record GMF pipeline");
    cleanup();
    return ESP_FAIL;
  }

  esp_gmf_element_handle_t head_el = nullptr;
  esp_gmf_element_handle_t tail_el = nullptr;
  esp_gmf_pipeline_get_el_by_name(pipe, "aud_enc", &head_el);
  esp_gmf_pipeline_get_el_by_name(pipe, "aud_muxer", &tail_el);
  if (!head_el || !tail_el) {
    cleanup();
    return ESP_FAIL;
  }

  auto* in_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_IN_BYTE(
      reinterpret_cast<void*>(&record_in_acquire), reinterpret_cast<void*>(&noop_port_release),
      nullptr, &io_ctx, 960, ESP_GMF_MAX_DELAY));
  auto* out_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_OUT_BYTE(
      reinterpret_cast<void*>(&noop_port_acquire), reinterpret_cast<void*>(&record_out_release),
      nullptr, &io_ctx, 1024, ESP_GMF_MAX_DELAY));
  if (!in_port || !out_port ||
      esp_gmf_element_register_in_port(head_el, in_port) != ESP_GMF_ERR_OK ||
      esp_gmf_element_register_out_port(tail_el, out_port) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to register record ports");
    cleanup();
    return ESP_FAIL;
  }

  esp_gmf_task_cfg_t task_cfg = DEFAULT_ESP_GMF_TASK_CONFIG();
  task_cfg.thread.stack = kGmfTaskStackBytes;
  task_cfg.thread.prio = kGmfTaskPrio;
  task_cfg.thread.core = 0;
  task_cfg.thread.stack_in_ext = false;
  task_cfg.name = "gmf_rec";
  if (esp_gmf_task_init(&task_cfg, &task) != ESP_GMF_ERR_OK ||
      esp_gmf_pipeline_bind_task(pipe, task) != ESP_GMF_ERR_OK ||
      esp_gmf_pipeline_set_event(pipe, &pipeline_event_cb, &wait) != ESP_GMF_ERR_OK ||
      esp_gmf_pipeline_loading_jobs(pipe) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to initialize GMF record task/pipeline");
    cleanup();
    return ESP_FAIL;
  }

  esp_gmf_info_sound_t snd_info = {
      .format_id = ESP_AUDIO_TYPE_OPUS,
      .sample_rates = static_cast<int>(kSampleRate),
      .bitrate = kOpusBitrateBps,
      .channels = 1,
      .bits = 16,
  };
  esp_gmf_pipeline_report_info(pipe, ESP_GMF_INFO_SOUND, &snd_info, sizeof(snd_info));

  ESP_LOGI(TAG, "Starting voice memo recording (max %lu s, 24 kHz mono Ogg Opus @ %d bps)...",
           static_cast<unsigned long>(kMaxRecordSeconds), kOpusBitrateBps);
  if (esp_gmf_pipeline_run(pipe) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "esp_gmf_pipeline_run failed");
    cleanup();
    return ESP_FAIL;
  }

  // Blink green LED at 2 Hz while recording; stop early on a debounced BOOT button press.
  bool finished = false;
  bool led_on = true;
  halpp::BoardPower::set_status_led(true);
  int64_t last_blink_us = esp_timer_get_time();
  int64_t press_start_us = 0;
  bool pressed_stop = false;

  while (!finished) {
    if (xSemaphoreTake(wait.done_sem, pdMS_TO_TICKS(kPollMs)) == pdTRUE) {
      finished = true;
      break;
    }

    const int64_t now_us = esp_timer_get_time();
    if ((now_us - last_blink_us) >= 250000LL) {
      led_on = !led_on;
      halpp::BoardPower::set_status_led(led_on);
      last_blink_us = now_us;
    }

    if (!io_ctx.stop_requested.load(std::memory_order_acquire)) {
      if (halpp::BoardPower::is_boot_button_pressed()) {
        if (press_start_us == 0) {
          press_start_us = now_us;
        } else if ((now_us - press_start_us) >= static_cast<int64_t>(kDebounceMs) * 1000LL) {
          ESP_LOGI(TAG, "BOOT pressed; stopping recording");
          io_ctx.stop_requested.store(true, std::memory_order_release);
          pressed_stop = true;
          halpp::BoardPower::set_status_led(false);
        }
      } else {
        press_start_us = 0;
      }
    }
  }

  const bool failed = wait.failed.load(std::memory_order_acquire) ||
                      io_ctx.oom_error.load(std::memory_order_acquire);
  const size_t pcm_bytes = io_ctx.pcm_bytes_read.load(std::memory_order_acquire);

  cleanup();

  if (pressed_stop) {
    wait_for_boot_release();
  }

  if (failed || io_ctx.ogg_len == 0 || pcm_bytes == 0) {
    ESP_LOGE(TAG, "Recording failed (failed=%d, pcm=%zu B, ogg=%zu B)", failed, pcm_bytes,
             io_ctx.ogg_len);
    return ESP_FAIL;
  }

  // Trim HeapBuffer to exact recorded Ogg byte length to free unused PSRAM capacity.
  (void)memo.ogg_data.reallocate(io_ctx.ogg_len, kPsramCaps);
  memo.ogg_size = io_ctx.ogg_len;
  memo.duration_ms = static_cast<uint32_t>((static_cast<uint64_t>(pcm_bytes) * 1000ULL) /
                                           static_cast<uint64_t>(kBytesPerSecond));
  ESP_LOGI(TAG, "Recorded %.2f s (%zu B PCM -> %zu B Ogg Opus in PSRAM, %.1fx compression)",
           static_cast<double>(memo.duration_ms) / 1000.0, pcm_bytes, memo.ogg_size,
           static_cast<double>(pcm_bytes) / static_cast<double>(memo.ogg_size));

  return memo;
}

// ============================================================================
// GMF Playback Pipeline: PSRAM OGG -> aud_dec (OGG/Opus) -> aud_rate_cvt -> Es8311
// ============================================================================

struct PlaybackIoCtx {
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t offset = 0;
  halpp::Es8311* speaker = nullptr;
  std::atomic<bool> stop_requested{false};
  std::atomic<size_t> pcm_bytes_written{0};
};

esp_gmf_err_io_t play_in_acquire(void* handle, esp_gmf_payload_t* load, uint32_t wanted_size,
                                 int /*wait_ticks*/) {
  auto* ctx = static_cast<PlaybackIoCtx*>(handle);
  if (!ctx || !load || !load->buf) return ESP_GMF_IO_FAIL;

  if (ctx->stop_requested.load(std::memory_order_acquire) || ctx->offset >= ctx->size) {
    load->valid_size = 0;
    load->is_done = true;
    return ESP_GMF_IO_OK;
  }

  const size_t chunk = std::min<size_t>(wanted_size, ctx->size - ctx->offset);
  std::memcpy(load->buf, ctx->data + ctx->offset, chunk);
  ctx->offset += chunk;
  load->valid_size = static_cast<int>(chunk);
  load->is_done = (ctx->offset >= ctx->size);
  return ESP_GMF_IO_OK;
}

esp_gmf_err_io_t play_out_release(void* handle, esp_gmf_payload_t* load, int /*wait_ticks*/) {
  auto* ctx = static_cast<PlaybackIoCtx*>(handle);
  if (!ctx || !ctx->speaker || !load) return ESP_GMF_IO_FAIL;

  if (ctx->stop_requested.load(std::memory_order_acquire)) {
    return ESP_GMF_IO_OK;
  }
  if (load->valid_size > 0 && load->buf) {
    auto res = ctx->speaker->write(load->buf, static_cast<size_t>(load->valid_size),
                                   /*timeout_ms=*/500);
    if (!res) {
      ESP_LOGE(TAG, "Speaker write error: %s", esp_err_to_name(res.error()));
      return ESP_GMF_IO_FAIL;
    }
    ctx->pcm_bytes_written.fetch_add(*res, std::memory_order_relaxed);
  }
  return ESP_GMF_IO_OK;
}

EspResult<> play_voice_memo(const VoiceMemo& memo) {
  if (memo.ogg_data.empty() || memo.ogg_size == 0) return ESP_ERR_INVALID_ARG;
  if (EspError err = ensure_gmf_codecs_registered()) return err;

  ScopedPmLock pm_cpu(PmLock::CpuFreqMax);
  ScopedPmLock pm_ls(PmLock::NoLightSleep);

  halpp::BoardPower::set_audio_power(true);
  vTaskDelay(pdMS_TO_TICKS(kAudioRailSettleMs));

  halpp::Es8311 speaker;
  if (EspError err = speaker.start_tx()) {
    halpp::BoardPower::set_audio_power(false);
    return err.log(TAG, "Es8311 start_tx failed");
  }
  speaker.set_hardware_volume(settings::load_volume()).log_error(TAG, "set_hardware_volume");

  esp_gmf_pool_handle_t pool = nullptr;
  esp_gmf_pipeline_handle_t pipe = nullptr;
  esp_gmf_task_handle_t task = nullptr;
  PipelineWaitState wait{};
  wait.done_sem = xSemaphoreCreateBinary();
  PlaybackIoCtx io_ctx{
      .data = memo.ogg_data.data(),
      .size = memo.ogg_size,
      .offset = 0,
      .speaker = &speaker,
  };

  auto cleanup = [&]() {
    if (pipe) {
      esp_gmf_pipeline_stop(pipe);
      esp_gmf_pipeline_destroy(pipe);
      pipe = nullptr;
    }
    if (task) {
      esp_gmf_task_deinit(task);
      task = nullptr;
    }
    if (pool) {
      esp_gmf_pool_deinit(pool);
      pool = nullptr;
    }
    if (wait.done_sem) {
      vSemaphoreDelete(wait.done_sem);
      wait.done_sem = nullptr;
    }
    speaker.end_tx(/*powerdown=*/true).log_error(TAG, "speaker end_tx");
    halpp::BoardPower::set_audio_power(false);
    halpp::BoardPower::set_status_led(false);
  };

  if (!wait.done_sem || esp_gmf_pool_init(&pool) != ESP_GMF_ERR_OK) {
    cleanup();
    return ESP_ERR_NO_MEM;
  }

  esp_audio_simple_dec_cfg_t dec_cfg = DEFAULT_ESP_GMF_AUDIO_DEC_CONFIG();
  dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
  esp_gmf_element_handle_t dec_proto = nullptr;
  if (esp_gmf_audio_dec_init(&dec_cfg, &dec_proto) != ESP_GMF_ERR_OK ||
      esp_gmf_pool_register_element(pool, dec_proto, nullptr) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to register GMF aud_dec");
    cleanup();
    return ESP_FAIL;
  }

  // Ogg Opus may decode at 48 kHz per RFC 7845; aud_rate_cvt adapts to aud_dec's reported rate
  // (bypasses cleanly if already 24 kHz, or resamples to match Es8311's 24 kHz I2S clock).
  esp_ae_rate_cvt_cfg_t rate_cfg = DEFAULT_ESP_GMF_RATE_CVT_CONFIG();
  rate_cfg.src_rate = 48000;
  rate_cfg.dest_rate = kSampleRate;
  rate_cfg.channel = 1;
  rate_cfg.bits_per_sample = 16;
  esp_gmf_element_handle_t rate_proto = nullptr;
  if (esp_gmf_rate_cvt_init(&rate_cfg, &rate_proto) != ESP_GMF_ERR_OK ||
      esp_gmf_pool_register_element(pool, rate_proto, nullptr) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to register GMF aud_rate_cvt");
    cleanup();
    return ESP_FAIL;
  }

  const char* elements[] = {"aud_dec", "aud_rate_cvt"};
  if (esp_gmf_pool_new_pipeline(pool, nullptr, elements, 2, nullptr, &pipe) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to create playback GMF pipeline");
    cleanup();
    return ESP_FAIL;
  }

  esp_gmf_element_handle_t head_el = nullptr;
  esp_gmf_element_handle_t tail_el = nullptr;
  esp_gmf_pipeline_get_el_by_name(pipe, "aud_dec", &head_el);
  esp_gmf_pipeline_get_el_by_name(pipe, "aud_rate_cvt", &tail_el);
  if (!head_el || !tail_el) {
    cleanup();
    return ESP_FAIL;
  }

  auto* in_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_IN_BYTE(
      reinterpret_cast<void*>(&play_in_acquire), reinterpret_cast<void*>(&noop_port_release),
      nullptr, &io_ctx, 1024, ESP_GMF_MAX_DELAY));
  auto* out_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_OUT_BYTE(
      reinterpret_cast<void*>(&noop_port_acquire), reinterpret_cast<void*>(&play_out_release),
      nullptr, &io_ctx, 2048, ESP_GMF_MAX_DELAY));
  if (!in_port || !out_port ||
      esp_gmf_element_register_in_port(head_el, in_port) != ESP_GMF_ERR_OK ||
      esp_gmf_element_register_out_port(tail_el, out_port) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to register playback ports");
    cleanup();
    return ESP_FAIL;
  }

  esp_gmf_task_cfg_t task_cfg = DEFAULT_ESP_GMF_TASK_CONFIG();
  task_cfg.thread.stack = kGmfTaskStackBytes;
  task_cfg.thread.prio = kGmfTaskPrio;
  task_cfg.thread.core = 0;
  task_cfg.thread.stack_in_ext = false;
  task_cfg.name = "gmf_play";
  if (esp_gmf_task_init(&task_cfg, &task) != ESP_GMF_ERR_OK ||
      esp_gmf_pipeline_bind_task(pipe, task) != ESP_GMF_ERR_OK ||
      esp_gmf_pipeline_set_event(pipe, &pipeline_event_cb, &wait) != ESP_GMF_ERR_OK ||
      esp_gmf_pipeline_loading_jobs(pipe) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "Failed to initialize GMF playback task/pipeline");
    cleanup();
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "Playing %s (%zu B Ogg Opus)...", memo.label, memo.ogg_size);
  halpp::BoardPower::set_status_led(true);
  if (esp_gmf_pipeline_run(pipe) != ESP_GMF_ERR_OK) {
    ESP_LOGE(TAG, "esp_gmf_pipeline_run (playback) failed");
    cleanup();
    return ESP_FAIL;
  }

  bool finished = false;
  int64_t press_start_us = 0;
  bool pressed_stop = false;

  while (!finished) {
    if (xSemaphoreTake(wait.done_sem, pdMS_TO_TICKS(kPollMs)) == pdTRUE) {
      finished = true;
      break;
    }

    if (!io_ctx.stop_requested.load(std::memory_order_acquire)) {
      const int64_t now_us = esp_timer_get_time();
      if (halpp::BoardPower::is_boot_button_pressed()) {
        if (press_start_us == 0) {
          press_start_us = now_us;
        } else if ((now_us - press_start_us) >= static_cast<int64_t>(kDebounceMs) * 1000LL) {
          ESP_LOGI(TAG, "BOOT pressed; stopping playback");
          io_ctx.stop_requested.store(true, std::memory_order_release);
          pressed_stop = true;
        }
      } else {
        press_start_us = 0;
      }
    }
  }

  // Drain trailing I2S DMA silence when playback completes naturally so the last syllable isn't
  // clipped when NS4150B shuts down.
  if (!pressed_stop && !wait.failed.load(std::memory_order_acquire)) {
    static constexpr std::array<int16_t, 512> kSilence{};
    for (int i = 0; i < 3; ++i) {
      (void)speaker.write(kSilence.data(), kSilence.size() * sizeof(int16_t), 200);
    }
  }

  const bool failed = wait.failed.load(std::memory_order_acquire);
  ESP_LOGI(TAG, "Playback complete (stopped=%d, failed=%d, pcm=%zu B)", pressed_stop, failed,
           io_ctx.pcm_bytes_written.load(std::memory_order_relaxed));

  cleanup();

  if (pressed_stop) {
    wait_for_boot_release();
  }

  return failed ? EspResult<>(ESP_FAIL) : EspResult<>(ESP_OK);
}

// ============================================================================
// Voice Memo EpdMenu Submenu
// ============================================================================

enum class PendingAction { None, Record, Play };

struct MemoMenuState {
  bool exited = false;
  PendingAction pending_action = PendingAction::None;
  size_t play_memo_index = 0;
};

struct PlayMemoCtx {
  MemoMenuState* state = nullptr;
  size_t memo_index = 0;  // Index into g_memos
};

void on_memo_back(void* ctx) {
  static_cast<MemoMenuState*>(ctx)->exited = true;
}

void on_record_new(void* ctx) {
  static_cast<MemoMenuState*>(ctx)->pending_action = PendingAction::Record;
}

void on_play_memo(void* ctx) {
  auto* play_ctx = static_cast<PlayMemoCtx*>(ctx);
  if (!play_ctx || !play_ctx->state) return;
  play_ctx->state->pending_action = PendingAction::Play;
  play_ctx->state->play_memo_index = play_ctx->memo_index;
}

bool execute_record_action(halpp::SpeechHandle& speech) {
  const uint8_t volume_pct = settings::load_volume();
  speech.speak_blocking("Recording. Press button to stop.", volume_pct)
      .log_error(TAG, "speak record prompt");
  speech.release_audio();

  auto res = record_voice_memo();
  if (!res) {
    speech.speak_blocking("Recording failed.", volume_pct).log_error(TAG, "speak record fail");
    return false;
  }

  VoiceMemo memo = std::move(*res);
  memo.id = g_next_memo_id++;
  const uint32_t secs = (memo.duration_ms + 500U) / 1000U;
  if (secs == 0) {
    std::snprintf(memo.label, sizeof(memo.label), "Memo %lu (<1s)",
                  static_cast<unsigned long>(memo.id));
  } else {
    std::snprintf(memo.label, sizeof(memo.label), "Memo %lu (%lus)",
                  static_cast<unsigned long>(memo.id), static_cast<unsigned long>(secs));
  }

  if (g_memos.size() >= kMaxStoredMemos) {
    ESP_LOGI(TAG, "Evicting oldest memo %s to stay within %zu-item limit", g_memos.front().label,
             kMaxStoredMemos);
    g_memos.erase(g_memos.begin());
  }
  g_memos.push_back(std::move(memo));

  char confirm[48];
  if (secs <= 1) {
    std::snprintf(confirm, sizeof(confirm), "Saved. 1 second.");
  } else {
    std::snprintf(confirm, sizeof(confirm), "Saved. %lu seconds.",
                  static_cast<unsigned long>(secs));
  }
  speech.speak_blocking(confirm, volume_pct).log_error(TAG, "speak saved");
  return true;
}

void execute_play_action(halpp::SpeechHandle& speech, size_t memo_index) {
  if (memo_index >= g_memos.size()) return;
  speech.release_audio();
  if (EspError err = play_voice_memo(g_memos[memo_index])) {
    err.log(TAG, "play_voice_memo failed");
    speech.speak_blocking("Playback failed.", settings::load_volume())
        .log_error(TAG, "speak play fail");
  }
}

}  // namespace

size_t voice_memo_count() {
  return g_memos.size();
}

void run_voice_memo_mode(halpp::SpeechHandle& speech) {
  ESP_LOGI(TAG, "Entering Voice Memo submenu (%zu stored memos in PSRAM)", g_memos.size());

  MemoMenuState state{};
  lvly::EpdMenu menu;
  std::array<lvly::EpdMenuItem, 1 + kMaxStoredMemos> items{};
  std::array<PlayMemoCtx, kMaxStoredMemos> play_ctxs{};

  auto rebuild_menu = [&](size_t select_index) {
    size_t count = 0;
    items[count++] = {.label = "Record New", .on_activate = &on_record_new, .ctx = &state};

    // Show newest memos first so the most recently recorded snippet is immediately reachable.
    for (size_t i = 0; i < g_memos.size() && i < kMaxStoredMemos; ++i) {
      const size_t memo_idx = g_memos.size() - 1U - i;
      play_ctxs[i] = {.state = &state, .memo_index = memo_idx};
      items[count++] = {
          .label = g_memos[memo_idx].label,
          .on_activate = &on_play_memo,
          .ctx = &play_ctxs[i],
      };
    }

    halpp::Display::Guard lock;
    menu.set_root("Voice Memo", std::span<const lvly::EpdMenuItem>(items.data(), count),
                  &on_memo_back, &state);
    if (select_index > 0 && select_index < menu.item_count()) {
      menu.select(select_index);
    }
  };

  {
    halpp::Display::Guard lock;
    auto scr = lvly::Screen::active();
    lv_obj_clean(scr.get_lv_obj());
    lv_obj_set_scrollable(scr.get_lv_obj(), false);

    menu.emplace(scr, {
                          .bg_color = 0xFFFFFF,
                          .fg_color = 0x000000,
                          .title_font = &lv_font_montserrat_20,
                          .item_font = &lv_font_montserrat_16,
                          .hint_font = &lv_font_montserrat_12,
                          .exit_label = "Back",
                          .header_height = 28,
                          .row_height = 22,
                          .circle_size = 11,
                          .circle_border = 2,
                          .gap = 1,
                      });
  }

  // Default to "Record New" (index 1) on entry so one hold starts recording right away.
  rebuild_menu(/*select_index=*/1);

  auto& epd = halpp::default_display();
  bool pending_refresh = false;
  int64_t refresh_due_us = 0;

  auto schedule_refresh = [&]() {
    pending_refresh = true;
    refresh_due_us = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
  };

  const uint8_t volume_pct = settings::load_volume();
  halpp::speak_async(speech, "Voice memo. Record new.", volume_pct)
      .log_error(TAG, "speak memo entry");
  schedule_refresh();

  int64_t last_activity_us = esp_timer_get_time();

  while (!state.exited) {
    const int64_t now_us = esp_timer_get_time();
    if ((now_us - last_activity_us) >= static_cast<int64_t>(kIdleTimeoutMs) * 1000LL) {
      ESP_LOGI(TAG, "Voice memo submenu idle timeout; returning to root menu");
      break;
    }

    if (!halpp::BoardPower::is_boot_button_pressed()) {
      if (pending_refresh && now_us >= refresh_due_us) {
        pending_refresh = false;
        epd.refresh_async(epd.refresh_mode(), /*force=*/false)
            .log_error(TAG, "debounced memo menu refresh_async");
      }
      vTaskDelay(pdMS_TO_TICKS(kPollMs) + 1);
      continue;
    }

    halpp::BoardPower::set_status_led(true);
    const int64_t press_start_us = esp_timer_get_time();
    bool long_triggered = false;
    bool cancelled_speech = false;

    while (halpp::BoardPower::is_boot_button_pressed()) {
      const uint32_t held_ms =
          static_cast<uint32_t>((esp_timer_get_time() - press_start_us) / 1000LL);
      if (!cancelled_speech && held_ms >= kDebounceMs) {
        speech.cancel();
        cancelled_speech = true;
      }
      if (held_ms >= kLongPressMs) {
        long_triggered = true;
        halpp::BoardPower::set_status_led(false);
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(kPollMs) + 1);
    }

    const uint32_t held_ms =
        static_cast<uint32_t>((esp_timer_get_time() - press_start_us) / 1000LL);
    halpp::BoardPower::set_status_led(false);

    if (long_triggered) {
      wait_for_boot_release();
      speech.cancel_and_wait();
      last_activity_us = esp_timer_get_time();

      // Wait for any background e-Paper refresh before activating recording/playback so the SPI
      // commit doesn't contend with audio or leave the screen half-updated.
      epd.wait_for_commit();
      pending_refresh = false;

      state.pending_action = PendingAction::None;
      {
        halpp::Display::Guard lock;
        (void)menu.activate();
      }

      if (state.pending_action == PendingAction::Record) {
        if (execute_record_action(speech)) {
          // Highlight the newly recorded memo (row 2 = newest memo, right below Back / Record New).
          rebuild_menu(/*select_index=*/2);
          schedule_refresh();
        }
      } else if (state.pending_action == PendingAction::Play) {
        execute_play_action(speech, state.play_memo_index);
      }
      last_activity_us = esp_timer_get_time();
    } else if (held_ms >= kDebounceMs) {
      last_activity_us = esp_timer_get_time();
      const char* selected_label = "";
      {
        halpp::Display::Guard lock;
        selected_label = menu.next();
      }
      ESP_LOGI(TAG, "Voice memo selection -> %s", selected_label);
      halpp::speak_async(speech, selected_label, volume_pct).log_error(TAG, "speak memo item");
      schedule_refresh();
    }
  }

  halpp::BoardPower::set_status_led(false);
  speech.cancel_and_wait();
}

}  // namespace cardie
