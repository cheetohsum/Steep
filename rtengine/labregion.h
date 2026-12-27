// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <glibmm/ustring.h>

namespace rtengine
{

class Imagefloat;
class LabImage;

// The destination size and the validated source origin define the rectangle.
// Use only for linear working-space data, before any output profile transform.
void rgbToLabRegion(const Imagefloat& src, LabImage& dst, int x, int y, const Glib::ustring& workingSpace);
void labToRgbRegion(const LabImage& src, Imagefloat& dst, int x, int y, const Glib::ustring& workingSpace);

} // namespace rtengine
