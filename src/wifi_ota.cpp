#include "wifi_ota.hpp"

#include <cstdio>
#include <ctime>
#include <esp_log.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mqtt_client.h>

#include "card_ui.hpp"
#include "espbase/boot/network_logger.hpp"
#include "espbase/esp_timer.hpp"
#include "espbase/main_loop.hpp"
#include "halpp/display/default_display.hpp"
#include "halpp/network/default_network.hpp"
#include "halpp/rtc/pcf85063.hpp"
#include "halpp/system/board_power.hpp"
#include "happy/transports/mqtt_device.hpp"

#if __has_include("network/mqtt_config.h")
#include "network/mqtt_config.h"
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

constexpr uint32_t kWifiIdleTimeoutMs = 120000;  // 2 minutes before returning to deep sleep
constexpr uint32_t kDefaultSleepSec = 300;       // 5 minutes

class CardieNetwork : public DefaultNetwork {
 public:
  void provision(const std::string& qrcode) override {
    ESP_LOGI(TAG, "Displaying Wi-Fi DPP provisioning QR code");
    render_qr_card("Scan to Provision Wi-Fi", qrcode);
    halpp::default_display().set_refresh_mode(halpp::EpdRefreshMode::Fast);
    halpp::Display::instance().refresh_now();
  }

  void network_ready(const esp_netif_ip_info_t& ip_info) override {
    if (ready_) return;
    ready_ = true;

    if (auto server = install_network_logger_routes(nullptr); !server) {
      server.strip().log_error(TAG, "Failed to start network logger HTTP");
    }

#ifdef CARDIE_MQTT_URI
    esp_mqtt_client_config_t mqtt_cfg = {};
    mqtt_cfg.broker.address.uri = CARDIE_MQTT_URI;
    mqtt_cfg.outbox.limit = 8192;
#ifdef CARDIE_MQTT_USER
    mqtt_cfg.credentials.username = CARDIE_MQTT_USER;
#endif
#ifdef CARDIE_MQTT_PASS
    mqtt_cfg.credentials.authentication.password = CARDIE_MQTT_PASS;
#endif
    cardie_device.begin(mqtt_cfg).log_error(TAG, "Failed to start HAPPY MQTT client");
#else
    ESP_LOGI(TAG, "No src/network/mqtt_config.h defined; running Wi-Fi + NTP + HTTP log mode");
#endif

    char ip_str[IP4ADDR_STRLEN_MAX];
    esp_ip4addr_ntoa(&ip_info.ip, ip_str, sizeof(ip_str));

    char msg[96];
    std::snprintf(msg, sizeof(msg), "IP: %s\n\nReady for NTP / OTA.\nPress BOOT to sleep.",
                  ip_str);
    render_status_card("Wi-Fi Ready", msg, 0xFFE600);
    halpp::default_display().set_refresh_mode(halpp::EpdRefreshMode::Fast);
    halpp::Display::instance().refresh_now();
  }

 private:
  bool ready_ = false;
};

constinit CardieNetwork g_network;
bool g_led_state = false;
uint32_t g_elapsed_ms = 0;
bool g_boot_released = false;

void on_ntp_synced(struct timeval* /*tv*/) {
  time_t now = 0;
  struct tm local_tm {};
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
}

void on_heartbeat_main_loop(void*) {
  g_elapsed_ms += 250;
  if ((g_elapsed_ms % 500) == 0) {
    g_led_state = !g_led_state;
    halpp::BoardPower::set_status_led(g_led_state);
  }

  const bool boot_pressed = halpp::BoardPower::is_boot_button_pressed();
  if (!boot_pressed) {
    g_boot_released = true;
  } else if (g_boot_released) {
    ESP_LOGI(TAG, "BOOT pressed; exiting Wi-Fi/OTA mode to deep sleep");
    if (halpp::Pcf85063A::has_default_instance()) {
      halpp::Pcf85063A::default_instance()
          .set_alarm_in_seconds(kDefaultSleepSec)
          .log_error(TAG, "set_alarm_in_seconds");
    }
    halpp::BoardPower::enter_deep_sleep();
  }

  if (g_elapsed_ms >= kWifiIdleTimeoutMs) {
    ESP_LOGI(TAG, "Wi-Fi/OTA idle timeout reached; returning to deep sleep");
    if (halpp::Pcf85063A::has_default_instance()) {
      halpp::Pcf85063A::default_instance()
          .set_alarm_in_seconds(kDefaultSleepSec)
          .log_error(TAG, "set_alarm_in_seconds");
    }
    halpp::BoardPower::enter_deep_sleep();
  }
}

void on_heartbeat_timer() {
  main_loop.push_func(&on_heartbeat_main_loop, nullptr);
}

}  // namespace

[[noreturn]] void run_wifi_ota_mode() {
  ESP_LOGI(TAG, "Entering on-demand Wi-Fi / OTA mode");
  halpp::BoardPower::set_status_led(true);

  initialize_network_logger(4096, false);
  esp_log_level_set("wifi", ESP_LOG_WARN);
  esp_log_level_set("wifi_init", ESP_LOG_WARN);

  render_status_card("Wi-Fi / OTA", "Connecting to Wi-Fi...\nSyncing NTP & OTA.", 0xFFE600);
  halpp::default_display().set_refresh_mode(halpp::EpdRefreshMode::Fast);
  halpp::Display::instance().refresh_now();

  g_network.time_sync_callback = &on_ntp_synced;
  g_network.start().log_error(TAG, "DefaultNetwork::start failed");

  static EspTimer heartbeat;
  heartbeat.create<&on_heartbeat_timer>("wifi_ota_hb").log_error(TAG, "heartbeat timer create");
  heartbeat.start_periodic(250);

  main_loop.run_forever();
  halpp::BoardPower::enter_deep_sleep();
}

}  // namespace cardie
