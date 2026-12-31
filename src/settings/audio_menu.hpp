#pragma once

#include <span>

#include "lvly/composite/epd_menu.h"

namespace cardie::settings {

// Returns ROM-resident Audio settings submenu items ("Volume", "Speak Daytime", "Speak Always",
// "Speak Never") with dynamic label formatting backed by MenuContext and NVS.
std::span<const lvly::EpdMenuItem> audio_menu_items();

}  // namespace cardie::settings
