/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  RawTherapee is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

// Debug rig, inert unless STEEP_PANEL_SHOT=<file.png> is set: draws the Lens
// Blur panel in a few states, offscreen, with the user's theme and font, and
// saves them side by side. Returns true when it ran (the caller then exits
// without opening a window). STEEP_PANEL_SHOT_MENU=<file.png> also draws the
// lens list as the dropdown shows it.
bool runSteepPanelShot();
