#pragma once

#include <span>

#include "lvly/composite/epd_menu.h"

namespace cardie::settings {

// Returns ROM-resident Display settings submenu items ("Display Test" -> refresh benchmarks).
std::span<const lvly::EpdMenuItem> display_menu_items();

}  // namespace cardie::settings
