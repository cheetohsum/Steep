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
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include <gtkmm.h>

#include "hidpi.h"
#include "lockablecolorpicker.h"
#include "threadutils.h"

#include "rtengine/rtengine.h"

class EditSubscriber;

class CropDisplayHandler
{

public:
    virtual ~CropDisplayHandler() {}
    virtual void cropImageUpdated    () {}
    virtual void cropWindowChanged   () {}
    virtual void initialImageArrived () {}
    virtual void setDisplayPosition  (hidpi::LogicalCoord pos) {}
};

/**
 *  This class handle the displayed part of the image, ask for the initial data and process it so it can display it.
 *  Its position on the preview is handled not set by this class but by the CropHandlerListener (i.e. CropWindow) with which it works closely.
 */
class CropHandler final :
    public rtengine::DetailedCropListener,
    public rtengine::SizeListener
{
public:
    CropHandler ();
    ~CropHandler () override;

    void    setDisplayHandler (CropDisplayHandler* l)
    {
        displayHandler = l;
    }
    void    setEditSubscriber      (EditSubscriber* newSubscriber);

    void    newImage      (rtengine::StagedImageProcessor* ipc_, bool isDetailWindow);
    void    disconnectCrop ();
    void    setZoom       (int z, int centerx = -1, int centery = -1);
    float   getZoomFactor ();
    double  getFitZoom    ();
    double  getFitCropZoom();
    bool    isFullDisplay ();

    hidpi::DeviceSize getDeviceWSize() const;
    void setWSize(hidpi::LogicalSize size);

    ImageCoord getAnchorPosition() const { return ImageCoord(cax, cay); }
    void setAnchorPosition(ImageCoord pos, bool update = true);
    void moveAnchor(ImageCoord delta, bool update = true);
    void centerAnchor(bool update = true);

    ImageCoord getPosition() const { return ImageCoord(cropX, cropY); }

    ImageSize getSize() const;
    ImageSize getFullImageSize() const;

    int getDeviceScale() const { return deviceScale; }
    void setDeviceScale(int scale);

    void    setEnabled (bool e);
    bool    getEnabled ();

    void    colorPick (const rtengine::Coord &pickerPos, float &r, float &g, float &b, float &rpreview, float &gpreview, float &bpreview, LockableColorPicker::Size size);

    rtengine::DetailedCrop* getCrop()
    {
        return crop;
    }

    // DetailedCropListener interface
    void setDetailedCrop(
        rtengine::IImage8* im,
        rtengine::IImage8* imworking,
        const rtengine::procparams::ColorManagementParams& cmp,
        const rtengine::procparams::CropParams& cp,
        int cx,
        int cy,
        int cw,
        int ch,
        int skip
    ) override;
    void getWindow(int& cwx, int& cwy, int& cww, int& cwh, int& cskip) override;
    bool wantsTrueImage() const override
    {
        // Always produce one when we are holding none: skipping is only ever
        // safe as "keep the buffer we already have", never as "leave the
        // consumers with nothing".
        return trueImageWanted.load(std::memory_order_acquire)
            || !trueImagePresent.load(std::memory_order_acquire);
    }

    /** Told by the crop window whether any consumer of the output-profile
      * image is live: the pointer is over the canvas, a colour picker exists,
      * or a clipping / focus-mask overlay is switched on. While none are, the
      * engine skips that conversion during interactive edits. */
    void setTrueImageWanted(bool wanted)
    {
        trueImageWanted.store(wanted, std::memory_order_release);
    }

    // SizeListener interface
    void    sizeChanged  (int w, int h, int ow, int oh) override;

    void    update  ();

    // For HiDPI support, these params and buffers are sized for device pixels.
    const std::unique_ptr<rtengine::procparams::CropParams> cropParams;
    const std::unique_ptr<rtengine::procparams::ColorManagementParams> colorParams;
    Glib::RefPtr<Gdk::Pixbuf> cropPixbuf;     // image displayed on monitor, using the monitor profile (i.e. lab to monitor profile)
    Glib::RefPtr<Gdk::Pixbuf> cropPixbuftrue; // internal image in output color space for analysis (i.e. lab to either Working profile or Output profile, depending on options.rtSettings.HistogramWorking)

    /// Where a painted frame sits in the image: its top-left in 1:1 image
    /// coordinates, its pixels per image pixel, and the image size it was
    /// rendered against (a rotate or crop edit invalidates the mapping).
    struct FrameGeometry {
        int x = 0;
        int y = 0;
        double zoom = 0.0;
        int fullWidth = 0;
        int fullHeight = 0;
    };
    FrameGeometry cropPixbufGeometry; // valid while cropPixbuf is set

    /** The last sharp frame, kept after a pan or zoom invalidated cropPixbuf
      * and until the re-render is accepted. Painting only: it no longer
      * matches the current window, so overlays and pickers never read it. */
    Glib::RefPtr<Gdk::Pixbuf> heldPixbuf;
    FrameGeometry heldPixbufGeometry;

    MyMutex cimg;

private:
    struct PendingUpdate {
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        int scale = 1;
        int zoom = 0;
        int limitWidth = 0;
        int limitHeight = 0;
        int fullWidth = 0;
        int fullHeight = 0;
        unsigned long long revision = 0;
    };

    void compDim();
    struct PreparedFrame;
    void publishFrame();
    void resetFrames();
    /// cropPixbuf is about to stop matching the window: keep it for painting.
    void holdCropPixbuf();

    // size of the crop's canvas on the screen ; might be bigger than the displayed image, but not smaller
    hidpi::LogicalSize windowSize;

    int zoom;               // scale factor (e.g. 5 if 1:5 scale) ; if 1:1 scale and bigger, factor is multiplied by 1000  (i.e. 1000 for 1:1 scale, 2000 for 2:1, etc...)
    int cax, cay;           // clamped crop anchor's coordinate, i.e. point of the image that coincide to the center of the display area, expressed in image coordinates; cannot be outside the image's bounds; but if cax==cay==-1, designate the center of the image
    int cx, cy, cw, ch;     // position and size of the requested crop ; position expressed in image coordinates, so cx and cy might be negative and cw and ch higher than the image's 1:1 size
    int cropX, cropY, cropW, cropH; // cropPixbuf's displayed area (position and size), i.e. coordinates in 1:1 scale, i.e. cx, cy, cw & ch trimmed to the image's bounds
    std::atomic<bool> enabled;
    // Only immutable, fully prepared frames cross to the GTK thread.
    std::mutex frameMutex_;
    PendingUpdate viewport_;
    unsigned long long trueRevision_ = 0;
    std::unique_ptr<PreparedFrame> pendingFrame_;
    int deviceScale;
    bool isLowUpdatePriority;

    rtengine::StagedImageProcessor* ipc;
    rtengine::DetailedCrop* crop;

    CropDisplayHandler* displayHandler;

    std::atomic<bool> trueImageWanted{true};
    /// Mirrors "cropPixbuftrue is non-null", readable from the engine thread.
    std::atomic<bool> trueImagePresent{false};
    std::atomic<bool> redraw_needed;
    std::atomic<bool> initial;

    IdleRegister idle_register;
};
