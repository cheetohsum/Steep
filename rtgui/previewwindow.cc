/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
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
#include "previewwindow.h"

#include <algorithm>

#include "cursormanager.h"
#include "guiutils.h"
#include "hidpi.h"
#include "imagearea.h"
#include "options.h"
#include "rtscalable.h"

#include "rtengine/procparams.h"

PreviewWindow::PreviewWindow () : previewHandler(nullptr), mainCropWin(nullptr), imageArea(nullptr),
    press_x(0), press_y(0), isMoving(false), cursor_type(CSUndefined)

{
    set_name("PreviewWindow");
    get_style_context()->add_class("drawingarea");
    rconn = signal_size_allocate().connect( sigc::mem_fun(*this, &PreviewWindow::on_resized) );
}

void PreviewWindow::on_realize ()
{

    Gtk::DrawingArea::on_realize ();
    add_events(Gdk::POINTER_MOTION_MASK | Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK);
}

void PreviewWindow::getObservedFrameArea (int& x, int& y, int& w, int& h)
{

    if (mainCropWin) {
        int cropX, cropY, cropW, cropH;
        mainCropWin->getCropRectangle (cropX, cropY, cropW, cropH);
        // translate it to screen coordinates
        x = round(cropX * geometry.zoom);
        y = round(cropY * geometry.zoom);
        w = round(cropW * geometry.zoom);
        h = round(cropH * geometry.zoom);
    }
}

void PreviewWindow::requestDraw()
{
    // A hidden popup retains its GdkWindow. GTK coalesces draws while
    // mapped, and will paint the latest revision on the next map.
    if (get_mapped()) {
        queue_draw();
    }
}

void PreviewWindow::clearPreview()
{
    backBuffer.clear();
    geometry = {};
    // A transiently missing preview must not swallow the button release
    // that ends an active remote pan in the main crop window.
}

bool PreviewWindow::updatePreviewImage()
{
    const auto logical = hidpi::LogicalSize::forWidget(this);
    const int scale = RTScalable::getScaleForWidget(this);
    steep::preview::NavigatorRequest request{logical.width, logical.height, scale};
    if (!previewHandler || logical.width <= 0 || logical.height <= 0 || scale <= 0
        || previewHandler->getFitLogicalZoom(logical, request.revision) <= 0) {
        clearPreview();
        return false;
    }

    auto crop = previewHandler->getCropParams();
    if (crop.enabled) {
        const auto& options = App::get().options();
        switch (options.cropGuides) {
        case Options::CROP_GUIDE_NONE:
            crop.guide = rtengine::procparams::CropParams::Guide::NONE;
            break;
        case Options::CROP_GUIDE_FRAME:
            crop.guide = rtengine::procparams::CropParams::Guide::FRAME;
            break;
        default:
            break;
        }
        request.cropped = true;
        request.crop = {crop.x, crop.y, crop.w, crop.h};
        request.guide = static_cast<int>(crop.guide);
        std::copy_n(options.cutOverlayBrush.begin(), request.overlay.size(), request.overlay.begin());
    }
    if (backBuffer && geometry.request == request) {
        return true;
    }

    double zoom = 0.0;
    const auto result = previewHandler->getRoughImage(logical, scale, zoom);
    if (!result.pixbuf() || zoom <= 0) {
        clearPreview();
        return false;
    }

    const auto device = result.size();
    backBuffer = Cairo::RefPtr<BackBuffer>(new BackBuffer(device.width, device.height, Cairo::FORMAT_ARGB32));
    if (!backBuffer->surfaceCreated()) {
        clearPreview();
        return false;
    }
    Cairo::RefPtr<Cairo::ImageSurface> surface = backBuffer->getSurface();
    hidpi::setDeviceScale(surface, device.device_scale);

    Cairo::RefPtr<Cairo::Context> cc = Cairo::Context::create(surface);
    cc->set_source_rgba (0., 0., 0., 0.);
    cc->set_operator (Cairo::OPERATOR_CLEAR);
    cc->paint ();
    cc->set_operator (Cairo::OPERATOR_OVER);
    cc->set_antialias(Cairo::ANTIALIAS_NONE);
    cc->set_line_join(Cairo::LINE_JOIN_MITER);

    Gdk::Cairo::set_source_pixbuf(cc, result.pixbuf(), 0, 0);
    auto pattern = hidpi::getSourceForSurface(cc);
    hidpi::setDeviceScale(pattern->get_surface(), device.device_scale);
    cc->rectangle(0, 0, device.width, device.height);
    cc->fill();

    geometry = steep::preview::NavigatorGeometry::fit(request, device.width, device.height, zoom);
    if (crop.enabled) {
        drawCrop(cc, 0, 0, geometry.width, geometry.height, geometry.width, geometry.height,
                 0, 0, zoom, crop, true, false);
    }
    return true;
}

void PreviewWindow::setPreviewHandler(PreviewHandler* ph)
{
    if (previewHandler == ph) {
        return;
    }
    // Different handlers can have identical revision numbers.
    clearPreview();
    previewHandler = ph;
    if (previewHandler) {
        previewHandler->addPreviewImageListener(this);
    }
    requestDraw();
}

void PreviewWindow::on_resized(Gtk::Allocation&)
{
    requestDraw();
}

bool PreviewWindow::on_draw(const ::Cairo::RefPtr<Cairo::Context>& cr)
{
    if (!get_mapped()) {
        return true;
    }
    const auto style = get_style_context();
    style->render_background(cr, 0, 0, get_width(), get_height());

    if (!updatePreviewImage()) {
        return true;
    }
    if (!mainCropWin && imageArea) {
        setImageArea(imageArea);
    }

    cr->save();
    cr->translate(geometry.offsetX, geometry.offsetY);
    backBuffer->copySurface(cr, nullptr);

    if (mainCropWin) {
        int x, y, w, h;
        getObservedFrameArea(x, y, w, h);
        if (geometry.frameVisible(x, y, w, h)) {
            const double s = geometry.request.scale;
            const double rectX = x + 0.5 * s;
            const double rectY = y + 0.5 * s;
            const double rectW = std::min(double(w), geometry.width - x) - s;
            const double rectH = std::min(double(h), geometry.height - y) - s;

            // draw a black "shadow" line
            cr->set_source_rgba (0.0, 0.0, 0.0, 0.65);
            cr->set_line_width (1 * s);
            cr->set_line_join(Cairo::LINE_JOIN_MITER);
            cr->rectangle (rectX + 1 * s, rectY + 1 * s, rectW - 2 * s, rectH - 2 * s);
            cr->stroke ();

            const auto& options = App::get().options();
            // draw a "frame" line. Color of frame line can be set in preferences
            cr->set_source_rgba(options.navGuideBrush[0], options.navGuideBrush[1], options.navGuideBrush[2], options.navGuideBrush[3]); //( 1.0, 1.0, 1.0, 1.0);
            cr->rectangle (rectX, rectY, rectW, rectH);
            cr->stroke ();
        }
    }

    cr->restore();

    style->render_frame (cr, 0, 0, get_width(), get_height());

    return true;
}

void PreviewWindow::previewImageChanged()
{
    requestDraw();
}

void PreviewWindow::setImageArea(ImageArea* ia)
{
    imageArea = ia;
    auto* window = ia ? ia->getMainCropWindow() : nullptr;
    if (mainCropWin == window) {
        return;
    }
    if (mainCropWin) {
        mainCropWin->delCropWindowListener(this);
    }
    mainCropWin = window;
    if (mainCropWin) {
        mainCropWin->addCropWindowListener(this);
    }
}

void PreviewWindow::cropPositionChanged(CropWindow* w)
{
    requestDraw();
}

void PreviewWindow::cropWindowSizeChanged(CropWindow* w)
{
    requestDraw();
}

void PreviewWindow::cropZoomChanged(CropWindow* w)
{
    requestDraw();
}

void PreviewWindow::initialImageArrived()
{
}

bool PreviewWindow::on_motion_notify_event (GdkEventMotion* event)
{

    if (!mainCropWin || !backBuffer) {
        return true;
    }

    int x, y, w, h;
    getObservedFrameArea (x, y, w, h);
    if (geometry.frameVisible(x, y, w, h)) {
        const bool inside = geometry.overFrame(event->x, event->y, x, y, w, h);

        CursorShape newType;

        if (isMoving) {
            mainCropWin->remoteMove ((event->x - press_x) / geometry.zoom, (event->y - press_y) / geometry.zoom);
            press_x = event->x;
            press_y = event->y;
            newType = CSHandClosed;
        } else if (inside) {
            newType = CSHandOpen;
        } else {
            newType = CSArrow;
        }

        if (newType != cursor_type) {
            cursor_type = newType;
            CursorManager::setWidgetCursor(get_window(), cursor_type);
        }
    }

    return true;
}

bool PreviewWindow::on_button_press_event (GdkEventButton* event)
{

    if (!mainCropWin || !backBuffer) {
        return true;
    }

    int x, y, w, h;
    getObservedFrameArea (x, y, w, h);
    if (geometry.frameVisible(x, y, w, h)) {

        if (!isMoving) {
            isMoving = true;

            press_x = event->x;
            press_y = event->y;

            if (cursor_type != CSHandClosed) {
                cursor_type = CSHandClosed;
                CursorManager::setWidgetCursor(get_window(), cursor_type);
            }
        }
    }

    return true;
}

bool PreviewWindow::on_button_release_event (GdkEventButton* event)
{

    if (!mainCropWin) {
        return true;
    }

    if (isMoving) {
        isMoving = false;

        if (cursor_type != CSArrow) {
            cursor_type = CSArrow;
            CursorManager::setWidgetCursor(get_window(), cursor_type);
        }

        mainCropWin->remoteMoveReady ();
    }

    return true;
}

Gtk::SizeRequestMode PreviewWindow::get_request_mode_vfunc () const
{
    return Gtk::SIZE_REQUEST_CONSTANT_SIZE;
}

void PreviewWindow::get_preferred_height_vfunc (int &minimum_height, int &natural_height) const
{
    // ~30% taller than the historical 50/100 — more visible navigator
    // preview without widening the right panel.
    minimum_height= RTScalable::scalePixelSize(65);
    natural_height = RTScalable::scalePixelSize(130);
}

void PreviewWindow::get_preferred_width_vfunc (int &minimum_width, int &natural_width) const
{
    minimum_width = RTScalable::scalePixelSize(80);
    natural_width = RTScalable::scalePixelSize(120);
}

void PreviewWindow::get_preferred_height_for_width_vfunc (int width, int &minimum_height, int &natural_height) const
{
    get_preferred_height_vfunc(minimum_height, natural_height);
}

void PreviewWindow::get_preferred_width_for_height_vfunc (int height, int &minimum_width, int &natural_width) const
{
    get_preferred_width_vfunc (minimum_width, natural_width);
}
