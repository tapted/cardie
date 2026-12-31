#include "cardie_sanotts.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/esp_clk.h>
#include <esp_spiffs.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string>
#include <vector>

extern "C" {
#include "espeak-ng/espeak_ng.h"
#include "espeak-ng/speak_lib.h"
#include "nano_q8_meta.h"
#include "snt_nano.h"

bool snt_port_esp32s3_start_worker(void);
void snt_port_esp32s3_stop_worker(void);
}

namespace cardie::sanotts {
namespace {

constexpr char TAG[] = "cardie::sanotts";

// eSpeak MakePhonemeList uses ~32 KiB of stack for ph_list3[1000] plus TranslateClause frames.
constexpr uint32_t kWorkerStackBytes = 48 * 1024;
constexpr size_t kPreferredArenaBytes = 160 * 1024;
constexpr size_t kFallbackPsramArenaBytes = 256 * 1024;
constexpr size_t kInternalReserveBytes = 32 * 1024;

extern const uint8_t kFrontBlob[] asm("_binary_front_q8_bin_start");
extern const uint8_t kModelBlob[] asm("_binary_model_q8_bin_start");

bool g_espeak_ready = false;

// Frozen 62-symbol Kokoro / Trellis-RIFT vocabulary (matches pypkg/sanotts/nano_frontend.py).
// Sorted by Unicode codepoint for binary search.
struct CpEntry {
  uint32_t cp;
  uint8_t id;
};

constexpr std::array<CpEntry, 59> kVocab = {{
    {0x0020, 3},   // ' '
    {0x0021, 4},   // '!'
    {0x0022, 5},   // '"'
    {0x0028, 6},   // '('
    {0x0029, 7},   // ')'
    {0x002C, 8},   // ','
    {0x002E, 9},   // '.'
    {0x003A, 10},  // ':'
    {0x003B, 11},  // ';'
    {0x003F, 12},  // '?'
    {0x0041, 13},  // 'A'
    {0x0049, 14},  // 'I'
    {0x004F, 15},  // 'O'
    {0x0054, 16},  // 'T'
    {0x0057, 17},  // 'W'
    {0x0059, 18},  // 'Y'
    {0x0062, 19},  // 'b'
    {0x0064, 20},  // 'd'
    {0x0066, 21},  // 'f'
    {0x0068, 22},  // 'h'
    {0x0069, 23},  // 'i'
    {0x006A, 24},  // 'j'
    {0x006B, 25},  // 'k'
    {0x006C, 26},  // 'l'
    {0x006D, 27},  // 'm'
    {0x006E, 28},  // 'n'
    {0x0070, 29},  // 'p'
    {0x0073, 30},  // 's'
    {0x0074, 31},  // 't'
    {0x0075, 32},  // 'u'
    {0x0076, 33},  // 'v'
    {0x0077, 34},  // 'w'
    {0x007A, 35},  // 'z'
    {0x00E6, 36},  // 'æ'
    {0x00F0, 37},  // 'ð'
    {0x014B, 38},  // 'ŋ'
    {0x0250, 39},  // 'ɐ'
    {0x0251, 40},  // 'ɑ'
    {0x0254, 41},  // 'ɔ'
    {0x0259, 42},  // 'ə'
    {0x025B, 43},  // 'ɛ'
    {0x025C, 44},  // 'ɜ'
    {0x0261, 45},  // 'ɡ'
    {0x026A, 46},  // 'ɪ'
    {0x0279, 47},  // 'ɹ'
    {0x0283, 48},  // 'ʃ'
    {0x028A, 49},  // 'ʊ'
    {0x028C, 50},  // 'ʌ'
    {0x0292, 51},  // 'ʒ'
    {0x02A4, 52},  // 'ʤ'
    {0x02A7, 53},  // 'ʧ'
    {0x02C8, 54},  // 'ˈ'
    {0x02CC, 55},  // 'ˌ'
    {0x03B8, 56},  // 'θ'
    {0x1D4A, 57},  // 'ᵊ'
    {0x1D7B, 58},  // 'ᵻ'
    {0x2014, 59},  // '—'
    {0x201C, 60},  // '“'
    {0x201D, 61},  // '”'
}};

int lookup_vocab(uint32_t cp) {
  auto it = std::lower_bound(kVocab.begin(), kVocab.end(), cp,
                             [](const CpEntry& e, uint32_t v) { return e.cp < v; });
  return (it != kVocab.end() && it->cp == cp) ? static_cast<int>(it->id) : -1;
}

void replace_all(std::string& s, const char* needle, const char* repl) {
  const size_t nlen = std::strlen(needle);
  const size_t rlen = std::strlen(repl);
  if (nlen == 0) return;
  size_t pos = 0;
  while ((pos = s.find(needle, pos)) != std::string::npos) {
    s.replace(pos, nlen, repl, rlen);
    pos += rlen;
  }
}

// Reproduces misaki EspeakFallback.E2M + apply_e2m() from pypkg/sanotts/nano_frontend.py.
void apply_e2m(std::string& ps) {
  // Normalize espeak default tie (U+0361) to '^' if present.
  replace_all(ps, "\xCD\xA1", "^");
  // Collapse underscores from espeak word/clause markers.
  replace_all(ps, "__", "_");
  replace_all(ps, "_ ", " ");
  replace_all(ps, "_", "");

  struct Rule {
    const char* from;
    const char* to;
  };
  static constexpr Rule kE2m[] = {
      {"\xCA\x94\xCB\x8Cn\xCC\xA9", "\xCA\x94n"},  // ʔˌn̩ -> ʔn
      {"\xCA\x94n\xCC\xA9", "\xCA\x94n"},          // ʔn̩ -> ʔn
      {"a^\xC9\xAA", "I"},                          // a^ɪ -> I
      {"a^\xCA\x8A", "W"},                          // a^ʊ -> W
      {"d^\xCA\x92", "\xCA\xA4"},                   // d^ʒ -> ʤ
      {"e^\xC9\xAA", "A"},                          // e^ɪ -> A
      {"t^\xCA\x83", "\xCA\xA7"},                   // t^ʃ -> ʧ
      {"\xC9\x94^\xC9\xAA", "Y"},                   // ɔ^ɪ -> Y
      {"\xC9\x99^l", "\xE1\xB5\x8Al"},              // ə^l -> ᵊl
      {"\xCA\xB2o", "jo"},                          // ʲo -> jo
      {"\xCA\xB2\xC9\x99", "j\xC9\x99"},            // ʲə -> jə
      {"e", "A"},
      {"\xCA\xB2", ""},                             // ʲ -> ""
      {"\xC9\x9A", "\xC9\x99\xC9\xB9"},             // ɚ -> əɹ
      {"r", "\xC9\xB9"},                            // r -> ɹ
      {"x", "k"},
      {"\xC3\xA7", "k"},                            // ç -> k
      {"\xC9\x90", "\xC9\x99"},                     // ɐ -> ə
      {"\xC9\xAC", "l"},                            // ɬ -> l
      {"\xCC\x83", ""},                             // combining tilde -> ""
  };
  for (const auto& r : kE2m) {
    replace_all(ps, r.from, r.to);
  }

  // (\S) + U+0329 (syllabic, \xCC\xA9) -> ᵊ\1 (U+1D4A, \xE1\xB5\x8A)
  static constexpr const char kSyllabic[] = "\xCC\xA9";
  static constexpr const char kSchwaSup[] = "\xE1\xB5\x8A";
  size_t pos = 0;
  while ((pos = ps.find(kSyllabic, pos)) != std::string::npos) {
    if (pos > 0 && ps[pos - 1] != ' ' && ps[pos - 1] != '\t') {
      // Find start of preceding UTF-8 codepoint.
      size_t prev = pos - 1;
      while (prev > 0 && (static_cast<uint8_t>(ps[prev]) & 0xC0) == 0x80) --prev;
      ps.erase(pos, 2);
      ps.insert(prev, kSchwaSup);
      pos = prev + 3;
    } else {
      ps.erase(pos, 2);
    }
  }

  replace_all(ps, "o^\xCA\x8A", "O");               // o^ʊ -> O
  replace_all(ps, "\xC9\x9C\xCB\x90\xC9\xB9", "\xC9\x9C\xC9\xB9");  // ɜːɹ -> ɜɹ
  replace_all(ps, "\xC9\x9C\xCB\x90", "\xC9\x9C\xC9\xB9");          // ɜː -> ɜɹ
  replace_all(ps, "\xC9\xAA\xC9\x99", "i\xC9\x99");                 // ɪə -> iə
  replace_all(ps, "\xCB\x90", "");                                  // ː -> ""
  replace_all(ps, "o", "\xC9\x94");                                 // o -> ɔ
  replace_all(ps, "\xC9\xBE", "T");                                 // ɾ -> T
  replace_all(ps, "\xCA\x94", "t");                                 // ʔ -> t
  replace_all(ps, "^", "");
}

esp_err_t ensure_espeak_init() {
  if (g_espeak_ready) return ESP_OK;

  esp_vfs_spiffs_conf_t conf = {
      .base_path = "/espeak",
      .partition_label = "espeak",
      .max_files = 6,
      .format_if_mount_failed = false,
  };
  esp_err_t err = esp_vfs_spiffs_register(&conf);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "Failed to mount espeak SPIFFS partition: %s", esp_err_to_name(err));
    return err;
  }

  espeak_ng_InitializePath("/espeak");
  espeak_ng_ERROR_CONTEXT ctx = nullptr;
  espeak_ng_STATUS st = espeak_ng_Initialize(&ctx);
  if (st != ENS_OK) {
    ESP_LOGE(TAG, "espeak_ng_Initialize failed (0x%x)", static_cast<unsigned>(st));
    return ESP_FAIL;
  }
  st = espeak_ng_SetVoiceByName("en-us");
  if (st != ENS_OK) {
    ESP_LOGE(TAG, "espeak_ng_SetVoiceByName(en-us) failed (0x%x)", static_cast<unsigned>(st));
    return ESP_FAIL;
  }
  g_espeak_ready = true;
  ESP_LOGI(TAG, "eSpeak NG initialized (voice=en-us)");
  return ESP_OK;
}

bool text_to_kokoro_ids(const char* text, std::vector<int32_t>& ids) {
  ids.clear();
  if (!text || !*text) return false;

  std::string ipa;
  ipa.reserve(256);

  const void* tp = text;
  const int phoneme_mode = espeakPHONEMES_IPA | espeakPHONEMES_TIE | (static_cast<int>('^') << 8);
  int guard = 0;
  while (tp && *static_cast<const char*>(tp) && guard++ < 128) {
    const char* p0 = static_cast<const char*>(tp);
    const char* ph = espeak_TextToPhonemes(&tp, espeakCHARS_UTF8, phoneme_mode);
    const char* p1 = tp ? static_cast<const char*>(tp) : p0 + std::strlen(p0);
    if (ph && *ph) {
      // Strip parenthesized language-switch tags like "(en)".
      bool in_paren = false;
      for (const char* c = ph; *c; ++c) {
        if (*c == '(') {
          in_paren = true;
          continue;
        }
        if (*c == ')') {
          in_paren = false;
          continue;
        }
        if (!in_paren) ipa.push_back(*c);
      }
    }
    // Re-attach clause-ending punctuation so prosody/pauses match nano_frontend.
    char tc = 0;
    for (const char* q = p1 - 1; q >= p0; --q) {
      const char c = *q;
      if (c == '.' || c == ',' || c == '?' || c == '!' || c == ':' || c == ';') {
        tc = c;
        break;
      }
      if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '-') break;
    }
    if (tc) {
      ipa.push_back(tc);
    }
    if (tp && *static_cast<const char*>(tp)) {
      ipa.push_back(' ');
    }
  }

  apply_e2m(ipa);

  ids.push_back(1);  // <bos>
  const char* p = ipa.c_str();
  while (*p && ids.size() + 1 < NANO_DUR_MAX_TOKENS) {
    uint32_t cp = 0;
    const uint8_t c = static_cast<uint8_t>(*p);
    if (c < 0x80) {
      cp = c;
      p += 1;
    } else if ((c >> 5) == 6 && p[1]) {
      cp = ((c & 0x1FU) << 6) | (static_cast<uint8_t>(p[1]) & 0x3FU);
      p += 2;
    } else if ((c >> 4) == 14 && p[1] && p[2]) {
      cp = ((c & 0x0FU) << 12) | ((static_cast<uint8_t>(p[1]) & 0x3FU) << 6) |
           (static_cast<uint8_t>(p[2]) & 0x3FU);
      p += 3;
    } else if ((c >> 3) == 30 && p[1] && p[2] && p[3]) {
      cp = ((c & 0x07U) << 18) | ((static_cast<uint8_t>(p[1]) & 0x3FU) << 12) |
           ((static_cast<uint8_t>(p[2]) & 0x3FU) << 6) | (static_cast<uint8_t>(p[3]) & 0x3FU);
      p += 4;
    } else {
      ++p;
      continue;
    }
    const int id = lookup_vocab(cp);
    if (id >= 0) ids.push_back(static_cast<int32_t>(id));
  }
  ids.push_back(2);  // <eos>
  return ids.size() > 2;
}

struct SynthJob {
  const char* text = nullptr;
  PcmSink sink = nullptr;
  void* user = nullptr;
  SemaphoreHandle_t done_sem = nullptr;
  esp_err_t result = ESP_FAIL;
};

struct PcmBridge {
  PcmSink sink = nullptr;
  void* user = nullptr;
  std::array<int16_t, 512> buf{};
  int64_t sink_wait_us = 0;
};

int float_to_s16_cb(const float* pcm, int count, void* arg) {
  auto* bridge = static_cast<PcmBridge*>(arg);
  if (!bridge || !bridge->sink || count <= 0) return 0;

  int offset = 0;
  while (offset < count) {
    const int chunk = std::min<int>(count - offset, static_cast<int>(bridge->buf.size()));
    for (int i = 0; i < chunk; ++i) {
      const float s = pcm[offset + i];
      if (!std::isfinite(s)) return 1;
      bridge->buf[i] = static_cast<int16_t>(std::clamp(s, -1.0f, 1.0f) * 32767.0f);
    }
    const int64_t t0 = esp_timer_get_time();
    const int rc = bridge->sink(bridge->buf.data(), static_cast<size_t>(chunk), bridge->user);
    bridge->sink_wait_us += esp_timer_get_time() - t0;
    if (rc != 0) {
      return 1;
    }
    offset += chunk;
  }
  return 0;
}

void synth_worker(void* arg) {
  auto* job = static_cast<SynthJob*>(arg);

  if (esp_err_t err = ensure_espeak_init(); err != ESP_OK) {
    job->result = err;
    xSemaphoreGive(job->done_sem);
    vTaskDelete(nullptr);
    return;
  }

  std::vector<int32_t> ids;
  if (!text_to_kokoro_ids(job->text, ids)) {
    ESP_LOGW(TAG, "G2P produced no valid tokens for \"%s\"", job->text ? job->text : "");
    job->result = ESP_ERR_INVALID_ARG;
    xSemaphoreGive(job->done_sem);
    vTaskDelete(nullptr);
    return;
  }

  // Prefer internal SRAM for the bump arena so ESP32-S3 PIE SIMD runs at ~0.38x RTF;
  // fall back to PSRAM (scalar path) if internal SRAM is tight.
  void* arena = nullptr;
  size_t arena_size = 0;
  const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (free_int > kInternalReserveBytes + 96 * 1024) {
    arena_size = std::min({kPreferredArenaBytes, free_int - kInternalReserveBytes,
                           largest_int > 1024 ? largest_int - 1024 : 0}) &
                 ~size_t(15);
    if (arena_size >= 96 * 1024) {
      arena = heap_caps_aligned_alloc(16, arena_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
  }
  bool arena_internal = (arena != nullptr);
  if (!arena) {
    arena_size = kFallbackPsramArenaBytes;
    arena = heap_caps_aligned_alloc(16, arena_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  if (!arena) {
    ESP_LOGE(TAG, "Failed to allocate sanoTTS arena");
    job->result = ESP_ERR_NO_MEM;
    xSemaphoreGive(job->done_sem);
    vTaskDelete(nullptr);
    return;
  }

  uint64_t seed = 0x5A17C0FFEEULL;
  snt_nano_sha256_seed(job->text, &seed);

  PcmBridge bridge{.sink = job->sink, .user = job->user};
  snt_nano_config cfg = {
      .front_blob = kFrontBlob,
      .dec_blob = kModelBlob,
      .arena = arena,
      .arena_size = arena_size,
      .dur_override = nullptr,
      .noise_seed = seed,
  };
  const bool dual_core = snt_port_esp32s3_start_worker();
  snt_nano_stats stats = {};
  const int rc = snt_nano_synthesize(&cfg, ids.data(), static_cast<int>(ids.size()),
                                     &float_to_s16_cb, &bridge, &stats);
  snt_port_esp32s3_stop_worker();
  heap_caps_free(arena);

  if (rc == 1) {
    ESP_LOGD(TAG, "snt_nano_synthesize aborted by sink");
    job->result = ESP_ERR_NOT_FINISHED;
  } else if (rc != 0) {
    ESP_LOGE(TAG, "snt_nano_synthesize failed (rc=%d, tokens=%u, arena=%u B %s)", rc,
             static_cast<unsigned>(ids.size()), static_cast<unsigned>(arena_size),
             arena_internal ? "SRAM" : "PSRAM");
    job->result = ESP_FAIL;
  } else {
    const float audio_s = static_cast<float>(stats.samples) / static_cast<float>(kSampleRateHz);
    const float wall_s = static_cast<float>(stats.elapsed_us) / 1e6f;
    const float cpu_s =
        static_cast<float>(std::max<int64_t>(0, stats.elapsed_us - bridge.sink_wait_us)) / 1e6f;
    ESP_LOGI(TAG,
             "Synthesized %.2fs in %.2fs cpu / %.2fs wall (RTF=%.2f, %d MHz, %d-core, peak=%u B %s, "
             "stack_hwm=%lu B)",
             audio_s, cpu_s, wall_s, audio_s > 0.0f ? (cpu_s / audio_s) : 0.0f,
             static_cast<int>(esp_clk_cpu_freq() / 1000000), dual_core ? 2 : 1,
             static_cast<unsigned>(stats.arena_peak), arena_internal ? "SRAM" : "PSRAM",
             static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
    job->result = ESP_OK;
  }

  xSemaphoreGive(job->done_sem);
  vTaskDelete(nullptr);
}

}  // namespace

esp_err_t synthesize_blocking(const char* text, PcmSink sink, void* user) {
  if (!text || !*text || !sink) return ESP_ERR_INVALID_ARG;

  SemaphoreHandle_t sem = xSemaphoreCreateBinary();
  if (!sem) return ESP_ERR_NO_MEM;

  SynthJob job{
      .text = text,
      .sink = sink,
      .user = user,
      .done_sem = sem,
      .result = ESP_FAIL,
  };

  // Pin synthesis coordinator to Core 0 so the Core-1 parallel worker uses g_scr[1] exclusively.
  BaseType_t ok =
      xTaskCreatePinnedToCore(&synth_worker, "sanotts", kWorkerStackBytes, &job, 3, nullptr, 0);
  if (ok != pdPASS) {
    vSemaphoreDelete(sem);
    ESP_LOGE(TAG, "Failed to spawn sanotts worker task");
    return ESP_ERR_NO_MEM;
  }

  xSemaphoreTake(sem, portMAX_DELAY);
  vSemaphoreDelete(sem);
  return job.result;
}

}  // namespace cardie::sanotts
