#include "settings/network_menu.hpp"

#include <array>
#include <cstdio>

#include "halpp/display/default_display.hpp"
#include "settings/menu_context.hpp"
#include "wifi_ota.hpp"

static constexpr char TAG[] = "cardie::settings::network";

namespace cardie::settings {
namespace {

void run_wifi_flow(MenuContext& state, bool force_provision) {
  auto& epd = halpp::default_display();
  epd.set_pll_rate(halpp::EpdPllRate::Dynamic);
  epd.set_fast_temp_code(0x5D);
  epd.set_partial_mode(halpp::EpdPartialMode::Auto);

  state.speak_blocking(force_provision ? "Starting provisioning." : "Starting Wi-Fi.")
      .log_error(TAG, "speak wifi");
  state.speech->release_audio();

  cardie::run_wifi_ota_mode(force_provision);

  char ip[24] = {};
  if (cardie::get_wifi_ip_address(ip, sizeof(ip))) {
    std::snprintf(state.return_phrase, sizeof(state.return_phrase), "Network. Connected. %s.", ip);
  } else {
    std::snprintf(state.return_phrase, sizeof(state.return_phrase), "Network. Back.");
  }
}

void run_connect_flow(MenuContext& state) {
  run_wifi_flow(state, /*force_provision=*/false);
}
void run_provision_flow(MenuContext& state) {
  run_wifi_flow(state, /*force_provision=*/true);
}

void on_connect(void* ctx) {
  static_cast<MenuContext*>(ctx)->deferred_action = &run_connect_flow;
}

void on_provision(void* ctx) {
  static_cast<MenuContext*>(ctx)->deferred_action = &run_provision_flow;
}

void format_ip_label(const lvly::EpdMenuItem& item, lvly::Label& lbl, void* /*ctx*/) {
  char ip[24] = {};
  if (cardie::get_wifi_ip_address(ip, sizeof(ip))) {
    lbl.text_str(ip);
  } else {
    lbl.text_static(item.label);
  }
}

void on_speak_ip(void* ctx) {
  const auto* state = static_cast<const MenuContext*>(ctx);
  char ip[24] = {};
  if (cardie::get_wifi_ip_address(ip, sizeof(ip))) {
    char phrase[48];
    std::snprintf(phrase, sizeof(phrase), "IP address %s.", ip);
    state->speak_async(phrase).log_error(TAG, "speak ip");
  } else {
    state->speak_async("Not connected.").log_error(TAG, "speak offline");
  }
}

constexpr std::array<lvly::EpdMenuItem, 3> kNetworkItems = {{
    {.label = "Connect", .on_activate = &on_connect},
    {.label = "Provision", .on_activate = &on_provision},
    {.label = "Not connected", .on_activate = &on_speak_ip, .format_label = &format_ip_label},
}};

}  // namespace

std::span<const lvly::EpdMenuItem> network_menu_items() {
  return std::span<const lvly::EpdMenuItem>(kNetworkItems.data(),
                                            cardie::is_wifi_connected() ? 3 : 2);
}

}  // namespace cardie::settings
