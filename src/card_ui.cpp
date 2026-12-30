#include "card_ui.hpp"

#include <cstdio>
#include <lvgl.h>

#include "halpp/display/display.hpp"
#include "lvly/container.h"
#include "lvly/label.h"
#include "lvly/qrcode.h"
#include "lvly/screen.h"

namespace cardie {
namespace {

constexpr uint32_t kBlack = 0x000000;
constexpr uint32_t kWhite = 0xFFFFFF;
constexpr uint32_t kYellow = 0xFFE600;
constexpr uint32_t kRed = 0xDC1414;

lvly::Screen reset_active_screen() {
  auto scr = lvly::Screen::active();
  lv_obj_clean(scr.get_lv_obj());
  lv_obj_set_scrollable(scr.get_lv_obj(), false);
  scr.bg_color(kWhite).bg_opa(LV_OPA_COVER).pad(0);
  return scr;
}

}  // namespace

void render_sensor_card(const CardData& data) {
  halpp::Display::Guard lock;
  auto scr = reset_active_screen();

  auto root = lvly::Container::column(scr, {.main = lvly::FlexAlign::SpaceBetween,
                                            .cross = lvly::FlexAlign::Center,
                                            .gap = 0})
                  .fill_parent()
                  .bg_color(kWhite)
                  .bg_opa(LV_OPA_COVER);

  // --- Header Bar (Black banner with RTC time & battery pill) ---
  auto header = lvly::Container::row(root, {.main = lvly::FlexAlign::SpaceBetween,
                                            .cross = lvly::FlexAlign::Center,
                                            .gap = 4})
                    .size(lvly::Full, 34)
                    .bg_color(kBlack)
                    .bg_opa(LV_OPA_COVER)
                    .pad({.hor = 8, .ver = 4});

  char time_buf[16];
  if (data.rtc_valid) {
    std::snprintf(time_buf, sizeof(time_buf), "%02d:%02d", data.rtc_time.tm_hour,
                  data.rtc_time.tm_min);
  } else {
    std::snprintf(time_buf, sizeof(time_buf), "--:--");
  }
  lvly::Label::create(header)
      .text_str(time_buf)
      .text_color(kWhite)
      .text_font(&lv_font_montserrat_20);

  char bat_buf[20];
  uint32_t bat_bg = kWhite;
  uint32_t bat_fg = kBlack;
  if (data.battery_pct) {
    std::snprintf(bat_buf, sizeof(bat_buf), "%u%%", static_cast<unsigned>(*data.battery_pct));
    if (*data.battery_pct <= 15) {
      bat_bg = kRed;
      bat_fg = kWhite;
    } else if (*data.battery_pct <= 35) {
      bat_bg = kYellow;
      bat_fg = kBlack;
    }
  } else {
    std::snprintf(bat_buf, sizeof(bat_buf), "BAT?");
    bat_bg = kYellow;
  }

  auto bat_pill = lvly::Container::create(header)
                      .bg_color(bat_bg)
                      .bg_opa(LV_OPA_COVER)
                      .radius(4)
                      .pad({.hor = 6, .ver = 2});
  lvly::Label::create(bat_pill)
      .text_str(bat_buf)
      .text_color(bat_fg)
      .text_font(&lv_font_montserrat_14);

  // --- Main Sensor Panel (Temperature & Humidity) ---
  auto body = lvly::Container::column(root, {.main = lvly::FlexAlign::Center,
                                             .cross = lvly::FlexAlign::Center,
                                             .gap = 6})
                  .size(lvly::Full, 128)
                  .pad({.hor = 8, .ver = 6});

  char temp_buf[24];
  uint32_t temp_color = kBlack;
  if (data.temp_c) {
    std::snprintf(temp_buf, sizeof(temp_buf), "%.1f C", static_cast<double>(*data.temp_c));
    if (*data.temp_c >= 30.0f) {
      temp_color = kRed;
    }
  } else {
    std::snprintf(temp_buf, sizeof(temp_buf), "ERR");
    temp_color = kRed;
  }
  lvly::Label::create(body)
      .text_str(temp_buf)
      .text_color(temp_color)
      .text_font(&lv_font_montserrat_36);

  char rh_buf[32];
  if (data.humidity_pct) {
    std::snprintf(rh_buf, sizeof(rh_buf), "Humidity  %.0f%%",
                  static_cast<double>(*data.humidity_pct));
  } else {
    std::snprintf(rh_buf, sizeof(rh_buf), "SHTC3 Unavailable");
  }
  auto rh_badge = lvly::Container::create(body)
                      .bg_color(kYellow)
                      .bg_opa(LV_OPA_COVER)
                      .border({.width = 2, .color = kBlack})
                      .radius(6)
                      .pad({.hor = 10, .ver = 4});
  lvly::Label::create(rh_badge)
      .text_str(rh_buf)
      .text_color(kBlack)
      .text_font(&lv_font_montserrat_16);

  if (data.battery_v) {
    char volt_buf[24];
    std::snprintf(volt_buf, sizeof(volt_buf), "%.2f V", static_cast<double>(*data.battery_v));
    lvly::Label::create(body)
        .text_str(volt_buf)
        .text_color(kBlack)
        .text_font(&lv_font_montserrat_14);
  }

  // --- Footer Bar (Date, wake count & source) ---
  auto footer = lvly::Container::row(root, {.main = lvly::FlexAlign::SpaceBetween,
                                            .cross = lvly::FlexAlign::Center,
                                            .gap = 4})
                    .size(lvly::Full, 38)
                    .bg_color(kWhite)
                    .bg_opa(LV_OPA_COVER)
                    .border({.width = 2, .color = kBlack, .side = LV_BORDER_SIDE_TOP})
                    .pad({.hor = 8, .ver = 4});

  char date_buf[40];
  if (data.rtc_valid && data.rtc_time.tm_year >= 120) {
    std::snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d", data.rtc_time.tm_year + 1900,
                  data.rtc_time.tm_mon + 1, data.rtc_time.tm_mday);
  } else {
    std::snprintf(date_buf, sizeof(date_buf), "BOOT=WiFi");
  }
  lvly::Label::create(footer)
      .text_str(date_buf)
      .text_color(kBlack)
      .text_font(&lv_font_montserrat_12);

  char wake_buf[24];
  std::snprintf(wake_buf, sizeof(wake_buf), "#%lu %s",
                static_cast<unsigned long>(data.wake_count),
                halpp::wake_source_name(data.wake_source));
  lvly::Label::create(footer)
      .text_str(wake_buf)
      .text_color(kBlack)
      .text_font(&lv_font_montserrat_12);
}

void render_status_card(const char* title, const char* subtitle, uint32_t accent_hex) {
  halpp::Display::Guard lock;
  auto scr = reset_active_screen();

  auto root = lvly::Container::column(scr, {.main = lvly::FlexAlign::SpaceBetween,
                                            .cross = lvly::FlexAlign::Center,
                                            .gap = 0})
                  .fill_parent();

  auto banner = lvly::Container::row(root, {.main = lvly::FlexAlign::Center,
                                            .cross = lvly::FlexAlign::Center})
                    .size(lvly::Full, 44)
                    .bg_color(accent_hex)
                    .bg_opa(LV_OPA_COVER)
                    .border({.width = 2, .color = kBlack, .side = LV_BORDER_SIDE_BOTTOM});

  const uint32_t title_fg = (accent_hex == kRed || accent_hex == kBlack) ? kWhite : kBlack;
  lvly::Label::create(banner)
      .text_str(title)
      .text_color(title_fg)
      .text_font(&lv_font_montserrat_20);

  auto body = lvly::Container::column(root, {.main = lvly::FlexAlign::Center,
                                             .cross = lvly::FlexAlign::Center})
                  .size(lvly::Full, 156)
                  .pad({.hor = 12, .ver = 12});

  lvly::Label::create(body)
      .text_str(subtitle)
      .text_color(kBlack)
      .text_font(&lv_font_montserrat_16)
      .text_align(lvly::Align::Center)
      .width(176);
}

void render_qr_card(const char* title, std::string_view payload) {
  halpp::Display::Guard lock;
  auto scr = reset_active_screen();

  auto root = lvly::Container::column(scr, {.main = lvly::FlexAlign::Center,
                                            .cross = lvly::FlexAlign::Center,
                                            .gap = 8})
                  .fill_parent()
                  .pad(6);

  lvly::Label::create(root)
      .text_str(title)
      .text_color(kBlack)
      .text_font(&lv_font_montserrat_14);

  auto qr = lvly::QrCode::create(root).qr_size(156).dark_color(kBlack).light_color(kWhite);
  qr.update(payload);
}

}  // namespace cardie
