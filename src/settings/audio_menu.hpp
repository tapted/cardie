#pragma once

#include <array>

#include "lvly/composite/epd_menu.h"

namespace cardie::settings {

// ROM-resident Audio settings submenu ("Volume", "Speak Daytime", "Speak Always", "Speak Never").
extern const std::array<lvly::EpdMenuItem, 4> kAudioMenuItems;

}  // namespace cardie::settings
