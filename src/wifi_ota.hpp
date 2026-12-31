#pragma once

#include <cstddef>

namespace cardie {

// Enters on-demand Wi-Fi / NTP / Home Assistant MQTT + OTA mode.
//   - force_provision = false ("Connect"): connects using stored credentials (falling back to
//     DPP QR provisioning if none are stored), or shows status if already connected.
//   - force_provision = true ("Provision"): resets any active Wi-Fi session, ignores stored
//     credentials, and starts fresh DPP QR provisioning.
// Syncs wall-clock time to PCF85063A on NTP response, blinks the green LED, and returns to the
// caller when BOOT is pressed or after the idle timeout, keeping Wi-Fi connected until sleep.
void run_wifi_ota_mode(bool force_provision = false);

// Returns true if Wi-Fi is currently connected with an IPv4 address.
bool is_wifi_connected();

// Copies the current IPv4 address into `buf` (NUL-terminated) and returns true if connected.
// Writes an empty string and returns false if disconnected.
bool get_wifi_ip_address(char* buf, size_t buf_len);

}  // namespace cardie
