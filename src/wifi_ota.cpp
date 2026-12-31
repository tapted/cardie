#include "wifi_ota.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <esp_dpp.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mqtt_client.h>
#include <string>

#include "card_ui.hpp"
#include "espbase/boot/network_logger.hpp"
#include "espbase/main_loop.hpp"
#include "espbase/nvs_store.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/network/net_stack.hpp"
#include "halpp/network/ntp_client.hpp"
#include "halpp/network/wifi.hpp"
#include "halpp/rtc/pcf85063.hpp"
#include "halpp/system/board_power.hpp"
#include "happy/transports/mqtt_device.hpp"

#if __has_include("network/ssid.h")
#include "network/ssid.h"
#endif

#if __has_include("network/mqtt_config.h")
#include "network/mqtt_config.h"
#endif

#ifdef WIFI_SSID
static constexpr const char* kDefaultWifiSsid = WIFI_SSID;
#else
static constexpr const char* kDefaultWifiSsid = nullptr;
#endif
#ifdef WIFI_PASS
static constexpr const char* kDefaultWifiPass = WIFI_PASS;
#else
static constexpr const char* kDefaultWifiPass = nullptr;
#endif
#ifndef TIMEZONE
#define TIMEZONE "AEST-10AEDT,M10.1.0,M4.1.0/3"
#endif

static constexpr char TAG[] = "cardie::wifi_ota";

HAPPY_DEFINE_DEVICE(cardie_device, HAPPY::Transports::MqttDevice,
                    {
                        .identifiers = "cardie",
                        .name = "Cardie",
                        .manufacturer = "Waveshare",
                        .model = "ESP32-S3 ePaper 1.54G V2",
                        .append_mac_chars = 4,
                    });

namespace cardie {
namespace {

constexpr uint32_t kWifiIdleTimeoutMs = 180000;  // 3 minutes before returning to menu
constexpr uint32_t kPollMs = 50;
constexpr uint32_t kLedToggleMs = 500;

enum class UiPhase : uint8_t {
  Connecting = 0,
  ProvisioningQr,
  Ready,
  NtpSynced,
  Error,
};

halpp::NetStack g_net_stack;
halpp::NtpClient g_ntp;
halpp::WifiSta g_wifi;

bool g_stack_started = false;
bool g_main_loop_started = false;
bool g_logger_initialized = false;
bool g_http_logger_started = false;
#ifdef CARDIE_MQTT_URI
bool g_mqtt_started = false;
#endif

portMUX_TYPE g_state_mux = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> g_connected{false};
std::atomic<bool> g_ui_dirty{false};
UiPhase g_ui_phase = UiPhase::Connecting;
char g_ip_str[IP4ADDR_STRLEN_MAX] = {};
std::string g_qr_payload;
struct tm g_synced_tm{};

void ensure_main_loop_task() {
  if (g_main_loop_started) return;
  BaseType_t res =
      xTaskCreate([](void*) { main_loop.run_forever(); }, "main_loop", 6144, nullptr, 4, nullptr);
  if (res == pdPASS) {
    g_main_loop_started = true;
  } else {
    ESP_LOGE(TAG, "Failed to start main_loop task");
  }
}

void on_ntp_synced(struct timeval* tv, void* /*ctx*/) {
  if (!tv) return;

  time_t now = 0;
  struct tm local_tm{};
  time(&now);
  localtime_r(&now, &local_tm);

  if (halpp::Pcf85063A::has_default_instance()) {
    if (EspError err = halpp::Pcf85063A::default_instance().set_datetime(&local_tm)) {
      err.log(TAG, "Failed to write NTP time to PCF85063A");
    } else {
      ESP_LOGI(TAG, "Synced PCF85063A RTC: %04d-%02d-%02d %02d:%02d:%02d", local_tm.tm_year + 1900,
               local_tm.tm_mon + 1, local_tm.tm_mday, local_tm.tm_hour, local_tm.tm_min,
               local_tm.tm_sec);
    }
  }

  portENTER_CRITICAL(&g_state_mux);
  g_synced_tm = local_tm;
  g_ui_phase = UiPhase::NtpSynced;
  portEXIT_CRITICAL(&g_state_mux);
  g_ui_dirty.store(true, std::memory_order_release);
}

void ensure_network_stack() {
  if (g_stack_started) return;

  NvsStore::init_flash().log_error(TAG, "NvsStore::init_flash");
  setenv("TZ", TIMEZONE, 1);
  tzset();

  if (!g_logger_initialized) {
    initialize_network_logger(4096, false);
    g_logger_initialized = true;
  }
  esp_log_level_set("wifi", ESP_LOG_WARN);
  esp_log_level_set("wifi_init", ESP_LOG_WARN);

  ensure_main_loop_task();

  if (EspError err = g_net_stack.start()) {
    err.log(TAG, "NetStack::start failed");
  }
  if (EspError err = g_ntp.init({
          .server = "pool.ntp.org",
          .on_sync = &on_ntp_synced,
      })) {
    err.log(TAG, "NtpClient::init failed");
  }

  g_stack_started = true;
}

void on_wifi_ready(EspResult<std::string> qrcode, void* /*ctx*/) {
  if (!qrcode) {
    qrcode.strip().log_error(TAG, "Wi-Fi init / DPP provisioning failed");
    portENTER_CRITICAL(&g_state_mux);
    g_ui_phase = UiPhase::Error;
    portEXIT_CRITICAL(&g_state_mux);
    g_ui_dirty.store(true, std::memory_order_release);
    return;
  }

  if (qrcode->empty()) {
    ESP_LOGI(TAG, "Wi-Fi credentials available; connecting to AP");
    return;
  }

  ESP_LOGI(TAG, "DPP provisioning QR code ready");
  portENTER_CRITICAL(&g_state_mux);
  g_qr_payload = *qrcode;
  g_ui_phase = UiPhase::ProvisioningQr;
  portEXIT_CRITICAL(&g_state_mux);
  g_ui_dirty.store(true, std::memory_order_release);
}

void on_wifi_got_ip(const esp_netif_ip_info_t& ip_info, void* /*ctx*/) {
  char ip_buf[IP4ADDR_STRLEN_MAX] = {};
  esp_ip4addr_ntoa(&ip_info.ip, ip_buf, sizeof(ip_buf));

  portENTER_CRITICAL(&g_state_mux);
  std::strncpy(g_ip_str, ip_buf, sizeof(g_ip_str) - 1);
  g_ip_str[sizeof(g_ip_str) - 1] = '\0';
  g_ui_phase = UiPhase::Ready;
  portEXIT_CRITICAL(&g_state_mux);
  g_connected.store(true, std::memory_order_release);
  g_ui_dirty.store(true, std::memory_order_release);

  g_ntp.start();

  if (!g_http_logger_started) {
    if (auto server = install_network_logger_routes(nullptr); !server) {
      server.strip().log_error(TAG, "Failed to start network logger HTTP");
    } else {
      g_http_logger_started = true;
    }
  }

#ifdef CARDIE_MQTT_URI
  if (!g_mqtt_started) {
    esp_mqtt_client_config_t mqtt_cfg = {};
    mqtt_cfg.broker.address.uri = CARDIE_MQTT_URI;
    mqtt_cfg.outbox.limit = 8192;
#ifdef CARDIE_MQTT_USER
    mqtt_cfg.credentials.username = CARDIE_MQTT_USER;
#endif
#ifdef CARDIE_MQTT_PASS
    mqtt_cfg.credentials.authentication.password = CARDIE_MQTT_PASS;
#endif
    if (cardie_device.begin(mqtt_cfg).log_error(TAG, "Failed to start HAPPY MQTT client")) {
      g_mqtt_started = true;
    }
  }
#else
  ESP_LOGI(TAG, "No src/network/mqtt_config.h defined; running Wi-Fi + NTP + HTTP log mode");
#endif
}

void on_wifi_disconnected(void* /*ctx*/) {
  g_connected.store(false, std::memory_order_release);
  portENTER_CRITICAL(&g_state_mux);
  g_ip_str[0] = '\0';
  portEXIT_CRITICAL(&g_state_mux);
}

void render_current_ui() {
  UiPhase phase;
  char ip_buf[IP4ADDR_STRLEN_MAX] = {};
  std::string qr;
  struct tm synced_tm{};

  portENTER_CRITICAL(&g_state_mux);
  phase = g_ui_phase;
  std::strncpy(ip_buf, g_ip_str, sizeof(ip_buf) - 1);
  if (phase == UiPhase::ProvisioningQr) {
    qr = g_qr_payload;
  }
  synced_tm = g_synced_tm;
  portEXIT_CRITICAL(&g_state_mux);

  switch (phase) {
    case UiPhase::Connecting:
      render_status_card("Wi-Fi / OTA", "Connecting to Wi-Fi...\nSyncing NTP & OTA.\n\nBOOT: Back",
                         0xFFE600);
      break;
    case UiPhase::ProvisioningQr:
      ESP_LOGI(TAG, "Rendering Wi-Fi DPP provisioning QR code on e-Paper");
      render_qr_card("Scan to Provision Wi-Fi", qr);
      break;
    case UiPhase::Ready: {
      char msg[112];
      std::snprintf(msg, sizeof(msg), "IP: %s\n\nReady for NTP / OTA.\nPress BOOT to return.",
                    ip_buf[0] ? ip_buf : "-");
      render_status_card("Wi-Fi Ready", msg, 0xFFE600);
      break;
    }
    case UiPhase::NtpSynced: {
      char msg[120];
      std::snprintf(
          msg, sizeof(msg), "IP: %s\nRTC: %02d:%02d:%02d\n\nReady for OTA.\nPress BOOT to return.",
          ip_buf[0] ? ip_buf : "-", synced_tm.tm_hour, synced_tm.tm_min, synced_tm.tm_sec);
      render_status_card("NTP Synced", msg, 0xFFE600);
      break;
    }
    case UiPhase::Error:
      render_status_card("Wi-Fi Error", "Failed to start Wi-Fi.\n\nPress BOOT to return.",
                         0xDC1414);
      break;
  }

  halpp::default_display()
      .refresh_async(halpp::EpdRefreshMode::Fast)
      .log_error(TAG, "refresh_async failed");
}

void wait_for_boot_release() {
  while (halpp::BoardPower::is_boot_button_pressed()) {
    vTaskDelay(pdMS_TO_TICKS(20) + 1);
  }
  vTaskDelay(pdMS_TO_TICKS(50) + 1);
}

}  // namespace

bool is_wifi_connected() {
  return g_connected.load(std::memory_order_acquire);
}

bool get_wifi_ip_address(char* buf, size_t buf_len) {
  if (!buf || buf_len == 0) return false;
  portENTER_CRITICAL(&g_state_mux);
  const bool connected = g_connected.load(std::memory_order_acquire) && g_ip_str[0] != '\0';
  if (connected) {
    std::strncpy(buf, g_ip_str, buf_len - 1);
    buf[buf_len - 1] = '\0';
  } else {
    buf[0] = '\0';
  }
  portEXIT_CRITICAL(&g_state_mux);
  return connected;
}

void run_wifi_ota_mode(bool force_provision) {
  ESP_LOGI(TAG, "Entering Wi-Fi / OTA mode (force_provision=%d)", force_provision);
  halpp::BoardPower::set_status_led(true);

  ensure_network_stack();

  if (force_provision) {
    if (g_wifi.is_provisioning()) {
      esp_supp_dpp_stop_listen();
      esp_supp_dpp_deinit();
    }
    g_wifi.reset();
    g_connected.store(false, std::memory_order_release);
    portENTER_CRITICAL(&g_state_mux);
    g_ip_str[0] = '\0';
    g_qr_payload.clear();
    g_ui_phase = UiPhase::Connecting;
    portEXIT_CRITICAL(&g_state_mux);
    g_ui_dirty.store(false, std::memory_order_release);

    render_status_card("Provision Wi-Fi", "Starting DPP QR...\n\nPress BOOT to cancel.", 0xFFE600);
    halpp::default_display()
        .refresh_async(halpp::EpdRefreshMode::Fast)
        .log_error(TAG, "refresh_async(Provision) failed");

    g_wifi.start({
        .ssid = nullptr,
        .password = nullptr,
        .ignore_stored_credentials = true,
        .on_ready = &on_wifi_ready,
        .on_got_ip = &on_wifi_got_ip,
        .on_disconnected = &on_wifi_disconnected,
        .ctx = nullptr,
    });
  } else if (is_wifi_connected()) {
    g_ui_dirty.store(true, std::memory_order_release);
  } else {
    if (g_wifi.is_provisioning()) {
      esp_supp_dpp_stop_listen();
      esp_supp_dpp_deinit();
      g_wifi.reset();
    }
    portENTER_CRITICAL(&g_state_mux);
    g_ui_phase = UiPhase::Connecting;
    portEXIT_CRITICAL(&g_state_mux);
    g_ui_dirty.store(true, std::memory_order_release);

    g_wifi.start({
        .ssid = kDefaultWifiSsid,
        .password = kDefaultWifiPass,
        .ignore_stored_credentials = false,
        .on_ready = &on_wifi_ready,
        .on_got_ip = &on_wifi_got_ip,
        .on_disconnected = &on_wifi_disconnected,
        .ctx = nullptr,
    });
  }

  bool led_state = true;
  bool boot_released = !halpp::BoardPower::is_boot_button_pressed();
  uint32_t elapsed_ms = 0;
  uint32_t led_elapsed_ms = 0;

  while (elapsed_ms < kWifiIdleTimeoutMs) {
    if (g_ui_dirty.exchange(false, std::memory_order_acq_rel)) {
      elapsed_ms = 0;
      render_current_ui();
    }

    const bool boot_pressed = halpp::BoardPower::is_boot_button_pressed();
    if (!boot_pressed) {
      boot_released = true;
    } else if (boot_released) {
      ESP_LOGI(TAG, "BOOT pressed; returning from Wi-Fi / OTA screen");
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(kPollMs) + 1);
    elapsed_ms += kPollMs;
    led_elapsed_ms += kPollMs;
    if (led_elapsed_ms >= kLedToggleMs) {
      led_elapsed_ms = 0;
      led_state = !led_state;
      halpp::BoardPower::set_status_led(led_state);
    }
  }

  halpp::BoardPower::set_status_led(false);
  wait_for_boot_release();
  halpp::default_display().wait_for_commit();
}

}  // namespace cardie
