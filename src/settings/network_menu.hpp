#pragma once

#include <array>

#include "lvly/composite/epd_menu.h"

namespace cardie::settings {

// ROM-resident Network settings submenu ("Connect", "Provision", and live IPv4 status row).
extern const std::array<lvly::EpdMenuItem, 3> kNetworkMenuItems;

}  // namespace cardie::settings
