// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <gdkmm/pixbuf.h>
#include <sigc++/signal.h>

#include "autoeditlook.h"

class Thumbnail;

namespace steep {
namespace autolook {

// GTK thread, session only. Off is distinct from the technical Auto Edit.
constexpr int Off = -1;
int mode();
void select(int mode);
void settingsChanged();
sigc::signal<void>& changed();
sigc::signal<void, const Glib::ustring&>& tileFinished();
void hover(const Glib::ustring& filename);
void forget(Thumbnail* photo);
Glib::RefPtr<Gdk::Pixbuf> preview(Thumbnail* photo, int height);

enum class OpenResult { Ready, Pending, Failed };
// Only called for the active, successfully loaded editor image.
OpenResult applyOnOpen(Thumbnail& photo);

} // namespace autolook
} // namespace steep
