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

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>

#include <gtkmm.h>

#include "guiutils.h"
#include "hidpi.h"
#include "previewregions.h"
#include "threadutils.h"

#include "rtengine/noncopyable.h"
#include "rtengine/rtengine.h"

class PreviewListener
{
public:
    virtual ~PreviewListener() = default;
    virtual void previewImageChanged() = 0;
};

class PreviewHandler;

struct PreviewHandlerIdleHelper {
    PreviewHandler* phandler;
    bool destroyed;
    int pending;
};

class PreviewHandler final : public rtengine::PreviewImageListener, public rtengine::NonCopyable
{
private:
    friend int setImageUI   (void* data);
    friend int delImageUI   (void* data);
    friend int imageReadyUI (void* data);

    IdleRegister idle_register;

protected:
    rtengine::IImage8* image;
    const std::unique_ptr<rtengine::procparams::CropParams> cropParams;
    double previewScale;
    PreviewHandlerIdleHelper* pih;
    std::list<PreviewListener*> listeners;
    MyMutex previewImgMutex;
    Glib::RefPtr<Gdk::Pixbuf> previewImg;
    bool previewImgReferencesEngineData;
    // Protected by previewImgMutex. An engine update can change pixels in place.
    std::uint64_t previewRevision_ = 0;
    std::function<void()> firstEngineImageReadyCallback;
    std::function<void()> engineImageReadyCallback;

public:

    explicit PreviewHandler (
        std::function<void()> firstEngineImageReadyCallback = {},
        std::function<void()> engineImageReadyCallback = {});
    ~PreviewHandler () override;

    void addPreviewImageListener (PreviewListener* l)
    {
        listeners.push_back (l);
    }

    // previewimagelistener
    void setImage(rtengine::IImage8* img, double scale, const rtengine::procparams::CropParams& cp) override;
    void delImage(rtengine::IImage8* img) override;
    void imageReady(const rtengine::procparams::CropParams& cp, const rtengine::SmartRepairJob& repair = {}) override;

    // this function is called when a new preview image arrives from rtengine
    void previewImageChanged ();

    // Set a placeholder preview (e.g. cached thumbnail) before the engine delivers the real image
    void setPlaceholder(Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale);
    bool trySetPlaceholder(Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale);
    bool hasPlaceholder() const;

    // with this function it is possible to ask for a rough approximation of a (possibly zoomed) crop of the image
    /// Bilinear by default: this is what a pan or zoom shows until the crop
    /// re-renders. A drag repaints it every motion event, where bilinear's
    /// cost (17 ms vs 4 ms for a 2560x1440 canvas) matters more than its look.
    Glib::RefPtr<Gdk::Pixbuf> getRoughImage(ImageCoord pos, hidpi::ScaledDeviceSize desiredSize, double zoom,
                                            Gdk::InterpType interp = Gdk::INTERP_BILINEAR);
    struct PreviewPatch {
        Glib::RefPtr<Gdk::Pixbuf> pixbuf;
        int x = 0, y = 0; // device pixels from the original blit origin
    };
    using PreviewPatches = std::array<PreviewPatch, 4>;
    PreviewPatches getRoughImagePatches(ImageCoord pos, hidpi::ScaledDeviceSize desiredSize, double zoom,
                                        Gdk::InterpType interp, const steep::preview::CoveredPixels& covered);
    hidpi::DevicePixbuf getRoughImage(hidpi::LogicalSize desiredSize, int deviceScale, double& outLogicalZoom);
    /// Display zoom (relative to the full image) a fit into desiredSize
    /// would use — pure math, no scaling. 0 if no preview is loaded.
    double getFitLogicalZoom(hidpi::LogicalSize desiredSize, std::uint64_t& revision);

    // Downsample the latest monitor-space engine result without first copying
    // the full editor preview. imageScale is output pixels per full-size pixel.
    Glib::RefPtr<Gdk::Pixbuf> getScaledEnginePreview(
        int width,
        int height,
        double& imageScale);

    // Full-size image dimensions the current engine preview represents
    // (same convention as getScaledEnginePreview). False without a preview.
    bool getEnginePreviewFullSize(int& fullWidth, int& fullHeight, int* previewLongEdge = nullptr) {
        MyMutex::MyLock lock(previewImgMutex);
        if (!previewImg || previewScale <= 0.0) {
            return false;
        }
        if (previewLongEdge) {
            *previewLongEdge = std::max(previewImg->get_width(), previewImg->get_height());
        }
        fullWidth = static_cast<int>(previewImg->get_width() * previewScale + 0.5);
        fullHeight = static_cast<int>(previewImg->get_height() * previewScale + 0.5);
        return fullWidth > 0 && fullHeight > 0;
    }

    rtengine::procparams::CropParams    getCropParams ();

    // Snapshot the current preview pixbuf and scale for reuse as a placeholder.
    // Returns a deep copy because previewImg may wrap engine memory that gets freed.
    Glib::RefPtr<Gdk::Pixbuf> getPreviewPixbuf(double& scale) {
        MyMutex::MyLock lock(previewImgMutex);
        scale = previewScale;
        if (!previewImg) {
            return Glib::RefPtr<Gdk::Pixbuf>();
        }

        return previewImgReferencesEngineData ? previewImg->copy() : previewImg;
    }
    Glib::RefPtr<Gdk::Pixbuf> tryGetPreviewPixbuf(double& scale, bool* lockBusy = nullptr) {
        if (lockBusy) {
            *lockBusy = false;
        }

        if (!previewImgMutex.trylock()) {
            if (lockBusy) {
                *lockBusy = true;
            }
            scale = 1.0;
            return {};
        }

        struct UnlockGuard {
            MyMutex& mutex;
            ~UnlockGuard() { mutex.unlock(); }
        } guard{previewImgMutex};

        scale = previewScale;
        if (!previewImg) {
            return {};
        }

        return previewImgReferencesEngineData ? previewImg->copy() : previewImg;
    }
};
