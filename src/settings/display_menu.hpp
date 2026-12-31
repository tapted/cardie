#pragma once

#include <array>

#include "lvly/composite/epd_menu.h"

namespace cardie::settings {

// ROM-resident Display settings submenu ("Display Test" -> refresh benchmarks).
extern const std::array<lvly::EpdMenuItem, 1> kDisplayMenuItems;

}  // namespace cardie::settings
