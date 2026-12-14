#pragma once

#include <sigc++/sigc++.h>

// Shared by the editor's context menus and Preferences. The array order is
// the persisted hiddenPreviewStrips bit order in Options.
namespace steep
{
namespace editorvisibility
{
constexpr const char* groups[] = {
    "TOOLGROUP_LIGHT", "TOOLGROUP_COLOR", "TOOLGROUP_DETAIL", "TOOLGROUP_EFFECTS", "TOOLGROUP_BW"
};

inline sigc::signal<void>& stripsChanged()
{
    static sigc::signal<void> changed;
    return changed;
}

inline sigc::signal<void>& paletteChanged()
{
    static sigc::signal<void> changed;
    return changed;
}
}
}
