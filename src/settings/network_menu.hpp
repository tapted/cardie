#pragma once

#include <span>

#include "lvly/composite/epd_menu.h"

namespace cardie::settings {

// Returns ROM-resident Network settings submenu items ("Connect", "Provision", plus the current
// IPv4 address row when Wi-Fi is connected).
std::span<const lvly::EpdMenuItem> network_menu_items();

}  // namespace cardie::settings
