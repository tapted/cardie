#pragma once

namespace cardie {

// Runs the interactive single-button e-Paper menu (triggered on BOOT button wake).
//   - Short press BOOT: advances selection (wrapping around), speaks item name interruptibly
//     via sanoTTS, and defers the async e-Paper redraw until ~500 ms after the last tap.
//   - Long press BOOT (~650 ms): enters submenu or activates the selected item.
//   - Row 0 is always "Exit" (root) or "Back" (submenu).
// Returns when the user selects "Exit" or the menu idle timeout expires (Wi-Fi/OTA and
// Power Off actions do not return).
void run_menu_mode();

}  // namespace cardie
