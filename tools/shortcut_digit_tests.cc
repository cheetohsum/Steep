// SPDX-License-Identifier: GPL-3.0-or-later
// No GTK initialization, display or synthetic input.
#include "rtgui/shortcutdigit.h"

int main()
{
    using namespace steep::shortcut;
    GdkEventKey key{};
    for (int n = 0; n <= 9; ++n) {
        key.keyval = GDK_KEY_0 + n;
#ifdef _WIN32
        key.hardware_keycode = 0x30 + n;
#else
        key.hardware_keycode = 0x12; // must not be decoded as X11's 9
#endif
        if (digit(key) != n) return 1;
        key.state = 0;
        if (photoAction(key, n) != (n <= 5 ? PhotoAction::Rank : PhotoAction::Ignore)) return 2;
        key.state = GDK_SHIFT_MASK;
        if (photoAction(key, n) != (n <= 7 ? PhotoAction::FilterRank : PhotoAction::Ignore)) return 3;
        key.state = GDK_CONTROL_MASK | GDK_SHIFT_MASK;
        if (n <= 5 && photoAction(key, n) != PhotoAction::Color) return 4;
        key.state = GDK_MOD1_MASK;
        if (photoAction(key, n) != (n <= 7 ? PhotoAction::FilterColor : PhotoAction::Ignore)) return 5;
        key.state = GDK_CONTROL_MASK;
        if (photoAction(key, n) != PhotoAction::Ignore) return 6;
        key.state = GDK_MOD1_MASK | GDK_SHIFT_MASK;
        if (photoAction(key, n) != PhotoAction::Ignore) return 7;
    }
    key.hardware_keycode = 0;
    key.keyval = GDK_KEY_KP_1;
    if (digit(key) != -1 || photoAction(key, -1) != PhotoAction::Ignore) return 8;
#ifdef _WIN32
    key.state = GDK_MOD2_MASK;
#else
    key.state = GDK_MOD5_MASK;
#endif
    return photoAction(key, 1) == PhotoAction::Ignore ? 0 : 9;
}
