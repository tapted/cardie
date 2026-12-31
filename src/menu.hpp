#pragma once

namespace cardie {

// Starts the event-driven single-button e-Paper menu on `main_loop` (using MainLoopTask +
// DebouncedInput, with zero polling).
//   - Short press BOOT: advances selection (wrapping around), speaks item name interruptibly
//     via sanoTTS, and defers the async e-Paper redraw until ~500 ms after the last tap.
//   - Long press BOOT (~650 ms): enters submenu or activates the selected item.
//   - Row 0 is always "Exit" (root) or "Back" (submenu).
// Invokes `on_exit()` on `main_loop` after cleaning up the menu (when the user selects "Exit"
// or the menu idle timeout expires). Caller must run `main_loop.run_forever()` after calling this.
void start_menu_mode(void (*on_exit)());

}  // namespace cardie
