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
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rtengine.h"
#include "cropupdatestate.h"
#include "detailcache.h"
#include "pipettebuffer.h"
#include "refreshmap.h"
#include "procparams.h"
#include "rtgui/threadutils.h"

namespace rtengine
{

class Image8;
class CieImage;

using namespace procparams;

class ImProcCoordinator;
struct PartnerDepth;

class Crop final : public DetailedCrop, public PipetteBuffer
{

protected:
    // --- permanently allocated in RAM and only renewed on size changes
    Imagefloat*  origCrop;   // "one chunk" allocation
    Imagefloat*  spotCrop;   // "one chunk" allocation
    LabImage*    laboCrop;   // "one chunk" allocation
    LabImage*    labnCrop;   // "one chunk" allocation
    Imagefloat*  filmLabTapCrop; // scene-linear working RGB captured in rgbProc for Film Lab V4
    Image8*      cropImg;    // "one chunk" allocation ; displayed image in monitor color space, showing the output profile as well (soft-proofing enabled, which then correspond to workimg) or not
    float *      shbuf_real;  // "one chunk" allocation

    // --- automatically allocated and deleted when necessary, and only renewed on size changes
    Imagefloat*  transCrop;    // "one chunk" allocation, allocated if necessary
    /// Locallab's RGB output. Kept and reused across passes: allocating a
    /// crop-sized image on every pass churned tens of megabytes per slider
    /// tick and eventually stalled the pipeline outright.
    Imagefloat*  locallabCrop = nullptr;
    /// True when transCrop holds the geometric transform of the current
    /// working image. Tone edits leave both the working image and the
    /// geometry untouched, so the transform can be reused instead of re-run.
    bool         transCropValid = false;
    /// Crop origin and scale the cached transform was computed for. Panning
    /// keeps the dimensions but moves these, and the transform is position
    /// dependent, so they are part of the cache key.
    int          transCropX = -1;
    int          transCropY = -1;
    int          transCropTrafX = -1;
    int          transCropTrafY = -1;
    int          transCropSkip = -1;
    /// Lens Blur's depth model on this crop (see ImProcCoordinator's
    /// lensBlurPrev): reused until the crop's image, place, the settings or
    /// the depth map change.
    Imagefloat*  lensBlurCrop = nullptr;
    bool         lensBlurProvisional_ = false;
    // Signed defocus at unit radius, for consecutive Amount changes only.
    std::string lensFieldKey_;
    std::vector<float> lensField_;
    bool         lensBlurCropValid = false;
    std::string  lensBlurCropKey;
    std::shared_ptr<const PartnerDepth> lensBlurCropDepth;
    int          lensBlurCropX = -1;
    int          lensBlurCropY = -1;
    int          lensBlurCropSkip = -1;
    /// True when origCrop was last built from the fast preview demosaic or
    /// with preview-grade smart repairs, so the settled refinement has to
    /// rebuild it from source rather than just finish the frame.
    bool         sourceDegraded = true;
    // The last Lab pass ran Film Lab optics at reduced resolution (an
    // interactive pass); the settled pass must rerun the Lab stages.
    bool         filmOpticsDegraded = false;
    // The Lab image just before Film Lab, kept while a creative effect is on
    // so an EFFECTS-only pass (grain, light effects) replays only the tail.
    std::unique_ptr<LabImage> preEffectsCrop_;
    DetailCache detailCache_;
    // A bounded post-film copy for downstream edits, retained on settled
    // fit previews and while applying effects over an unchanged film.
    std::unique_ptr<LabImage> filmCrop_;
    procparams::FilmPresetsParams filmCropParams_; // of the last film pass
    bool         filmCropDegraded_ = false;
    struct PanFrame;
    std::unique_ptr<PanFrame> panFrame_;
    // Per-pass local-adjustment working copies, kept between passes.
    std::unique_ptr<LabImage> locallabReservBuf_;
    std::unique_ptr<LabImage> locallabLastOrigBuf_;

    // Spot prefix cache: the Lab image as it entered the selected spot k, so
    // a tick on spot k need not rerun spots 0..k-1. Keyed on the image that
    // entered the spot loop (a hash: it covers every upstream change), the
    // geometry, spots 0..k-1, the preview's references for them, the AI mask
    // generation and the global settings the spots read.
    struct SpotPrefix {
        std::unique_ptr<LabImage> image;
        int k = -1;
        std::uint64_t inputHash = 0;
        int cropx = 0, cropy = 0, skip = 0;
        std::uint64_t aiGeneration = 0;
        bool blackwhite = false;
        Glib::ustring workingProfile;
        std::vector<procparams::LocallabParams::LocallabSpot> spots;
        std::vector<float> refs;
        std::vector<LocallabListener::locallabDenoiseLC> denoiselc;
        std::vector<LocallabListener::locallabDenoiseMAD> denoisemadl;
        std::vector<LocallabListener::locallabsharAFT> sharaft;
        std::vector<LocallabListener::locallabDenoiseLC2> denoiselc2;
    };
    SpotPrefix spotPrefix_;
    /// Pipeline bits of coordinator passes that did not update this crop.
    std::atomic<int> skippedTodo{0};
    CieImage*    cieCrop;      // allocating 6 images, each in "one chunk" allocation
    // -----------------------------------------------------------------
    float**         shbuffer;

    CropUpdateState updateState;
    std::atomic<bool> closing_{false};
    int skip;
    int cropx, cropy, cropw, croph;         /// size of the detail crop image ('skip' taken into account), with border
    int trafx, trafy, trafw, trafh;         /// the size and position to get from the imagesource that is transformed to the requested crop area
    int rqcropx, rqcropy, rqcropw, rqcroph; /// size of the requested detail crop image (the image might be smaller) (without border)
    const int borderRequested;              /// requested extra border size for image processing
    int upperBorder, leftBorder;            /// extra border size really allocated for image processing

    bool cropAllocated;
    // Detach waits only for a listener callback, never an entire render.
    std::mutex listenerMutex_;
    std::atomic<DetailedCropListener*> cropImageListener;

    MyMutex cropMutex;
    ImProcCoordinator* const parent;
    const bool isDetailWindow;
    EditUniqueID getCurrEditID() const;
    bool setCropSizes(const int cropX, const int cropY, const int cropW, const int cropH, const int skip, const bool internal);
    void freeAll();

public:
    Crop(ImProcCoordinator* parent, EditDataProvider *editDataProvider, bool isDetailWindow);
    ~Crop    () override;
//   MyMutex* locMutex;
    void setEditSubscriber(EditSubscriber* newSubscriber);
    bool hasListener();
    void update(int todo, const std::function<bool()>& superseded = {}, bool progressiveRaw = false);
    /// Remember the work of a coordinator pass that skipped this crop.
    void noteSkippedUpdate(int todo)
    {
        // A union of multiple missed updates cannot promise effects-only
        // replay. Drop the hint and preserve all the required stages.
        skippedTodo.fetch_or(todo & ~(M_HIGHQUAL | M_EFFECTS));
    }
    void setWindow   (int cropX, int cropY, int cropW, int cropH, int skip) override
    {
        setCropSizes(cropX, cropY, cropW, cropH, skip, false);
    }

    /** @brief Synchronously look out if a full update is necessary
     * First try, only make fullUpdate if this returns false
     */
    bool tryUpdate   () override;
    /** @brief Asynchronously reprocess the detailed crop */
    void startUpdate () override;
    void fullUpdate  () override;

    void setListener    (DetailedCropListener* il) override;
    void detachListener () override;
    void destroy        () override;
    int get_skip();
    int getLeftBorder();
    int getUpperBorder();
};
}
