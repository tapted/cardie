#pragma once

namespace cardie {

// Enters on-demand Wi-Fi / NTP / Home Assistant MQTT + OTA mode.
// Syncs wall-clock time to PCF85063A on NTP response, blinks the green LED, and returns
// (or sleeps) after the idle timeout or a button press.
[[noreturn]] void run_wifi_ota_mode();

}  // namespace cardie
