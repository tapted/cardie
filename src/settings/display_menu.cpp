#include "settings/display_menu.hpp"

#include <array>
#include <cstdio>
#include <esp_log.h>

#include "halpp/display/default_display.hpp"
#include "settings/menu_context.hpp"

static constexpr char TAG[] = "cardie::settings::display";

namespace cardie::settings {
namespace {

void run_refresh_benchmark(MenuContext& state, const char* label, halpp::EpdRefreshMode mode,
                           halpp::EpdPllRate pll, uint8_t fast_temp_code, bool narrow_ptl) {
  auto& epd = halpp::default_display();
  epd.wait_for_commit();
  epd.set_refresh_mode(mode);
  epd.set_pll_rate(pll);
  epd.set_fast_temp_code(fast_temp_code);
  if (narrow_ptl) {
    // Narrow 16 px wide strip covering only the top two radio-circle indicators (x=8..23).
    epd.set_partial_window(8, 36, 16, 60);
  } else {
    epd.set_partial_mode(halpp::EpdPartialMode::Off);
  }

  ESP_LOGI(TAG, "Benchmarking %s...", label);
  state.speak_blocking(label).log_error(TAG, "speak benchmark label");
  // Cut the audio rail during the ~17-20 s e-Paper refresh so light sleep can engage.
  state.speech->release_audio();

  epd.commit(mode, /*force=*/true).log_error(TAG, "benchmark commit failed");
  const uint32_t ms = epd.last_commit_duration_ms();
  const float secs = static_cast<float>(ms) / 1000.0f;
  ESP_LOGI(TAG, "Benchmark [%s] completed in %lu ms (%.1f s)", label,
           static_cast<unsigned long>(ms), static_cast<double>(secs));

  // Restore Auto-PTL after the benchmark so subsequent menu taps diff cleanly.
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);

  char msg[64];
  std::snprintf(msg, sizeof(msg), "%.1f seconds.", static_cast<double>(secs));
  state.speak_blocking(msg).log_error(TAG, "speak benchmark result");
}

void on_bench_std_120(void* ctx) {
  run_refresh_benchmark(*static_cast<MenuContext*>(ctx), "Standard one twenty hertz",
                        halpp::EpdRefreshMode::Standard, halpp::EpdPllRate::Hz120, 0x5D, false);
}

void on_bench_fast_7f(void* ctx) {
  run_refresh_benchmark(*static_cast<MenuContext*>(ctx), "Fast seven F",
                        halpp::EpdRefreshMode::Fast, halpp::EpdPllRate::Hz120, 0x7F, false);
}

void on_bench_ptl_gutter(void* ctx) {
  run_refresh_benchmark(*static_cast<MenuContext*>(ctx), "Partial gutter",
                        halpp::EpdRefreshMode::Fast, halpp::EpdPllRate::Hz120, 0x5D, true);
}

void on_reset_display_mode(void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  auto& epd = halpp::default_display();
  epd.set_refresh_mode(halpp::EpdRefreshMode::Standard);
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);
  state->force_redraw = true;
  state->needs_redraw = true;
  state->speak_blocking("Reset to standard.").log_error(TAG, "speak reset");
}

constexpr std::array<lvly::EpdMenuItem, 4> kDisplayTestItems = {{
    {.label = "Std 120 Hz", .on_activate = &on_bench_std_120},
    {.label = "Fast 0x7F", .on_activate = &on_bench_fast_7f},
    {.label = "PTL Gutter", .on_activate = &on_bench_ptl_gutter},
    {.label = "Reset Mode", .on_activate = &on_reset_display_mode},
}};

constexpr std::array<lvly::EpdMenuItem, 1> kDisplayItems = {{
    {.label = "Display Test", .submenu = kDisplayTestItems},
}};

}  // namespace

std::span<const lvly::EpdMenuItem> display_menu_items() {
  return kDisplayItems;
}

}  // namespace cardie::settings
