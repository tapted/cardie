#include "wifi_ota.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <esp_dpp.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <memory>
#include <mqtt_client.h>
#include <optional>
#include <string>

#include "card_ui.hpp"
#include "espbase/boot/network_logger.hpp"
#include "espbase/main_loop.hpp"
#include "espbase/main_loop_task.hpp"
#include "espbase/nvs_store.hpp"
#include "halpp/config.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/gpio/debounced_input.hpp"
#include "halpp/network/net_stack.hpp"
#include "halpp/network/ntp_client.hpp"
#include "halpp/network/wifi.hpp"
#include "halpp/rtc/pcf85063.hpp"
#include "halpp/system/board_power.hpp"
#include "happy/transports/mqtt_device.hpp"
#include "memo_store.hpp"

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
constexpr uint32_t kLedToggleMs = 500;
constexpr uint32_t kDebounceMs = 30;

enum class UiPhase : uint8_t {
  Connecting = 0,
  ProvisioningQr,
  Ready,
  NtpSynced,
  Error,
};

// Lazily allocated on first Wi-Fi use so normal offline wakes pay zero RAM for network objects.
struct WifiServices {
  halpp::NetStack net_stack;
  halpp::NtpClient ntp;
  halpp::WifiSta wifi;
  bool http_logger_started = false;
#ifdef CARDIE_MQTT_URI
  bool mqtt_started = false;
#endif
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  std::atomic<bool> connected{false};
  UiPhase phase = UiPhase::Connecting;
  char ip_str[IP4ADDR_STRLEN_MAX] = {};
  std::string qr_payload;
  struct tm synced_tm{};
};

std::unique_ptr<WifiServices> g_services;

// Transient overlay active only while the Wi-Fi status / QR screen is shown.
struct WifiOverlay {
  MainLoopTask<WifiOverlay> task;
  std::optional<halpp::gpio::DebouncedInput> boot_btn;
  void (*on_done)(void*) = nullptr;
  void* on_done_ctx = nullptr;
  int64_t idle_deadline_us = 0;
  bool led_state = true;
  bool boot_released = false;
  bool exit_on_release = false;
  bool stopping = false;
};

std::unique_ptr<WifiOverlay> g_overlay;

void render_current_ui() {
  if (!g_services || !g_overlay || g_overlay->stopping) return;

  UiPhase phase;
  char ip_buf[IP4ADDR_STRLEN_MAX] = {};
  std::string qr;
  struct tm synced_tm{};

  portENTER_CRITICAL(&g_services->mux);
  phase = g_services->phase;
  std::strncpy(ip_buf, g_services->ip_str, sizeof(ip_buf) - 1);
  if (phase == UiPhase::ProvisioningQr) {
    qr = g_services->qr_payload;
  }
  synced_tm = g_services->synced_tm;
  portEXIT_CRITICAL(&g_services->mux);

  g_overlay->idle_deadline_us =
      esp_timer_get_time() + static_cast<int64_t>(kWifiIdleTimeoutMs) * 1000LL;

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

void render_ui_on_main_loop(void*) {
  render_current_ui();
}

void on_ntp_synced(struct timeval* tv, void* /*ctx*/) {
  if (!tv || !g_services) return;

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

  portENTER_CRITICAL(&g_services->mux);
  g_services->synced_tm = local_tm;
  g_services->phase = UiPhase::NtpSynced;
  portEXIT_CRITICAL(&g_services->mux);

  render_current_ui();
}

void ensure_services() {
  if (g_services) return;
  g_services = std::make_unique<WifiServices>();

  NvsStore::init_flash().log_error(TAG, "NvsStore::init_flash");
  setenv("TZ", TIMEZONE, 1);
  tzset();

  initialize_network_logger(4096, false);
  esp_log_level_set("wifi", ESP_LOG_WARN);
  esp_log_level_set("wifi_init", ESP_LOG_WARN);

  if (EspError err = g_services->net_stack.start()) {
    err.log(TAG, "NetStack::start failed");
  }
  if (EspError err = g_services->ntp.init({
          .server = "pool.ntp.org",
          .on_sync = &on_ntp_synced,
      })) {
    err.log(TAG, "NtpClient::init failed");
  }
}

void on_wifi_ready(EspResult<std::string> qrcode, void* /*ctx*/) {
  if (!g_services) return;
  if (!qrcode) {
    qrcode.strip().log_error(TAG, "Wi-Fi init / DPP provisioning failed");
    portENTER_CRITICAL(&g_services->mux);
    g_services->phase = UiPhase::Error;
    portEXIT_CRITICAL(&g_services->mux);
    main_loop.push_func(&render_ui_on_main_loop, nullptr);
    return;
  }

  if (qrcode->empty()) {
    ESP_LOGI(TAG, "Wi-Fi credentials available; connecting to AP");
    return;
  }

  ESP_LOGI(TAG, "DPP provisioning QR code ready");
  portENTER_CRITICAL(&g_services->mux);
  g_services->qr_payload = *qrcode;
  g_services->phase = UiPhase::ProvisioningQr;
  portEXIT_CRITICAL(&g_services->mux);
  main_loop.push_func(&render_ui_on_main_loop, nullptr);
}

void on_wifi_got_ip(const esp_netif_ip_info_t& ip_info, void* /*ctx*/) {
  if (!g_services) return;
  char ip_buf[IP4ADDR_STRLEN_MAX] = {};
  esp_ip4addr_ntoa(&ip_info.ip, ip_buf, sizeof(ip_buf));

  portENTER_CRITICAL(&g_services->mux);
  std::strncpy(g_services->ip_str, ip_buf, sizeof(g_services->ip_str) - 1);
  g_services->ip_str[sizeof(g_services->ip_str) - 1] = '\0';
  g_services->phase = UiPhase::Ready;
  portEXIT_CRITICAL(&g_services->mux);
  g_services->connected.store(true, std::memory_order_release);

  g_services->ntp.start();

  if (!g_services->http_logger_started) {
      httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
      httpd_cfg.max_open_sockets = 7;
      httpd_cfg.lru_purge_enable = true;
      httpd_cfg.uri_match_fn = httpd_uri_match_wildcard;

      httpd_handle_t server = nullptr;
      if (EspError err = httpd_start(&server, &httpd_cfg)) {
        err.log(TAG, "Failed to start HTTP server");
      } else {
        g_services->http_logger_started = true;
        install_network_logger_routes(server).strip().log_error(
            TAG, "Failed to install network logger HTTP routes");
        memo_store::install_http_routes(server).log_error(TAG,
                                                          "Failed to install memo HTTP routes");
      }
    }

#ifdef CARDIE_MQTT_URI
    if (!g_services->mqtt_started) {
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
        g_services->mqtt_started = true;
      }
    }
#else
    ESP_LOGI(TAG, "No src/network/mqtt_config.h defined; running Wi-Fi + NTP + HTTP log mode");
#endif

    main_loop.push_func(&render_ui_on_main_loop, nullptr);
  }

  void on_wifi_disconnected(void* /*ctx*/) {
    if (!g_services) return;
    g_services->connected.store(false, std::memory_order_release);
    portENTER_CRITICAL(&g_services->mux);
    g_services->ip_str[0] = '\0';
    portEXIT_CRITICAL(&g_services->mux);
  }

  void finish_overlay_on_main_loop(void*) {
    if (!g_overlay) return;
    auto on_done = g_overlay->on_done;
    void* on_done_ctx = g_overlay->on_done_ctx;

    halpp::BoardPower::set_status_led(false);
    g_overlay->boot_btn.reset();
    // `task` has already stopped (inflight_count == 0), so destroying `g_overlay` is immediate.
    g_overlay.reset();

    halpp::default_display().wait_for_commit();
    if (on_done) on_done(on_done_ctx);
  }

  void on_overlay_stop(MainLoopTask<WifiOverlay>& /*task*/) {
    main_loop.push_func(&finish_overlay_on_main_loop, nullptr);
  }

  std::optional<uint32_t> on_overlay_step(MainLoopTask<WifiOverlay> & task) {
    WifiOverlay* ov = task.data();
    if (!ov || ov->stopping) return std::nullopt;

    if (esp_timer_get_time() >= ov->idle_deadline_us) {
      ESP_LOGI(TAG, "Wi-Fi/OTA idle timeout; returning to menu");
      ov->stopping = true;
      return std::nullopt;
    }

    ov->led_state = !ov->led_state;
    halpp::BoardPower::set_status_led(ov->led_state);
    return kLedToggleMs;
  }

  void on_boot_edge_main_loop(void* arg) {
    if (!g_overlay || g_overlay->stopping) return;
    const bool level = (arg != nullptr);
    if (level) {
      // Button released (HIGH).
      if (g_overlay->exit_on_release) {
        ESP_LOGI(TAG, "BOOT released; returning from Wi-Fi / OTA screen");
        g_overlay->stopping = true;
        g_overlay->task.politely_request_stop();
      } else {
        g_overlay->boot_released = true;
      }
    } else {
      // Button pressed (LOW).
      if (g_overlay->boot_released) {
        g_overlay->exit_on_release = true;
      }
    }
  }

  void on_boot_changed_timer(bool level, void* /*ctx*/) {
    main_loop.push_func(&on_boot_edge_main_loop, level ? reinterpret_cast<void*>(1) : nullptr);
  }

}  // namespace

bool is_wifi_connected() {
  return g_services && g_services->connected.load(std::memory_order_acquire);
}

bool get_wifi_ip_address(char* buf, size_t buf_len) {
  if (!buf || buf_len == 0) return false;
  if (!g_services) {
    buf[0] = '\0';
    return false;
  }
  portENTER_CRITICAL(&g_services->mux);
  const bool connected =
      g_services->connected.load(std::memory_order_acquire) && g_services->ip_str[0] != '\0';
  if (connected) {
    std::strncpy(buf, g_services->ip_str, buf_len - 1);
    buf[buf_len - 1] = '\0';
  } else {
    buf[0] = '\0';
  }
  portEXIT_CRITICAL(&g_services->mux);
  return connected;
}

void start_wifi_ota_mode(bool force_provision, void (*on_done)(void*), void* on_done_ctx) {
  ESP_LOGI(TAG, "Entering Wi-Fi / OTA mode (force_provision=%d)", force_provision);
  halpp::BoardPower::set_status_led(true);

  ensure_services();

  g_overlay = std::make_unique<WifiOverlay>();
  g_overlay->on_done = on_done;
  g_overlay->on_done_ctx = on_done_ctx;
  g_overlay->idle_deadline_us =
      esp_timer_get_time() + static_cast<int64_t>(kWifiIdleTimeoutMs) * 1000LL;
  g_overlay->boot_released = !halpp::BoardPower::is_boot_button_pressed();

  g_overlay->boot_btn.emplace(halpp::config::System::PIN_BOOT);
  g_overlay->boot_btn
      ->begin({
          .debounce_ms = kDebounceMs,
          .intr_type = GPIO_INTR_ANYEDGE,
          .pull_mode = GPIO_PULLUP_ONLY,
          .on_changed = &on_boot_changed_timer,
          .ctx = nullptr,
      })
      .log_error(TAG, "DebouncedInput begin failed");

  if (force_provision) {
    if (g_services->wifi.is_provisioning()) {
      esp_supp_dpp_stop_listen();
      esp_supp_dpp_deinit();
    }
    g_services->wifi.reset();
    g_services->connected.store(false, std::memory_order_release);
    portENTER_CRITICAL(&g_services->mux);
    g_services->ip_str[0] = '\0';
    g_services->qr_payload.clear();
    g_services->phase = UiPhase::Connecting;
    portEXIT_CRITICAL(&g_services->mux);

    render_status_card("Provision Wi-Fi", "Starting DPP QR...\n\nPress BOOT to cancel.", 0xFFE600);
    halpp::default_display()
        .refresh_async(halpp::EpdRefreshMode::Fast)
        .log_error(TAG, "refresh_async(Provision) failed");

    g_services->wifi.start({
        .ssid = nullptr,
        .password = nullptr,
        .ignore_stored_credentials = true,
        .on_ready = &on_wifi_ready,
        .on_got_ip = &on_wifi_got_ip,
        .on_disconnected = &on_wifi_disconnected,
        .ctx = nullptr,
    });
  } else if (is_wifi_connected()) {
    render_current_ui();
  } else {
    if (g_services->wifi.is_provisioning()) {
      esp_supp_dpp_stop_listen();
      esp_supp_dpp_deinit();
      g_services->wifi.reset();
    }
    portENTER_CRITICAL(&g_services->mux);
    g_services->phase = UiPhase::Connecting;
    portEXIT_CRITICAL(&g_services->mux);
    render_current_ui();

    g_services->wifi.start({
        .ssid = kDefaultWifiSsid,
        .password = kDefaultWifiPass,
        .ignore_stored_credentials = false,
        .on_ready = &on_wifi_ready,
        .on_got_ip = &on_wifi_got_ip,
        .on_disconnected = &on_wifi_disconnected,
        .ctx = nullptr,
    });
  }

  g_overlay->task.start({.name = "wifi_ota"}, g_overlay.get(), &on_overlay_step, &on_overlay_stop)
      .log_error(TAG, "WifiOverlay task start failed");
}

}  // namespace cardie
