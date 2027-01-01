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
#include <freertos/task.h>
#include <lvgl.h>
#include <memory>
#include <optional>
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
#include "espbase/main_loop.hpp"
#include "espbase/main_loop_task.hpp"
#include "espbase/pm_lock.hpp"
#include "halpp/audio/es8311.hpp"
#include "halpp/audio/es8311_mic.hpp"
#include "halpp/audio/tts.hpp"
#include "halpp/config.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/display/display.hpp"
#include "halpp/gpio/debounced_input.hpp"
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

constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 650;
constexpr uint32_t kRefreshDelayMs = 500;
constexpr uint32_t kIdleTimeoutMs = 60000;
constexpr uint32_t kRecordBlinkMs = 250;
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

  struct PipelineNotifyState {
    void (*on_done)(void*) = nullptr;
    void* ctx = nullptr;
    std::atomic<bool> failed{false};
    std::atomic<bool> notified{false};
  };

  esp_gmf_err_t pipeline_event_cb(esp_gmf_event_pkt_t* event, void* ctx) {
    if (!event || !ctx) return ESP_GMF_ERR_OK;
    auto* st = static_cast<PipelineNotifyState*>(ctx);
    if (event->type == ESP_GMF_EVT_TYPE_CHANGE_STATE) {
        const auto state = static_cast<esp_gmf_event_state_t>(event->sub);
        if (state == ESP_GMF_EVENT_STATE_ERROR) {
          ESP_LOGE(TAG, "GMF pipeline error event");
          st->failed.store(true, std::memory_order_release);
          if (!st->notified.exchange(true, std::memory_order_acq_rel) && st->on_done) {
            main_loop.push_func(st->on_done, st->ctx);
          }
        } else if (state == ESP_GMF_EVENT_STATE_FINISHED || state == ESP_GMF_EVENT_STATE_STOPPED) {
          if (!st->notified.exchange(true, std::memory_order_acq_rel) && st->on_done) {
            main_loop.push_func(st->on_done, st->ctx);
          }
        }
      }
      return ESP_GMF_ERR_OK;
    }

    esp_gmf_err_io_t noop_port_acquire(void* /*handle*/, esp_gmf_payload_t* /*load*/,
                                       uint32_t /*wanted_size*/, int /*wait_ticks*/) {
      return ESP_GMF_IO_OK;
    }

    esp_gmf_err_io_t noop_port_release(void* /*handle*/, esp_gmf_payload_t* /*load*/,
                                       int /*wait_ticks*/) {
      return ESP_GMF_IO_OK;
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

      // explicit {valid_size = 0, is_done = true} EOS handoff.
      if (filled < target && ctx->stop_requested.load(std::memory_order_acquire)) {
        load->valid_size = 0;
        load->is_done = true;
        return ESP_GMF_IO_OK;
      }

      load->valid_size = static_cast<int>(filled);
      load->is_done = false;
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

      struct ActiveRecordSession {
        ScopedPmLock pm_cpu{PmLock::CpuFreqMax};
        ScopedPmLock pm_ls{PmLock::NoLightSleep};
        halpp::Es8311Mic mic;
        VoiceMemo memo{};
        RecordIoCtx io_ctx{};
        PipelineNotifyState notify{};
        esp_gmf_pool_handle_t pool = nullptr;
        esp_gmf_pipeline_handle_t pipe = nullptr;
        esp_gmf_task_handle_t task = nullptr;
        bool audio_powered = false;
        bool led_on = true;
        bool stopped_by_user = false;

          ~ActiveRecordSession() {
            teardown();
          }

          void teardown() {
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
              mic.end_rx(/*powerdown=*/true).log_error(TAG, "mic end_rx");
              if (audio_powered) {
                halpp::BoardPower::set_audio_power(false);
                audio_powered = false;
              }
              halpp::BoardPower::set_status_led(false);
          }
        };

          EspResult<std::unique_ptr<ActiveRecordSession>> start_record_session(
              void (*on_done)(void*), void* on_done_ctx) {
            if (EspError err = ensure_gmf_codecs_registered()) return err;

            auto sess = std::make_unique<ActiveRecordSession>();
            if (!sess->memo.ogg_data.allocate(kInitialOggReserveBytes, kPsramCaps)) {
              ESP_LOGE(TAG, "Failed to reserve %zu B PSRAM for recording", kInitialOggReserveBytes);
              return ESP_ERR_NO_MEM;
            }

              halpp::BoardPower::set_audio_power(true);
              sess->audio_powered = true;
              vTaskDelay(pdMS_TO_TICKS(kAudioRailSettleMs));

              if (EspError err = sess->mic.start_rx()) {
                return err.log(TAG, "Es8311Mic start_rx failed");
              }

              sess->io_ctx.mic = &sess->mic;
              sess->io_ctx.out_ogg = &sess->memo.ogg_data;
              sess->notify.on_done = on_done;
              sess->notify.ctx = on_done_ctx;

              if (esp_gmf_pool_init(&sess->pool) != ESP_GMF_ERR_OK) return ESP_ERR_NO_MEM;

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
      esp_gmf_pool_register_element(sess->pool, enc_proto, nullptr) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Failed to register GMF aud_enc");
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
      esp_gmf_pool_register_element(sess->pool, mux_proto, nullptr) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Failed to register GMF aud_muxer");
        return ESP_FAIL;
      }

      const char* elements[] = {"aud_enc", "aud_muxer"};
        if (esp_gmf_pool_new_pipeline(sess->pool, nullptr, elements, 2, nullptr, &sess->pipe) !=
            ESP_GMF_ERR_OK) {
          ESP_LOGE(TAG, "Failed to create record GMF pipeline");
          return ESP_FAIL;
        }

        esp_gmf_element_handle_t head_el = nullptr;
        esp_gmf_element_handle_t tail_el = nullptr;
        esp_gmf_pipeline_get_el_by_name(sess->pipe, "aud_enc", &head_el);
        esp_gmf_pipeline_get_el_by_name(sess->pipe, "aud_muxer", &tail_el);
        if (!head_el || !tail_el) return ESP_FAIL;

        auto* in_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_IN_BYTE(
            reinterpret_cast<void*>(&record_in_acquire),
      nullptr, &sess->io_ctx, 960, ESP_GMF_MAX_DELAY));
      auto* out_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_OUT_BYTE(
          reinterpret_cast<void*>(&noop_port_acquire), reinterpret_cast<void*>(&record_out_release),
      nullptr, &sess->io_ctx, 1024, ESP_GMF_MAX_DELAY));
      if (!in_port || !out_port ||
          esp_gmf_element_register_in_port(head_el, in_port) != ESP_GMF_ERR_OK ||
          esp_gmf_element_register_out_port(tail_el, out_port) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Failed to register record ports");
        return ESP_FAIL;
      }

      esp_gmf_task_cfg_t task_cfg = DEFAULT_ESP_GMF_TASK_CONFIG();
      task_cfg.thread.stack = kGmfTaskStackBytes;
      task_cfg.thread.prio = kGmfTaskPrio;
      task_cfg.thread.core = 0;
      task_cfg.thread.stack_in_ext = false;
      task_cfg.name = "gmf_rec";
        if (esp_gmf_task_init(&task_cfg, &sess->task) != ESP_GMF_ERR_OK ||
            esp_gmf_pipeline_bind_task(sess->pipe, sess->task) != ESP_GMF_ERR_OK ||
            esp_gmf_pipeline_set_event(sess->pipe, &pipeline_event_cb, &sess->notify) !=
                ESP_GMF_ERR_OK ||
            esp_gmf_pipeline_loading_jobs(sess->pipe) != ESP_GMF_ERR_OK) {
          ESP_LOGE(TAG, "Failed to initialize GMF record task/pipeline");
          return ESP_FAIL;
        }

        esp_gmf_info_sound_t snd_info = {
            .format_id = ESP_AUDIO_TYPE_OPUS,
            .sample_rates = static_cast<int>(kSampleRate),
            .bitrate = kOpusBitrateBps,
            .channels = 1,
            .bits = 16,
        };
        esp_gmf_pipeline_report_info(sess->pipe, ESP_GMF_INFO_SOUND, &snd_info, sizeof(snd_info));

        ESP_LOGI(TAG, "Starting voice memo recording (max %lu s, 24 kHz mono Ogg Opus @ %d bps)...",
                 static_cast<unsigned long>(kMaxRecordSeconds), kOpusBitrateBps);
          halpp::BoardPower::set_status_led(true);
          if (esp_gmf_pipeline_run(sess->pipe) != ESP_GMF_ERR_OK) {
            ESP_LOGE(TAG, "esp_gmf_pipeline_run failed");
            return ESP_FAIL;
          }

          return sess;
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

        esp_gmf_err_io_t play_in_acquire(void* handle, esp_gmf_payload_t* load,
                                         uint32_t wanted_size, int /*wait_ticks*/) {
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

        esp_gmf_err_io_t play_out_release(void* handle, esp_gmf_payload_t* load,
                                          int /*wait_ticks*/) {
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

          struct ActivePlaySession {
            ScopedPmLock pm_cpu{PmLock::CpuFreqMax};
            ScopedPmLock pm_ls{PmLock::NoLightSleep};
            halpp::Es8311 speaker;
            PlaybackIoCtx io_ctx{};
            PipelineNotifyState notify{};
            esp_gmf_pool_handle_t pool = nullptr;
            esp_gmf_pipeline_handle_t pipe = nullptr;
            esp_gmf_task_handle_t task = nullptr;
            bool audio_powered = false;
            bool stopped_by_user = false;

              ~ActivePlaySession() {
                teardown();
              }

              void teardown() {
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
                  speaker.end_tx(/*powerdown=*/true).log_error(TAG, "speaker end_tx");
                  if (audio_powered) {
                    halpp::BoardPower::set_audio_power(false);
                    audio_powered = false;
                  }
                  halpp::BoardPower::set_status_led(false);
              }
            };

              EspResult<std::unique_ptr<ActivePlaySession>> start_play_session(
                  const VoiceMemo& memo, void (*on_done)(void*), void* on_done_ctx) {
                if (memo.ogg_data.empty() || memo.ogg_size == 0) return ESP_ERR_INVALID_ARG;
                if (EspError err = ensure_gmf_codecs_registered()) return err;

                auto sess = std::make_unique<ActivePlaySession>();
                halpp::BoardPower::set_audio_power(true);
                sess->audio_powered = true;
                vTaskDelay(pdMS_TO_TICKS(kAudioRailSettleMs));

                if (EspError err = sess->speaker.start_tx()) {
                  return err.log(TAG, "Es8311 start_tx failed");
                }
                sess->speaker.set_hardware_volume(settings::load_volume())
                    .log_error(TAG, "set_hardware_volume");

                sess->io_ctx.data = memo.ogg_data.data();
                sess->io_ctx.size = memo.ogg_size;
                sess->io_ctx.offset = 0;
                sess->io_ctx.speaker = &sess->speaker;
                sess->notify.on_done = on_done;
                sess->notify.ctx = on_done_ctx;

                if (esp_gmf_pool_init(&sess->pool) != ESP_GMF_ERR_OK) return ESP_ERR_NO_MEM;

                esp_audio_simple_dec_cfg_t dec_cfg = DEFAULT_ESP_GMF_AUDIO_DEC_CONFIG();
                dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
                esp_gmf_element_handle_t dec_proto = nullptr;
                if (esp_gmf_audio_dec_init(&dec_cfg, &dec_proto) != ESP_GMF_ERR_OK ||
      esp_gmf_pool_register_element(sess->pool, dec_proto, nullptr) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Failed to register GMF aud_dec");
        return ESP_FAIL;
      }

      esp_ae_rate_cvt_cfg_t rate_cfg = DEFAULT_ESP_GMF_RATE_CVT_CONFIG();
      rate_cfg.src_rate = 48000;
      rate_cfg.dest_rate = kSampleRate;
      rate_cfg.channel = 1;
      rate_cfg.bits_per_sample = 16;
      esp_gmf_element_handle_t rate_proto = nullptr;
      if (esp_gmf_rate_cvt_init(&rate_cfg, &rate_proto) != ESP_GMF_ERR_OK ||
      esp_gmf_pool_register_element(sess->pool, rate_proto, nullptr) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Failed to register GMF aud_rate_cvt");
        return ESP_FAIL;
      }

      const char* elements[] = {"aud_dec", "aud_rate_cvt"};
        if (esp_gmf_pool_new_pipeline(sess->pool, nullptr, elements, 2, nullptr, &sess->pipe) !=
            ESP_GMF_ERR_OK) {
          ESP_LOGE(TAG, "Failed to create playback GMF pipeline");
          return ESP_FAIL;
        }

        esp_gmf_element_handle_t head_el = nullptr;
        esp_gmf_element_handle_t tail_el = nullptr;
        esp_gmf_pipeline_get_el_by_name(sess->pipe, "aud_dec", &head_el);
        esp_gmf_pipeline_get_el_by_name(sess->pipe, "aud_rate_cvt", &tail_el);
        if (!head_el || !tail_el) return ESP_FAIL;

        auto* in_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_IN_BYTE(
            reinterpret_cast<void*>(&play_in_acquire), reinterpret_cast<void*>(&noop_port_release),
      nullptr, &sess->io_ctx, 1024, ESP_GMF_MAX_DELAY));
      auto* out_port = static_cast<esp_gmf_port_handle_t>(NEW_ESP_GMF_PORT_OUT_BYTE(
          reinterpret_cast<void*>(&noop_port_acquire), reinterpret_cast<void*>(&play_out_release),
      nullptr, &sess->io_ctx, 2048, ESP_GMF_MAX_DELAY));
      if (!in_port || !out_port ||
          esp_gmf_element_register_in_port(head_el, in_port) != ESP_GMF_ERR_OK ||
          esp_gmf_element_register_out_port(tail_el, out_port) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Failed to register playback ports");
        return ESP_FAIL;
      }

      esp_gmf_task_cfg_t task_cfg = DEFAULT_ESP_GMF_TASK_CONFIG();
      task_cfg.thread.stack = kGmfTaskStackBytes;
      task_cfg.thread.prio = kGmfTaskPrio;
      task_cfg.thread.core = 0;
      task_cfg.thread.stack_in_ext = false;
      task_cfg.name = "gmf_play";
        if (esp_gmf_task_init(&task_cfg, &sess->task) != ESP_GMF_ERR_OK ||
            esp_gmf_pipeline_bind_task(sess->pipe, sess->task) != ESP_GMF_ERR_OK ||
            esp_gmf_pipeline_set_event(sess->pipe, &pipeline_event_cb, &sess->notify) !=
                ESP_GMF_ERR_OK ||
            esp_gmf_pipeline_loading_jobs(sess->pipe) != ESP_GMF_ERR_OK) {
          ESP_LOGE(TAG, "Failed to initialize GMF playback task/pipeline");
          return ESP_FAIL;
        }

        ESP_LOGI(TAG, "Playing %s (%zu B Ogg Opus)...", memo.label, memo.ogg_size);
        halpp::BoardPower::set_status_led(true);
          if (esp_gmf_pipeline_run(sess->pipe) != ESP_GMF_ERR_OK) {
            ESP_LOGE(TAG, "esp_gmf_pipeline_run (playback) failed");
            return ESP_FAIL;
          }

          return sess;
        }

        // ============================================================================
        // Event-Driven Voice Memo Submenu on MainLoopTask + DebouncedInput
        // ============================================================================

        class VoiceMemoController {
         public:
          VoiceMemoController(halpp::SpeechHandle& speech, void (*on_done)(void*),
                              void* on_done_ctx)
              : speech_(speech),
                on_done_(on_done),
                on_done_ctx_(on_done_ctx),
                volume_pct_(settings::load_volume()) {}

          void start() {
            ESP_LOGI(TAG, "Entering Voice Memo submenu (%zu stored memos in PSRAM)",
                     g_memos.size());
            {
              halpp::Display::Guard lock;
              auto scr = lvly::Screen::active();
              lv_obj_clean(scr.get_lv_obj());
              lv_obj_set_scrollable(scr.get_lv_obj(), false);

              menu_.emplace(scr, {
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

            last_activity_us_ = esp_timer_get_time();
            boot_btn_.emplace(halpp::config::System::PIN_BOOT);
            boot_btn_
                ->begin({
                    .debounce_ms = kDebounceMs,
                    .intr_type = GPIO_INTR_ANYEDGE,
                    .pull_mode = GPIO_PULLUP_ONLY,
                    .on_changed = &VoiceMemoController::on_boot_changed_timer,
                    .ctx = this,
                })
                .log_error(TAG, "DebouncedInput begin failed");

            halpp::speak_async(speech_, "Voice memo. Record new.", volume_pct_)
                .log_error(TAG, "speak memo entry");
            schedule_refresh();

                task_
                    .start({.name = "voice_memo"}, this, &VoiceMemoController::on_step,
                           &VoiceMemoController::on_stop)
                    .log_error(TAG, "VoiceMemoController task start failed");
              }

                void cleanup_before_destroy() {
                  boot_btn_.reset();
                  rec_session_.reset();
                  play_session_.reset();
                  halpp::BoardPower::set_status_led(false);
                  speech_.cancel_and_wait();
                }

                  void (*done_cb() const)(void*) {
                    return on_done_;
                  }
                  void* done_ctx() const {
                    return on_done_ctx_;
                  }

                 private:
                  enum class Mode : uint8_t { Menu = 0, Recording, Playing };

                  static void on_memo_back(void* ctx) {
                    static_cast<VoiceMemoController*>(ctx)->request_exit();
                  }

                    static void on_record_new(void* ctx) {
                      static_cast<VoiceMemoController*>(ctx)->begin_recording();
                    }

                      static void on_play_memo(const lvly::EpdMenuItem& item, void* ctx) {
                        static_cast<VoiceMemoController*>(ctx)->begin_playback(
                            static_cast<size_t>(item.tag));
                      }

  void rebuild_menu(size_t select_index) {
    size_t count = 0;
    items_[count++] = {.label = "Record New", .on_activate = &on_record_new};

    // Show newest memos first so the most recently recorded snippet is immediately reachable.
    for (size_t i = 0; i < g_memos.size() && i < kMaxStoredMemos; ++i) {
      const size_t memo_idx = g_memos.size() - 1U - i;
      items_[count++] = {
          .label = g_memos[memo_idx].label,
          .on_item_activate = &on_play_memo,
          .tag = static_cast<int32_t>(memo_idx),
      };
    }

    halpp::Display::Guard lock;
    menu_.set_root("Voice Memo", std::span<const lvly::EpdMenuItem>(items_.data(), count),
                   &on_memo_back, this);
    if (select_index > 0 && select_index < menu_.item_count()) {
      menu_.select(select_index);
    }
  }

  void schedule_refresh() {
    pending_refresh_ = true;
    refresh_due_us_ = esp_timer_get_time() + static_cast<int64_t>(kRefreshDelayMs) * 1000LL;
  }

  void request_exit() {
    if (stopping_) return;
    stopping_ = true;
    boot_btn_.reset();
    task_.politely_request_stop();
  }

  void begin_recording() {
    pending_refresh_ = false;
    halpp::default_display().wait_for_commit();

    speech_.speak_blocking("Recording. Press button to stop.", volume_pct_)
        .log_error(TAG, "speak record prompt");
    speech_.release_audio();

    auto res = start_record_session(&VoiceMemoController::on_record_finished_trampoline, this);
    if (!res) {
      res.strip().log_error(TAG, "start_record_session failed");
      speech_.speak_blocking("Recording failed.", volume_pct_).log_error(TAG, "speak record fail");
      last_activity_us_ = esp_timer_get_time();
      task_.notify();
      return;
    }

    rec_session_ = std::move(*res);
    mode_ = Mode::Recording;
    task_.notify();
  }

  void on_record_finished() {
    if (!rec_session_) return;
    auto sess = std::move(rec_session_);
    mode_ = Mode::Menu;

    const bool failed = sess->notify.failed.load(std::memory_order_acquire) ||
                        sess->io_ctx.oom_error.load(std::memory_order_acquire);
    const size_t pcm_bytes = sess->io_ctx.pcm_bytes_read.load(std::memory_order_acquire);
    const size_t ogg_len = sess->io_ctx.ogg_len;
    VoiceMemo memo = std::move(sess->memo);
    const bool stopped_by_user = sess->stopped_by_user;
    sess.reset();  // Stops pipeline, powers down mic & audio rail.

    if (stopped_by_user && halpp::BoardPower::is_boot_button_pressed()) {
      ignore_next_release_ = true;
    }

    if (failed || ogg_len == 0 || pcm_bytes == 0) {
      ESP_LOGE(TAG, "Recording failed (failed=%d, pcm=%zu B, ogg=%zu B)", failed, pcm_bytes,
               ogg_len);
      speech_.speak_blocking("Recording failed.", volume_pct_).log_error(TAG, "speak record fail");
    } else {
      (void)memo.ogg_data.reallocate(ogg_len, kPsramCaps);
      memo.ogg_size = ogg_len;
      memo.duration_ms = static_cast<uint32_t>((static_cast<uint64_t>(pcm_bytes) * 1000ULL) /
                                               static_cast<uint64_t>(kBytesPerSecond));
      ESP_LOGI(TAG, "Recorded %.2f s (%zu B PCM -> %zu B Ogg Opus in PSRAM, %.1fx compression)",
               static_cast<double>(memo.duration_ms) / 1000.0, pcm_bytes, memo.ogg_size,
               static_cast<double>(pcm_bytes) / static_cast<double>(memo.ogg_size));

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
        ESP_LOGI(TAG, "Evicting oldest memo %s to stay within %zu-item limit",
                 g_memos.front().label, kMaxStoredMemos);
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
      speech_.speak_blocking(confirm, volume_pct_).log_error(TAG, "speak saved");

      rebuild_menu(/*select_index=*/2);
      schedule_refresh();
    }

    last_activity_us_ = esp_timer_get_time();
    if (!stopping_) task_.notify();
  }

  void begin_playback(size_t memo_index) {
    if (memo_index >= g_memos.size()) return;
    pending_refresh_ = false;
    halpp::default_display().wait_for_commit();
    speech_.release_audio();

    auto res =
        start_play_session(g_memos[memo_index], &VoiceMemoController::on_play_finished_trampoline,
                           this);
    if (!res) {
      res.strip().log_error(TAG, "start_play_session failed");
      speech_.speak_blocking("Playback failed.", volume_pct_).log_error(TAG, "speak play fail");
      last_activity_us_ = esp_timer_get_time();
      task_.notify();
      return;
    }

    play_session_ = std::move(*res);
    mode_ = Mode::Playing;
    task_.notify();
  }

  void on_play_finished() {
    if (!play_session_) return;
    auto sess = std::move(play_session_);
    mode_ = Mode::Menu;

    const bool failed = sess->notify.failed.load(std::memory_order_acquire);
    const bool stopped_by_user = sess->stopped_by_user;
    if (!stopped_by_user && !failed) {
      static constexpr std::array<int16_t, 512> kSilence{};
      for (int i = 0; i < 3; ++i) {
        (void)sess->speaker.write(kSilence.data(), kSilence.size() * sizeof(int16_t), 200);
      }
    }
    ESP_LOGI(TAG, "Playback complete (stopped=%d, failed=%d, pcm=%zu B)", stopped_by_user, failed,
             sess->io_ctx.pcm_bytes_written.load(std::memory_order_relaxed));
    sess.reset();

    if (stopped_by_user && halpp::BoardPower::is_boot_button_pressed()) {
      ignore_next_release_ = true;
    }
    if (failed) {
      speech_.speak_blocking("Playback failed.", volume_pct_).log_error(TAG, "speak play fail");
    }

    last_activity_us_ = esp_timer_get_time();
    if (!stopping_) task_.notify();
  }

  void on_boot_edge(bool level) {
    if (stopping_) return;
    const int64_t now_us = esp_timer_get_time();

    if (mode_ == Mode::Recording) {
      if (!level && rec_session_ &&
          !rec_session_->io_ctx.stop_requested.load(std::memory_order_acquire)) {
        ESP_LOGI(TAG, "BOOT pressed; stopping recording");
        rec_session_->stopped_by_user = true;
        rec_session_->io_ctx.stop_requested.store(true, std::memory_order_release);
        halpp::BoardPower::set_status_led(false);
      }
      return;
    }

    if (mode_ == Mode::Playing) {
      if (!level && play_session_ &&
          !play_session_->io_ctx.stop_requested.load(std::memory_order_acquire)) {
        ESP_LOGI(TAG, "BOOT pressed; stopping playback");
        play_session_->stopped_by_user = true;
        play_session_->io_ctx.stop_requested.store(true, std::memory_order_release);
      }
      return;
    }

    // Menu mode
    if (level) {
      if (ignore_next_release_) {
        ignore_next_release_ = false;
        return;
      }
      if (!press_active_) return;
      press_active_ = false;
      halpp::BoardPower::set_status_led(false);
      last_activity_us_ = now_us;

      if (long_triggered_) {
        long_triggered_ = false;
        speech_.cancel_and_wait();
        halpp::Display::Guard lock;
        (void)menu_.activate();
      } else {
        char selected_label[32] = {};
        {
          halpp::Display::Guard lock;
          std::snprintf(selected_label, sizeof(selected_label), "%s", menu_.next());
        }
        ESP_LOGI(TAG, "Voice memo selection -> %s", selected_label);
        halpp::speak_async(speech_, selected_label, volume_pct_).log_error(TAG, "speak memo item");
        schedule_refresh();
      }

      if (!stopping_ && mode_ == Mode::Menu) {
        task_.notify();
      }
    } else {
      speech_.cancel();
      halpp::BoardPower::set_status_led(true);
      press_active_ = true;
      long_triggered_ = false;
      last_activity_us_ = now_us;
      long_press_due_us_ = now_us + static_cast<int64_t>(kLongPressMs) * 1000LL;
      task_.notify();
    }
  }

  static void on_record_finished_trampoline(void* ctx) {
    if (ctx) static_cast<VoiceMemoController*>(ctx)->on_record_finished();
  }

  static void on_play_finished_trampoline(void* ctx) {
    if (ctx) static_cast<VoiceMemoController*>(ctx)->on_play_finished();
  }

  static void on_boot_changed_timer(bool level, void* ctx) {
    auto* self = static_cast<VoiceMemoController*>(ctx);
    if (!self) return;
    if (level) {
      main_loop.push<&VoiceMemoController::on_boot_released>(self);
    } else {
      main_loop.push<&VoiceMemoController::on_boot_pressed>(self);
    }
  }

  void on_boot_pressed() { on_boot_edge(false); }
  void on_boot_released() { on_boot_edge(true); }

  static std::optional<uint32_t> on_step(MainLoopTask<VoiceMemoController>& task) {
    auto* self = task.data();
    if (!self || self->stopping_) return std::nullopt;

    if (self->mode_ == Mode::Recording) {
      if (self->rec_session_ &&
          !self->rec_session_->io_ctx.stop_requested.load(std::memory_order_acquire)) {
        self->rec_session_->led_on = !self->rec_session_->led_on;
        halpp::BoardPower::set_status_led(self->rec_session_->led_on);
        return kRecordBlinkMs;
      }
      return std::nullopt;
    }

    if (self->mode_ == Mode::Playing) {
      return std::nullopt;
    }

    const int64_t now_us = esp_timer_get_time();
    uint32_t next_delay_ms = kIdleTimeoutMs;

    auto update_delay = [&](int64_t due_us) {
      const int64_t rem_us = due_us - now_us;
      const uint32_t rem_ms =
          (rem_us <= 0) ? 1U : static_cast<uint32_t>((rem_us + 999LL) / 1000LL);
      next_delay_ms = std::min(next_delay_ms, rem_ms);
    };

    if (self->press_active_ && !self->long_triggered_) {
      if (now_us >= self->long_press_due_us_) {
        self->long_triggered_ = true;
        halpp::BoardPower::set_status_led(false);
      } else {
        update_delay(self->long_press_due_us_);
      }
    }

    if (self->pending_refresh_) {
      if (now_us >= self->refresh_due_us_) {
        self->pending_refresh_ = false;
        auto& epd = halpp::default_display();
        epd.refresh_async(epd.refresh_mode(), /*force=*/false)
            .log_error(TAG, "debounced memo menu refresh_async");
      } else {
        update_delay(self->refresh_due_us_);
      }
    }

    const int64_t idle_due_us =
        self->last_activity_us_ + static_cast<int64_t>(kIdleTimeoutMs) * 1000LL;
    if (!self->press_active_ && now_us >= idle_due_us) {
      ESP_LOGI(TAG, "Voice memo submenu idle timeout; returning to root menu");
      self->stopping_ = true;
      self->boot_btn_.reset();
      return std::nullopt;
    }
    update_delay(idle_due_us);

    return next_delay_ms;
  }

  static void on_stop(MainLoopTask<VoiceMemoController>& task) {
    auto* self = task.data();
    if (self && self->stopping_) {
      main_loop.push_func(&finish_exit_on_main_loop, nullptr);
    }
  }

  static void finish_exit_on_main_loop(void*);

  halpp::SpeechHandle& speech_;
  void (*on_done_)(void*) = nullptr;
  void* on_done_ctx_ = nullptr;
  uint8_t volume_pct_ = halpp::config::Audio::DEFAULT_VOLUME;

  lvly::EpdMenu menu_;
  std::array<lvly::EpdMenuItem, 1 + kMaxStoredMemos> items_{};
  MainLoopTask<VoiceMemoController> task_;
  std::optional<halpp::gpio::DebouncedInput> boot_btn_;

  Mode mode_ = Mode::Menu;
  std::unique_ptr<ActiveRecordSession> rec_session_;
  std::unique_ptr<ActivePlaySession> play_session_;

  bool stopping_ = false;
  bool press_active_ = false;
  bool long_triggered_ = false;
  bool ignore_next_release_ = false;
  bool pending_refresh_ = false;

  int64_t last_activity_us_ = 0;
  int64_t long_press_due_us_ = 0;
  int64_t refresh_due_us_ = 0;
};

std::unique_ptr<VoiceMemoController> g_memo_controller;

void VoiceMemoController::finish_exit_on_main_loop(void*) {
  if (!g_memo_controller) return;
  auto on_done = g_memo_controller->done_cb();
  void* on_done_ctx = g_memo_controller->done_ctx();
  g_memo_controller->cleanup_before_destroy();
  g_memo_controller.reset();
  if (on_done) on_done(on_done_ctx);
}

}  // namespace

size_t voice_memo_count() { return g_memos.size(); }

void start_voice_memo_mode(halpp::SpeechHandle& speech, void (*on_done)(void*), void* on_done_ctx) {
  g_memo_controller = std::make_unique<VoiceMemoController>(speech, on_done, on_done_ctx);
  g_memo_controller->start();
}

}  // namespace cardie
