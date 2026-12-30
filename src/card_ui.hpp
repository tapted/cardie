#pragma once

#include <cstdint>
#include <ctime>
#include <optional>
#include <string_view>

#include "halpp/system/board_power.hpp"

namespace cardie {

struct CardData {
  std::optional<float> temp_c;
  std::optional<float> humidity_pct;
  std::optional<float> battery_v;
  std::optional<uint8_t> battery_pct;
  struct tm rtc_time {};
  bool rtc_valid = false;
  uint32_t wake_count = 0;
  halpp::WakeSource wake_source = halpp::WakeSource::ColdBoot;
};

// Renders the 200x200 4-color (Black/White/Yellow/Red) Sensor & Clock Card into LVGL.
// Caller must invoke Display::instance().refresh_now() to commit to the e-Paper panel.
void render_sensor_card(const CardData& data);

// Renders a centered status screen (e.g. Power Off, Wi-Fi/OTA Ready) with an accent banner.
void render_status_card(const char* title, const char* subtitle, uint32_t accent_hex = 0xFFD000);

// Renders a high-contrast black-on-white QR code (e.g. Wi-Fi DPP provisioning) with a title.
void render_qr_card(const char* title, std::string_view payload);

}  // namespace cardie
