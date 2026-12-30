#pragma once

#include <cstddef>
#include <cstdint>
#include <esp_err.h>

namespace cardie::sanotts {

inline constexpr uint32_t kSampleRateHz = 24000;

// Streaming PCM callback invoked during synthesis with mono signed 16-bit 24 kHz samples.
// Return 0 to continue, non-zero to abort.
using PcmSink = int (*)(const int16_t* samples, size_t count, void* user);

// Synthesizes a single English UTF-8 utterance using eSpeak NG G2P + sanoTTS en_us_e12nano
// (294k params, Kokoro af_heart lineage, 24 kHz mono, ESP32-S3 PIE SIMD).
// Runs on a temporary high-stack worker task (eSpeak MakePhonemeList requires >32 KiB stack)
// and frees its arena before returning.
esp_err_t synthesize_blocking(const char* text, PcmSink sink, void* user);

}  // namespace cardie::sanotts
