#pragma once

#include <cstddef>

namespace cardie {

// Starts the on-demand Wi-Fi / NTP / Home Assistant MQTT + OTA screen on `main_loop`.
//   - force_provision = false ("Connect"): connects using stored credentials (falling back to
//     DPP QR provisioning if none are stored), or shows status if already connected.
//   - force_provision = true ("Provision"): resets any active Wi-Fi session, ignores stored
//     credentials, and starts fresh DPP QR provisioning.
// Runs cooperatively on `main_loop` (zero polling) and invokes `on_done(on_done_ctx)` on
// `main_loop` when BOOT is pressed or after the idle timeout, keeping Wi-Fi connected until sleep.
void start_wifi_ota_mode(bool force_provision, void (*on_done)(void*), void* on_done_ctx);

// Returns true if Wi-Fi is currently connected with an IPv4 address.
bool is_wifi_connected();

// Copies the current IPv4 address into `buf` (NUL-terminated) and returns true if connected.
// Writes an empty string and returns false if disconnected.
bool get_wifi_ip_address(char* buf, size_t buf_len);

}  // namespace cardie
