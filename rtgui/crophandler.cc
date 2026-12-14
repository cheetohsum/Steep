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
#include "crophandler.h"
#include "cropframescale.h"

#include <cstring>
#include "guiutils.h"
#include "cropwindow.h"
#include "imagearea.h"

#include "rtengine/dcrop.h"
#include "rtengine/edittrace.h"
#include "rtengine/procparams.h"
#include "rtengine/refreshmap.h"
#include "rtengine/rt_math.h"

using namespace rtengine;

struct CropHandler::PreparedFrame {
    PendingUpdate view;
    steep::cropframe::Pixels display, data;
    procparams::CropParams crop;
    procparams::ColorManagementParams color;
    unsigned long long serial = 0, newest = 0;
};

CropHandler::CropHandler() :
    cropParams(new procparams::CropParams),
    colorParams(new procparams::ColorManagementParams),
    zoom(100),
    cax(-1),
    cay(-1),
    cx(0),
    cy(0),
    cw(0),
    ch(0),
    cropX(0),
    cropY(0),
    cropW(0),
    cropH(0),
    enabled(false),
    deviceScale(1),
    isLowUpdatePriority(false),
    ipc(nullptr),
    crop(nullptr),
    displayHandler(nullptr),
    redraw_needed(false),
    initial(false)
{
}

CropHandler::~CropHandler ()
{
    if (crop) {
        crop->detachListener();
    }
    idle_register.destroy();

    if (ipc) {
        ipc->delSizeListener (this);
    }

    setEnabled (false);

    if (crop) {
        //crop->destroy ();
        delete crop; // will do the same than destroy, plus delete the object
        crop = nullptr;
    }
}

void CropHandler::setEditSubscriber (EditSubscriber* newSubscriber)
{
    if (crop) {
        (static_cast<rtengine::Crop *>(crop))->setEditSubscriber(newSubscriber);
    }
}

void CropHandler::disconnectCrop ()
{
    // Safely detach from the current crop so the IPC can be destroyed
    // without leaving a dangling pointer.  Must be called while the
    // crop object is still alive (before IPC destruction).
    if (crop) {
        crop->detachListener();
        crop = nullptr;
    }

    idle_register.destroy();
    resetFrames();
    cropPixbuf.clear();
    heldPixbuf.clear();
    cropPixbuftrue.clear();
    trueImagePresent.store(false, std::memory_order_release);

    if (ipc) {
        ipc->delSizeListener(this);
        ipc = nullptr;
    }
}

void CropHandler::newImage (StagedImageProcessor* ipc_, bool isDetailWindow)
{
    // Disconnect the old crop's listener FIRST, before clearing callbacks.
    // This prevents the old IPC's processing thread from calling
    // setDetailedCrop() on this CropHandler after we've switched images.
    // The old crop will be destroyed when the old IPC is cleaned up.
    if (crop) {
        crop->detachListener();
        crop = nullptr;
    }

    // Cancel any pending idle callbacks from the previous IPC's processing
    // to prevent stale callbacks from firing after the image has changed.
    idle_register.destroy();
    resetFrames();
    cropPixbuf.clear();
    heldPixbuf.clear();
    cropPixbuftrue.clear();
    trueImagePresent.store(false, std::memory_order_release);

    ipc = ipc_;
    cx = 0;
    cy = 0;

    if (!ipc) {
        return;
    }

    EditDataProvider *editDataProvider = nullptr;
    CropWindow *cropWin = displayHandler ? static_cast<CropWindow*>(displayHandler) : nullptr;

    if (cropWin) {
        editDataProvider = cropWin->getImageArea();
    }

    crop = ipc->createCrop (editDataProvider, isDetailWindow);
    ipc->setSizeListener (this);
    crop->setListener (enabled ? this : nullptr);
    initial = true;
}

void CropHandler::sizeChanged(int x, int y, int ow, int oh)    // the ipc notifies it to keep track size changes like rotation
{
    compDim ();
}

bool CropHandler::isFullDisplay ()
{
    ImageSize fullSize = getFullImageSize();
    if (fullSize.width == 0) {
        return false;
    }
    return cropW == fullSize.width && cropH == fullSize.height;
}

double CropHandler::getFitCropZoom ()
{
    hidpi::DeviceSize device = getDeviceWSize();

    double z1 = (double) device.height / cropParams->h;
    double z2 = (double) device.width / cropParams->w;
    return z1 < z2 ? z1 : z2;
}

double CropHandler::getFitZoom ()
{
    if (ipc) {
        hidpi::DeviceSize device = getDeviceWSize();
        ImageSize imageSize = getFullImageSize();
        double z1 = (double) device.height / imageSize.height;
        double z2 = (double) device.width / imageSize.width;
        return z1 < z2 ? z1 : z2;
    } else {
        return 1.0;
    }
}

void CropHandler::setZoom (int z, int centerx, int centery)
{
    assert (ipc);

    int oldZoom = zoom;
    float oldScale = zoom >= 1000 ? float(zoom / 1000) : 10.f / float(zoom);
    float newScale = z >= 1000 ? float(z / 1000) : 10.f / float(z);

    int oldcax = cax;
    int oldcay = cay;

    ImageSize imageSize = getFullImageSize();
    if (centerx == -1) {
        cax = imageSize.width / 2;
    } else {
        float distToAnchor = float(cax - centerx);
        distToAnchor = distToAnchor / newScale * oldScale;
        cax = centerx + int(distToAnchor);
    }

    if (centery == -1) {
        cay = imageSize.height / 2;
    } else {
        float distToAnchor = float(cay - centery);
        distToAnchor = distToAnchor / newScale * oldScale;
        cay = centery + int(distToAnchor);
    }

    // maybe demosaic etc. if we cross the border to >100%
    bool needsFullRefresh = (z >= 1000 && zoom < 1000);

    zoom = z;

    hidpi::DeviceSize output = getDeviceWSize();
    if (zoom >= 1000) {
        cw = output.width * 1000 / zoom;
        ch = output.height * 1000 / zoom;
    } else {
        cw = output.width * (zoom / 10);
        ch = output.height * (zoom / 10);
    }

    cx = cax - cw / 2;
    cy = cay - ch / 2;


    int oldCropX = cropX;
    int oldCropY = cropY;
    int oldCropW = cropW;
    int oldCropH = cropH;

    compDim ();

    if (enabled && (oldZoom != zoom || oldcax != cax || oldcay != cay || oldCropX != cropX || oldCropY != cropY || oldCropW != cropW || oldCropH != cropH)) {
        if (needsFullRefresh) {
            holdCropPixbuf();
            // A preview preference (or an earlier queued request) does not
            // prove that the current RAW has finished its detailed demosaic.
            ipc->startProcessing(M_HIGHQUAL | M_MONITOR);
        } else {
            update ();
        }
    }
}

float CropHandler::getZoomFactor ()
{
    if (zoom >= 1000) {
        return zoom / 1000;
    } else {
        return 10.f / (float)zoom;
    }
}


void CropHandler::setWSize(hidpi::LogicalSize newSize)
{
    windowSize = newSize;
    hidpi::DeviceSize output = getDeviceWSize();

    if (zoom >= 1000) {
        cw = output.width * 1000 / zoom;
        ch = output.height * 1000 / zoom;
    } else {
        cw = output.width * (zoom / 10);
        ch = output.height * (zoom / 10);
    }

    compDim ();

    if (enabled) {
        update ();
    }
}

hidpi::DeviceSize CropHandler::getDeviceWSize() const
{
    hidpi::DeviceSize device = {};
    device.width = windowSize.width * deviceScale;
    device.height = windowSize.height * deviceScale;
    return device;
}

void CropHandler::setAnchorPosition(ImageCoord pos, bool update_)
{
    cax = pos.x;
    cay = pos.y;

    compDim();

    if (enabled && update_) {
        update();
    }
}

void CropHandler::moveAnchor(ImageCoord delta, bool update_)
{
    cax += delta.x;
    cay += delta.y;

    compDim();

    if (enabled && update_) {
        update();
    }
}

void CropHandler::centerAnchor(bool update_)
{
    assert (ipc);

    // Computes the crop's size and position given the anchor's position and display size

    ImageSize size = getFullImageSize();
    cax = size.width / 2;
    cay = size.height / 2;

    compDim();

    if (update_) {
        update();
    }
}

void CropHandler::setDeviceScale(int scale) {
    deviceScale = scale;
    compDim();
    update();
}

void CropHandler::resetFrames()
{
    std::lock_guard<std::mutex> lock(frameMutex_);
    ++viewport_.revision;
    pendingFrame_.reset();
    redraw_needed = false;
}

void CropHandler::setDetailedCrop(
    IImage8* im,
    IImage8* imtrue,
    const rtengine::procparams::ColorManagementParams& cmp,
    const rtengine::procparams::CropParams& cp,
    int ax,
    int ay,
    int aw,
    int ah,
    int askip
)
{
    if (!enabled || !im) {
        return;
    }
    auto frame = std::make_unique<PreparedFrame>();
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        frame->view = viewport_;
    }
    const auto& v = frame->view;
    if (v.x != ax || v.y != ay || v.width != aw || v.height != ah || v.scale != askip || v.zoom <= 0) {
        return;
    }

    frame->serial = edittrace::lastPublishedSerial();
    frame->newest = edittrace::lastPublishedNewestSerial();
    frame->crop = cp;
    frame->color = cmp;
    const float scale = v.zoom >= 1000 ? v.zoom / 1000.f : float((v.zoom / 10) * 10) / v.zoom;
    const auto prepare = [&](IImage8* src) {
        return steep::cropframe::prepare(src->getData(), src->getWidth(), src->getHeight(),
                                         v.limitWidth, v.limitHeight, scale);
    };

    // The render thread owns both sources until this callback returns.
    // Neither the GTK drawing lock nor the mailbox is held while scaling.
    const bool trace = edittrace::enabled();
    const auto start = trace ? edittrace::nowUs() : 0;
    frame->display = prepare(im);
    const auto displayDone = trace ? edittrace::nowUs() : 0;
    if (!frame->display) {
        return;
    }
    if (imtrue && imtrue->getWidth() == im->getWidth() && imtrue->getHeight() == im->getHeight()) {
        frame->data = prepare(imtrue);
    }
    if (trace) {
        edittrace::logf("cropPrepare serial=%llu displayMs=%.2f trueMs=%.2f scale=%.4f",
                        frame->serial, (displayDone - start) / 1000.,
                        (edittrace::nowUs() - displayDone) / 1000., scale);
    }
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        if (!enabled || v.revision != viewport_.revision) {
            return;
        }
        pendingFrame_ = std::move(frame);
        if (redraw_needed.exchange(true)) {
            return;
        }
    }
    idle_register.add([this]() {
        publishFrame();
        return false;
    });
}

void CropHandler::publishFrame()
{
    const auto start = edittrace::enabled() ? edittrace::nowUs() : 0;
    std::unique_ptr<PreparedFrame> frame;
    {
        MyMutex::MyLock drawing(cimg);
        std::lock_guard<std::mutex> lock(frameMutex_);
        redraw_needed = false;
        frame = std::move(pendingFrame_);
        if (!enabled || !frame || frame->view.revision != viewport_.revision) {
            return;
        }
        const auto& v = frame->view;
        *cropParams = frame->crop;
        *colorParams = frame->color;
        cropPixbuf = Glib::wrap(frame->display.get(), true);
        cropPixbufGeometry = {v.x, v.y, v.zoom >= 1000 ? v.zoom / 1000.f : 10.f / v.zoom, v.fullWidth, v.fullHeight};
        heldPixbuf.clear();
        if (frame->data) {
            cropPixbuftrue = Glib::wrap(frame->data.get(), true);
            trueRevision_ = v.revision;
        } else if (trueRevision_ != v.revision || (cropPixbuftrue &&
                   (cropPixbuftrue->get_width() != cropPixbuf->get_width()
                    || cropPixbuftrue->get_height() != cropPixbuf->get_height()))) {
            cropPixbuftrue.clear();
        }
        trueImagePresent.store(bool(cropPixbuftrue), std::memory_order_release);
    }
    const auto installed = start ? edittrace::nowUs() : 0;
    if (displayHandler) {
        displayHandler->cropImageUpdated();
        if (initial.exchange(false)) {
            displayHandler->initialImageArrived();
        }
    }
    if (frame->serial && start) {
        edittrace::logf("cropPainted serial=%llu totalLatency=%.1fms newest=%llu newestLag=%.1fms installMs=%.2f drawMs=%.2f",
                        frame->serial, edittrace::ageMs(frame->serial), frame->newest, edittrace::ageMs(frame->newest),
                        (installed - start) / 1000., (edittrace::nowUs() - installed) / 1000.);
    }
}

void CropHandler::getWindow(int& cwx, int& cwy, int& cww, int& cwh, int& cskip)
{
    std::lock_guard<std::mutex> lock(frameMutex_);
    cwx = viewport_.x;
    cwy = viewport_.y;
    cww = viewport_.width;
    cwh = viewport_.height;

    // hack: if called before first size allocation the size will be 0
    if (cww == 0) {
        cww = 10;
    }

    if (cwh == 0) {
        cwh = 32;
    }

    cskip = viewport_.scale;
}

void CropHandler::update ()
{
    if (crop && enabled) {
//        crop->setWindow (cropX, cropY, cropW, cropH, zoom>=1000 ? 1 : zoom); --> we use the "getWindow" hook instead of setting the size before
        crop->setListener (this);
        // Keep painting the last sharp frame, shifted, until the re-render
        // is accepted; clearing it left the canvas blocky for a whole
        // 100% render after every pan release.
        holdCropPixbuf();

        // To save threads, try to mark "needUpdate" without a thread first
        if (crop->tryUpdate()) {
            crop->startUpdate();
        }
    }
}

void CropHandler::setEnabled (bool e)
{
    enabled = e;

    if (!enabled) {
        if (crop) {
            crop->setListener (nullptr);
        }

        cimg.lock();
        resetFrames();
        cropPixbuftrue.clear();
        trueImagePresent.store(false, std::memory_order_release);
        cropPixbuf.clear();
        heldPixbuf.clear();
        cimg.unlock();
    } else {
        update ();
    }
}

void CropHandler::holdCropPixbuf()
{
    // Several pans/zooms before a render lands keep the oldest sharp frame:
    // only an accepted frame replaces it.
    if (cropPixbuf) {
        heldPixbuf = cropPixbuf;
        heldPixbufGeometry = cropPixbufGeometry;
        cropPixbuf.clear();
    }
}

bool CropHandler::getEnabled ()
{

    return enabled;
}

void CropHandler::colorPick (const rtengine::Coord &pickerPos, float &r, float &g, float &b, float &rpreview, float &gpreview, float &bpreview, LockableColorPicker::Size size)
{

    if (!cropPixbuf || !cropPixbuftrue) {
        r = g = b = 0.f;
        rpreview = gpreview = bpreview = 0.f;
        return;
    }

    int xSize = (int)size;
    int ySize = (int)size;
    int pixbufW = cropPixbuftrue->get_width();
    int pixbufH = cropPixbuftrue->get_height();
    rtengine::Coord topLeftPos(pickerPos.x - xSize/2, pickerPos.y - ySize/2);

    if (topLeftPos.x > pixbufW || topLeftPos.y > pixbufH || topLeftPos.x + xSize < 0 || topLeftPos.y + ySize < 0) {
        return;
    }

    // Store the position of the center of the picker
    int radius = (int)size / 2;

    // X/Width clip
    if (topLeftPos.x < 0) {
        xSize += topLeftPos.x;
        topLeftPos.x = 0;
    }
    if (topLeftPos.x + xSize > pixbufW) {
        xSize = pixbufW - topLeftPos.x;
    }
    // Y/Height clip
    if (topLeftPos.y < 0) {
        ySize += topLeftPos.y;
        topLeftPos.y = 0;
    }
    if (topLeftPos.y + ySize > pixbufH) {
        ySize = pixbufH - topLeftPos.y;
    }

    // Accumulating the data
    std::uint32_t r2=0, g2=0, b2=0;
    std::uint32_t count = 0;
    const guint8* data = cropPixbuftrue->get_pixels();
    for (int j = topLeftPos.y ; j < topLeftPos.y + ySize ; ++j) {
        const guint8* data2 = data + cropPixbuftrue->get_rowstride()*j;
        for (int i = topLeftPos.x ; i < topLeftPos.x + xSize ; ++i) {
            const guint8* data3 = data2 + i*3;
            rtengine::Coord currPos(i, j);
            rtengine::Coord delta = pickerPos - currPos;
            rtengine::PolarCoord p(delta);
            if (p.radius <= radius) {
                r2 += *data3;
                g2 += *(data3+1);
                b2 += *(data3+2);
                ++count;
            }
        }
    }

    count = std::max(1u, count);
    // Averaging
    r = (float)r2 / (float)count / 255.f;
    g = (float)g2 / (float)count / 255.f;
    b = (float)b2 / (float)count / 255.f;

    // Accumulating the data
    r2=0, g2=0, b2=0;
    count = 0;
    data = cropPixbuf->get_pixels();
    for (int j = topLeftPos.y ; j < topLeftPos.y + ySize ; ++j) {
        const guint8* data2 = data + cropPixbuf->get_rowstride()*j;
        for (int i = topLeftPos.x ; i < topLeftPos.x + xSize ; ++i) {
            const guint8* data3 = data2 + i*3;
            rtengine::Coord currPos(i, j);
            rtengine::Coord delta = pickerPos - currPos;
            rtengine::PolarCoord p(delta);
            if (p.radius <= radius) {
                r2 += *data3;
                g2 += *(data3+1);
                b2 += *(data3+2);
                ++count;
            }
        }
    }

    count = std::max(1u, count);
    // Averaging
    rpreview = (float)r2 / (float)count / 255.f;
    gpreview = (float)g2 / (float)count / 255.f;
    bpreview = (float)b2 / (float)count / 255.f;
}

ImageSize CropHandler::getSize() const
{
    return ImageSize(cropW, cropH);
}

ImageSize CropHandler::getFullImageSize() const
{
    if (ipc) {
        return ImageSize(ipc->getFullWidth(), ipc->getFullHeight());
    } else {
        return ImageSize(0, 0);
    }
}

void CropHandler::compDim()
{
    assert (ipc && displayHandler);

    // Computes the crop's size and position given the anchor's position and display size

    ImageSize imageSize = getFullImageSize();
    int fullW = imageSize.width;
    int fullH = imageSize.height;

    cax = rtengine::LIM(cax, 0, fullW-1);
    cay = rtengine::LIM(cay, 0, fullH-1);

    // Convert GUI logical pixel coord space to image pixel coord space
    hidpi::DeviceSize output = getDeviceWSize();

    double scaledWidth;
    double scaledHeight;
    if (zoom >= 1000) {
        scaledWidth = static_cast<double>(output.width) / (zoom/1000.0) + 0.5;
        scaledHeight = static_cast<double>(output.height) / (zoom/1000.0) + 0.5;
    } else {
        scaledWidth = static_cast<double>(output.width) * (zoom/10.0) + 0.5;
        scaledHeight = static_cast<double>(output.height) * (zoom/10.0) + 0.5;
    }

    cropX = cax - (scaledWidth/2);
    cropY = cay - (scaledHeight/2);
    cropW = scaledWidth;
    cropH = scaledHeight;

    if (cropX + cropW > fullW) {
        cropW = fullW - cropX;
    }
    if (cropY + cropH > fullH) {
        cropH = fullH - cropY;
    }

    if (cropX < 0) {
        cropW += cropX;
        cropX = 0;
    }
    if (cropY < 0) {
        cropH += cropY;
        cropY = 0;
    }

    // Should be good already, but this will correct eventual rounding error
    if (cropW > fullW) {
        cropW = fullW;
    }
    if (cropH > fullH) {
        cropH = fullH;
    }

    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        const auto& v = viewport_;
        if (v.x != cropX || v.y != cropY || v.width != cropW || v.height != cropH || v.zoom != zoom
            || v.limitWidth != output.width || v.limitHeight != output.height
            || v.fullWidth != fullW || v.fullHeight != fullH) {
            viewport_ = {cropX, cropY, cropW, cropH, zoom >= 1000 ? 1 : zoom / 10,
                         zoom, output.width, output.height, fullW, fullH, v.revision + 1};
        }
    }

    // Update display position
    ImageCoord scaledAnchor;
    if (zoom >= 1000) {
        scaledAnchor.x = cax * (zoom/1000);
        scaledAnchor.y = cay * (zoom/1000);
    } else {
        scaledAnchor.x = int(float(cax) / (float(zoom)/10.f));
        scaledAnchor.y = int(float(cay) / (float(zoom)/10.f));
    }

    // Go from image pixel space back to GUI logical pixel space
    scaledAnchor.x /= deviceScale;
    scaledAnchor.y /= deviceScale;

    int imgX = windowSize.width / 2 - scaledAnchor.x;
    if (imgX < 0) {
        imgX = 0;
    }
    int imgY = windowSize.height / 2 - scaledAnchor.y;
    if (imgY < 0) {
        imgY = 0;
    }
    displayHandler->setDisplayPosition(hidpi::LogicalCoord(imgX, imgY));
}
