#include "settings/audio_menu.hpp"

#include <array>
#include <cstdio>
#include <esp_log.h>

#include "settings/menu_context.hpp"
#include "settings/settings.hpp"

static constexpr char TAG[] = "cardie::settings::audio";

namespace cardie::settings {
namespace {

void format_volume_parent(const lvly::EpdMenuItem& /*item*/, lvly::Label& lbl, void* ctx) {
  const auto* state = static_cast<const MenuContext*>(ctx);
  lbl.text_fmt("Volume (%u%%)", static_cast<unsigned>(state->volume_pct));
}

void format_volume_item(const lvly::EpdMenuItem& item, lvly::Label& lbl, void* ctx) {
  const auto* state = static_cast<const MenuContext*>(ctx);
  if (item.tag == static_cast<int32_t>(state->volume_pct)) {
    lbl.text_fmt("%s*", item.label);
  } else {
    lbl.text_static(item.label);
  }
}

void format_tts_item(const lvly::EpdMenuItem& item, lvly::Label& lbl, void* ctx) {
  const auto* state = static_cast<const MenuContext*>(ctx);
  if (item.tag == static_cast<int32_t>(state->tts_mode)) {
    lbl.text_fmt("%s*", item.label);
  } else {
    lbl.text_static(item.label);
  }
}

void on_set_volume(const lvly::EpdMenuItem& item, void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  const auto volume_pct = static_cast<uint8_t>(item.tag);
  save_volume(volume_pct).log_error(TAG, "save_volume");
  state->volume_pct = volume_pct;
  state->menu->refresh_labels();
  state->needs_redraw = true;

  ESP_LOGI(TAG, "Volume set to %u%%", static_cast<unsigned>(volume_pct));
  char phrase[32];
  std::snprintf(phrase, sizeof(phrase), "Volume %u percent.", static_cast<unsigned>(volume_pct));
  state->speak_async(phrase).log_error(TAG, "speak volume");
}

void on_set_tts_mode(const lvly::EpdMenuItem& item, void* ctx) {
  auto* state = static_cast<MenuContext*>(ctx);
  const auto mode = static_cast<TtsMode>(item.tag);
  save_tts_mode(mode).log_error(TAG, "save_tts_mode");
  state->tts_mode = mode;
  state->menu->refresh_labels();
  state->needs_redraw = true;

  ESP_LOGI(TAG, "TTS mode set to %s", tts_mode_name(mode));
  state->speak_async(item.label).log_error(TAG, "speak tts mode");
}

constexpr std::array<lvly::EpdMenuItem, 4> kVolumeItems = {{
    {
        .label = "50%",
        .on_item_activate = &on_set_volume,
        .format_label = &format_volume_item,
        .tag = 50,
    },
    {
        .label = "75%",
        .on_item_activate = &on_set_volume,
        .format_label = &format_volume_item,
        .tag = 75,
    },
    {
        .label = "90%",
        .on_item_activate = &on_set_volume,
        .format_label = &format_volume_item,
        .tag = 90,
    },
    {
        .label = "100%",
        .on_item_activate = &on_set_volume,
        .format_label = &format_volume_item,
        .tag = 100,
    },
}};

}  // namespace

const std::array<lvly::EpdMenuItem, 4> kAudioMenuItems = {{
    {
        .label = "Volume",
        .format_label = &format_volume_parent,
        .submenu = kVolumeItems,
    },
    {
        .label = "Speak to 7pm",
        .on_item_activate = &on_set_tts_mode,
        .format_label = &format_tts_item,
        .tag = static_cast<int32_t>(TtsMode::Daytime),
    },
    {
        .label = "Speak Always",
        .on_item_activate = &on_set_tts_mode,
        .format_label = &format_tts_item,
        .tag = static_cast<int32_t>(TtsMode::Always),
    },
    {
        .label = "Speak Never",
        .on_item_activate = &on_set_tts_mode,
        .format_label = &format_tts_item,
        .tag = static_cast<int32_t>(TtsMode::Never),
    },
}};

}  // namespace cardie::settings
