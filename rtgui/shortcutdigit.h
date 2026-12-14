// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <gdk/gdk.h>

namespace steep {
namespace shortcut {

inline bool altGr(const GdkEventKey& key)
{
#ifdef _WIN32
    return key.state & GDK_MOD2_MASK;
#else
    return key.state & GDK_MOD5_MASK;
#endif
}

// Top-row digits only. Keep the Windows virtual-key mapping. On other
// backends a hardware code has no portable meaning (on Quartz the X11
// code for 9 is the 1 key). Ask the active layout for both digit levels.
inline int digit(const GdkEventKey& key)
{
#ifdef _WIN32
    return key.hardware_keycode >= 0x30 && key.hardware_keycode <= 0x39
        ? key.hardware_keycode - 0x30 : -1;
#else
    if (key.keyval >= GDK_KEY_0 && key.keyval <= GDK_KEY_9) {
        return key.keyval - GDK_KEY_0;
    }
    if (!key.window) {
        return -1;
    }
    GdkKeymap* map = gdk_keymap_get_for_display(gdk_window_get_display(key.window));
    if (map) {
        const GdkModifierType levels[] = {static_cast<GdkModifierType>(0), GDK_SHIFT_MASK};
        for (const auto level : levels) {
            guint symbol = 0;
            if (gdk_keymap_translate_keyboard_state(map, key.hardware_keycode, level, key.group,
                                                    &symbol, nullptr, nullptr, nullptr)
                && symbol >= GDK_KEY_0 && symbol <= GDK_KEY_9) {
                return symbol - GDK_KEY_0;
            }
        }
    }
    return -1;
#endif
}

enum class PhotoAction { Ignore, Rank, Color, FilterRank, FilterColor };

inline PhotoAction photoAction(const GdkEventKey& key, int number)
{
    if (number < 0 || number > 7 || altGr(key)) {
        return PhotoAction::Ignore;
    }
    const bool ctrl = key.state & GDK_CONTROL_MASK;
    const bool shift = key.state & GDK_SHIFT_MASK;
    const bool alt = key.state & GDK_MOD1_MASK;
    if (alt) {
        return shift ? PhotoAction::Ignore : PhotoAction::FilterColor;
    }
    // FileCatalog sees the event before FileBrowser. Leave Ctrl+Shift+0..5
    // for assigning labels instead of consuming them as Shift+digit filters.
    if (shift) {
        return ctrl && number <= 5 ? PhotoAction::Color : PhotoAction::FilterRank;
    }
    return !ctrl && number <= 5 ? PhotoAction::Rank : PhotoAction::Ignore;
}

} // namespace shortcut
} // namespace steep
