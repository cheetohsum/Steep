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
#include "imagearea.h"

#include "rtengine/edittrace.h"

#include <ctime>
#include <cmath>

#include "rtengine/refreshmap.h"
#include "rtengine/procparams.h"
#include "rtengine/rt_math.h"

#include "cropwindow.h"
#include "hidpi.h"
#include "multilangmgr.h"
#include "options.h"
#include "rtscalable.h"

ImageArea::ImageArea (ImageAreaPanel* p) : parent(p), quickPreviewFit_(false), fullImageWidth(0), fullImageHeight(0)
{

    cropgl = nullptr;
    pmlistener = nullptr;
    pmhlistener = nullptr;
    focusGrabber = nullptr;
    flawnOverWindow = nullptr;
    mainCropWindow = nullptr;
    previewHandler = nullptr;
    showClippedH = false;
    showClippedS = false;
    listener = nullptr;
    infoMouseX_ = 0;
    infoMouseY_ = 0;

    zoomPanel = Gtk::manage (new ZoomPanel (this));
    indClippedPanel = Gtk::manage (new IndicateClippedPanel (this));
    previewModePanel =  Gtk::manage (new PreviewModePanel (this));
    previewModePanel->get_style_context()->add_class("narrowbuttonbox");

    // Styled as the neutral photo surround (widgets.css #PhotoCanvas).
    set_name("PhotoCanvas");

    add_events(Gdk::LEAVE_NOTIFY_MASK);

    signal_size_allocate().connect( sigc::mem_fun(*this, &ImageArea::on_resized) );

    dirty = false;
    ipc = nullptr;
    iLinkedImageArea = nullptr;
}

void ImageArea::showBeforeAfterContextMenu ()
{
    // Built fresh each time — it is tiny and state must reflect the option
    static Gtk::Menu* menu = nullptr;
    delete menu;
    menu = new Gtk::Menu();

    if (beforeLockGet_ && beforeLockSet_) {
        auto* lockItem = Gtk::manage(new Gtk::CheckMenuItem(M("EDITOR_BEFOREAFTER_LOCK")));
        lockItem->set_active(beforeLockGet_());
        lockItem->set_tooltip_markup(M("MAIN_TOOLTIP_BEFOREAFTERLOCK"));
        lockItem->signal_toggled().connect([this, lockItem]() {
            beforeLockSet_(lockItem->get_active());
        });
        menu->append(*lockItem);
    }

    auto* snugItem = Gtk::manage(new Gtk::CheckMenuItem(M("EDITOR_BEFOREAFTER_SNUG")));
    snugItem->set_active(App::get().options().beforeAfterSnug);
    snugItem->signal_toggled().connect([this, snugItem]() {
        App::get().mut_options().beforeAfterSnug = snugItem->get_active();
        Options::saveAsync();

        // Re-fit both panes so the new alignment takes effect immediately
        if (mainCropWindow) {
            mainCropWindow->zoomFit();
        }
        if (iLinkedImageArea && iLinkedImageArea->mainCropWindow) {
            iLinkedImageArea->mainCropWindow->zoomFit();
        }
        queue_draw();
        if (iLinkedImageArea) {
            iLinkedImageArea->queue_draw();
        }
    });
    menu->append(*snugItem);
    menu->attach_to_widget(*this);
    menu->show_all();
    menu->popup_at_pointer(nullptr);
}

ImageArea::~ImageArea ()
{
    detailRestoreConn_.disconnect();

    for (auto cropWin : cropWins) {
        delete cropWin;
    }

    cropWins.clear ();

    if (mainCropWindow) {
        delete mainCropWindow;
    }
}

void ImageArea::on_realize()
{
    Gtk::DrawingArea::on_realize();

#if defined (__APPLE__)
    // Workaround: disabling POINTER_MOTION_HINT_MASK as for gtk 2.24.22 the get_pointer() function is buggy for quartz and modifier mask is not updated correctly.
    // This workaround should be removed when bug is fixed in GTK2 or when migrating to GTK3
    add_events(Gdk::EXPOSURE_MASK | Gdk::POINTER_MOTION_MASK | Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::SCROLL_MASK);
#else
    add_events(Gdk::EXPOSURE_MASK | Gdk::POINTER_MOTION_MASK | Gdk::POINTER_MOTION_HINT_MASK | Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::SCROLL_MASK | Gdk::SMOOTH_SCROLL_MASK);
#endif

    Cairo::FontOptions cfo;
    cfo.set_antialias (Cairo::ANTIALIAS_SUBPIXEL);
    get_pango_context ()->set_cairo_font_options (cfo);
}

void ImageArea::on_resized (Gtk::Allocation& req)
{
    if (ipc && get_width() > 1) { // sometimes on_resize is called in some init state, causing wrong sizes
        if (!mainCropWindow) {
            mainCropWindow = new CropWindow (this, false, false);
            mainCropWindow->setDecorated (false);
            mainCropWindow->setFitZoomEnabled (true);
            mainCropWindow->addCropWindowListener (this);
            mainCropWindow->setCropGUIListener (cropgl);
            mainCropWindow->setPointerMotionListener (pmlistener);
            mainCropWindow->setPointerMotionHListener (pmhlistener);

            int deviceScale = RTScalable::getScaleForWidget(this);
            // Needs to be before setSize()
            mainCropWindow->cropHandler.setDeviceScale(deviceScale);

            mainCropWindow->setPosition (0, 0);
            mainCropWindow->setSolidCropOverlay (cropPreviewSolid_);
            mainCropWindow->setSize (get_width(), get_height());  // this execute the refresh itself
            mainCropWindow->enable();  // start processing !
        } else {
            mainCropWindow->setSize (get_width(), get_height());  // this execute the refresh itself
        }

        keepDetailWindowsInView_();
        parent->syncBeforeAfterViews();
    }
}

void ImageArea::keepDetailWindowsInView_()
{
    const int areaW = get_width();
    const int areaH = get_height();

    if (areaW <= 1 || areaH <= 1) {
        return;
    }

    const int oldW = lastAreaW_ > 1 ? lastAreaW_ : areaW;
    const int oldH = lastAreaH_ > 1 ? lastAreaH_ : areaH;
    lastAreaW_ = areaW;
    lastAreaH_ = areaH;

    if (oldW == areaW && oldH == areaH) {
        return;
    }

    // The canvas changes size when before/after splits or joins, the side
    // panels open, or the window is resized. Detail windows kept their pixel
    // position and ended up off the visible canvas; instead, one docked to
    // an edge stays docked, any other keeps its relative place, and every
    // one stays fully inside.
    constexpr int dockSlack = 4;

    for (auto* cw : cropWins) {
        int x = 0, y = 0, w = 0, h = 0;
        cw->getPosition(x, y);
        cw->getSize(w, h);

        const int newW = std::max(64, std::min(w, areaW));
        const int newH = std::max(64, std::min(h, areaH));

        int newX;
        if (x + w >= oldW - dockSlack) {
            newX = areaW - newW;
        } else if (x <= dockSlack) {
            newX = 0;
        } else {
            newX = static_cast<int>(std::lround(static_cast<double>(x) * areaW / oldW));
        }

        int newY;
        if (y + h >= oldH - dockSlack) {
            newY = areaH - newH;
        } else if (y <= dockSlack) {
            newY = 0;
        } else {
            newY = static_cast<int>(std::lround(static_cast<double>(y) * areaH / oldH));
        }

        newX = rtengine::LIM(newX, 0, std::max(0, areaW - newW));
        newY = rtengine::LIM(newY, 0, std::max(0, areaH - newH));

        if (newW != w || newH != h) {
            cw->setSize(newW, newH);
        }
        if (newX != x || newY != y) {
            cw->setPosition(newX, newY);
        }
    }

    queue_draw();
}

rtengine::StagedImageProcessor* ImageArea::getImProcCoordinator() const
{
    return ipc;
}

void ImageArea::setImProcCoordinator(rtengine::StagedImageProcessor* ipc_)
{
    if( !ipc_ ) {
        captureDetailWindows_();
        focusGrabber = nullptr;

        for (auto cropWin : cropWins) {
            delete cropWin;
        }

        cropWins.clear();

        if (mainCropWindow) {
            mainCropWindow->deleteColorPickers ();
            mainCropWindow->setObservedCropWin (nullptr);
        }
    }

    ipc = ipc_;

}

void ImageArea::setPreviewHandler (PreviewHandler* ph)
{

    // A replacement handler may publish the same revision as its predecessor.
    fitPreview_ = FitPreview();
    previewHandler = ph;
    if (!previewHandler) {
        quickPreviewFit_ = false;
    }
}

void ImageArea::setQuickPreviewFit (bool enabled)
{
    if (enabled && !quickPreviewFit_ && mainCropWindow) {
        // A new photo is taking over the canvas. Its frame is drawn right
        // away; the old photo's last frame just fades out on top of it. When
        // switches come faster than frames (held arrow key) there is no old
        // frame to take, and nothing fades.
        CropWindow::PaintedFrame previous = mainCropWindow->takeLastPaintedFrame();

        if (previous.surface && previous.w > 0 && previous.h > 0) {
            switchFadeFrame_ = previous;
            switchFadeAlpha_ = 1.0;
            switchFade_ = steep::motion::run(*this, 1.0, 0.0, 100, steep::motion::Ease::Linear,
                [this](double alpha) {
                    switchFadeAlpha_ = alpha;
                    queue_draw();
                },
                [this]() {
                    switchFadeAlpha_ = 0.0;
                    switchFadeFrame_ = CropWindow::PaintedFrame();
                    queue_draw();
                });
        }
    }

    if (!enabled) {
        fitPreview_ = FitPreview();
    }
    quickPreviewFit_ = enabled;
    queue_draw();
}

void ImageArea::on_style_updated ()
{

    // TODO: notify all crop windows that the style has been changed
    queue_draw ();
}

void ImageArea::setInfoText (Glib::ustring&& text)
{
    // Called after every edit, but the text only changes with the photo.
    // Rebuilding means a Pango layout plus a fresh ARGB buffer per slider
    // tick, so skip it when nothing visible would change.
    if (text == infotext && iBackBuffer.getSurface()
            && backBufferDeviceScale == RTScalable::getScaleForWidget(this)) {
        return;
    }

    infotext = std::move(text);
    updateInfoTextBackBuffer();
}

void ImageArea::updateInfoTextBackBuffer()
{
    backBufferDeviceScale = RTScalable::getScaleForWidget(this);

    Glib::RefPtr<Pango::Context> context = get_pango_context () ;
    Pango::FontDescription fontd(get_style_context()->get_font());

    // update font
    fontd.set_weight (Pango::WEIGHT_BOLD);
    const int fontSize = App::get().options().fontSize;
    // Non-absolute size is defined in "Pango units" and shall be multiplied by
    // Pango::SCALE from "pt":
    fontd.set_size (fontSize * Pango::SCALE);
    context->set_font_description (fontd);

    // create text layout
    Glib::RefPtr<Pango::Layout> ilayout = create_pango_layout("");
    ilayout->set_markup(infotext);

    // get size of the text block
    int iw, ih;
    ilayout->get_pixel_size (iw, ih);

    int bufferWidth = (iw + 16) * backBufferDeviceScale;
    int bufferHeight = (ih + 16) * backBufferDeviceScale;
    int bufferOffset = 8;

    // create BackBuffer
    iBackBuffer.setDrawRectangle(Cairo::FORMAT_ARGB32, 0, 0, bufferWidth, bufferHeight, true);
    iBackBuffer.setDestPosition(bufferOffset, bufferOffset);
    hidpi::setDeviceScale(iBackBuffer.getSurface(), backBufferDeviceScale);

    Cairo::RefPtr<Cairo::Context> cr = iBackBuffer.getContext();

    // cleaning the back buffer (make it full transparent)
    cr->set_source_rgba (0., 0., 0., 0.);
    cr->set_operator (Cairo::OPERATOR_CLEAR);
    cr->paint ();
    cr->set_operator (Cairo::OPERATOR_OVER);

    // paint transparent black background
    cr->set_source_rgba (0., 0., 0., 0.5);
    cr->paint ();

    // paint text
    cr->set_source_rgb (1.0, 1.0, 1.0);
    cr->move_to (8, 8);
    ilayout->add_to_cairo_context (cr);
    cr->fill ();

}

void ImageArea::infoEnabled (bool e)
{
    auto& options = App::get().mut_options();
    if (options.showInfo != e) {
        options.showInfo = e;
        queue_draw ();
    }
}

CropWindow* ImageArea::getCropWindow (int x, int y)
{

    CropWindow* cw = mainCropWindow;

    for (auto cropWin : cropWins) {
        if (cropWin->isInside (x, y)) {
            return cropWin;
        }
    }

    return cw;
}

void ImageArea::redraw ()
{
    // dirty prevents multiple updates queued up
    if (!dirty) {
        dirty = true;
        queue_draw ();
    }
}

void ImageArea::setCropPreviewMode (bool editingCrop)
{
    setCropPreviewSolid (!editingCrop);
}

void ImageArea::setCropPreviewSolid (bool solid, bool refit)
{
    cropPreviewSolid_ = solid;

    if (mainCropWindow) {
        mainCropWindow->setSolidCropOverlay(solid);

        // refit == false leaves the current framing alone. The before pane
        // uses that on setup: its zoom is driven by the after pane, and
        // refitting here would push a fit zoom back across the link and
        // undo whatever the user had zoomed to.
        if (refit) {
            if (solid && mainCropWindow->cropHandler.cropParams->enabled) {
                mainCropWindow->zoomFitCrop();
            } else if (!solid) {
                mainCropWindow->zoomFit();
            }
        }

        redraw();
    }

    // The before pane has no tool panel of its own, so it never hears about
    // crop-tab changes. Drag it along: half a comparison showing the pixels
    // the crop threw away is noise, not information.
    if (iLinkedImageArea && iLinkedImageArea->isBeforeView
            && iLinkedImageArea->cropPreviewSolid_ != solid) {
        iLinkedImageArea->setCropPreviewSolid (solid, refit);
    }
}

void ImageArea::switchPickerVisibility (bool isVisible)
{
    redraw();
}

bool ImageArea::on_draw(const ::Cairo::RefPtr< Cairo::Context> &cr)
{
    const long long drawStartUs =
        rtengine::edittrace::verbose() ? rtengine::edittrace::nowUs() : 0;
    struct DrawTrace {
        long long start;
        ~DrawTrace()
        {
            if (start) {
                rtengine::edittrace::logf("imageAreaDraw ms=%.1f",
                                          (rtengine::edittrace::nowUs() - start) / 1000.0);
            }
        }
    } drawTrace{drawStartUs};

    dirty = false;

    int deviceScale = RTScalable::getScaleForWidget(this);

    const auto drawFitPreview = [&]() {
        get_style_context()->render_background(cr, 0, 0, get_width(), get_height());

        // Pre-snap the fit ratio to the crop window's zoom ladder — that is
        // the size zoomFit() will land on. Drawing the placeholder at the
        // exact continuous fit made the image visibly shrink a hair when the
        // first real render replaced it.
        hidpi::LogicalSize target(get_width(), get_height());
        std::uint64_t revision = 0;
        const double exactFit = previewHandler->getFitLogicalZoom(target, revision);
        if (exactFit > 0.0) {
            const double snapped = CropWindow::snapZoomToLadderStep(exactFit);
            if (snapped > 0.0 && snapped < exactFit) {
                const double f = snapped / exactFit;
                target = hidpi::LogicalSize(
                    std::max(20, (int)std::lround(get_width() * f)),
                    std::max(20, (int)std::lround(get_height() * f)));
            }
        }

        // During the fade only the outgoing frame's alpha changes. Store
        // the converted incoming image, never a view into engine memory.
        auto& fit = fitPreview_;
        if (!fit.surface || fit.revision != revision || fit.deviceScale != deviceScale
                || fit.targetWidth != target.width || fit.targetHeight != target.height) {
            fit = FitPreview();
            double logicalZoom = 1.0;
            auto rough = previewHandler->getRoughImage(target, deviceScale, logicalZoom);
            if (!rough) {
                return;
            }
            const auto size = rough.size();
            fit.deviceScale = std::max(1, size.device_scale);
            fit.width = size.width / fit.deviceScale;
            fit.height = size.height / fit.deviceScale;
            fit.targetWidth = target.width;
            fit.targetHeight = target.height;
            fit.revision = revision;

            Gdk::Cairo::set_source_pixbuf(cr, rough.pixbuf(), 0, 0);
            fit.surface = hidpi::getSourceForSurface(cr)->get_surface();
            hidpi::setDeviceScale(fit.surface, fit.deviceScale);
            if (drawStartUs) {
                rtengine::edittrace::logf("fitPreviewScaled width=%d height=%d", size.width, size.height);
            }
        }

        const int x = (get_width() - fit.width) / 2;
        const int y = (get_height() - fit.height) / 2;
        cr->set_source(fit.surface, x, y);
        cr->rectangle(x, y, fit.width, fit.height);
        cr->fill();
    };

    if (quickPreviewFit_ && previewHandler && get_width() > 1 && get_height() > 1) {
        // Before the new processor exists, the crop window still describes
        // the previous photo. Fit the selected photo directly so its cached
        // preview occupies the same frame as the decoded image will.
        drawFitPreview();
    } else if (mainCropWindow) {
        fitPreview_ = FitPreview();
        if (deviceScale != mainCropWindow->cropHandler.getDeviceScale()) {
            for (const auto& win : cropWins) {
                win->cropHandler.setDeviceScale(deviceScale);
            }
            mainCropWindow->setSize(get_width(), get_height());
        }

        mainCropWindow->expose (cr);
    } else if (previewHandler && get_width() > 1 && get_height() > 1) {
        // A newly-created tab can receive a cached filmstrip preview before
        // the real processor exists. Draw it directly until open() creates the
        // crop window and hands the same placeholder to the processor-backed
        // PreviewHandler.
        drawFitPreview();
    }

    if (switchFadeFrame_.surface && (deviceScale != switchFadeFrame_.deviceScale
            || get_width() != switchFadeFrame_.viewportWidth || get_height() != switchFadeFrame_.viewportHeight)) {
        switchFade_.stop();
        switchFadeFrame_ = CropWindow::PaintedFrame();
        switchFadeAlpha_ = 0.0;
    }
    if (switchFadeFrame_.surface && switchFadeAlpha_ > 0.0) {
        cr->save();
        cr->set_source(switchFadeFrame_.surface, switchFadeFrame_.x, switchFadeFrame_.y);
        cr->rectangle(switchFadeFrame_.x, switchFadeFrame_.y, switchFadeFrame_.w, switchFadeFrame_.h);
        cr->clip();
        cr->paint_with_alpha(switchFadeAlpha_);
        cr->restore();
    }

    for (std::list<CropWindow*>::reverse_iterator i = cropWins.rbegin(); i != cropWins.rend(); ++i) {
        (*i)->expose (cr);
    }

    if (App::get().options().showInfo && !infotext.empty()) {
        if (deviceScale != backBufferDeviceScale) {
            updateInfoTextBackBuffer();
        }
        // Position info overlay at bottom-left of mouse cursor
        int bw = iBackBuffer.getWidth() / std::max(1, backBufferDeviceScale);
        int bh = iBackBuffer.getHeight() / std::max(1, backBufferDeviceScale);
        int ix = infoMouseX_;
        int iy = infoMouseY_ + 16; // 16px below cursor
        // Keep within widget bounds
        int aw = get_width();
        int ah = get_height();
        if (ix + bw > aw) ix = aw - bw;
        if (iy + bh > ah) iy = infoMouseY_ - bh - 4; // flip above if no room
        if (ix < 0) ix = 0;
        if (iy < 0) iy = 0;
        iBackBuffer.setDestPosition(ix, iy);
        iBackBuffer.copySurface(cr);
    }


    return true;
}


bool ImageArea::on_motion_notify_event (GdkEventMotion* event)
{
    infoMouseX_ = static_cast<int>(event->x);
    infoMouseY_ = static_cast<int>(event->y);

    if (App::get().options().showInfo && !infotext.empty()) {
        queue_draw();
    }

    if (focusGrabber) {
        focusGrabber->pointerMoved (event->state, event->x, event->y);
    } else {
        CropWindow* cw = getCropWindow (event->x, event->y);

        if (cw) {
            if (cw != flawnOverWindow) {
                if (flawnOverWindow) {
                    flawnOverWindow->flawnOver(false);
                }

                cw->flawnOver(true);
                flawnOverWindow = cw;
            }

            cw->pointerMoved (event->state, event->x, event->y);
        } else if (flawnOverWindow) {
            flawnOverWindow->flawnOver(false);
            flawnOverWindow = nullptr;
        }
    }

    return true;
}

bool ImageArea::on_button_press_event (GdkEventButton* event)
{

    if (focusGrabber) {
        focusGrabber->buttonPress (event->button, event->type, event->state, event->x, event->y);
    } else {
        CropWindow* cw = getCropWindow (event->x, event->y);

        if (cw) {
            cw->buttonPress (event->button, event->type, event->state, event->x, event->y);
        }
    }

    return true;
}

bool ImageArea::on_scroll_event (GdkEventScroll* event)
{

//    printf("ImageArea::on_scroll_event / delta_x=%.5f, delta_y=%.5f, direction=%d, type=%d, send_event=%d\n",
//            event->delta_x, event->delta_y, (int)event->direction, (int)event->type, event->send_event);

    CropWindow* cw = getCropWindow (event->x, event->y);
    if (cw) {
        cw->scroll (event->state, event->direction, event->x, event->y, event->delta_x, event->delta_y);
    }

    return true;
}

bool ImageArea::on_button_release_event (GdkEventButton* event)
{

    if (focusGrabber) {
        focusGrabber->buttonRelease (event->button, event->type, event->state, event->x, event->y);
    } else {
        CropWindow* cw = getCropWindow (event->x, event->y);

        if (cw) {
            cw->buttonRelease (event->button, event->type, event->state, event->x, event->y);
        }
    }

    return true;
}

bool ImageArea::on_leave_notify_event  (GdkEventCrossing* event)
{
    if (flawnOverWindow) {
        flawnOverWindow->flawnOver(false);
        flawnOverWindow = nullptr;
    }

    if (focusGrabber) {
        focusGrabber->flawnOver(false);
        focusGrabber->leaveNotify (event);
    } else {
        CropWindow* cw = getCropWindow (event->x, event->y);

        if (cw) {
            cw->flawnOver(false);
            cw->leaveNotify (event);
        }
    }

    return true;
}

void ImageArea::subscribe(EditSubscriber *subscriber)
{
    EditDataProvider::subscribe(subscriber);

    mainCropWindow->setEditSubscriber(subscriber);
    for (auto cropWin : cropWins) {
        cropWin->setEditSubscriber(subscriber);
    }

    if (listener && listener->getToolBar()) {
        listener->getToolBar()->startEditMode ();
    }

    if (subscriber && subscriber->getEditingType() == ET_OBJECTS) {
        // In this case, no need to reprocess the image, so we redraw the image to display the geometry
        queue_draw();
    }
}

void ImageArea::unsubscribe()
{
    bool wasObjectType = false;
    EditSubscriber*  oldSubscriber = EditDataProvider::getCurrSubscriber();

    if (oldSubscriber && oldSubscriber->getEditingType() == ET_OBJECTS) {
        wasObjectType = true;
    }

    EditDataProvider::unsubscribe();

    // Ask the Crops to free-up edit mode buffers
    mainCropWindow->setEditSubscriber(nullptr);
    for (auto cropWin : cropWins) {
        cropWin->setEditSubscriber(nullptr);
    }

    setToolHand();

    if (listener && listener->getToolBar()) {
        listener->getToolBar()->stopEditMode ();
    }

    if (wasObjectType) {
        queue_draw();
    }
}

void ImageArea::getImageSize (int &w, int&h)
{
    if (ipc) {
        w = ipc->getFullWidth();
        h = ipc->getFullHeight();
    } else {
        w = h = 0;
    }
}

void ImageArea::getPreviewCenterPos(int &x, int &y)
{
    if (mainCropWindow) {
        // Getting crop window size
        int cW, cH;
        mainCropWindow->getSize(cW, cH);

        // Converting center coord of crop window to image coord
        const int cX = cW / 2;
        const int cY = cH / 2;
        mainCropWindow->screenCoordToImage(cX, cY, x, y);
    } else {
        x = y = 0;
    }
}

void ImageArea::getPreviewSize(int &w, int &h)
{
    if (mainCropWindow) {
        int tmpW, tmpH;
        mainCropWindow->getSize(tmpW, tmpH);
        w = mainCropWindow->scaleValueToImage(tmpW);
        h = mainCropWindow->scaleValueToImage(tmpH);
    } else {
        w = h = 0;
    }
}

void ImageArea::grabFocus (CropWindow* cw)
{

    focusGrabber = cw;

    if (cw && cw != mainCropWindow) {
        cropWindowSelected (cw);
    }
}

void ImageArea::unGrabFocus ()
{

    focusGrabber = nullptr;
}

void ImageArea::captureDetailWindows_()
{
    // Only the main canvas carries detail windows across photos; a switch
    // that tears down before the previous restore happened keeps what was
    // pending rather than forgetting it.
    if (isBeforeView || cropWins.empty()) {
        return;
    }

    const int areaW = get_width();
    const int areaH = get_height();

    if (areaW <= 1 || areaH <= 1 || fullImageWidth <= 0 || fullImageHeight <= 0) {
        return;
    }

    pendingDetailWindows_.clear();

    // cropWins is most-recent-first.
    for (auto* cw : cropWins) {
        DetailWindowState state;
        int x = 0, y = 0, ax = 0, ay = 0;
        cw->getPosition(x, y);
        cw->getSize(state.width, state.height);
        cw->getCropAnchorPosition(ax, ay);
        state.posX = static_cast<double>(x) / areaW;
        state.posY = static_cast<double>(y) / areaH;
        state.zoom = cw->getZoom();
        state.anchorX = rtengine::LIM01(static_cast<double>(ax) / fullImageWidth);
        state.anchorY = rtengine::LIM01(static_cast<double>(ay) / fullImageHeight);
        pendingDetailWindows_.push_back(state);
    }

    auto& options = App::get().mut_options();
    const DetailWindowState& recent = pendingDetailWindows_.front();
    options.detailWindowOpen = true;
    options.detailWindowPosX = recent.posX;
    options.detailWindowPosY = recent.posY;
    options.detailWindowAnchorX = recent.anchorX;
    options.detailWindowAnchorY = recent.anchorY;
    options.detailWindowZoom = recent.zoom;
    options.detailWindowWidth = recent.width;
    options.detailWindowHeight = recent.height;
}

void ImageArea::restoreDetailWindows_()
{
    if (!mainCropWindow || !ipc || !cropWins.empty() || pendingDetailWindows_.empty()) {
        return;
    }

    const int areaW = get_width();
    const int areaH = get_height();
    const ImageSize full = mainCropWindow->cropHandler.getFullImageSize();

    if (areaW <= 1 || areaH <= 1 || full.width <= 0 || full.height <= 0) {
        return;
    }

    // Oldest first, so the most recent ends up on top and observed.
    for (auto it = pendingDetailWindows_.rbegin(); it != pendingDetailWindows_.rend(); ++it) {
        // No remembered size or position (first use, or a session that ended
        // without a photo switch): 200px in the top-right corner, as a fresh
        // detail window opens.
        const int wantW = it->width > 0 ? it->width : 200;
        const int wantH = it->height > 0 ? it->height : 200;
        const int w = std::max(64, std::min(wantW, areaW));
        const int h = std::max(64, std::min(wantH, areaH));
        const int wantX = it->posX >= 0.0 ? static_cast<int>(std::lround(it->posX * areaW)) : areaW - w;
        const int wantY = it->posY >= 0.0 ? static_cast<int>(std::lround(it->posY * areaH)) : 0;
        const int x = rtengine::LIM(wantX, 0, std::max(0, areaW - w));
        const int y = rtengine::LIM(wantY, 0, std::max(0, areaH - h));

        CropWindow* cw = createDetailWindow_(x, y, w, h);
        if (it->zoom > 0.0) {
            cw->setZoom(it->zoom);
        }
        cw->setCropAnchorPosition(static_cast<int>(std::lround(it->anchorX * full.width)),
                                  static_cast<int>(std::lround(it->anchorY * full.height)));
    }

    pendingDetailWindows_.clear();
    mainCropWindow->setObservedCropWin(cropWins.front());
    ipc->startProcessing(M_HIGHQUAL | M_MONITOR);
    queue_draw();
}

CropWindow* ImageArea::createDetailWindow_(int x, int y, int w, int h)
{
    CropWindow* cw = new CropWindow (this, true, true);
    cw->zoom11(false);
    cw->setCropGUIListener (cropgl);
    cw->setPointerMotionListener (pmlistener);
    cw->setPointerMotionHListener (pmhlistener);
    cropWins.push_front (cw);

    // Needs to be before setSize()
    cw->cropHandler.setDeviceScale(RTScalable::getScaleForWidget(this));
    cw->setSize (w, h);
    cw->setPosition (x, y);
    cw->setEditSubscriber (getCurrSubscriber());
    cw->enable(); // start processing!
    return cw;
}

void ImageArea::addCropWindow ()
{
    if (!mainCropWindow) {
        return;    // if called but no image is loaded, it would crash
    }

    // The user opened one: reopen it on the next photo and next session.
    App::get().mut_options().detailWindowOpen = true;

    CropWindow* cw = new CropWindow (this, true, true);
    cw->zoom11(false);
    cw->setCropGUIListener (cropgl);
    cw->setPointerMotionListener (pmlistener);
    cw->setPointerMotionHListener (pmhlistener);
    const auto& options = App::get().options();
    int lastWidth = options.detailWindowWidth;
    int lastHeight = options.detailWindowHeight;

    if (lastWidth < lastHeight) {
        lastHeight = lastWidth;
    }

    if (lastHeight < lastWidth) {
        lastWidth = lastHeight;
    }

    if(!cropWins.empty()) {
        CropWindow *lastCrop;
        lastCrop = cropWins.front();

        if(lastCrop) {
            lastCrop->getSize(lastWidth, lastHeight);
        }
    }

    cropWins.push_front (cw);

    // Position the new crop window this way: start from top right going down to bottom. When bottom is reached, continue top left going down......
    int N = cropWins.size() - 1;
    int cropwidth, cropheight;

    if(lastWidth <= 0) { // this is only the case for very first start of RT 4.1 or when options file is deleted
        cropwidth = 200;
        cropheight = 200;
    } else {
        cropwidth = lastWidth;
        cropheight = lastHeight;
    }

    int deviceScale = RTScalable::getScaleForWidget(this);
    // Needs to be before setSize()
    cw->cropHandler.setDeviceScale(deviceScale);

    cw->setSize (cropwidth, cropheight);
    int x, y;
    int maxRows = get_height() / cropheight;

    if(maxRows == 0) {
        maxRows = 1;
    }

    int col = N / maxRows;

    if(col % 2) { // from left side
        col = col / 2;
        x = col * cropwidth;

        if(x >= get_width() - 50) {
            x = get_width() - 50;
        }
    } else {    // from right side
        col /= 2;
        col++;
        x = get_width() - col * cropwidth;

        if(x <= 0) {
            x = 0;
        }
    }

    y = cropheight * (N % maxRows);
    cw->setPosition (x, y);
    cw->setEditSubscriber (getCurrSubscriber());
    cw->enable(); // start processing!

    {
    int anchorX = 0;
    int anchorY = 0;
    mainCropWindow->getCropAnchorPosition(anchorX, anchorY);
    cw->setCropAnchorPosition(anchorX, anchorY);
    }

    mainCropWindow->setObservedCropWin (cropWins.front());

    ipc->startProcessing(M_HIGHQUAL | M_MONITOR);
}


void ImageArea::cropWindowSelected (CropWindow* cw)
{

    std::list<CropWindow*>::iterator i = std::find (cropWins.begin(), cropWins.end(), cw);

    if (i != cropWins.end()) {
        cropWins.erase (i);
    }

    cropWins.push_front (cw);
    mainCropWindow->setObservedCropWin (cropWins.front());
}

void ImageArea::cropWindowClosed (CropWindow* cw)
{

    focusGrabber = nullptr;
    std::list<CropWindow*>::iterator i = std::find (cropWins.begin(), cropWins.end(), cw);

    if (i != cropWins.end()) {
        cropWins.erase (i);
    }

    if (!cropWins.empty()) {
        mainCropWindow->setObservedCropWin (cropWins.front());
    } else {
        mainCropWindow->setObservedCropWin (nullptr);
        // The user closed the last one: stop bringing it back.
        App::get().mut_options().detailWindowOpen = false;
        pendingDetailWindows_.clear();
    }

    queue_draw ();
}

void ImageArea::straightenReady (double rotDeg)
{

    if (listener) {
        listener->rotateSelectionReady (rotDeg);
    }
}

void ImageArea::spotWBSelected (int x, int y)
{

    if (listener) {
        listener->spotWBselected (x, y);
    }
}

void ImageArea::pointColorSelected (int x, int y)
{
    if (listener) {
        listener->pointColorSelected (x, y);
    }
}

void ImageArea::aiMaskPickSelected (int x, int y)
{
    if (listener) {
        listener->aiMaskPickSelected (x, y);
    }
}

void ImageArea::sharpMaskSelected (bool sharpMask)
{

    if (listener) {
        listener->sharpMaskSelected (sharpMask);
    }
}

void ImageArea::getScrollImageSize (int& w, int& h)
{

    if (mainCropWindow && ipc) {
        w = ipc->getFullWidth();
        h = ipc->getFullHeight();
    } else {
        w = h = 0;
    }
}

void ImageArea::getScrollPosition (int& x, int& y)
{

    if (mainCropWindow) {
        mainCropWindow->getCropAnchorPosition (x, y);
    } else {
        x = y = 0;
    }
}

void ImageArea::setScrollPosition (int x, int y)
{

    if (mainCropWindow) {
        mainCropWindow->delCropWindowListener (this);
        mainCropWindow->setCropAnchorPosition (x, y);
        mainCropWindow->addCropWindowListener (this);
    }
}

void ImageArea::cropPositionChanged (CropWindow* cw)
{

    syncBeforeAfterViews ();
}

void ImageArea::cropWindowSizeChanged (CropWindow* cw)
{

    syncBeforeAfterViews ();
}

void ImageArea::cropZoomChanged (CropWindow* cw)
{

    if (cw == mainCropWindow) {
        if (!suppressZoomSync_) {
            parent->zoomChanged ();
        }
        syncBeforeAfterViews ();
        zoomPanel->refreshZoomLabel ();
    }
}

double ImageArea::getZoom ()
{

    if (mainCropWindow) {
        return mainCropWindow->getZoom ();
    } else {
        return 1.0;
    }
}

// Called by imageAreaPanel before/after views
void ImageArea::setZoom (double zoom)
{

    if (mainCropWindow) {
        suppressZoomSync_ = true;
        mainCropWindow->setZoom (zoom);
        suppressZoomSync_ = false;
    }

    zoomPanel->refreshZoomLabel ();
}

void ImageArea::initialImageArrived ()
{
    // The crop now uses the new image's final dimensions and fit zoom, so it
    // can replace the viewport-fitted transition preview without a size jump.
    setQuickPreviewFit(false);

    if (mainCropWindow) {
        // If this is the "before" panel, match the "after" panel's zoom and
        // position so the before image shows the same area immediately.
        if (parent->isBeforePanel()) {
            ImageArea* linked = parent->getLinkedImageArea();
            if (linked) {
                double linkedZoom = linked->getZoom();
                if (linkedZoom > 0) {
                    suppressZoomSync_ = true;
                    mainCropWindow->setZoom(linkedZoom);
                    suppressZoomSync_ = false;
                }
                int x, y;
                linked->getScrollPosition(x, y);
                mainCropWindow->setCropAnchorPosition(x, y);
            }
            parent->initialImageReady_ = true;
            parent->syncBeforeAfterViews();

            ImageSize size = mainCropWindow->cropHandler.getFullImageSize();
            fullImageWidth = size.width;
            fullImageHeight = size.height;
            return;
        }

        const auto& options = App::get().options();
        ImageSize size = mainCropWindow->cropHandler.getFullImageSize();
        if(options.prevdemo != PD_Sidecar || !options.rememberZoomAndPan ||
                size.width != fullImageWidth || size.height != fullImageHeight) {
            if (options.cropAutoFit || options.bgcolor != 0) {
                mainCropWindow->zoomFitCrop();
            } else {
                mainCropWindow->zoomFit();
            }
        } else if ((options.cropAutoFit || options.bgcolor != 0) && mainCropWindow->cropHandler.cropParams->enabled) {
            mainCropWindow->zoomFitCrop();
        }
        fullImageWidth = size.width;
        fullImageHeight = size.height;

        // First photo of the session: reopen the detail window the user had
        // open last time, where it was and over the same spot.
        if (!detailSessionSeeded_) {
            detailSessionSeeded_ = true;

            if (pendingDetailWindows_.empty() && options.detailWindowOpen) {
                pendingDetailWindows_.push_back({
                    options.detailWindowPosX, options.detailWindowPosY,
                    options.detailWindowWidth, options.detailWindowHeight,
                    options.detailWindowZoom,
                    options.detailWindowAnchorX, options.detailWindowAnchorY});
            }
        }

        // After the main view has settled (fit/zoom above), outside this
        // callback: creating crops re-enters the processor.
        if (!pendingDetailWindows_.empty() && cropWins.empty() && !detailRestoreConn_.connected()) {
            detailRestoreConn_ = Glib::signal_idle().connect([this]() -> bool {
                restoreDetailWindows_();
                return false;
            });
        }
    }
}

void ImageArea::syncBeforeAfterViews ()
{
    parent->syncBeforeAfterViews ();
}

void ImageArea::setCropGUIListener (CropGUIListener* l)
{

    cropgl = l;

    for (auto cropWin : cropWins) {
        cropWin->setCropGUIListener (cropgl);
    }

    if (mainCropWindow) {
        mainCropWindow->setCropGUIListener (cropgl);
    }
}

void ImageArea::setPointerMotionListener (PointerMotionListener* pml)
{

    pmlistener = pml;

    for (auto cropWin : cropWins) {
        cropWin->setPointerMotionListener (pml);
    }

    if (mainCropWindow) {
        mainCropWindow->setPointerMotionListener (pml);
    }
}

void ImageArea::setPointerMotionHListener (PointerMotionListener* pml)
{

    pmhlistener = pml;

    for (auto cropWin : cropWins) {
        cropWin->setPointerMotionHListener (pml);
    }

    if (mainCropWindow) {
        mainCropWindow->setPointerMotionHListener (pml);
    }
}

ToolMode ImageArea::getToolMode ()
{

    if (listener && listener->getToolBar()) {
        return listener->getToolBar()->getTool ();
    } else {
        return TMHand;
    }
}

bool ImageArea::showColorPickers ()
{

    if (listener && listener->getToolBar()) {
        return listener->getToolBar()->showColorPickers ();
    } else {
        return false;
    }
}

void ImageArea::setToolHand ()
{

    if (listener && listener->getToolBar()) {
        listener->getToolBar()->setTool (TMHand);
    }
}

int ImageArea::getSpotWBRectSize  ()
{

    if (listener) {
        return listener->getSpotWBRectSize ();
    } else {
        return 1;
    }
}

Gtk::SizeRequestMode ImageArea::get_request_mode_vfunc () const
{
    return Gtk::SIZE_REQUEST_CONSTANT_SIZE;
}

void ImageArea::get_preferred_height_vfunc (int &minimum_height, int &natural_height) const
{
    minimum_height = RTScalable::scalePixelSize(50);
    natural_height = RTScalable::scalePixelSize(300);
}

void ImageArea::get_preferred_width_vfunc (int &minimum_width, int &natural_width) const
{
    minimum_width = RTScalable::scalePixelSize(100);
    natural_width = RTScalable::scalePixelSize(400);
}

void ImageArea::get_preferred_height_for_width_vfunc (int width, int &minimum_height, int &natural_height) const
{
    get_preferred_height_vfunc(minimum_height, natural_height);
}

void ImageArea::get_preferred_width_for_height_vfunc (int height, int &minimum_width, int &natural_width) const
{
    get_preferred_width_vfunc (minimum_width, natural_width);
}
