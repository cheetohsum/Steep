/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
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

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>

#include <glibmm/ustring.h>
#include <glibmm/timer.h>

#include "cieimage.h"
#include "color.h"
#include "curves.h"
#include "dcp.h"
#include "dcrop.h"
#include "lenspreview.h"
#include "edittrace.h"
#include "filmlaboptics.h"
#include "graincharacter.h"
#include "grainpreview.h"
#include "previewrefresh.h"
#include "panpreview.h"
#include "guidedfilter.h"
#include "image8.h"
#include "imagefloat.h"
#include "improccoordinator.h"
#include "labimage.h"
#include "localpreview.h"
#include "mytime.h"
#include "procparams.h"
#include "rawpipeline.h"
#include "refreshmap.h"
#include "rt_math.h"
#include "utils.h"
#include "aidenoise.h"
#include "memguard.h"
#include "iccstore.h"
// Always built: lens blur reads scene depth with or without AI masking.
#include "partnerdepthstore.h"
#ifdef RT_AI_MASKING
#include "aimaskcache.h"
#include "aimaskinput.h"
#endif

#include "rtgui/editcallbacks.h"

#pragma GCC diagnostic warning "-Wall"
#pragma GCC diagnostic warning "-Wextra"
namespace
{
// "ceil" rounding
template<typename T>
constexpr T skips(T a, T b)
{
    return a / b + static_cast<bool>(a % b);
}

}

namespace rtengine
{
using rtengine::TMatrix;

struct Crop::PanFrame {
    int x = 0, y = 0;
    bool monochrome = false, working = false;
    Glib::ustring monitor;
    RenderingIntent intent{};
    ColorManagementParams icm;
    std::unique_ptr<LabImage> input;
    std::unique_ptr<Image8> analysis;
};

Crop::Crop(ImProcCoordinator* parent, EditDataProvider *editDataProvider, bool isDetailWindow)
    : PipetteBuffer(editDataProvider), origCrop(nullptr), spotCrop(nullptr), laboCrop(nullptr), labnCrop(nullptr), filmLabTapCrop(nullptr),
      cropImg(nullptr), shbuf_real(nullptr), transCrop(nullptr), cieCrop(nullptr), shbuffer(nullptr),
      skip(10),
      cropx(0), cropy(0), cropw(-1), croph(-1),
      trafx(0), trafy(0), trafw(-1), trafh(-1),
      rqcropx(0), rqcropy(0), rqcropw(-1), rqcroph(-1),
      borderRequested(32), upperBorder(0), leftBorder(0),
      cropAllocated(false),
      cropImageListener(nullptr), parent(parent), isDetailWindow(isDetailWindow)
{
    MemGuard::objectCreated(MemGuard::Crops);
    parent->crops.push_back(this);
}

Crop::~Crop()
{
    // fullUpdate no longer holds updaterThreadStart, so the crop window's
    // close-button trylock can succeed mid-render: stop the loop and wait
    // for it before tearing anything down.
    closing_ = true;
    MemGuard::objectDestroyed(MemGuard::Crops);
    cropImageListener.store(nullptr, std::memory_order_release);
    {
        MyMutex::MyLock renderLock(parent->cropRenderMutex);
    }

    delete locallabCrop;
    locallabCrop = nullptr;
    delete lensBlurCrop;
    lensBlurCrop = nullptr;

    MyMutex::MyLock cropLock(cropMutex);

    std::vector<Crop*>::iterator i = std::find(parent->crops.begin(), parent->crops.end(), this);

    if (i != parent->crops.end()) {
        parent->crops.erase(i);
    }

    MyMutex::MyLock processingLock(parent->mProcessing);
    freeAll();
}

void Crop::destroy()
{
    MyMutex::MyLock lock(cropMutex);
    MyMutex::MyLock processingLock(parent->mProcessing);
    freeAll();
}

void Crop::setListener(DetailedCropListener* il)
{
    // We can make reads in the IF, because the mProcessing lock is only needed for change
    if (cropImageListener.load(std::memory_order_acquire) != il) {
        MyMutex::MyLock lock(cropMutex);
        cropImageListener.store(il, std::memory_order_release);
    }
}

void Crop::detachListener()
{
    std::lock_guard<std::mutex> lock(listenerMutex_);
    cropImageListener.store(nullptr, std::memory_order_release);
}

EditUniqueID Crop::getCurrEditID() const
{
    const EditSubscriber *subscriber = PipetteBuffer::dataProvider ? PipetteBuffer::dataProvider->getCurrSubscriber() : nullptr;
    return subscriber ? subscriber->getEditID() : EUID_None;
}

/*
 * Delete the edit image buffer if there's no subscriber anymore.
 * If allocation has to be done, it is deferred to Crop::update
 */
void Crop::setEditSubscriber(EditSubscriber* newSubscriber)
{
    MyMutex::MyLock lock(cropMutex);

    // At this point, editCrop.dataProvider->currSubscriber is the old subscriber
    const EditSubscriber *oldSubscriber = PipetteBuffer::dataProvider ? PipetteBuffer::dataProvider->getCurrSubscriber() : nullptr;

    if (newSubscriber == nullptr || (oldSubscriber != nullptr && oldSubscriber->getPipetteBufferType() != newSubscriber->getPipetteBufferType())) {
        if (PipetteBuffer::imgFloatBuffer != nullptr) {
            delete PipetteBuffer::imgFloatBuffer;
            PipetteBuffer::imgFloatBuffer = nullptr;
        }

        if (PipetteBuffer::LabBuffer != nullptr) {
            delete PipetteBuffer::LabBuffer;
            PipetteBuffer::LabBuffer = nullptr;
        }

        if (PipetteBuffer::singlePlaneBuffer.getWidth() != -1) {
            PipetteBuffer::singlePlaneBuffer.flushData();
        }
    }

    // If oldSubscriber == NULL && newSubscriber != NULL && newSubscriber->getEditingType() == ET_PIPETTE-> the image will be allocated when necessary
}

bool Crop::hasListener()
{
    MyMutex::MyLock cropLock(cropMutex);
    return cropImageListener.load(std::memory_order_acquire);
}

namespace
{

/// STEEP_NO_TRANSFORM_CACHE=1 restores the unconditional geometric transform.
bool neverCacheTransform()
{
    static const bool value = []() {
        const char* const env = std::getenv("STEEP_NO_TRANSFORM_CACHE");
        return env != nullptr && env[0] != '\0' && env[0] != '0';
    }();

    return value;
}

}

void Crop::update(int todo, const std::function<bool()>& superseded, bool progressiveRaw)
{
    // A repair must start from source pixels; see updatePreviewImage.
    if ((todo & M_SPOT) && !(todo & (M_INIT | M_LINDENOISE | M_HDR))) {
        todo |= M_INIT;
    }
    MyMutex::MyLock cropLock(cropMutex);
    // Any partial, cancelled or unrelated update invalidates the prior
    // monitor pixels. Re-arm the cache only after both conversions succeed.
    auto previousPan = std::move(panFrame_);
    const bool panRequest = todo == ALL && !progressiveRaw;
    ProcParams& params = *parent->params;

    // Latency instrumentation: the detail crop is what actually paints the
    // canvas, so its stage breakdown is the one that matters most. See
    // edittrace.h.
    using CropClock = std::chrono::steady_clock;
    const bool traceCrop = edittrace::enabled();
    const auto traceStart = CropClock::now();
    auto traceLast = traceStart;
    const unsigned long long traceSerial = parent->currentEditSerialFirst_;
    auto traceStage = [&](const char* stage) {
        if (!traceCrop) {
            return;
        }

        const auto now = CropClock::now();
        const auto delta = std::chrono::duration_cast<std::chrono::microseconds>(now - traceLast).count();
        const auto total = std::chrono::duration_cast<std::chrono::microseconds>(now - traceStart).count();
        edittrace::logf("cropStage stage=%s delta=%.1fms total=%.1fms todo=0x%x skip=%d size=%dx%d serial=%llu",
                        stage, delta / 1000.0, total / 1000.0, todo, skip, cropw, croph, traceSerial);
        traceLast = now;
    };
//       CropGUIListener* cropgl;

    // No need to update todo here, since it has already been changed in ImprocCoordinator::updatePreviewImage,
    // and Crop::update ask to do ALL anyway

    // give possibility to the listener to modify crop window (as the full image dimensions are already known at this point)
    int wx, wy, ww, wh, ws;
    DetailedCropListener* cropListener;
    bool listenerNeedsTrue = false;
    bool spotsDone = false;
    {
        std::lock_guard<std::mutex> lock(listenerMutex_);
        cropListener = cropImageListener.load(std::memory_order_acquire);
        if (cropListener) {
            cropListener->getWindow(wx, wy, ww, wh, ws);
            listenerNeedsTrue = cropListener->wantsTrueImage();
        }
    }
    const bool overrideWindow = cropListener != nullptr;

    // re-allocate sub-images and arrays if their dimensions changed
    bool needsinitupdate = false;

    if (!overrideWindow) {
        needsinitupdate = setCropSizes(rqcropx, rqcropy, rqcropw, rqcroph, skip, true);
    } else {
        needsinitupdate = setCropSizes(wx, wy, ww, wh, ws, true);     // this set skip=ws
    }

    // The output-profile "true" image is only needed by analysis consumers
    // (navigator readout, colour pickers, clipping / focus-mask overlays).
    // Producing it is a full-precision Lab->output LCMS conversion of the
    // whole visible crop -- measured at ~40ms for a 1.6MP fit-zoom crop,
    // more than the entire rest of an interactive tone edit. Build it on
    // settled passes and whenever geometry changed, and otherwise only while
    // something is actually reading it.
    const bool settledPass = needsinitupdate || (todo & M_HIGHQUAL) || skip == 1;
    static const bool neverSkipTrueImage = []() {
        // Verification switch: STEEP_NO_SKIP_TRUE=1 restores the old
        // unconditional conversion.
        const char* const value = std::getenv("STEEP_NO_SKIP_TRUE");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    const bool wantTrueImage = settledPass || neverSkipTrueImage || listenerNeedsTrue;

    // Coordinator passes this crop sat out still have to reach it.
    // A skipped upstream Lab edit invalidates downstream-only replay.
    todo = mergePreviewRefresh(todo, skippedTodo.exchange(0));

    // it something has been reallocated, all processing steps have to be performed
    if (needsinitupdate) {
        todo = ALL;
    } else if (todo & M_HIGHQUAL) {
        // The settled refinement only has to redo what the interactive passes
        // degraded. A working image built from the fast demosaic or with
        // preview-grade repairs is rebuilt from source; otherwise the stages
        // already ran at full quality on these very pixels, and the settled
        // pass just adds the analysis image (wantTrueImage above). Rerunning
        // everything here cost ~100ms of source, transform and local
        // adjustments for a bit-identical frame.
        static const bool legacySettle = []() {
            // Verification switch: STEEP_LEGACY_SETTLE=1 redoes the whole
            // crop on every settled pass, as before.
            const char* const value = std::getenv("STEEP_LEGACY_SETTLE");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();

        if (legacySettle || sourceDegraded
                || (todo & (M_PREPROC | M_RAW | M_INIT | M_LINDENOISE | M_HDR | M_SPOT))) {
            todo = ALL;
        } else if (lensBlurProvisional_) {
            todo |= RGBCURVE;
        } else if (filmOpticsDegraded) {
            todo |= LUMINANCECURVE;
        }
    }

    // Tells to the ImProcFunctions' tool what is the preview scale, which may lead to some simplifications
    parent->ipf.setScale(skip);

    // Keep a single immutable snapshot for both the crop and its HDR frame.
    std::shared_ptr<const Imagefloat> denoiseResult;
    Imagefloat* baseCrop = origCrop;
    int widIm = parent->fw;//full image
    int heiIm = parent->fh;

    if (todo & (M_INIT | M_LINDENOISE | M_HDR)) {
        MyMutex::MyLock lock(parent->minit);  // Also used in improccoord

        int tr = getCoarseBitMask(params.coarse);

        if (!needsinitupdate) {
            setCropSizes(rqcropx, rqcropy, rqcropw, rqcroph, skip, true);
        }
        

        //       printf("x=%d y=%d crow=%d croh=%d skip=%d\n",rqcropx, rqcropy, rqcropw, rqcroph, skip);
        //      printf("trafx=%d trafyy=%d trafwsk=%d trafHs=%d \n",trafx, trafy, trafw*skip, trafh*skip);

        Imagefloat *calclum = nullptr;//for Luminance denoise curve
        NoiseCurve noiseLCurve;
        NoiseCurve noiseCCurve;
        float autoNR = (float) settings->nrauto;//
        float autoNRmax = (float) settings->nrautomax;//

        params.dirpyrDenoise.getCurves(noiseLCurve, noiseCCurve);
        // An edit can enable denoise without rerunning RAW preprocessing.
        // Resolve before the parallel tile loop and only at full resolution.
        const double denoiseExposure = skip == 1 && params.dirpyrDenoise.enabled
            ? RawPipeline::denoiseExposure(*parent->imgsrc) : 0.;

        const int tilesize = settings->leveldnti == 0 ? 1024 : 768;
        const int overlap = settings->leveldnti == 0 ? 128 : 96;

        int numtiles_W, numtiles_H, tilewidth, tileheight, tileWskip, tileHskip;

        parent->ipf.Tile_calc(tilesize, overlap, 2, widIm, heiIm, numtiles_W, numtiles_H, tilewidth, tileheight, tileWskip, tileHskip);

        const std::unique_ptr<float[]> min_bOwner(new float[9]);
        float *min_b = min_bOwner.get();
        const std::unique_ptr<float[]> min_rOwner(new float[9]);
        float *min_r = min_rOwner.get();
        const std::unique_ptr<float[]> lumLOwner(new float[9]);
        float *lumL = lumLOwner.get();
        const std::unique_ptr<float[]> chromCOwner(new float[9]);
        float *chromC = chromCOwner.get();
        const std::unique_ptr<float[]> ryOwner(new float[9]);
        float *ry = ryOwner.get();
        const std::unique_ptr<float[]> skOwner(new float[9]);
        float *sk = skOwner.get();
        const std::unique_ptr<float[]> pcskOwner(new float[9]);
        float *pcsk = pcskOwner.get();
        const std::unique_ptr<int[]> centerTile_XOwner(new int[numtiles_W]);
        int *centerTile_X = centerTile_XOwner.get();
        const std::unique_ptr<int[]> centerTile_YOwner(new int[numtiles_H]);
        int *centerTile_Y = centerTile_YOwner.get();

        for (int cX = 0; cX < numtiles_W; cX++) {
            centerTile_X[cX] = tileWskip / 2 + tileWskip * cX;
        }

        for (int cY = 0; cY < numtiles_H; cY++) {
            centerTile_Y[cY] = tileHskip / 2 + tileHskip * cY;
        }

        if (settings->leveldnautsimpl == 1) {
            if (params.dirpyrDenoise.Cmethod == "MAN" || params.dirpyrDenoise.Cmethod == "PON")  {
                PreviewProps pp(trafx, trafy, trafw * skip, trafh * skip, skip);
                parent->imgsrc->getImage(parent->currWB, tr, origCrop, pp, params.toneCurve, params.raw);
            }
        } else {
            if (params.dirpyrDenoise.C2method == "MANU")  {
                PreviewProps pp(trafx, trafy, trafw * skip, trafh * skip, skip);
                parent->imgsrc->getImage(parent->currWB, tr, origCrop, pp, params.toneCurve, params.raw);
            }
        }

        if ((settings->leveldnautsimpl == 1 && params.dirpyrDenoise.Cmethod == "PRE") || (settings->leveldnautsimpl == 0 && params.dirpyrDenoise.C2method == "PREV")) {
            PreviewProps pp(trafx, trafy, trafw * skip, trafh * skip, skip);
            parent->imgsrc->getImage(parent->currWB, tr, origCrop, pp, params.toneCurve, params.raw);

            if ((!isDetailWindow) && parent->adnListener && skip == 1 && params.dirpyrDenoise.enabled) {
                float lowdenoise = 1.f;
                int levaut = settings->leveldnaut;

                if (levaut == 1) { //Standard
                    lowdenoise = 0.7f;
                }

                int CenterPreview_X = trafx + (trafw * skip) / 2;
                int CenterPreview_Y = trafy + (trafh * skip) / 2;
                int minimuX = 20000;
                int minimuY = 20000;
                int poscenterX = 0;
                int poscenterY = 0;

                for (int cc = 0; cc < numtiles_W; cc++) {
                    if (abs(centerTile_X[cc] - CenterPreview_X) < minimuX) {
                        minimuX = abs(centerTile_X[cc] - CenterPreview_X);
                        poscenterX = cc;
                    }
                }

                for (int cc = 0; cc < numtiles_H; cc++) {
                    if (abs(centerTile_Y[cc] - CenterPreview_Y) < minimuY) {
                        minimuY = abs(centerTile_Y[cc] - CenterPreview_Y);
                        poscenterY = cc;
                    }
                }

                //  printf("TileCX=%d  TileCY=%d  prevX=%d  prevY=%d \n",centerTile_X[poscenterX],centerTile_Y[poscenterY],CenterPreview_X,CenterPreview_Y);
                int crW;

                if (settings->leveldnv == 0) {
                    crW = 100;
                }

                if (settings->leveldnv == 1) {
                    crW = 250;
                }

                //  if (settings->leveldnv ==2) {crW=int(tileWskip/2);crH=int((tileWskip/2));}//adapted to scale of preview
                if (settings->leveldnv == 2) {
                    crW = int (tileWskip / 2);
                }

                if (settings->leveldnv == 3) {
                    crW = tileWskip - 10;
                }

                float adjustr = 1.f;

                if (params.icm.workingProfile == "ProPhoto")   {
                    adjustr = 1.f;
                } else if (params.icm.workingProfile == "Adobe RGB")  {
                    adjustr = 1.f / 1.3f;
                } else if (params.icm.workingProfile == "sRGB")       {
                    adjustr = 1.f / 1.3f;
                } else if (params.icm.workingProfile == "WideGamut")  {
                    adjustr = 1.f / 1.1f;
                } else if (params.icm.workingProfile == "Beta RGB")   {
                    adjustr = 1.f / 1.2f;
                } else if (params.icm.workingProfile == "BestRGB")    {
                    adjustr = 1.f / 1.2f;
                } else if (params.icm.workingProfile == "BruceRGB")   {
                    adjustr = 1.f / 1.2f;
                }

                AutoChromaListener* const adn = parent->adnListener.load();
                if (!parent->destroying && adn) {
                    adn->noiseTilePrev(centerTile_X[poscenterX], centerTile_Y[poscenterY], CenterPreview_X, CenterPreview_Y, crW, trafw * skip);
                }

                // I have tried "blind" some solutions..to move review ...but GUI is not my truc !
                //  int W,H;
                //  cropgl->cropMoved (centerTile_X[poscenterX],centerTile_Y[poscenterY] , W, H);
                //   cropImageListener->setPosition (int x, int y, bool update=true);
                //   bool update;
                //   cropImageListener->setPosition (centerTile_X[poscenterX],centerTile_Y[poscenterY] , true);
                //setCropSizes (centerTile_X[poscenterX], centerTile_Y[poscenterY], trafw*skip,trafh*skip , skip, true);

                // we only need image reduced to 1/4 here
                int W = origCrop->getWidth();
                int H = origCrop->getHeight();
                Imagefloat *provicalc = new Imagefloat((W + 1) / 2, (H + 1) / 2);  //for denoise curves

                for (int ii = 0; ii < H; ii += 2) {
                    for (int jj = 0; jj < W; jj += 2) {
                        provicalc->r(ii >> 1, jj >> 1) = origCrop->r(ii, jj);
                        provicalc->g(ii >> 1, jj >> 1) = origCrop->g(ii, jj);
                        provicalc->b(ii >> 1, jj >> 1) = origCrop->b(ii, jj);
                    }
                }

                parent->imgsrc->convertColorSpace(provicalc, params.icm, parent->currWB);  //for denoise luminance curve

                float maxr = 0.f;
                float maxb = 0.f;
                float chaut, redaut, blueaut, maxredaut, maxblueaut, minredaut, minblueaut, chromina, sigma, lumema, sigma_L, redyel, skinc, nsknc;
                int Nb;

                chaut = 0.f;
                redaut = 0.f;
                blueaut = 0.f;
                maxredaut = 0.f;
                maxblueaut = 0.f;
                minredaut = 0.f;
                minblueaut = 0.f;
                LUTf gamcurve(65536, 0);
                float gam, gamthresh, gamslope;
                parent->ipf.RGB_denoise_infoGamCurve(params.dirpyrDenoise, parent->imgsrc->isRAW(), gamcurve, gam, gamthresh, gamslope);
                parent->ipf.RGB_denoise_info(origCrop, provicalc, parent->imgsrc->isRAW(), gamcurve, gam, gamthresh, gamslope, params.dirpyrDenoise, denoiseExposure, chaut, Nb, redaut, blueaut, maxredaut, maxblueaut, minredaut, minblueaut, chromina, sigma, lumema, sigma_L, redyel, skinc, nsknc, true);
//                  printf("redy=%f skin=%f pcskin=%f\n",redyel, skinc,nsknc);
//                  printf("DCROP skip=%d cha=%4.0f Nb=%d red=%4.0f bl=%4.0f redM=%4.0f bluM=%4.0f  L=%4.0f sigL=%4.0f Ch=%4.0f Si=%4.0f\n",skip, chaut,Nb, redaut,blueaut, maxredaut, maxblueaut, lumema, sigma_L, chromina, sigma);
                float multip = 1.f;

                if (!parent->imgsrc->isRAW()) {
                    multip = 2.f;    //take into account gamma for TIF / JPG approximate value...not good for gamma=1
                }

                float maxmax = max(maxredaut, maxblueaut);
                float delta;
                int mode = 0;
                //  float redyel, skinc, nsknc;
                int lissage = settings->leveldnliss;
                parent->ipf.calcautodn_info(chaut, delta, Nb, levaut, maxmax, lumema, chromina, mode, lissage, redyel, skinc, nsknc);


                if (maxredaut > maxblueaut) {
                    //  maxr=(maxredaut-chaut)/((autoNRmax*multip*adjustr)/2.f);
                    maxr = (delta) / ((autoNRmax * multip * adjustr * lowdenoise) / 2.f);

                    if (minblueaut <= minredaut  && minblueaut < chaut) {
                        maxb = (-chaut + minblueaut) / (autoNRmax * multip * adjustr * lowdenoise);
                    }
                } else {
                    //  maxb=(maxblueaut-chaut)/((autoNRmax*multip*adjustr)/2.f);
                    maxb = (delta) / ((autoNRmax * multip * adjustr * lowdenoise) / 2.f);

                    if (minredaut <= minblueaut  && minredaut < chaut) {
                        maxr = (-chaut + minredaut) / (autoNRmax * multip * adjustr * lowdenoise);
                    }
                }//maxb mxr - empirical evaluation red / blue


                params.dirpyrDenoise.chroma = chaut / (autoNR * multip * adjustr * lowdenoise);
                params.dirpyrDenoise.redchro = maxr;
                params.dirpyrDenoise.bluechro = maxb;
                if (!parent->destroying && adn) {
                    adn->chromaChanged(params.dirpyrDenoise.chroma, params.dirpyrDenoise.redchro, params.dirpyrDenoise.bluechro);
                }

                delete provicalc;
            }
        }

        if (skip == 1 && params.dirpyrDenoise.enabled && !parent->denoiseInfoStore.valid && ((settings->leveldnautsimpl == 1 && params.dirpyrDenoise.Cmethod == "AUT")  || (settings->leveldnautsimpl == 0 && params.dirpyrDenoise.C2method == "AUTO"))) {
            MyTime t1aue, t2aue;
            t1aue.set();

            int crW = 100; // settings->leveldnv == 0
            int crH = 100; // settings->leveldnv == 0

            if (settings->leveldnv == 1) {
                crW = 250;
                crH = 250;
            }

            //  if (settings->leveldnv ==2) {crW=int(tileWskip/2);crH=int((tileWskip/2));}//adapted to scale of preview
            if (settings->leveldnv == 2) {
                crW = int (tileWskip / 2);
                crH = int (tileHskip / 2);
            }

            if (settings->leveldnv == 3) {
                crW = tileWskip - 10;
                crH = tileHskip - 10;
            }

            float lowdenoise = 1.f;
            int levaut = settings->leveldnaut;

            if (levaut == 1) { //Standard
                lowdenoise = 0.7f;
            }

            LUTf gamcurve(65536, 0);
            float gam, gamthresh, gamslope;
            parent->ipf.RGB_denoise_infoGamCurve(params.dirpyrDenoise, parent->imgsrc->isRAW(), gamcurve, gam, gamthresh, gamslope);
            int Nb[9];
#ifdef _OPENMP
            #pragma omp parallel
#endif
            {
                Imagefloat *origCropPart = new Imagefloat(crW, crH); //allocate memory
                Imagefloat *provicalc = new Imagefloat((crW + 1) / 2, (crH + 1) / 2);  //for denoise curves

                int  coordW[3];//coordinate of part of image to measure noise
                int  coordH[3];
                int begW = 50;
                int begH = 50;
                coordW[0] = begW;
                coordW[1] = widIm / 2 - crW / 2;
                coordW[2] = widIm - crW - begW;
                coordH[0] = begH;
                coordH[1] = heiIm / 2 - crH / 2;
                coordH[2] = heiIm - crH - begH;
#ifdef _OPENMP
                #pragma omp for schedule(dynamic) collapse(2) nowait
#endif

                for (int wcr = 0; wcr <= 2; wcr++) {
                    for (int hcr = 0; hcr <= 2; hcr++) {
                        PreviewProps ppP(coordW[wcr], coordH[hcr], crW, crH, 1);
                        parent->imgsrc->getImage(parent->currWB, tr, origCropPart, ppP, params.toneCurve, params.raw);

                        // we only need image reduced to 1/4 here
                        for (int ii = 0; ii < crH; ii += 2) {
                            for (int jj = 0; jj < crW; jj += 2) {
                                provicalc->r(ii >> 1, jj >> 1) = origCropPart->r(ii, jj);
                                provicalc->g(ii >> 1, jj >> 1) = origCropPart->g(ii, jj);
                                provicalc->b(ii >> 1, jj >> 1) = origCropPart->b(ii, jj);
                            }
                        }

                        parent->imgsrc->convertColorSpace(provicalc, params.icm, parent->currWB);  //for denoise luminance curve

                        float pondcorrec = 1.0f;
                        float chaut = 0.f, redaut = 0.f, blueaut = 0.f, maxredaut = 0.f, maxblueaut = 0.f, minredaut = 0.f, minblueaut = 0.f, chromina = 0.f, sigma = 0.f, lumema = 0.f, sigma_L = 0.f, redyel = 0.f, skinc = 0.f, nsknc = 0.f;
                        int nb = 0;
                        parent->ipf.RGB_denoise_info(origCropPart, provicalc, parent->imgsrc->isRAW(), gamcurve, gam, gamthresh, gamslope, params.dirpyrDenoise, denoiseExposure, chaut, nb, redaut, blueaut, maxredaut, maxblueaut, minredaut, minblueaut, chromina, sigma, lumema, sigma_L, redyel, skinc, nsknc);

                        //printf("DCROP skip=%d cha=%f red=%f bl=%f redM=%f bluM=%f chrom=%f sigm=%f lum=%f\n",skip, chaut,redaut,blueaut, maxredaut, maxblueaut, chromina, sigma, lumema);
                        Nb[hcr * 3 + wcr] = nb;
                        parent->denoiseInfoStore.ch_M[hcr * 3 + wcr] = pondcorrec * chaut;
                        parent->denoiseInfoStore.max_r[hcr * 3 + wcr] = pondcorrec * maxredaut;
                        parent->denoiseInfoStore.max_b[hcr * 3 + wcr] = pondcorrec * maxblueaut;
                        min_r[hcr * 3 + wcr] = pondcorrec * minredaut;
                        min_b[hcr * 3 + wcr] = pondcorrec * minblueaut;
                        lumL[hcr * 3 + wcr] = lumema;
                        chromC[hcr * 3 + wcr] = chromina;
                        ry[hcr * 3 + wcr] = redyel;
                        sk[hcr * 3 + wcr] = skinc;
                        pcsk[hcr * 3 + wcr] = nsknc;

                    }
                }

                delete provicalc;
                delete origCropPart;
            }
            float chM = 0.f;
            float MaxR = 0.f;
            float MaxB = 0.f;
            float MinR = 100000000000.f;
            float MinB = 100000000000.f;
            float maxr = 0.f;
            float maxb = 0.f;
            float Max_R[9] = {0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f};
            float Max_B[9] = {0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f};
            float Min_R[9];
            float Min_B[9];
            float MaxRMoy = 0.f;
            float MaxBMoy = 0.f;
            float MinRMoy = 0.f;
            float MinBMoy = 0.f;

            float multip = 1.f;

            if (!parent->imgsrc->isRAW()) {
                multip = 2.f;    //take into account gamma for TIF / JPG approximate value...not good for gamma=1
            }

            float adjustr = 1.f;

            if (params.icm.workingProfile == "ProPhoto")   {
                adjustr = 1.f;   //
            } else if (params.icm.workingProfile == "Adobe RGB")  {
                adjustr = 1.f / 1.3f;
            } else if (params.icm.workingProfile == "sRGB")       {
                adjustr = 1.f / 1.3f;
            } else if (params.icm.workingProfile == "WideGamut")  {
                adjustr = 1.f / 1.1f;
            } else if (params.icm.workingProfile == "Beta RGB")   {
                adjustr = 1.f / 1.2f;
            } else if (params.icm.workingProfile == "BestRGB")    {
                adjustr = 1.f / 1.2f;
            } else if (params.icm.workingProfile == "BruceRGB")   {
                adjustr = 1.f / 1.2f;
            }

            float delta[9];
            int mode = 1;
            int lissage = settings->leveldnliss;

            for (int k = 0; k < 9; k++) {
                float maxmax = max(parent->denoiseInfoStore.max_r[k], parent->denoiseInfoStore.max_b[k]);
                parent->ipf.calcautodn_info(parent->denoiseInfoStore.ch_M[k], delta[k], Nb[k], levaut, maxmax, lumL[k], chromC[k], mode, lissage, ry[k], sk[k], pcsk[k]);
                //  printf("ch_M=%f delta=%f\n",ch_M[k], delta[k]);
            }

            for (int k = 0; k < 9; k++) {
                if (parent->denoiseInfoStore.max_r[k] > parent->denoiseInfoStore.max_b[k]) {
                    Max_R[k] = (delta[k]) / ((autoNRmax * multip * adjustr * lowdenoise) / 2.f);
                    Min_B[k] = - (parent->denoiseInfoStore.ch_M[k] - min_b[k]) / (autoNRmax * multip * adjustr * lowdenoise);
                    Max_B[k] = 0.f;
                    Min_R[k] = 0.f;
                } else {
                    Max_B[k] = (delta[k]) / ((autoNRmax * multip * adjustr * lowdenoise) / 2.f);
                    Min_R[k] = - (parent->denoiseInfoStore.ch_M[k] - min_r[k])   / (autoNRmax * multip * adjustr * lowdenoise);
                    Min_B[k] = 0.f;
                    Max_R[k] = 0.f;
                }
            }

            for (int k = 0; k < 9; k++) {
                //  printf("ch_M= %f Max_R=%f Max_B=%f min_r=%f min_b=%f\n",ch_M[k],Max_R[k], Max_B[k],Min_R[k], Min_B[k]);
                chM += parent->denoiseInfoStore.ch_M[k];
                MaxBMoy += Max_B[k];
                MaxRMoy += Max_R[k];
                MinRMoy += Min_R[k];
                MinBMoy += Min_B[k];

                if (Max_R[k] > MaxR) {
                    MaxR = Max_R[k];
                }

                if (Max_B[k] > MaxB) {
                    MaxB = Max_B[k];
                }

                if (Min_R[k] < MinR) {
                    MinR = Min_R[k];
                }

                if (Min_B[k] < MinB) {
                    MinB = Min_B[k];
                }
            }

            chM /= 9;
            MaxBMoy /= 9;
            MaxRMoy /= 9;
            MinBMoy /= 9;
            MinRMoy /= 9;

            if (MaxR > MaxB) {
                maxr = MaxRMoy + (MaxR - MaxRMoy) * 0.66f; //#std Dev
                //maxb=MinB;
                maxb = MinBMoy + (MinB - MinBMoy) * 0.66f;
            } else {
                maxb = MaxBMoy + (MaxB - MaxBMoy) * 0.66f;
                maxr = MinRMoy + (MinR - MinRMoy) * 0.66f;
            }

//                  printf("DCROP skip=%d cha=%f red=%f bl=%f \n",skip, chM,maxr,maxb);
            params.dirpyrDenoise.chroma = chM / (autoNR * multip * adjustr);
            params.dirpyrDenoise.redchro = maxr;
            params.dirpyrDenoise.bluechro = maxb;
            parent->denoiseInfoStore.valid = true;
            AutoChromaListener* const adn = parent->adnListener.load();
            if (!parent->destroying && adn) {
                adn->chromaChanged(params.dirpyrDenoise.chroma, params.dirpyrDenoise.redchro, params.dirpyrDenoise.bluechro);
            }

            if (settings->verbose) {
                t2aue.set();
                printf("Info denoise auto performed in %d usec:\n", t2aue.etime(t1aue));
            }

            //end evaluate noise
        }

        //  if (params.dirpyrDenoise.Cmethod=="AUT" || params.dirpyrDenoise.Cmethod=="PON") {//reinit origCrop after Auto
        if ((settings->leveldnautsimpl == 1 && params.dirpyrDenoise.Cmethod == "AUT")  || (settings->leveldnautsimpl == 0 && params.dirpyrDenoise.C2method == "AUTO")) { //reinit origCrop after Auto
            PreviewProps pp(trafx, trafy, trafw * skip, trafh * skip, skip);
            parent->imgsrc->getImage(parent->currWB, tr, origCrop, pp, params.toneCurve, params.raw);
        }

        if (params.aiDenoise.enabled && params.aiDenoise.blend > 0) {
            denoiseResult = AIDenoiseManager::getInstance().getCachedResult(
                parent->imgsrc->getFileName(), params, parent->currWB);
            if (denoiseResult) {
                ImProcFunctions::blendAIDenoise(origCrop, denoiseResult.get(),
                    params.aiDenoise.blend / 100.0, trafx, trafy, skip);
            }
        }

        delete spotCrop;
        spotCrop = nullptr;
        if (params.spot.enabled && !params.spot.entries.empty()) {
            spotsDone = true;
            PreviewProps pp(trafx, trafy, trafw * skip, trafh * skip, skip);
            //parent->imgsrc->getImage(parent->currWB, tr, origCrop, pp, params.toneCurve, params.raw);
            parent->ipf.removeSpots(origCrop, parent->imgsrc, params.spot.entries, pp, parent->currWB, nullptr, tr,
                parent->highDetailRawComputed || !parent->imgsrc->isRAW(), parent->smartRepairPass_);
        }

        // Smart repairs may render a placeholder until their full-resolution
        // patch is ready, so a crop carrying one is never taken as settled.
        bool smartRepairs = false;
        if (params.spot.enabled) {
            for (const auto& entry : params.spot.entries) {
                smartRepairs = smartRepairs || int(entry.method) >= int(SpotMethod::AI_REMOVE);
            }
        }
        sourceDegraded = (parent->imgsrc->isRAW() && !parent->highDetailRawComputed) || smartRepairs;

        DirPyrDenoiseParams denoiseParams = params.dirpyrDenoise;

        if (params.dirpyrDenoise.Lmethod == "CUR") {
            if (noiseLCurve) {
                denoiseParams.luma = 0.5f;    //very small value to init process - select curve or slider
            } else {
                denoiseParams.luma = 0.0f;
            }
        } else if (denoiseParams.Lmethod == "SLI") {
            noiseLCurve.Reset();
        }

        if ((noiseLCurve || noiseCCurve) && skip == 1 && denoiseParams.enabled)   {  //only allocate memory if enabled and skip
            // we only need image reduced to 1/4 here
            int W = origCrop->getWidth();
            int H = origCrop->getHeight();
            calclum = new Imagefloat((W + 1) / 2, (H + 1) / 2);  //for denoise curves

            for (int ii = 0; ii < H; ii += 2) {
                for (int jj = 0; jj < W; jj += 2) {
                    calclum->r(ii >> 1, jj >> 1) = origCrop->r(ii, jj);
                    calclum->g(ii >> 1, jj >> 1) = origCrop->g(ii, jj);
                    calclum->b(ii >> 1, jj >> 1) = origCrop->b(ii, jj);
                }
            }

            parent->imgsrc->convertColorSpace(calclum, params.icm, parent->currWB);  //for denoise luminance curve
        }

        AutoChromaListener* const adn = parent->adnListener.load();
        if (skip != 1 && !parent->destroying && adn) {
                adn->noiseChanged(0.f, 0.f);
            }

        if (todo & (M_INIT | M_LINDENOISE | M_HDR)) {

            if (skip == 1 && denoiseParams.enabled) {

                float nresi, highresi;
                parent->ipf.RGB_denoise(0, origCrop, origCrop, calclum, parent->denoiseInfoStore.ch_M, parent->denoiseInfoStore.max_r, parent->denoiseInfoStore.max_b, parent->imgsrc->isRAW(), /*Roffset,*/ denoiseParams, denoiseExposure, noiseLCurve, noiseCCurve, nresi, highresi);

                AutoChromaListener* const adn = parent->adnListener.load();
                if (!parent->destroying && adn) {
                    adn->noiseChanged(nresi, highresi);
                }

                if (settings->leveldnautsimpl == 1) {
                    if ((denoiseParams.Cmethod == "AUT" || denoiseParams.Cmethod == "PRE") && !parent->destroying && adn) { // force display value of sliders
                        adn->chromaChanged(denoiseParams.chroma, denoiseParams.redchro, denoiseParams.bluechro);
                    }
                } else {
                    if ((denoiseParams.C2method == "AUTO" || denoiseParams.C2method == "PREV") && !parent->destroying && adn) { // force display value of sliders
                        adn->chromaChanged(denoiseParams.chroma, denoiseParams.redchro, denoiseParams.bluechro);
                    }
                }

            }
        }

        if (params.filmNegative.enabled && params.filmNegative.colorSpace == FilmNegativeParams::ColorSpace::INPUT) {
            parent->ipf.filmNegativeProcess(baseCrop, baseCrop, params.filmNegative);
        }

        parent->convertPreviewInput(origCrop, parent->cropConversion_);

        if (params.filmNegative.enabled && params.filmNegative.colorSpace != FilmNegativeParams::ColorSpace::INPUT) {
            parent->ipf.filmNegativeProcess(baseCrop, baseCrop, params.filmNegative);
        }

        // Double exposure: mirror of the main-preview composite, over the
        // crop's region of the full frame.
        if (params.doubleExposure.enabled && !params.doubleExposure.layers.empty()) {
            parent->ipf.doubleExposure(baseCrop, params.doubleExposure, params.icm.workingProfile, parent->fw, parent->fh, trafx, trafy, skip, false);
        }

        if (params.cg.enabled) {//gamut compression
            float mac = 0.f;
            float mac0 = 0.f;
            float mac1 = 0.f;
            float mac2 = 0.f;
            int beginend = 0;
            parent->ipf.gamutcompr(baseCrop, baseCrop, beginend, mac, mac0, mac1, mac2);
        }


    }

    traceStage("source-to-working");

    // has to be called after setCropSizes! Tools prior to this point can't handle the Edit mechanism, but that shouldn't be a problem.
    createBuffer(cropw, croph);

    // Apply Spot removal
    if ((todo & M_SPOT) && !spotsDone) {
        if (params.spot.enabled && !params.spot.entries.empty()) {
            if(!spotCrop) {
                spotCrop = new Imagefloat (cropw, croph);
            }
            baseCrop->copyData (spotCrop);
            PreviewProps pp (trafx, trafy, trafw * skip, trafh * skip, skip);
            int tr = getCoarseBitMask(params.coarse);
            parent->ipf.removeSpots (spotCrop, parent->imgsrc, params.spot.entries, pp, parent->currWB, &params.icm, tr,
                parent->highDetailRawComputed || !parent->imgsrc->isRAW(), parent->smartRepairPass_);
        } else {
            if (spotCrop) {
                delete spotCrop;
                spotCrop = nullptr;
            }
        }
    }

    if (spotCrop) {
        baseCrop = spotCrop;
    }

    std::unique_ptr<Imagefloat> fattalCrop;

    // Whenever the working image was just rebuilt from source it no longer
    // carries dehaze/Fattal, which are applied to it in place, so a rebuild
    // without M_HDR (a bare M_SPOT, a re-demosaic) must put them back too.
    if ((todo & (M_INIT | M_LINDENOISE | M_HDR)) && (params.fattal.enabled || params.dehaze.enabled)) {
        Imagefloat *f = origCrop;
        int fw = skips(parent->fw, skip);
        int fh = skips(parent->fh, skip);
        bool need_cropping = false;
        bool need_fattal = true;

        if (trafx || trafy || trafw != fw || trafh != fh) {
            need_cropping = true;

            // fattal needs to work on the full image. So here we get the full
            // image from imgsrc, and replace the denoised crop in case
            // The dehaze/Fattal result for the whole frame depends only on
            // the source image and the dehaze/Fattal parameters -- never on
            // where this crop sits -- so it can be reused until something
            // upstream actually changes. That invalidation already exists:
            // the preview pipeline drops this cache whenever a pass carries
            // M_HDR, which every event that alters the source or those tools
            // does. Tone edits and settled refreshes do not, which is the
            // point: ToneMapFattal02 measured 6.1s at fit zoom on a 26MP
            // frame, and it used to be paid on every single pass.
            //
            // Only cacheable when nothing splices crop-local pixels into the
            // frame below. Spot removal used to be one of those, which put
            // every spotted photo back on a multi-second frame per pan, zoom
            // or WB tick; heal/clone spots are now removed from the frame
            // itself and keyed below. Denoise only touches the crop at 100%,
            // so below that it splices nothing either. Smart repairs (AI
            // remove and up) fill in asynchronously and still splice.
            bool smartRepairSpots = false;
            if (params.spot.enabled) {
                for (const auto& entry : params.spot.entries) {
                    smartRepairSpots = smartRepairSpots || int(entry.method) >= int(SpotMethod::AI_REMOVE);
                }
            }
            const bool spliceDenoise = params.dirpyrDenoise.enabled && skip == 1;
            // Verification switch: STEEP_LEGACY_FATTAL=1 restores the old
            // rule (no cache with denoise, film negative or any spot).
            static const bool legacyFattal = []() {
            const char* const value = std::getenv("STEEP_LEGACY_FATTAL");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
            const bool fattalCacheable = legacyFattal
                ? !params.dirpyrDenoise.enabled && !params.filmNegative.enabled && !params.spot.enabled
                : !spliceDenoise && !params.filmNegative.enabled && !smartRepairSpots;
            const bool spotsInFrame = fattalCacheable && params.spot.enabled && !params.spot.entries.empty();

            // The frame also carries the source-side stages that run ahead
            // of dehaze in the preview; a frame built under other settings
            // for those (or before the AI Denoise result landed) is stale.
            ImProcCoordinator::FattalSourceKey sourceKey;
            sourceKey.doubleExposure = params.doubleExposure;
            sourceKey.cg = params.cg;
            sourceKey.aiDenoise = params.aiDenoise;
            sourceKey.denoiseResult = denoiseResult;
            if (spotsInFrame) {
                sourceKey.spot = params.spot;
                sourceKey.spotFullQuality = parent->highDetailRawComputed || !parent->imgsrc->isRAW();
            }

            if (fattalCacheable && parent->fattalCachePrev
                    && parent->fattalCachePrevSkip == skip
                    && parent->fattalCachePrevKey == sourceKey) {
                std::swap(parent->fattal_11_dcrop_cache, parent->fattalCachePrev);
                std::swap(parent->fattalCacheSkip, parent->fattalCachePrevSkip);
                std::swap(parent->fattalCacheKey, parent->fattalCachePrevKey);
            }

            if (fattalCacheable && parent->fattal_11_dcrop_cache
                    && parent->fattalCacheSkip == skip
                    && parent->fattalCacheKey == sourceKey) {
                f = parent->fattal_11_dcrop_cache;
                need_fattal = false;
            } else {
                f = new Imagefloat(fw, fh);
                fattalCrop.reset(f);
                PreviewProps pp(0, 0, parent->fw, parent->fh, skip);
                int tr = getCoarseBitMask(params.coarse);
                parent->imgsrc->getImage(parent->currWB, tr, f, pp, params.toneCurve, params.raw);
                traceStage("hdr-fullframe-getImage");

                // Same source-side stages, in the same order, as the preview
                // (improccoordinator) and this crop's own buffer: dropping
                // them here lost Double Exposure, gamut compression and AI
                // Denoise from every 1:1 view with dehaze or Fattal on.
                if (denoiseResult) {
                    ImProcFunctions::blendAIDenoise(f, denoiseResult.get(), params.aiDenoise.blend / 100.0, 0, 0, skip);
                }

                if (spotsInFrame) {
                    // Where the crop removes them: on source pixels, before
                    // the colour-space conversion.
                    PreviewProps framePP(0, 0, parent->fw, parent->fh, skip);
                    parent->ipf.removeSpots(f, parent->imgsrc, params.spot.entries, framePP, parent->currWB, nullptr, tr,
                        sourceKey.spotFullQuality, parent->smartRepairPass_);
                    traceStage("hdr-fullframe-spots");
                }

                parent->imgsrc->convertColorSpace(f, params.icm, parent->currWB);

                if (params.doubleExposure.enabled && !params.doubleExposure.layers.empty()) {
                    parent->ipf.doubleExposure(f, params.doubleExposure, params.icm.workingProfile, parent->fw, parent->fh, 0, 0, skip, false);
                }

                if (params.cg.enabled) {
                    float mac = 0.f;
                    float mac0 = 0.f;
                    float mac1 = 0.f;
                    float mac2 = 0.f;
                    int beginend = 0;
                    parent->ipf.gamutcompr(f, f, beginend, mac, mac0, mac1, mac2);
                }
                traceStage("hdr-fullframe-convert");

                if (!fattalCacheable) {
                    // copy the denoised crop
                    int oy = trafy / skip;
                    int ox = trafx / skip;
#ifdef _OPENMP
                    #pragma omp parallel for
#endif

                    for (int y = 0; y < baseCrop->getHeight(); ++y) {
                        int dy = oy + y;

                        for (int x = 0; x < baseCrop->getWidth(); ++x) {
                            int dx = ox + x;
                            f->r(dy, dx) = baseCrop->r(y, x);
                            f->g(dy, dx) = baseCrop->g(y, x);
                            f->b(dy, dx) = baseCrop->b(y, x);
                        }
                    }
                } else if (fattalCacheable) {
                    // A different zoom needs a different frame; keep the
                    // newest two (fit and 100%).
                    if (parent->fattal_11_dcrop_cache != f) {
                        delete parent->fattalCachePrev;
                        parent->fattalCachePrev = parent->fattal_11_dcrop_cache;
                        parent->fattalCachePrevSkip = parent->fattalCacheSkip;
                        parent->fattalCachePrevKey = parent->fattalCacheKey;
                    }

                    parent->fattal_11_dcrop_cache = f; // cache this globally
                    parent->fattalCacheSkip = skip;
                    parent->fattalCacheKey = sourceKey;
                    fattalCrop.release();
                }
            }
        }

        if (need_fattal) {
            parent->ipf.dehaze(f, params.dehaze);
            traceStage("hdr-dehaze");
            parent->ipf.ToneMapFattal02(f, params.fattal, 3, 0, nullptr, 0, 0, 0, false);
            traceStage("hdr-fattal");
        }

        // crop back to the size expected by the rest of the pipeline
        if (need_cropping) {
            Imagefloat *c = origCrop;

            int oy = trafy / skip;
            int ox = trafx / skip;
#ifdef _OPENMP
            #pragma omp parallel for
#endif

            for (int y = 0; y < trafh; ++y) {
                int cy = y + oy;

                for (int x = 0; x < trafw; ++x) {
                    int cx = x + ox;
                    c->r(y, x) = f->r(cy, cx);
                    c->g(y, x) = f->g(cy, cx);
                    c->b(y, x) = f->b(cy, cx);
                }
            }

            baseCrop = c;
        } else {
            baseCrop = f;
        }
    }

    traceStage("spot-and-hdr");

    const bool needstransform  = parent->ipf.needsTransform(skips(parent->fw, skip), skips(parent->fh, skip), parent->imgsrc->getRotateDegree(), parent->imgsrc->getMetaData());
    const bool cam02 = params.colorappearance.modelmethod == "02" && params.colorappearance.enabled;

    // transform
   // if (needstransform || ((todo & (M_TRANSFORM | M_RGBCURVE)) && params.dirpyrequalizer.cbdlMethod == "bef" && params.dirpyrequalizer.enabled && !params.colorappearance.enabled)) {
    const bool cbdlBefore = (todo & (M_TRANSFORM | M_RGBCURVE))
        && params.dirpyrequalizer.cbdlMethod == "bef"
        && params.dirpyrequalizer.enabled && !cam02;

    if (needstransform || cbdlBefore) {
        const bool sizeChanged = !transCrop
            || transCrop->getWidth() != cropw || transCrop->getHeight() != croph;

        if (sizeChanged) {
            delete transCrop;
            transCrop = nullptr;    // never dangling if the new throws
            transCrop = new Imagefloat(cropw, croph);
            transCropValid = false;
        }

        // Lens correction, rotation and the rest of the geometric transform
        // consume the working image and the geometry parameters -- a tone
        // edit changes neither, so the previous result still stands. Recompute
        // only when the working image was rebuilt or the geometry moved.
        //
        // The cbdl "bef" branch just below writes its result back into this
        // same buffer, so whenever it runs the transform must be redone from
        // the working image and the cache is marked spent.
        // The transform is position dependent -- lens distortion, vignetting
        // and rotation all key off where this crop sits in the full frame.
        // Panning changes cropx/cropy/trafx/trafy without changing the crop's
        // dimensions, so geometry alone is not enough to decide the cache is
        // still good; the origin and skip have to match too.
        const bool originMoved = transCropX != cropx || transCropY != cropy
            || transCropTrafX != trafx || transCropTrafY != trafy
            || transCropSkip != skip;

        const bool transformDirty = !transCropValid
            || cbdlBefore
            || sizeChanged
            || originMoved
            || (todo & (M_PREPROC | M_RAW | M_INIT | M_LINDENOISE | M_HDR | M_SPOT | M_TRANSFORM))
            || neverCacheTransform();

        if (transformDirty) {
            if (needstransform)
                parent->ipf.transform(baseCrop, transCrop, cropx / skip, cropy / skip, trafx / skip, trafy / skip, skips(parent->fw, skip), skips(parent->fh, skip), parent->getFullWidth(), parent->getFullHeight(),
                                      parent->imgsrc->getMetaData(),
                                      parent->imgsrc->getRotateDegree(), false);
            else {
                baseCrop->copyData(transCrop);
            }

            transCropX = cropx;
            transCropY = cropy;
            transCropTrafX = trafx;
            transCropTrafY = trafy;
            transCropSkip = skip;
            transCropValid = !cbdlBefore;
        }

        baseCrop = transCrop;
    } else {
        delete transCrop;
        transCrop = nullptr;
        transCropValid = false;
    }

   // if ((todo & (M_TRANSFORM | M_RGBCURVE))  && params.dirpyrequalizer.cbdlMethod == "bef" && params.dirpyrequalizer.enabled && !params.colorappearance.enabled) {
    if ((todo & (M_TRANSFORM | M_RGBCURVE))  && params.dirpyrequalizer.cbdlMethod == "bef" && params.dirpyrequalizer.enabled && !cam02) {

        const int W = baseCrop->getWidth();
        const int H = baseCrop->getHeight();
        LabImage labcbdl(W, H);
        parent->ipf.rgb2lab(*baseCrop, labcbdl, params.icm.workingProfile);
        parent->ipf.dirpyrequalizer(&labcbdl, skip);
        parent->ipf.lab2rgb(labcbdl, *baseCrop, params.icm.workingProfile);

    }
    traceStage("transform");

    // Lens Blur's depth model: mirror of the main preview's, over the crop's
    // part of the transformed frame.
    if (ImProcFunctions::lensBlurSceneActive(params.lensBlur)) {
        const auto imageId = parent->imgsrc->getFileName().raw();
        std::shared_ptr<const PartnerDepth> sceneDepth;
#ifdef RT_AI_MASKING
        if (ImProcFunctions::lensBlurSceneNeedsDepth(params.lensBlur)) {
            sceneDepth = previewSceneDepth(imageId, params, parent->fw, parent->fh);
        }
#endif
        const bool firstDepth = bool(sceneDepth);
        if (!sceneDepth) {
            sceneDepth = PartnerDepthStore::getInstance().peekSceneDepth(
                imageId, parent->fw, parent->fh, params.icm.workingProfile);
        }
        const std::string key = ImProcFunctions::lensBlurSceneKey(params.lensBlur, params.toneCurve.expcomp);
        const bool sizeChanged = !lensBlurCrop
            || lensBlurCrop->getWidth() != baseCrop->getWidth() || lensBlurCrop->getHeight() != baseCrop->getHeight();
        constexpr int downstream = M_AUTOEXP | M_RGBCURVE | M_LUMACURVE | M_LUMINANCE | M_COLOR | M_EFFECTS
                                       | M_MONITOR | M_HIGHQUAL | M_MINUPDATE | M_CROP | M_BLURMAP | M_VOID;
        const bool sourceChanged = sizeChanged || !lensBlurCropValid || (todo & ~downstream) || cbdlBefore
            || lensBlurCropX != cropx || lensBlurCropY != cropy || lensBlurCropSkip != skip
            || sceneDepth != lensBlurCropDepth;
        const bool dirty = sourceChanged || (settledPass && lensBlurProvisional_) || key != lensBlurCropKey;

        if (dirty) {
            if (sizeChanged) {
                delete lensBlurCrop;
                lensBlurCrop = nullptr;    // never dangling if the new throws
                lensBlurCrop = new Imagefloat(baseCrop->getWidth(), baseCrop->getHeight());
            }

            lensBlurProvisional_ = (!settledPass || (firstDepth && skip > 1)) && !std::getenv("STEEP_FULL_LENS_PREVIEW");
            const bool cacheField = lensBlurProvisional_ && sceneDepth && params.lensBlur.focusMode != 1
                && size_t(baseCrop->getWidth()) * baseCrop->getHeight() <= 8000000;
            if (cacheField) {
                auto focus = params.lensBlur;
                // The signed depth field depends on focus, not on
                // the pupil's shape or size. The rendered crop key includes both.
                focus.amount = 1;
                focus.aperture = 1.4;
                focus.shape.clear();
                focus.lens.clear();
                focus.cateye = 0.;
                focus.glow = 0.;
                focus.bokeh = 0.;
                const auto fieldKey = ImProcFunctions::lensBlurSceneKey(focus, 0.);
                if (sourceChanged || fieldKey != lensFieldKey_) {
                    lensField_.clear();
                } else if (!lensField_.empty()) {
                    traceStage("lens-field-hit");
                }
                lensFieldKey_ = fieldKey;
            } else {
                std::vector<float>().swap(lensField_);
            }
            lensBlurCropValid = renderLensPreview(baseCrop, lensBlurCrop, params.lensBlur, params.toneCurve.expcomp,
                                                   parent->fw, parent->fh, cropx, cropy, std::max(skip, 1),
                                                   sceneDepth.get(), lensBlurProvisional_, superseded,
                                                   cacheField ? &lensField_ : nullptr);
            if (superseded && superseded()) {
                lensBlurCropValid = false;
                noteSkippedUpdate(RGBCURVE);
                traceStage("superseded-lens");
                return;
            }
            if (firstDepth && lensBlurCropValid) {
                traceStage("lens-depth-preview");
            }
            lensBlurCropKey = key;
            lensBlurCropDepth = sceneDepth;
            lensBlurCropX = cropx;
            lensBlurCropY = cropy;
            lensBlurCropSkip = skip;
        }

        if (lensBlurCropValid) {
            baseCrop = lensBlurCrop;
        }
    } else if (lensBlurCrop) {
        delete lensBlurCrop;
        lensBlurCrop = nullptr;
        lensBlurCropValid = false;
        lensBlurCropDepth.reset();
        std::vector<float>().swap(lensField_);
        lensBlurProvisional_ = false;
    }
    traceStage("lens-blur");

    if ((todo & (M_AUTOEXP | M_RGBCURVE)) && params.locallab.enabled && !params.locallab.spots.empty()) {
        //I made a little change here. Rather than have luminanceCurve (and others) use in/out lab images, we can do more if we copy right here.
        parent->ipf.rgb2lab(*baseCrop, *laboCrop, params.icm.workingProfile);
 

        const std::unique_ptr<LabImage>& reservCrop = reuseLabCopy(locallabReservBuf_, *laboCrop);
        std::unique_ptr<LabImage> savenormtmCrop;
        std::unique_ptr<LabImage> savenormretiCrop;
        auto& lllocalcurve2 = parent->lllocalcurve;
        auto& cllocalcurve2 = parent->cllocalcurve;
        auto& lclocalcurve2 = parent->lclocalcurve;
        auto& cclocalcurve2 = parent->cclocalcurve;
        auto& rgblocalcurve2 = parent->rgblocalcurve;
        auto& exlocalcurve2 = parent->exlocalcurve;
        auto& lmasklocalcurve2 = parent->lmasklocalcurve;
        auto& lmaskexplocalcurve2 = parent->lmaskexplocalcurve;
        auto& lmaskSHlocalcurve2 = parent->lmaskSHlocalcurve;
       // auto& ghslocalcurve2 = parent->ghslocalcurve;
        auto& lmaskviblocalcurve2 = parent->lmaskviblocalcurve;
        auto& lmasktmlocalcurve2 = parent->lmasktmlocalcurve;
        auto& lmaskretilocalcurve2 = parent->lmaskretilocalcurve;
        auto& lmaskcblocalcurve2 = parent->lmaskcblocalcurve;
        auto& lmaskbllocalcurve2 = parent->lmaskbllocalcurve;
        auto& lmasklclocalcurve2 = parent->lmasklclocalcurve;
        auto& lmaskloglocalcurve2 = parent->lmaskloglocalcurve;
        auto& lmaskcielocalcurve2 = parent->lmaskcielocalcurve;
        auto& cielocalcurve2 = parent->cielocalcurve;
        auto& cielocalcurve22 = parent->cielocalcurve2;
        auto& jzlocalcurve2 = parent->jzlocalcurve;
        auto& czlocalcurve2 = parent->czlocalcurve;
        auto& czjzlocalcurve2 = parent->czjzlocalcurve;
        auto& hltonecurveloc2 = parent->hltonecurveloc;
        auto& shtonecurveloc2 = parent->shtonecurveloc;
        auto& tonecurveloc2 = parent->tonecurveloc;
        auto& lightCurveloc2 = parent->lightCurveloc;
        auto& locRETgainCurve = parent->locRETgainCurve;
        auto& locRETtransCurve = parent->locRETtransCurve;
        auto& loclhCurve = parent->loclhCurve;
        auto& lochhCurve = parent->lochhCurve;
        auto& locchCurve = parent->locchCurve;
        auto& lochhCurvejz = parent->lochhCurvejz;
        auto& locchCurvejz = parent->locchCurvejz;
        auto& loclhCurvejz = parent->loclhCurvejz;
        auto& locccmasCurve = parent->locccmasCurve;
        auto& locllmasCurve = parent->locllmasCurve;
        auto& lochhmasCurve = parent->lochhmasCurve;
        auto& lochhhmasCurve = parent->lochhhmasCurve;
        auto& lochhhmascieCurve = parent->lochhhmascieCurve;
        auto& locccmasexpCurve = parent->locccmasexpCurve;
        auto& locllmasexpCurve = parent->locllmasexpCurve;
        auto& lochhmasexpCurve = parent->lochhmasexpCurve;
        auto& locccmasSHCurve = parent->locccmasSHCurve;
        auto& locllmasSHCurve = parent->locllmasSHCurve;
        auto& lochhmasSHCurve = parent->lochhmasSHCurve;
        auto& locccmasvibCurve = parent->locccmasvibCurve;
        auto& locllmasvibCurve = parent->locllmasvibCurve;
        auto& lochhmasvibCurve = parent->lochhmasvibCurve;
        auto& locccmaslcCurve = parent->locccmaslcCurve;
        auto& locllmaslcCurve = parent->locllmaslcCurve;
        auto& lochhmaslcCurve = parent->lochhmaslcCurve;
        auto& locccmascbCurve = parent->locccmascbCurve;
        auto& locllmascbCurve = parent->locllmascbCurve;
        auto& lochhmascbCurve = parent->lochhmascbCurve;
        auto& locccmasretiCurve = parent->locccmasretiCurve;
        auto& locllmasretiCurve = parent->locllmasretiCurve;
        auto& lochhmasretiCurve = parent->lochhmasretiCurve;
        auto& locccmastmCurve = parent->locccmastmCurve;
        auto& locllmastmCurve = parent->locllmastmCurve;
        auto& lochhmastmCurve = parent->lochhmastmCurve;
        auto& locccmasblCurve = parent->locccmasblCurve;
        auto& locllmasblCurve = parent->locllmasblCurve;
        auto& lochhmasblCurve = parent->lochhmasblCurve;
        auto& locccmaslogCurve = parent->locccmaslogCurve;
        auto& locllmaslogCurve = parent->locllmaslogCurve;
        auto& lochhmaslogCurve = parent->lochhmaslogCurve;
        auto& locccmascieCurve = parent->locccmascieCurve;
        auto& locllmascieCurve = parent->locllmascieCurve;
        auto& lochhmascieCurve = parent->lochhmascieCurve;
        
        auto& locccmas_Curve = parent->locccmas_Curve;
        auto& locllmas_Curve = parent->locllmas_Curve;
        auto& lochhmas_Curve = parent->lochhmas_Curve;
        auto& lochhhmas_Curve = parent->lochhhmas_Curve;
        auto& locwavCurve = parent->locwavCurve;
        auto& locwavCurvejz = parent->locwavCurvejz;
        auto& loclmasCurveblwav = parent->loclmasCurveblwav;
        auto& loclmasCurvecolwav = parent->loclmasCurvecolwav;
        auto& loclmasCurveciewav = parent->loclmasCurveciewav;
        auto& loclevwavCurve = parent->loclevwavCurve;
        auto& locconwavCurve = parent->locconwavCurve;
        auto& loccompwavCurve = parent->loccompwavCurve;
        auto& loccomprewavCurve = parent->loccomprewavCurve;
        auto& locedgwavCurve = parent->locedgwavCurve;
        auto& locwavCurvehue = parent->locwavCurvehue;
        auto& locwavCurvehuecont = parent->locwavCurvehuecont;
        auto& locwavCurveden = parent->locwavCurveden;
        auto& lmasklocal_curve2 = parent->lmasklocal_curve;
        auto& loclmasCurve_wav = parent->loclmasCurve_wav;
        //big bug found 29//11/2024
        std::vector<LocallabListener::locallabDenoiseLC> localldenoiselc;
        std::vector<LocallabListener::locallabDenoiseMAD> localldenoisemadl;
        std::vector<LocallabListener::locallabsharAFT> locallsharaft;
        std::vector<LocallabListener::locallabDenoiseLC2> localldenoiselc2;

        // Spot prefix cache (see SpotPrefix in dcrop.h). Off in every mask or
        // delta-E display mode (those rewrite params after the selected spot)
        // and for spot 0. STEEP_NO_LOCALLAB_PREFIX=1 turns it off.
        static const bool noSpotPrefix = []() {
            const char* const value = std::getenv("STEEP_NO_LOCALLAB_PREFIX");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        const int spotCount = static_cast<int>(params.locallab.spots.size());
        const int prefixSpot = params.locallab.selspot;
        const bool prefixUsable = !noSpotPrefix && prefixSpot > 0 && prefixSpot < spotCount
            && !parent->isShowingMaskView();
        std::uint64_t prefixInputHash = 0;
        std::uint64_t prefixAiGeneration = 0;
        std::vector<float> prefixRefs;
        if (prefixUsable) {
            prefixInputHash = localPreviewFingerprint(*laboCrop);
#ifdef RT_AI_MASKING
            prefixAiGeneration = AIMaskCache::getInstance().getGeneration();
#endif
            for (int sp = 0; sp < prefixSpot; ++sp) {
                for (const std::vector<float>* refs : {&parent->huerefblurs, &parent->chromarefblurs, &parent->lumarefblurs,
                                                       &parent->huerefs, &parent->chromarefs, &parent->lumarefs,
                                                       &parent->sobelrefs, &parent->avgs, &parent->meantms,
                                                       &parent->stdtms, &parent->meanretis, &parent->stdretis}) {
                    prefixRefs.push_back(sp < static_cast<int>(refs->size()) ? (*refs)[sp] : 0.f);
                }
            }
        }
        const auto prefixMatches = [&]() {
            const SpotPrefix& c = spotPrefix_;
            if (!c.image || c.k != prefixSpot || c.inputHash != prefixInputHash
                    || c.image->W != labnCrop->W || c.image->H != labnCrop->H
                    || c.cropx != cropx || c.cropy != cropy || c.skip != skip
                    || c.aiGeneration != prefixAiGeneration
                    || c.blackwhite != params.blackwhite.enabled
                    || c.workingProfile != params.icm.workingProfile
                    || c.refs != prefixRefs || static_cast<int>(c.spots.size()) != prefixSpot) {
                return false;
            }
            for (int sp = 0; sp < prefixSpot; ++sp) {
                if (!(c.spots[sp] == params.locallab.spots[sp])) {
                    return false;
                }
            }
            return true;
        };

        int firstSpot = 0;
        const bool hit = prefixUsable && prefixMatches();
        LabImage* startImage = hit ? spotPrefix_.image.get() : laboCrop;
        labnCrop->CopyFrom(startImage);
        // Lab_Local only reads lastorig for Merge with previous (mfou).
        // The first spot already has an immutable input, including on a hit.
        LabImage* lastorigCrop = startImage;
        if (hit) {
            localldenoiselc = spotPrefix_.denoiselc;
            localldenoisemadl = spotPrefix_.denoisemadl;
            locallsharaft = spotPrefix_.sharaft;
            localldenoiselc2 = spotPrefix_.denoiselc2;
            firstSpot = prefixSpot;
            traceStage("locallab-prefix-hit");
        }

        traceStage("locallab-setup");
        for (int sp = firstSpot; sp < (int)params.locallab.spots.size(); sp++) {
            if (prefixUsable && firstSpot == 0 && sp == prefixSpot) {
                // Entering the selected spot: keep what spots 0..k-1 made.
                SpotPrefix& c = spotPrefix_;
                if (!c.image || c.image->W != labnCrop->W || c.image->H != labnCrop->H) {
                    c.image.reset(new LabImage(*labnCrop, true));
                } else {
                    c.image->CopyFrom(labnCrop);
                }
                c.k = prefixSpot;
                c.inputHash = prefixInputHash;
                c.cropx = cropx;
                c.cropy = cropy;
                c.skip = skip;
                c.aiGeneration = prefixAiGeneration;
                c.blackwhite = params.blackwhite.enabled;
                c.workingProfile = params.icm.workingProfile;
                c.refs = prefixRefs;
                c.spots.assign(params.locallab.spots.begin(), params.locallab.spots.begin() + prefixSpot);
                c.denoiselc = localldenoiselc;
                c.denoisemadl = localldenoisemadl;
                c.sharaft = locallsharaft;
                c.denoiselc2 = localldenoiselc2;
            }
            locRETgainCurve.Set(params.locallab.spots.at(sp).localTgaincurve);
            locRETtransCurve.Set(params.locallab.spots.at(sp).localTtranscurve);
            const bool LHutili = loclhCurve.Set(params.locallab.spots.at(sp).LHcurve);
            const bool HHutili = lochhCurve.Set(params.locallab.spots.at(sp).HHcurve);
            const bool CHutili = locchCurve.Set(params.locallab.spots.at(sp).CHcurve);
            const bool HHutilijz = lochhCurvejz.Set(params.locallab.spots.at(sp).HHcurvejz);
            const bool CHutilijz = locchCurvejz.Set(params.locallab.spots.at(sp).CHcurvejz);
            const bool LHutilijz = loclhCurvejz.Set(params.locallab.spots.at(sp).LHcurvejz);
            const bool lcmasutili = locccmasCurve.Set(params.locallab.spots.at(sp).CCmaskcurve);
            const bool llmasutili = locllmasCurve.Set(params.locallab.spots.at(sp).LLmaskcurve);
            const bool lhmasutili = lochhmasCurve.Set(params.locallab.spots.at(sp).HHmaskcurve);
            const bool lhhmasutili = lochhhmasCurve.Set(params.locallab.spots.at(sp).HHhmaskcurve);
            const bool lhhmascieutili = lochhhmascieCurve.Set(params.locallab.spots.at(sp).HHhmaskciecurve);
            const bool lcmasexputili = locccmasexpCurve.Set(params.locallab.spots.at(sp).CCmaskexpcurve);
            const bool llmasexputili = locllmasexpCurve.Set(params.locallab.spots.at(sp).LLmaskexpcurve);
            const bool lhmasexputili = lochhmasexpCurve.Set(params.locallab.spots.at(sp).HHmaskexpcurve);
            const bool lcmasSHutili = locccmasSHCurve.Set(params.locallab.spots.at(sp).CCmaskSHcurve);
            const bool llmasSHutili = locllmasSHCurve.Set(params.locallab.spots.at(sp).LLmaskSHcurve);
            const bool lhmasSHutili = lochhmasSHCurve.Set(params.locallab.spots.at(sp).HHmaskSHcurve);
            const bool lcmasvibutili = locccmasvibCurve.Set(params.locallab.spots.at(sp).CCmaskvibcurve);
            const bool llmasvibutili = locllmasvibCurve.Set(params.locallab.spots.at(sp).LLmaskvibcurve);
            const bool lhmasvibutili = lochhmasvibCurve.Set(params.locallab.spots.at(sp).HHmaskvibcurve);
            const bool lcmascbutili = locccmascbCurve.Set(params.locallab.spots.at(sp).CCmaskcbcurve);
            const bool llmascbutili = locllmascbCurve.Set(params.locallab.spots.at(sp).LLmaskcbcurve);
            const bool lhmascbutili = lochhmascbCurve.Set(params.locallab.spots.at(sp).HHmaskcbcurve);
            const bool lcmasretiutili = locccmasretiCurve.Set(params.locallab.spots.at(sp).CCmaskreticurve);
            const bool llmasretiutili = locllmasretiCurve.Set(params.locallab.spots.at(sp).LLmaskreticurve);
            const bool lhmasretiutili = lochhmasretiCurve.Set(params.locallab.spots.at(sp).HHmaskreticurve);
            const bool lcmastmutili = locccmastmCurve.Set(params.locallab.spots.at(sp).CCmasktmcurve);
            const bool llmastmutili = locllmastmCurve.Set(params.locallab.spots.at(sp).LLmasktmcurve);
            const bool lhmastmutili = lochhmastmCurve.Set(params.locallab.spots.at(sp).HHmasktmcurve);
            const bool lcmasblutili = locccmasblCurve.Set(params.locallab.spots.at(sp).CCmaskblcurve);
            const bool llmasblutili = locllmasblCurve.Set(params.locallab.spots.at(sp).LLmaskblcurve);
            const bool lhmasblutili = lochhmasblCurve.Set(params.locallab.spots.at(sp).HHmaskblcurve);
            const bool lcmaslogutili = locccmaslogCurve.Set(params.locallab.spots.at(sp).CCmaskcurveL);
            const bool llmaslogutili = locllmaslogCurve.Set(params.locallab.spots.at(sp).LLmaskcurveL);
            const bool lhmaslogutili = lochhmaslogCurve.Set(params.locallab.spots.at(sp).HHmaskcurveL);
            const bool lcmascieutili = locccmascieCurve.Set(params.locallab.spots.at(sp).CCmaskciecurve);
            const bool llmascieutili = locllmascieCurve.Set(params.locallab.spots.at(sp).LLmaskciecurve);
            const bool lhmascieutili = lochhmascieCurve.Set(params.locallab.spots.at(sp).HHmaskciecurve);
            
            const bool lcmas_utili = locccmas_Curve.Set(params.locallab.spots.at(sp).CCmask_curve);
            const bool llmas_utili = locllmas_Curve.Set(params.locallab.spots.at(sp).LLmask_curve);
            const bool lhmas_utili = lochhmas_Curve.Set(params.locallab.spots.at(sp).HHmask_curve);
            const bool lhhmas_utili = lochhhmas_Curve.Set(params.locallab.spots.at(sp).HHhmask_curve);
            const bool lmasutili_wav = loclmasCurve_wav.Set(params.locallab.spots.at(sp).LLmask_curvewav);
            const bool lmasutiliblwav = loclmasCurveblwav.Set(params.locallab.spots.at(sp).LLmaskblcurvewav);
            const bool lmasutilicolwav = loclmasCurvecolwav.Set(params.locallab.spots.at(sp).LLmaskcolcurvewav);
            const bool lmasutiliciewav = loclmasCurveciewav.Set(params.locallab.spots.at(sp).LLmaskciecurvewav);
            const bool lcmaslcutili = locccmaslcCurve.Set(params.locallab.spots.at(sp).CCmasklccurve);
            const bool llmaslcutili = locllmaslcCurve.Set(params.locallab.spots.at(sp).LLmasklccurve);
            const bool lhmaslcutili = lochhmaslcCurve.Set(params.locallab.spots.at(sp).HHmasklccurve);
            const bool locwavutili = locwavCurve.Set(params.locallab.spots.at(sp).locwavcurve);
            const bool locwavutilijz = locwavCurvejz.Set(params.locallab.spots.at(sp).locwavcurvejz);
            const bool locwavhueutili = locwavCurvehue.Set(params.locallab.spots.at(sp).locwavcurvehue);
            const bool locwavhueutilicont = locwavCurvehuecont.Set(params.locallab.spots.at(sp).locwavcurvehuecont);
            const bool locwavdenutili = locwavCurveden.Set(params.locallab.spots.at(sp).locwavcurveden);
            const bool loclevwavutili = loclevwavCurve.Set(params.locallab.spots.at(sp).loclevwavcurve);
            const bool locconwavutili = locconwavCurve.Set(params.locallab.spots.at(sp).locconwavcurve);
            const bool loccompwavutili = loccompwavCurve.Set(params.locallab.spots.at(sp).loccompwavcurve);
            const bool loccomprewavutili = loccomprewavCurve.Set(params.locallab.spots.at(sp).loccomprewavcurve);
            const bool locedgwavutili = locedgwavCurve.Set(params.locallab.spots.at(sp).locedgwavcurve);
            const bool locallutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).llcurve, lllocalcurve2, skip);
            const bool localclutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).clcurve, cllocalcurve2, skip);
            const bool locallcutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).lccurve, lclocalcurve2, skip);
            const bool localrgbutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).rgbcurve, rgblocalcurve2, skip);
            const bool localcutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).cccurve, cclocalcurve2, skip);
            const bool localexutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).excurve, exlocalcurve2, skip);
            const bool localmaskutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskcurve, lmasklocalcurve2, skip);
            const bool localmaskexputili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskexpcurve, lmaskexplocalcurve2, skip);
            const bool localmaskSHutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).LmaskSHcurve, lmaskSHlocalcurve2, skip);
          //  const bool localghsutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).ghscurve, ghslocalcurve2, skip);
            const bool localmaskvibutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskvibcurve, lmaskviblocalcurve2, skip);
            const bool localmasktmutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmasktmcurve, lmasktmlocalcurve2, skip);
            const bool localmaskretiutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskreticurve, lmaskretilocalcurve2, skip);
            const bool localmaskcbutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskcbcurve, lmaskcblocalcurve2, skip);
            const bool localmasklcutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmasklccurve, lmasklclocalcurve2, skip);
            const bool localmaskblutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskblcurve, lmaskbllocalcurve2, skip);
            const bool localmasklogutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).LmaskcurveL, lmaskloglocalcurve2, skip);
            const bool localmask_utili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmask_curve, lmasklocal_curve2, skip);
            const bool localmaskcieutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).Lmaskciecurve, lmaskcielocalcurve2, skip);
            const bool localcieutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).ciecurve, cielocalcurve2, skip);
            const bool localcieutili2 = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).ciecurve2, cielocalcurve22, skip);
            const bool localjzutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).jzcurve, jzlocalcurve2, skip);
            const bool localczutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).czcurve, czlocalcurve2, skip);
            const bool localczjzutili = CurveFactory::diagonalCurve2Lut(params.locallab.spots.at(sp).czjzcurve, czjzlocalcurve2, skip);

            double ecomp = params.locallab.spots.at(sp).expcomp;
            double black = params.locallab.spots.at(sp).black;
            double hlcompr = params.locallab.spots.at(sp).hlcompr;
            double hlcomprthresh = params.locallab.spots.at(sp).hlcomprthresh;
            double shcompr = params.locallab.spots.at(sp).shcompr;
            double br = params.locallab.spots.at(sp).lightness;
            if (black < 0. && params.locallab.spots.at(sp).expMethod == "pde" ) {
                black *= 1.5;
            }

            double cont = params.locallab.spots.at(sp).contrast;
            double huere, chromare, lumare, huerefblu, chromarefblu, lumarefblu, sobelre;
            huerefblu = parent->huerefblurs[sp];
            chromarefblu = parent->chromarefblurs[sp];
            lumarefblu = parent->lumarefblurs[sp];
            huere = parent->huerefs[sp];
            chromare = parent->chromarefs[sp];
            lumare = parent->lumarefs[sp];
            sobelre = parent->sobelrefs[sp];
            const float avge = parent->avgs[sp];
            float meantme = parent->meantms[sp];
            float stdtme = parent->stdtms[sp];
            float meanretie = parent->meanretis[sp];
            float stdretie = parent->stdretis[sp];

            float fab = 1.f;
            float maxicam = -1000.f;
            float rdx, rdy, grx, gry, blx, bly = 0.f;
            float meanx, meany, meanxe, meanye, maxdat = 0.f;
            int ill = 2;
            int prim = 3;
            float minCD;
            float maxCD;
            float mini;
            float maxi;
            float Tmean;
            float Tsigma;
            float Tmin;
            float Tmax;
            int lastsav;
            float resi[8];
            
            float contsig = params.locallab.spots.at(sp).contsigqcie;
            float slopeg = 1.f;
            bool linkrgb = true;
            float lightsig = params.locallab.spots.at(sp).lightsigqcie;
            float sharc = 0.f;
            float denocont = 0.f;
            int ghsbpwp[2];
            float ghsbpwpvalue[2];
            float savmadl[21]  = {100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, 100.f}; 
            float ghsbwslider[2];
            float michbwslider[2]= {0.f, 0.f};//added to facilitate a possible modification requested by users, but is not currently in use
            float ghscolor[4];
            float ghssym;
            float ghsmid;
            float ghsmaxrgb;
            float ghs3sig;
            bool ghsautsp;
/*            huerefp[sp] = huere;
            chromarefp[sp] = chromare;
            lumarefp[sp] = lumare;
*/            
            CurveFactory::complexCurvelocal(ecomp, black / 65535., hlcompr, hlcomprthresh, shcompr, br, cont, lumare,
                                            hltonecurveloc2, shtonecurveloc2, tonecurveloc2, lightCurveloc2, avge,
                                            skip);
            // Locallab mask are only shown for selected spot
            int fh = parent->fh;
            int fw = parent->fw;

            if (sp == params.locallab.selspot) {
                parent->ipf.Lab_Local(1, sp, (float**)shbuffer, labnCrop, labnCrop, reservCrop.get(), savenormtmCrop.get(), savenormretiCrop.get(), lastorigCrop, fw, fh, cropx / skip, cropy / skip, skips(parent->fw, skip), skips(parent->fh, skip), trafx, trafy, trafw, trafh , skip, locRETgainCurve, locRETtransCurve,
                        lllocalcurve2,locallutili, 
                        cllocalcurve2, localclutili,
                        lclocalcurve2, locallcutili,
                        loclhCurve, lochhCurve, locchCurve,
                        lochhCurvejz, locchCurvejz, loclhCurvejz,

                        lmasklocalcurve2, localmaskutili, 
                        lmaskexplocalcurve2, localmaskexputili, 
                        lmaskSHlocalcurve2, localmaskSHutili, 
                        lmaskviblocalcurve2, localmaskvibutili, 
                        lmasktmlocalcurve2, localmasktmutili, 
                        lmaskretilocalcurve2, localmaskretiutili, 
                        lmaskcblocalcurve2, localmaskcbutili, 
                        lmaskbllocalcurve2, localmaskblutili, 
                        lmasklclocalcurve2, localmasklcutili,
                        lmaskloglocalcurve2, localmasklogutili,
                        lmasklocal_curve2, localmask_utili, 
                        lmaskcielocalcurve2, localmaskcieutili, 
                        cielocalcurve2,localcieutili, 
                        cielocalcurve22,localcieutili2, 
                        jzlocalcurve2,localjzutili, 
                        czlocalcurve2,localczutili, 
                        czjzlocalcurve2,localczjzutili, 
                        
                        locccmasCurve, lcmasutili, locllmasCurve, llmasutili, lochhmasCurve, lhmasutili, lochhhmasCurve, lhhmasutili, lochhhmascieCurve, lhhmascieutili, locccmasexpCurve, lcmasexputili, locllmasexpCurve, llmasexputili, lochhmasexpCurve, lhmasexputili,
                        locccmasSHCurve, lcmasSHutili, locllmasSHCurve, llmasSHutili, lochhmasSHCurve, lhmasSHutili,
                        locccmasvibCurve, lcmasvibutili, locllmasvibCurve, llmasvibutili, lochhmasvibCurve, lhmasvibutili,
                        locccmascbCurve, lcmascbutili, locllmascbCurve, llmascbutili, lochhmascbCurve, lhmascbutili,
                        locccmasretiCurve, lcmasretiutili, locllmasretiCurve, llmasretiutili, lochhmasretiCurve, lhmasretiutili,
                        locccmastmCurve, lcmastmutili, locllmastmCurve, llmastmutili, lochhmastmCurve, lhmastmutili,
                        locccmasblCurve, lcmasblutili, locllmasblCurve, llmasblutili, lochhmasblCurve, lhmasblutili,
                        locccmaslcCurve, lcmaslcutili, locllmaslcCurve, llmaslcutili, lochhmaslcCurve, lhmaslcutili,
                        locccmaslogCurve, lcmaslogutili, locllmaslogCurve, llmaslogutili, lochhmaslogCurve, lhmaslogutili,
                        
                        locccmas_Curve, lcmas_utili, locllmas_Curve, llmas_utili, lochhmas_Curve, lhmas_utili,
                        locccmascieCurve, lcmascieutili, locllmascieCurve, llmasSHutili, lochhmascieCurve, lhmascieutili,

                        lochhhmas_Curve, lhhmas_utili,
                        loclmasCurveblwav,lmasutiliblwav,
                        loclmasCurvecolwav,lmasutilicolwav,
                        loclmasCurveciewav,lmasutiliciewav,
                        locwavCurve, locwavutili,
                        locwavCurvejz, locwavutilijz,
                        loclevwavCurve, loclevwavutili,
                        locconwavCurve, locconwavutili,
                        loccompwavCurve, loccompwavutili,
                        loccomprewavCurve, loccomprewavutili,
                        locwavCurvehue, locwavhueutili,
                        locwavCurvehuecont, locwavhueutilicont,
                        locwavCurveden, locwavdenutili,
                        locedgwavCurve, locedgwavutili,
                        loclmasCurve_wav,lmasutili_wav,
                        LHutili, HHutili, CHutili, HHutilijz, CHutilijz, LHutilijz, cclocalcurve2, localcutili, rgblocalcurve2, localrgbutili, localexutili, exlocalcurve2, hltonecurveloc2, shtonecurveloc2, tonecurveloc2, lightCurveloc2,
                        huerefblu, chromarefblu, lumarefblu, huere, chromare, lumare, sobelre, lastsav, 
                        parent->previewDeltaE, parent->showMaskOverlay, parent->locallColorMask, parent->locallColorMaskinv, parent->locallExpMask, parent->locallExpMaskinv, parent->locallSHMask, parent->locallSHMaskinv, parent->locallvibMask,  parent->localllcMask, parent->locallsharMask, parent->locallcbMask, parent->locallretiMask, parent->locallsoftMask, parent->localltmMask, parent->locallblMask,
                        parent->localllogMask, parent->locall_Mask, parent->locallcieMask, minCD, maxCD, mini, maxi, Tmean, Tsigma, Tmin, Tmax,
                        meantme, stdtme, meanretie, stdretie, fab, maxicam,rdx, rdy, grx, gry, blx, bly, meanx, meany, meanxe, meanye, maxdat, prim, ill, contsig, lightsig, slopeg, linkrgb,
                        resi, sharc, denocont, ghsbpwp, ghsbpwpvalue, savmadl, ghsbwslider, ghssym, ghsautsp, ghscolor, ghsmid, ghsmaxrgb, ghs3sig, michbwslider);

                        if (parent->previewDeltaE || parent->showMaskOverlay || parent->locallColorMask == 5 || parent->locallvibMask == 4 || parent->locallExpMask == 5 || parent->locallSHMask == 4 || parent->localllcMask == 4 || parent->localltmMask == 4 || parent->localllogMask == 4 || parent->locallsoftMask == 6 || parent->localllcMask == 4 || parent->locallcieMask == 4) {
                            params.blackwhite.enabled = false;
                            params.colorToning.enabled = false;
                            params.rgbCurves.enabled = false;
                            params.chmixer.enabled = false;
                            params.hsvequalizer.enabled = false;
                            params.filmSimulation.enabled = false;
                            params.toneCurve.black = 0.f;
                            params.toneCurve.saturation = 0.f;
                            params.toneCurve.brightness= 0.f;
                            params.toneCurve.contrast = 0.f;
                            params.toneCurve.hlcompr = 0.f;
                            //these 3 are "before" LA
                            //params.toneCurve.expcomp = 0;
                            //params.toneCurve.curve = { 0 };
                            //params.toneCurve.curve2 = { 0 };
                            params.colorappearance.enabled = false;
                            params.vibrance.enabled = false;
                            params.labCurve.enabled = false;
                            params.wavelet.enabled = false;
                            params.epd.enabled = false;
                            params.softlight.enabled = false;
                        }
                        /*
                        if (parent->locallListener) {
                            parent->locallListener->refChanged2(huerefp, chromarefp, lumarefp, fabrefp, params.locallab.selspot);

                        }
                        */
            } else {
                parent->ipf.Lab_Local(1, sp, (float**)shbuffer, labnCrop, labnCrop, reservCrop.get(), savenormtmCrop.get(), savenormretiCrop.get(), lastorigCrop, fw, fh, cropx / skip, cropy / skip, skips(parent->fw, skip), skips(parent->fh, skip), trafx, trafy, trafw , trafh, skip, locRETgainCurve, locRETtransCurve,
                        lllocalcurve2,locallutili, 
                        cllocalcurve2, localclutili,
                        lclocalcurve2, locallcutili,
                        loclhCurve, lochhCurve, locchCurve,
                        lochhCurvejz, locchCurvejz, loclhCurvejz,
                        lmasklocalcurve2, localmaskutili,
                        lmaskexplocalcurve2, localmaskexputili, 
                        lmaskSHlocalcurve2, localmaskSHutili, 
                        lmaskviblocalcurve2, localmaskvibutili, 
                        lmasktmlocalcurve2, localmasktmutili, 
                        lmaskretilocalcurve2, localmaskretiutili, 
                        lmaskcblocalcurve2, localmaskcbutili, 
                        lmaskbllocalcurve2, localmaskblutili, 
                        lmasklclocalcurve2, localmasklcutili,
                        lmaskloglocalcurve2, localmasklogutili,
                        lmasklocal_curve2, localmask_utili, 
                        lmaskcielocalcurve2, localmaskcieutili, 
                        cielocalcurve2,localcieutili, 
                        cielocalcurve22,localcieutili2, 
                        jzlocalcurve2,localjzutili, 
                        czlocalcurve2,localczutili, 
                        czjzlocalcurve2,localczjzutili, 
                        
                        locccmasCurve, lcmasutili, locllmasCurve, llmasutili, lochhmasCurve, lhmasutili,lochhhmasCurve, lhhmasutili, lochhhmascieCurve, lhhmascieutili, locccmasexpCurve, lcmasexputili, locllmasexpCurve, llmasexputili, lochhmasexpCurve, lhmasexputili, 
                        locccmasSHCurve, lcmasSHutili, locllmasSHCurve, llmasSHutili, lochhmasSHCurve, lhmasSHutili,
                        locccmasvibCurve, lcmasvibutili, locllmasvibCurve, llmasvibutili, lochhmasvibCurve, lhmasvibutili,
                        locccmascbCurve, lcmascbutili, locllmascbCurve, llmascbutili, lochhmascbCurve, lhmascbutili,
                        locccmasretiCurve, lcmasretiutili, locllmasretiCurve, llmasretiutili, lochhmasretiCurve, lhmasretiutili,
                        locccmastmCurve, lcmastmutili, locllmastmCurve, llmastmutili, lochhmastmCurve, lhmastmutili,
                        locccmasblCurve, lcmasblutili, locllmasblCurve, llmasblutili, lochhmasblCurve, lhmasblutili,
                        locccmaslcCurve, lcmaslcutili, locllmaslcCurve, llmaslcutili, lochhmaslcCurve, lhmaslcutili,
                        locccmaslogCurve, lcmaslogutili, locllmaslogCurve, llmaslogutili, lochhmaslogCurve, lhmaslogutili,
                        
                        locccmas_Curve, lcmas_utili, locllmas_Curve, llmas_utili, lochhmas_Curve, lhmas_utili,
                        locccmascieCurve, lcmascieutili, locllmascieCurve, llmascieutili, lochhmascieCurve, lhmascieutili,
                        lochhhmas_Curve, lhhmas_utili,

                        loclmasCurveblwav,lmasutiliblwav,
                        loclmasCurvecolwav,lmasutilicolwav,
                        loclmasCurveciewav,lmasutiliciewav,
                        locwavCurve, locwavutili,
                        locwavCurvejz, locwavutilijz,
                        loclevwavCurve, loclevwavutili,
                        locconwavCurve, locconwavutili,
                        loccompwavCurve, loccompwavutili,
                        loccomprewavCurve, loccomprewavutili,
                        locwavCurvehue, locwavhueutili,
                        locwavCurvehuecont, locwavhueutilicont,
                        locwavCurveden, locwavdenutili,
                        locedgwavCurve, locedgwavutili,
                        loclmasCurve_wav,lmasutili_wav,
                        LHutili, HHutili, CHutili, HHutilijz, CHutilijz, LHutilijz, cclocalcurve2, localcutili, rgblocalcurve2, localrgbutili, localexutili, exlocalcurve2, hltonecurveloc2, shtonecurveloc2, tonecurveloc2, lightCurveloc2,
                        huerefblu, chromarefblu, lumarefblu, huere, chromare, lumare, sobelre, lastsav, false, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                        minCD, maxCD, mini, maxi, Tmean, Tsigma, Tmin, Tmax,
                        meantme, stdtme, meanretie, stdretie, fab, maxicam, rdx, rdy, grx, gry, blx, bly, meanx, meany, meanxe, meanye, maxdat, prim, ill, contsig, lightsig, slopeg, linkrgb,
                        resi, sharc, denocont, ghsbpwp, ghsbpwpvalue, savmadl, ghsbwslider, ghssym, ghsautsp, ghscolor, ghsmid, ghsmaxrgb, ghs3sig, michbwslider);
            }

                       // for (int l = 0; l < 21; l++) {
                        //    params.locallab.spots.at(sp).madlsav[l] = savmadl[l];
                       // }

                        LocallabListener::locallabDenoiseLC2 denoiselc2;
                        denoiselc2.denocontrastaft = denocont;
                        localldenoiselc2.push_back(denoiselc2);
            
                        LocallabListener::locallabDenoiseLC denoiselc;
                        denoiselc.highres = resi[0];
                        denoiselc.nres = resi[1];
                        denoiselc.highres46 = resi[2];
                        denoiselc.nres46 = resi[3];
                        denoiselc.Lhighres = resi[5];
                        denoiselc.Lnres = resi[4];
                        denoiselc.Lhighres46 = resi[6];
                        denoiselc.Lnres46 = resi[7];
                        localldenoiselc.push_back(denoiselc);
 
                        LocallabListener::locallabDenoiseMAD madllc;
                        madllc.mad0 = savmadl[0];
                        madllc.mad1 = savmadl[1];
                        madllc.mad2 = savmadl[2];
                        madllc.mad3 = savmadl[3];
                        madllc.mad4 = savmadl[4];
                        madllc.mad5 = savmadl[5];
                        madllc.mad6 = savmadl[6];
                        madllc.mad7 = savmadl[7];
                        madllc.mad8 = savmadl[8];
                        madllc.mad9 = savmadl[9];
                        madllc.mad10 = savmadl[10];
                        madllc.mad11 = savmadl[11];
                        madllc.mad12 = savmadl[12];
                        madllc.mad13 = savmadl[13];
                        madllc.mad14 = savmadl[14];
                        madllc.mad15 = savmadl[15];
                        madllc.mad16 = savmadl[16];
                        madllc.mad17 = savmadl[17];
                        madllc.mad18 = savmadl[18];
                        madllc.mad19 = savmadl[19];
                        madllc.mad20 = savmadl[20];
                        madllc.madlock = params.locallab.spots.at(sp).madllock;
                        localldenoisemadl.push_back(madllc);
 
                        LocallabListener::locallabsharAFT locsharaft;
                        locsharaft.autocontrastaft = params.locallab.spots.at(sp).deconvAutoshar;
                        locsharaft.sharcontrastaft = sharc;
                        locallsharaft.push_back(locsharaft);
                        /*
                        if(locsharaft.autocontrastaft) {
                            printf("Autoshar\n");
                        } else {
                            printf("Pa sautoshar\n");
                        }
                        */
                        LocallabListener* const locall = parent->locallListener.load();
                        if (!parent->destroying && locall) {
                            if(params.locallab.spots.at(sp).expblur){//if not enable disable locallListener to avoid bad GUI behavior
                                locall->denChanged(localldenoiselc, params.locallab.selspot);
                                if (params.locallab.spots.at(sp).lockmadl) {
                                    locall->madChanged(localldenoisemadl, params.locallab.selspot);
                                }
                                locall->den2Changed(localldenoiselc2, params.locallab.selspot);
                            }
                            locall->sharaftChanged(locallsharaft,params.locallab.selspot);
                        }

            traceStage(sp == prefixSpot ? "locallab-selected" : "locallab-other");
            if (sp + 1u < params.locallab.spots.size()
                    && params.locallab.spots[sp + 1].merMethod == "mfou") {
                lastorigCrop = reuseLabCopy(locallabLastOrigBuf_, *labnCrop).get();
            }

            if (skip <= 2) {
                Glib::usleep(settings->cropsleep);    //wait to avoid crash when crop 100% and move window
            }
        }
        /*
                delete [] huerefp;
                delete [] chromarefp;
                delete [] lumarefp;
                delete [] fabrefp;
        */

        // NOTE: AI mask baseline save moved to end of processing pipeline (after all global steps)

        // Writing straight back over baseCrop would corrupt the cached
        // transform it points at: the next pass that skipped the transform
        // rebuild handed locallab its own output and applied the spot again,
        // and again, once per pass for as long as a slider kept moving. Give
        // the result its own buffer and the cache stays honest AND reusable.
        // ALWAYS to its own buffer, whatever baseCrop currently points at.
        // Guarding this on transCrop alone left the other candidates open:
        // origCrop and spotCrop are members too, kept across passes and
        // rebuilt only on flags a slider does not raise. Writing locallab
        // into any of them hands the spot its own output next pass, which is
        // why a drag still piled the effect up however the transform cache
        // behaved.
        const int llW = baseCrop->getWidth();
        const int llH = baseCrop->getHeight();

        if (!locallabCrop || locallabCrop->getWidth() != llW || locallabCrop->getHeight() != llH) {
            delete locallabCrop;
            locallabCrop = new Imagefloat(llW, llH);
        }

        parent->ipf.lab2rgb(*labnCrop, *locallabCrop, params.icm.workingProfile);
        baseCrop = locallabCrop;
    }

    traceStage("transform-and-locallab");

    if (todo & M_RGBCURVE) {
        double rrm, ggm, bbm;
        DCPProfileApplyState as;
        DCPProfile *dcpProf = parent->imgsrc->getDCP(params.icm, as);

        LUTu histToneCurve;

        const bool wantFilmTap = params.filmPresets.enabled && params.filmPresets.modelVersion >= 4;
        if (wantFilmTap) {
            if (!filmLabTapCrop || filmLabTapCrop->getWidth() != laboCrop->W || filmLabTapCrop->getHeight() != laboCrop->H) {
                delete filmLabTapCrop;
                filmLabTapCrop = new Imagefloat(laboCrop->W, laboCrop->H);
            }
        } else if (filmLabTapCrop) {
            delete filmLabTapCrop;
            filmLabTapCrop = nullptr;
        }

        parent->ipf.rgbProc (baseCrop, laboCrop, this, parent->hltonecurve, parent->shtonecurve, parent->tonecurve,
                            params.toneCurve.saturation, parent->rCurve, parent->gCurve, parent->bCurve, parent->colourToningSatLimit, parent->colourToningSatLimitOpacity, parent->ctColorCurve, parent->ctOpacityCurve, parent->opautili, parent->clToningcurve, parent->cl2Toningcurve,
                            parent->customToneCurve1, parent->customToneCurve2, parent->beforeToneCurveBW, parent->afterToneCurveBW, rrm, ggm, bbm,
                            parent->bwAutoR, parent->bwAutoG, parent->bwAutoB, dcpProf, as, histToneCurve, 1, false, filmLabTapCrop);
    }

    traceStage("rgb-curves");

    // apply luminance operations
    if (todo & (M_LUMINANCE + M_COLOR)) {
        // Grain and light-effects sliders change nothing before Film Lab.
        // Replaying the tail from the saved image skips grading, shadows/
        // highlights, local contrast, clarity, wavelets and the rest, which
        // reran on every tick of an effect slider.
        const bool effectsOn = params.filmPresets.enabled || params.lightEffects.enabled
            || params.grain.enabled || params.softlight.enabled;
        const int effectsOnlyFlags = M_EFFECTS | M_LUMACURVE | M_LUMINANCE | M_COLOR | M_HIGHQUAL | M_MONITOR | M_MINUPDATE | M_VOID;
        // Verification switch: STEEP_LEGACY_EFFECTS=1 reruns the whole Lab
        // block for effect sliders, as before.
        static const bool legacyEffects = []() {
            const char* const value = std::getenv("STEEP_LEGACY_EFFECTS");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        const bool effectsReplay = !legacyEffects && (todo & M_EFFECTS) && !(todo & ~effectsOnlyFlags)
            && effectsOn && preEffectsCrop_
            && preEffectsCrop_->W == labnCrop->W && preEffectsCrop_->H == labnCrop->H;

        const bool sameFilm = effectsReplay && params.filmPresets.enabled && filmCropParams_ == params.filmPresets;
        const bool keptFilm = sameFilm && filmCrop_ && filmCrop_->W == labnCrop->W && filmCrop_->H == labnCrop->H
            && !(settledPass && filmCropDegraded_);
        LUTu dummy; // also read by the tail below

        if (effectsReplay) {
            // Do not copy the entire pre-film image just to overwrite it.
            labnCrop->CopyFrom(keptFilm ? filmCrop_.get() : preEffectsCrop_.get());
            traceStage("detail-effects-replay");
        } else {
        //I made a little change here. Rather than have luminanceCurve (and others) use in/out lab images, we can do more if we copy right here.
        labnCrop->CopyFrom(laboCrop);

        bool utili = parent->utili;
        bool autili = parent->autili;
        bool butili = parent->butili;
        bool ccutili = parent->ccutili;
        bool clcutili = parent->clcutili;
        bool cclutili = parent->cclutili;

        if (params.colorToning.enabled && params.colorToning.method == "LabGrid") {
            parent->ipf.colorToningLabGrid(labnCrop, 0,labnCrop->W , 0, labnCrop->H, false);
        }

        parent->ipf.colorGrading(labnCrop, 0, labnCrop->W, 0, labnCrop->H, true);

        parent->ipf.shadowsHighlights(labnCrop, params.sh.enabled, params.sh.lab,params.sh.highlights ,params.sh.shadows, params.sh.radius, skip, params.sh.htonalwidth, params.sh.stonalwidth);
        traceStage("detail-shadowshighlights");

        if (params.localContrast.enabled) {
        // Alberto's local contrast
            parent->ipf.localContrast(labnCrop, labnCrop->L, params.localContrast, false, skip);
        }

        if (todo & (M_INIT | M_RAW | M_TRANSFORM | M_CROP)) {
            detailCache_.reset();
        }
        const auto changedDetail = detailCache_.track({
            params.texture.enabled ? params.texture.amount : 0.,
            params.clarity.enabled ? params.clarity.amount : 0.,
            skip == 1 && params.sharpening.enabled && params.sharpening.method == "rld"
                ? params.sharpening.deconvamount : 0
        });
        const auto detail = [&](DetailCache::Tool tool) {
            return changedDetail == tool ? &detailCache_ : nullptr;
        };
        if (params.texture.enabled) {
            parent->ipf.textureContrast(labnCrop, params.texture, skip, detail(DetailCache::Tool::Texture));
        }

        if (params.clarity.enabled) {
            parent->ipf.clarityContrast(labnCrop, params.clarity, skip, detail(DetailCache::Tool::Clarity));
        }

        // labnCrop is post-transform: its top-left sits at cropx/cropy of the
        // full frame (trafx/trafy is the pre-transform source window).
        if (params.lensBlur.enabled) {
            const auto sceneDepth = PartnerDepthStore::getInstance().peekSceneDepth(
                parent->imgsrc->getFileName().raw(), parent->fw, parent->fh, params.icm.workingProfile);
            parent->ipf.lensBlur(labnCrop, params.lensBlur, parent->fw, parent->fh, cropx, cropy, std::max(skip, 1),
                                 sceneDepth.get());
        }

        traceStage("detail-effects");
        parent->ipf.chromiLuminanceCurve(this, 1, labnCrop, labnCrop, parent->chroma_acurve, parent->chroma_bcurve, parent->satcurve, parent->lhskcurve,  parent->clcurve, parent->lumacurve, utili, autili, butili, ccutili, cclutili, clcutili, dummy, dummy);
        traceStage("detail-chromiluminance");
        parent->ipf.vibrance(labnCrop, params.vibrance, params.toneCurve.hrenabled, params.icm.workingProfile);
        traceStage("detail-vibrance");
        parent->ipf.labColorCorrectionRegions(labnCrop);

       // if ((params.colorappearance.enabled && !params.colorappearance.tonecie) || (!params.colorappearance.enabled)) {
        if ((params.colorappearance.enabled && !params.colorappearance.tonecie) || (!cam02)) {
            parent->ipf.EPDToneMap(labnCrop, 0, skip);
        }

        traceStage("detail-epd");

        //parent->ipf.EPDToneMap(labnCrop, 5, 1);    //Go with much fewer than normal iterates for fast redisplay.
        // for all treatments Defringe, Sharpening, Contrast detail , Microcontrast they are activated if "CIECAM" function are disabled
        if (skip == 1) {
          //  if ((params.colorappearance.enabled && !settings->autocielab)  || (!params.colorappearance.enabled)) {
            if ((params.colorappearance.enabled && !settings->autocielab)  || (!cam02)) {
                parent->ipf.impulsedenoise(labnCrop);
                parent->ipf.defringe(labnCrop);
            }

            parent->ipf.MLsharpen(labnCrop);

           // if ((params.colorappearance.enabled && !settings->autocielab)  || (!params.colorappearance.enabled)) {
            if ((params.colorappearance.enabled && !settings->autocielab)  || (!cam02)) {
                parent->ipf.MLmicrocontrast(labnCrop);
                parent->ipf.sharpening(labnCrop, params.sharpening, parent->sharpMask, detail(DetailCache::Tool::Sharpen));
                traceStage("detail-sharpening");
            }
        }

        //   if (skip==1) {

        if (params.dirpyrequalizer.cbdlMethod == "aft") {
           // if (((params.colorappearance.enabled && !settings->autocielab)  || (!params.colorappearance.enabled))) {
            if (((params.colorappearance.enabled && !settings->autocielab)  || (!cam02))) {
                parent->ipf.dirpyrequalizer(labnCrop, skip);
                //  parent->ipf.Lanczoslab (labnCrop,labnCrop , 1.f/skip);
            }
        }

        if ((params.wavelet.enabled)) {
            WaveletParams WaveParams = params.wavelet;
            int kall = 0;
            int minwin = min(labnCrop->W, labnCrop->H);
            int maxlevelcrop = 10;

            //  if (cp.mul[9]!=0)maxlevelcrop=10;
            // adap maximum level wavelet to size of crop
            if (minwin * skip < 1024) {
                maxlevelcrop = 9;    //sampling wavelet 512
            }

            if (minwin * skip < 512) {
                maxlevelcrop = 8;    //sampling wavelet 256
            }

            if (minwin * skip < 256) {
                maxlevelcrop = 7;    //sampling 128
            }

            if (minwin * skip < 128) {
                maxlevelcrop = 6;
            }

            if (minwin < 64) {
                maxlevelcrop = 5;
            }

            int realtile;

            if (params.wavelet.Tilesmethod == "big") {
                realtile = 22;
            } else /*if (params.wavelet.Tilesmethod == "lit")*/ {
                realtile = 12;
            }

            int tilesize = 128 * realtile;
            int overlap = (int) tilesize * 0.125f;

            int numtiles_W, numtiles_H, tilewidth, tileheight, tileWskip, tileHskip;

            parent->ipf.Tile_calc(tilesize, overlap, kall, labnCrop->W, labnCrop->H, numtiles_W, numtiles_H, tilewidth, tileheight, tileWskip, tileHskip);
            //now we have tile dimensions, overlaps
            //%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
            int minsizetile = min(tilewidth, tileheight);
            int maxlev2 = 10;

            if (minsizetile < 1024 && maxlevelcrop == 10) {
                maxlev2 = 9;
            }

            if (minsizetile < 512) {
                maxlev2 = 8;
            }

            if (minsizetile < 256) {
                maxlev2 = 7;
            }

            if (minsizetile < 128) {
                maxlev2 = 6;
            }

            int maxL = min(maxlev2, maxlevelcrop);

            WaveletListener* const awav = parent->awavListener.load();
            if (!parent->destroying && awav) {
                awav->wavChanged(float (maxL));
            }

            WavCurve wavCLVCurve;
            WavCurve wavdenoise;
            WavCurve wavdenoiseh;
            Wavblcurve wavblcurve;
            WavOpacityCurveRG waOpacityCurveRG;
            WavOpacityCurveSH waOpacityCurveSH;
            WavOpacityCurveBY waOpacityCurveBY;
            WavOpacityCurveW waOpacityCurveW;
            WavOpacityCurveWL waOpacityCurveWL;
            LUTf wavclCurve;

            params.wavelet.getCurves(wavCLVCurve, wavdenoise, wavdenoiseh, wavblcurve, waOpacityCurveRG, waOpacityCurveSH, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL);
            std::unique_ptr<LabImage> unshar;
            Glib::ustring provis;
            std::unique_ptr<LabImage> provradius;
            bool procont = WaveParams.expcontrast;
            bool prochro = WaveParams.expchroma;
            bool proedge = WaveParams.expedge;
            bool profin = WaveParams.expfinal;
            bool proton = WaveParams.exptoning;
            bool pronois = WaveParams.expnoise; 

            if (WaveParams.showmask) {
           //     WaveParams.showmask = false;
           //     WaveParams.expclari = true;
            }


            if (WaveParams.softrad > 0.f) {
                provradius.reset(new LabImage(*labnCrop, true));
            }



            if ((WaveParams.ushamethod == "sharp" || WaveParams.ushamethod == "clari") && WaveParams.expclari && WaveParams.CLmethod != "all") {

                provis = params.wavelet.CLmethod;
                params.wavelet.CLmethod = "all";
                parent->ipf.ip_wavelet(labnCrop, labnCrop, kall, WaveParams, wavCLVCurve, wavdenoise, wavdenoiseh, wavblcurve, waOpacityCurveRG, waOpacityCurveSH, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL, parent->wavclCurve, skip);
                unshar.reset(new LabImage(*labnCrop, true));

                params.wavelet.CLmethod = provis;

                WaveParams.expcontrast = false;
                WaveParams.expchroma = false;
                WaveParams.expedge = false;
                WaveParams.expfinal = false;
                WaveParams.exptoning = false;
                WaveParams.expnoise = false; 
            }


        
//        parent->ipf.ip_wavelet(labnCrop, labnCrop, kall, WaveParams, wavCLVCurve, wavblcurve, waOpacityCurveRG, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL, parent->wavclCurve, skip);
        
        parent->ipf.ip_wavelet(labnCrop, labnCrop, kall, WaveParams, wavCLVCurve, wavdenoise, wavdenoiseh, wavblcurve, waOpacityCurveRG, waOpacityCurveSH, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL, parent->wavclCurve, skip);

            if ((WaveParams.ushamethod == "sharp" || WaveParams.ushamethod == "clari") && WaveParams.expclari && WaveParams.CLmethod != "all") {
                WaveParams.expcontrast = procont;
                WaveParams.expchroma = prochro;
                WaveParams.expedge = proedge;
                WaveParams.expfinal = profin;
                WaveParams.exptoning = proton;
                WaveParams.expnoise = pronois;
                if (WaveParams.softrad > 0.f) {
                    array2D<float> ble(labnCrop->W, labnCrop->H);
                    array2D<float> guid(labnCrop->W, labnCrop->H);
                    std::unique_ptr<Imagefloat> tmpImageOwner(new Imagefloat(labnCrop->W, labnCrop->H));
                    Imagefloat *const tmpImage = tmpImageOwner.get();

#ifdef _OPENMP
                    #pragma omp parallel for
#endif

                    for (int ir = 0; ir < labnCrop->H ; ir++)
                        for (int jr = 0; jr < labnCrop->W; jr++) {
                            float X, Y, Z;
                            float L = provradius->L[ir][jr];
                            float a = provradius->a[ir][jr];
                            float b = provradius->b[ir][jr];
                            Color::Lab2XYZ(L, a, b, X, Y, Z);

                            guid[ir][jr] = Y / 32768.f;
                            float La = labnCrop->L[ir][jr];
                            float aa = labnCrop->a[ir][jr];
                            float ba = labnCrop->b[ir][jr];
                            Color::Lab2XYZ(La, aa, ba, X, Y, Z);
                            tmpImage->r(ir, jr) = X;
                            tmpImage->g(ir, jr) = Y;
                            tmpImage->b(ir, jr) = Z;
                            ble[ir][jr] = Y / 32768.f;
                        }
                    double epsilmax = 0.0001;
                    double epsilmin = 0.00001;
                    double aepsil = (epsilmax - epsilmin) / 100.f;
                    double bepsil = epsilmin; //epsilmax - 100.f * aepsil;
                    double epsil = aepsil * WaveParams.softrad + bepsil;
                    
                    float blur = 10.f / skip * (0.5f + 0.8f * WaveParams.softrad);
                    rtengine::guidedFilter(guid, ble, ble, blur, epsil, false);



#ifdef _OPENMP
                    #pragma omp parallel for
#endif

                    for (int ir = 0; ir < labnCrop->H; ir++)
                        for (int jr = 0; jr < labnCrop->W; jr++) {
                            float X = tmpImage->r(ir, jr);
                            float Y = 32768.f * ble[ir][jr];
                            float Z = tmpImage->b(ir, jr);
                            float L, a, b;
                            Color::XYZ2Lab(X, Y, Z, L, a, b);
                            labnCrop->L[ir][jr] = L;
                        }
                    tmpImageOwner.reset();
                }
                
            }


            if ((WaveParams.ushamethod == "sharp" || WaveParams.ushamethod == "clari")  && WaveParams.expclari && WaveParams.CLmethod != "all") {

                float mL = (float)(WaveParams.mergeL / 100.f);
                float mC = (float)(WaveParams.mergeC / 100.f);
                float mL0;
                float mC0;
                float background = 0.f;
                int show = 0; 

                if ((WaveParams.CLmethod == "one" || WaveParams.CLmethod == "inf")  && WaveParams.Backmethod == "black") {
                    mL0 = mC0 = 0.f;
                    mL = -1.5f * mL;
                    mC = -mC;
                    background = 12000.f;
                    show = 0;
                } else if (WaveParams.CLmethod == "sup" && WaveParams.Backmethod == "resid") {
                    mL0 = mL;
                    mC0 = mC;
                    background = 0.f;
                    show = 0;
                } else {
                    mL0 = mL = mC0 = mC = 0.f;
                    background = 0.f;
                    show = 0;
                }

                float indic = 1.f;
                if (WaveParams.showmask){
                    mL0 = mC0 = -1.f;
                    indic = -1.f;
                    mL = fabs(mL);
                    mC = fabs(mC);
                    show = 1;
                }

#ifdef _OPENMP
                #pragma omp parallel for
#endif

                for (int x = 0; x < labnCrop->H; x++)
                    for (int y = 0; y < labnCrop->W; y++) {
                        labnCrop->L[x][y] = LIM((1.f + mL0) * (unshar->L[x][y]) + show * background - mL * indic * labnCrop->L[x][y], 0.f, 32768.f);
                        labnCrop->a[x][y] = (1.f + mC0) * (unshar->a[x][y]) - mC * indic * labnCrop->a[x][y];
                        labnCrop->b[x][y] = (1.f + mC0) * (unshar->b[x][y]) - mC * indic * labnCrop->b[x][y];
                    }

                unshar.reset();
                if (WaveParams.softrad > 0.f) {
                    provradius.reset();
                }

            }

        }
        
            if (effectsOn) {
                if (!preEffectsCrop_ || preEffectsCrop_->W != labnCrop->W || preEffectsCrop_->H != labnCrop->H) {
                    preEffectsCrop_.reset(new LabImage(labnCrop->W, labnCrop->H));
                }
                preEffectsCrop_->CopyFrom(labnCrop);
            } else {
                preEffectsCrop_.reset();
            }
        } // !effectsReplay

        traceStage("detail-before-film");
        {
            FilmLabContext filmLabContext(
                trafx,
                trafy,
                parent->fw,
                parent->fh,
                std::max(skip, 1),
                ImProcFunctions::filmLabSeed(parent->imgsrc->getFileName()));
            filmLabContext.sceneTap = filmLabTapCrop;
            if (parent->imgsrc->getMetaData()) {
                filmLabContext.clipLuminance = filmoptics::clipLuminance(static_cast<float>(parent->imgsrc->getMetaData()->getFNumber()), static_cast<float>(parent->imgsrc->getMetaData()->getShutterSpeed()), static_cast<float>(parent->imgsrc->getMetaData()->getISOSpeed()));
            }
            filmLabContext.rgbSnapshot = laboCrop;
            // The editor schedules a full sidecar render after the temporary
            // RAW preview. Resize, pan, 1:1 and final renders stay exact.
            const bool firstFilm = progressiveRaw && needsinitupdate && skip > 1
                && params.filmPresets.enabled && params.filmPresets.modelVersion >= 5
                && params.filmPresets.process != "bw" && !filmGrainCharacter(params.filmPresets).mono
                && !std::getenv("STEEP_FULL_FILM_DRAG");
            if (firstFilm) {
                traceStage("film-progressive");
            }
            filmLabContext.interactive = !settledPass || firstFilm;
            // Earlier crop stages are complete. If the film pass yields, the
            // next crop must replay from the saved Lab input, even for a
            // downstream-only edit. Never expose the unfinished working Lab.
            if (!needsinitupdate && params.filmPresets.enabled && superseded) {
                filmLabContext.superseded = superseded;
            }
            if (keptFilm) {
                traceStage("detail-film-replay");
                filmLabContext.reducedOptics = filmCropDegraded_;
            } else {
                filmCrop_.reset();
                filmCropParams_.enabled = false;
                if (!filmLabContext.superseded || !superseded()) {
                    parent->ipf.filmPresets(labnCrop, params.filmPresets, filmLabContext);
                }
            }
            if (filmLabContext.superseded && superseded()) {
                noteSkippedUpdate(LUMINANCECURVE);
                traceStage("superseded-film");
                return;
            }
            filmOpticsDegraded = filmLabContext.reducedOptics;
            if (!keptFilm && params.filmPresets.enabled) {
                // Keep a full-quality preview on the first downstream edit,
                // including the first grain tick after opening a graded RAW.
                const bool cacheSettled = settledPass && !filmLabContext.reducedOptics && skip > 1;
                if (!legacyEffects && (sameFilm || cacheSettled)
                        && size_t(labnCrop->W) * labnCrop->H * 3 * sizeof(float) <= 32u * 1024 * 1024) {
                    filmCrop_.reset(new LabImage(labnCrop->W, labnCrop->H));
                    filmCrop_->CopyFrom(labnCrop);
                    filmCropDegraded_ = filmLabContext.reducedOptics;
                }
                filmCropParams_ = params.filmPresets;
            }
        }
        traceStage("detail-film-lab");
        parent->ipf.softLight(labnCrop, params.softlight);

        if (params.lightEffects.enabled) {
            parent->ipf.lightEffects(labnCrop, params.lightEffects, parent->fw, parent->fh, std::max(skip, 1),
                                     &params.filmPresets);
        }

        // Last texture, after sharpening (1:1 only) and Film Lab, as in the
        // other pipelines.
        if (params.grain.enabled) {
            // A tone drag changes lightness across the frame. Avoid streaming
            // five cache floats per pixel through memory on those previews.
            const bool keepTerms = settledPass || !(todo & M_RGBCURVE) || std::getenv("STEEP_KEEP_GRAIN_TERMS");
            if ((superseded && superseded())
                    || !applyGrainEffect(*labnCrop, params.grain, parent->fw, parent->fh, cropx, cropy,
                                         std::max(skip, 1), &params.filmPresets, true, keepTerms, superseded)) {
                noteSkippedUpdate(EFFECTS);
                traceStage("superseded-grain");
                return;
            }
        }

        if (params.icm.workingTRC != ColorManagementParams::WorkingTrc::NONE && params.icm.trcExp) {
            const int GW = labnCrop->W;
            const int GH = labnCrop->H;
            if(params.icm.trcExp) {//local contrast
                int level_hr = 7;
                int maxlevpo = 9;
                bool wavcurvecont = false; 
                WaveletParams WaveParams = params.wavelet;
                ColorManagementParams Colparams = params.icm;
                WavOpacityCurveWL icmOpacityCurveWL;
                Colparams.getCurves(icmOpacityCurveWL);
                parent->ipf.complete_local_contrast(labnCrop, labnCrop, WaveParams, Colparams, icmOpacityCurveWL, skip, level_hr, maxlevpo, wavcurvecont);
                bool enall = false;
                enall = wavcurvecont && Colparams.wavExp;//enable message only if curve enable and Expander on
                AutoprimListener* const autoPrim = parent->primListener.load();
                if (!parent->destroying && autoPrim) {
                    autoPrim->wavlocChanged(float (maxlevpo), float (level_hr), enall);
                }

            }
            
            std::unique_ptr<LabImage> provis;
            const float pres = 0.01f * params.icm.preser;
            if (pres > 0.f && params.icm.wprim != ColorManagementParams::Primaries::DEFAULT) {
                provis.reset(new LabImage(GW, GH));
                provis->CopyFrom(labnCrop);
            }

            const std::unique_ptr<Imagefloat> tmpImage1(new Imagefloat(GW, GH));
            const std::unique_ptr<Imagefloat> tmpImage2(new Imagefloat(GW, GH));

            parent->ipf.lab2rgb(*labnCrop, *tmpImage1, params.icm.workingProfile);
            tmpImage1.get()->copyData(tmpImage2.get());

            const float gamtone = parent->params->icm.wGamma;
            const float slotone = parent->params->icm.wSlope;

            int illum = rtengine::toUnderlying(params.icm.will);
            const int prim = rtengine::toUnderlying(params.icm.wprim);

            Glib::ustring prof = params.icm.workingProfile;

            cmsHTRANSFORM cmsDummy = nullptr;
            int ill = 0;
            int locprim = 0;
            bool gamutcontrol = params.icm.gamut;
            int catc = rtengine::toUnderlying(params.icm.wcat);
            
            const int midton = params.icm.wmidtcie;

            if(midton != 0) {
                ToneEqualizerParams params;
                params.enabled = true;
                params.regularization = 0.f;
                params.pivot = 0.f;
                params.bands[0] = 0;
                params.bands[2] = midton;
                params.bands[4] = 0;
                params.bands[5] = 0;
                int mid = abs(midton);
                int threshmid = 50;
                if(mid > threshmid) {
                    params.bands[1] = sign(midton) * (mid - threshmid);
                    params.bands[3] = sign(midton) * (mid - threshmid);     
                }
                parent->ipf.toneEqualizer(tmpImage1.get(), params, prof, skip, false);
            }
            
            float rdx, rdy, grx, gry, blx, bly = 0.f;
            float meanx, meany, meanxe, meanye, maxdat = 0.f;
            double p[6] = {0., 0., 0., 0., 0., 0.};

            parent->ipf.workingtrc(0, tmpImage1.get(), tmpImage1.get(), GW, GH, -5, prof, 2.4, 12.92310, 0, ill, 0, 0, rdx, rdy, grx, gry, blx, bly,meanx, meany, meanxe, meanye, maxdat, p, cmsDummy, true, false, false, false);
            parent->ipf.workingtrc(0, tmpImage1.get(), tmpImage1.get(), GW, GH, 5, prof, gamtone, slotone, catc,  illum, prim, locprim, rdx, rdy, grx, gry, blx, bly, meanx, meany, meanxe, meanye, maxdat, p, cmsDummy, false, true, true, gamutcontrol);
            float satu = params.icm.wapsat;
            if(satu > 0.f) {
                parent->ipf.apsatur(0, tmpImage1.get(), tmpImage2.get(), GW, GH, satu) ;    
            }


            const float smoothisli = params.icm.wsmoothciesli;
            if(smoothisli > 0.f) {
                ToneEqualizerParams params;
                params.enabled = true;
                params.regularization = 0.f;
                params.pivot = 0.f;
                params.bands[0] = 0;
                params.bands[1] = 0;
                params.bands[2] = 0;
                params.bands[3] = 0;
                params.bands[4] = -40;//arbitrary value to adapt with WhiteEvjz - here White Ev # 10
                params.bands[5] = -80;//8 Ev and above
                bool Evsix = true;
                if(Evsix) {//EV = 6 majority of images
                    params.bands[4] = -30 * smoothisli;
                    float smmothsli5 = std::min(smoothisli, 1.f);
                    params.bands[5] = -80 * smmothsli5;                     
                }
                
                parent->ipf.toneEqualizer(tmpImage1.get(), params, prof, skip, false);
            }

            parent->ipf.rgb2lab(*tmpImage1, *labnCrop, params.icm.workingProfile);
            //labnCrop and provis
            if (provis) {
                parent->ipf.preserv(labnCrop, provis.get(), GW, GH);
            }
            if (params.icm.fbw) {
#ifdef _OPENMP
            #pragma omp parallel for
#endif
            for (int x = 0; x < GH; x++)
                for (int y = 0; y < GW; y++) {
                    labnCrop->a[x][y] = 0.f;
                    labnCrop->b[x][y] = 0.f;
                }
            }
        }

        if (params.colorappearance.enabled) {
            float fnum = parent->imgsrc->getMetaData()->getFNumber();          // F number
            float fiso = parent->imgsrc->getMetaData()->getISOSpeed() ;        // ISO
            float fspeed = parent->imgsrc->getMetaData()->getShutterSpeed() ;  // Speed
            double fcomp = parent->imgsrc->getMetaData()->getExpComp();        // Compensation +/-
            double adap; // Scene's luminosity adaptation factor

            if (fnum < 0.3f || fiso < 5.f || fspeed < 0.00001f) { //if no exif data or wrong
                adap = 2000.;
            } else {
                double E_V = fcomp + log2(double ((fnum * fnum) / fspeed / (fiso / 100.f)));
                double kexp = 0.;
                E_V += kexp * params.toneCurve.expcomp;// exposure compensation in tonecurve ==> direct EV
                E_V += 0.5 * log2(params.raw.expos);  // exposure raw white point ; log2 ==> linear to EV
                adap = pow(2., E_V - 3.);  // cd / m2
                // end calculation adaptation scene luminosity
            }

            bool execsharp = false;

            if (skip == 1) {
                execsharp = true;
            }

            if (!cieCrop) {
                cieCrop = new CieImage(cropw, croph);
            }

            float d, dj, yb; // not used after this block
            parent->ipf.ciecam_02float(cieCrop, float (adap), 1, 2, labnCrop, &params, parent->customColCurve1, parent->customColCurvered, parent->customColCurvegreen,  parent->customColCurveblue, parent->customColCurve2, parent->customColCurve3,
                                       dummy, dummy, parent->CAMBrightCurveJ, parent->CAMBrightCurveQ, parent->CAMMean, 0, skip, execsharp, d, dj, yb, 1, parent->sharpMask);
        } else {
            // CIECAM is disabled, we free up its image buffer to save some space
            if (cieCrop) {
                delete cieCrop;
            }

            cieCrop = nullptr;
        }
        bool exec = params.icm.wgamut != ColorManagementParams::Wwgamut::NONE  || params.icm.wgamgain != 0.f;

        if (params.icm.workingTRC != ColorManagementParams::WorkingTrc::NONE && params.icm.trcExp  && exec) {

            //compression gamut and gain at the end of process
            traceStage("detail-before-gamut");
            const int GW = labnCrop->W;
            const int GH = labnCrop->H;
            TMatrix wprof = ICCStore::getInstance()->workingSpaceMatrix(params.icm.workingProfile);
                const double wp[3][3] = {
                    {wprof[0][0], wprof[0][1], wprof[0][2]},
                    {wprof[1][0], wprof[1][1], wprof[1][2]},
                    {wprof[2][0], wprof[2][1], wprof[2][2]}
                };
            TMatrix wiprof = ICCStore::getInstance()->workingSpaceInverseMatrix(params.icm.workingProfile);
                const double wip[3][3] = {//improve precision with double
                    {wiprof[0][0], wiprof[0][1], wiprof[0][2]},
                    {wiprof[1][0], wiprof[1][1], wiprof[1][2]},
                    {wiprof[2][0], wiprof[2][1], wiprof[2][2]}
                };

            std::unique_ptr<Imagefloat> provcompOwner(new Imagefloat(GW, GH));
            Imagefloat* const provcomp = provcompOwner.get();

#ifdef _OPENMP
        #   pragma omp parallel for
#endif
            for (int i = 0; i < GH; ++i){
                for (int j = 0; j < GW; ++j) {
                    float X, Y, Z = 0.f;
                    Color::Lab2XYZ(labnCrop->L[i][j], labnCrop->a[i][j], labnCrop->b[i][j] , X, Y, Z);
                    Color::xyz2rgb(X, Y, Z, provcomp->r(i, j), provcomp->g(i, j), provcomp->b(i, j), wp);
                }
            }

            const float gainev = pow_F(2.f, (float) params.icm.wgamgain);
            if (params.icm.wgamgain != 0.f) {//Final gain in Ev
           
#ifdef _OPENMP
        #   pragma omp parallel for
#endif
                for (int i = 0; i < GH; ++i){
                    for (int j = 0; j < GW; ++j) {
                        provcomp->r(i, j) *= gainev;
                        provcomp->g(i, j) *= gainev;
                        provcomp->b(i, j) *= gainev;
                    }
                }
            }

            float mac = 0.f;
            float mac0 = 0.f;
            float mac1 = 0.f;
            float mac2 = 0.f;
            int beginend = 1;
            if (params.icm.wgamut != ColorManagementParams::Wwgamut::NONE) {
                parent->ipf.gamutcompr(provcomp, provcomp, beginend, mac, mac0, mac1, mac2);
            }

#ifdef _OPENMP
        #   pragma omp parallel for
#endif
            for (int i = 0; i < GH; ++i){
                for (int j = 0; j < GW; ++j) {
                    float x, y, z = 0.f;
                    Color::rgbxyz (provcomp->r(i, j), provcomp->g(i, j), provcomp->b(i, j), x, y, z, wip);
                    Color::XYZ2Lab(x, y, z, labnCrop->L[i][j], labnCrop->a[i][j], labnCrop->b[i][j]);
            }
            }
            provcompOwner.reset();
        }
    }
    // all pipette buffer processing should be finished now
    PipetteBuffer::setReady();

    cropListener = cropImageListener.load(std::memory_order_acquire);
    if (!cropListener || parent->destroying) {
        return;
    }

    traceStage("lab-and-detail");

    const bool cropBwForced = ImProcFunctions::bwForced(params, parent->autili, parent->butili);
    const bool panEligible = panRequest && skip == 1 && wantTrueImage && cropw % 4 == 0
        && size_t(cropw) * croph <= 3u * 1024 * 1024 && !parent->softProof && !parent->gamutCheck
        && !parent->isShowingMaskView() && !std::getenv("STEEP_NO_PAN_REUSE");
    if (!panEligible) previousPan.reset();
    PanOverlap overlap(cropw, croph, previousPan ? cropx - previousPan->x : 0,
                       previousPan ? cropy - previousPan->y : 0);
    const bool reusePan = previousPan && previousPan->monochrome == cropBwForced
        && previousPan->working == settings->HistogramWorking && previousPan->icm == params.icm
        && previousPan->monitor == parent->monitorProfile && previousPan->intent == parent->monitorIntent
        && overlap.match(*labnCrop, *previousPan->input);
    std::unique_ptr<LabImage> strips;
    LabImage* convert = labnCrop;
    if (reusePan) {
        strips.reset(new LabImage(cropw, overlap.packedHeight()));
        overlap.pack(labnCrop->L[0], strips->L[0]);
        overlap.pack(labnCrop->a[0], strips->a[0]);
        overlap.pack(labnCrop->b[0], strips->b[0]);
        convert = strips.get();
        Image8 monitor(cropw, convert->H);
        parent->ipf.lab2monitorRgb(convert, &monitor);
        if (cropBwForced) ImProcFunctions::forceBWNeutral(&monitor);
        overlap.merge(cropImg->data, monitor.data);
        traceStage("pan-overlap");
    } else {
        parent->ipf.lab2monitorRgb(labnCrop, cropImg);
        if (cropBwForced) ImProcFunctions::forceBWNeutral(cropImg);
    }

    traceStage("lab2monitor");

    cropListener = cropImageListener.load(std::memory_order_acquire);
    if (cropListener) {
        // Computing the internal image for analysis, i.e. conversion from lab->Output profile (rtSettings.HistogramWorking disabled) or lab->WCS (rtSettings.HistogramWorking enabled)

        // internal image in output color space for analysis
        std::unique_ptr<Image8> cropImgtrueOwner(wantTrueImage
            ? parent->ipf.lab2rgb(convert, 0, 0, convert->W, convert->H, params.icm)
            : nullptr);
        Image8* cropImgtrue = cropImgtrueOwner.get();

        if (cropImgtrue && cropBwForced) {
            // Colour pickers read this buffer; they must report the neutral
            // values the export will actually contain.
            ImProcFunctions::forceBWNeutral(cropImgtrue);
        }

        if (panEligible) {
            if (!previousPan) previousPan.reset(new PanFrame);
            if (reusePan) {
                overlap.merge(previousPan->analysis->data, cropImgtrue->data);
            } else {
                previousPan->analysis = std::move(cropImgtrueOwner);
            }
            cropImgtrue = previousPan->analysis.get();
            previousPan->x = cropx;
            previousPan->y = cropy;
            previousPan->icm = params.icm;
            previousPan->working = settings->HistogramWorking;
            previousPan->monochrome = cropBwForced;
            previousPan->monitor = parent->monitorProfile;
            previousPan->intent = parent->monitorIntent;
            reuseLabCopy(previousPan->input, *labnCrop);
            panFrame_ = std::move(previousPan);
        }

        int finalW = rqcropw;

        if (cropImg->getWidth() - leftBorder < finalW) {
            finalW = cropImg->getWidth() - leftBorder;
        }

        int finalH = rqcroph;

        if (cropImg->getHeight() - upperBorder < finalH) {
            finalH = cropImg->getHeight() - upperBorder;
        }

        // The synchronous listener borrows the image only until it returns.
        // At fit zoom the display buffer often is the whole requested crop.
        // Only allocate and pack new rows when removing processing borders.
        const bool whole = !leftBorder && !upperBorder && finalW == cropw && finalH == croph;
        std::unique_ptr<Image8> finalOwner, finaltrueOwner;
        if (!whole) {
            finalOwner.reset(new Image8(finalW, finalH));
            if (cropImgtrue) finaltrueOwner.reset(new Image8(finalW, finalH));
            for (int i = 0; i < finalH; ++i) {
                const size_t src = 3 * (size_t(i + upperBorder) * cropw + leftBorder);
                const size_t dst = 3 * size_t(i) * finalW;
                memcpy(finalOwner->data + dst, cropImg->data + src, 3 * finalW);
                if (cropImgtrue) memcpy(finaltrueOwner->data + dst, cropImgtrue->data + src, 3 * finalW);
            }
        }
        Image8* const final = whole ? cropImg : finalOwner.get();
        Image8* const finaltrue = whole ? cropImgtrue : finaltrueOwner.get();

        traceStage("pipette-and-copy");

        if (edittrace::dumpDir() != nullptr) {
            // Tag by the tone parameters so two runs can be paired by the
            // edit they represent rather than by arrival order.
            char tag[128];
            // The settled marker matters: interactive passes render with the
            // fast demosaic, so only settled frames are comparable between
            // two runs.
            std::snprintf(tag, sizeof(tag), "crop-ev%+.2f-br%d-co%d-s%d",
                          params.toneCurve.expcomp, params.toneCurve.brightness,
                          params.toneCurve.contrast, settledPass ? 1 : 0);
            edittrace::dumpFrame(tag, final->data, finalW, finalH, 3 * finalW);
        }

        std::lock_guard<std::mutex> callback(listenerMutex_);
        if (cropListener != cropImageListener.load(std::memory_order_acquire) || parent->destroying) {
            return;
        }
        // Hand the serial to the GUI side so the paint can close the loop.
        edittrace::notePublish(traceSerial, parent->currentEditSerialLast_);
        cropListener->setDetailedCrop(final, finaltrue, params.icm, params.crop, rqcropx, rqcropy, rqcropw, rqcroph, skip);

        if (traceSerial != 0) {
            edittrace::logf("cropPublished serial=%llu age=%.1fms engine=%.1fms skip=%d size=%dx%d trueImage=%d settled=%d",
                            traceSerial, edittrace::ageMs(traceSerial),
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                CropClock::now() - traceStart).count() / 1000.0,
                            skip, finalW, finalH,
                            static_cast<int>(wantTrueImage), static_cast<int>(settledPass));
        }

    }
}

void Crop::freeAll()
{
    detailCache_.reset();
    panFrame_.reset();
    preEffectsCrop_.reset();
    filmCrop_.reset();

    if (cropAllocated) {
        if (origCrop) {
            delete    origCrop;
            origCrop = nullptr;
        }

        if (transCrop) {
            delete    transCrop;
            transCrop = nullptr;
        }

        transCropValid = false;

        if (laboCrop) {
            delete    laboCrop;
            laboCrop = nullptr;
        }


        if (labnCrop) {
            delete    labnCrop;
            labnCrop = nullptr;
        }

        if (filmLabTapCrop) {
            delete    filmLabTapCrop;
            filmLabTapCrop = nullptr;
        }

        if (cropImg) {
            delete    cropImg;
            cropImg = nullptr;
        }

        if (cieCrop) {
            delete    cieCrop;
            cieCrop = nullptr;
        }

        if (shbuffer) {
            delete [] shbuffer;
            shbuffer = nullptr;
        }

        if (shbuf_real) {
            delete [] shbuf_real;
            shbuf_real = nullptr;
        }

        PipetteBuffer::flush();
    }

    cropAllocated = false;
}


namespace
{

bool check_need_larger_crop_for_lcp_distortion(int fw, int fh, int x, int y, int w, int h, const procparams::ProcParams &params)
{
    if (x == 0 && y == 0 && w == fw && h == fh) {
        return false;
    }

    return (params.lensProf.useDist && (params.lensProf.useLensfun() || params.lensProf.useLcp() || params.lensProf.useMetadata()));
}

} // namespace

/** @brief Handles crop's image buffer reallocation and trigger sizeChanged of SizeListener[s]
 * If the scale changes, this method will free all buffers and reallocate ones of the new size.
 * It will then tell to the SizeListener that size has changed (sizeChanged)
 */
bool Crop::setCropSizes(const int cropX, const int cropY, const int cropW, const int cropH, const int skip, const bool internal)
{

    if (!internal) {
        cropMutex.lock();
    }

    bool changed = false;

    rqcropx = cropX;
    rqcropy = cropY;
    rqcropw = cropW;
    rqcroph = cropH;

    // store and set requested crop size
    int rqx1 = LIM(rqcropx, 0, parent->fullw - 1);
    int rqy1 = LIM(rqcropy, 0, parent->fullh - 1);
    int rqx2 = rqx1 + rqcropw - 1;
    int rqy2 = rqy1 + rqcroph - 1;
    rqx2 = LIM(rqx2, 0, parent->fullw - 1);
    rqy2 = LIM(rqy2, 0, parent->fullh - 1);

    this->skip = skip;

    // Keep emitters outside the viewport available to the material optics.
    int renderBorder = borderRequested;
    const auto& film = parent->params->filmPresets;
    if (film.enabled && film.strength > 0 && film.modelVersion >= 5) {
        const float frameMM = film.format == "120" ? 56.f : film.format == "large" ? 95.f : 24.f;
        renderBorder = std::max(renderBorder, filmoptics::supportPixels(
            std::min(parent->fullw, parent->fullh), frameMM, film.halationSize, skip));
    }
    // Light Effects spreads highlights by a share of the frame's short edge;
    // without some border a light just outside the view throws no glow into
    // it. Capped: the flare reach can be a third of the frame, and paying for
    // that on every 1:1 pass is not worth the last faint tail.
    const auto& light = parent->params->lightEffects;
    if (light.enabled && (light.glow > 0 || light.halation > 0 || light.flare > 0)) {
        const double shortFull = std::min(parent->fullw, parent->fullh);
        double reach = 0.0;
        if (light.glow > 0) {
            reach = std::max(reach, shortFull * (0.02 + 0.16 * light.glowRadius / 100.0));
        }
        if (light.halation > 0) {
            reach = std::max(reach, shortFull * (0.008 + 0.045 * light.halationSize / 100.0) * 3.4);
        }
        if (light.flare > 0) {
            reach = std::max(reach, shortFull * (0.03 + 0.35 * light.flareLength / 100.0));
        }
        renderBorder = std::max(renderBorder, std::min(384, static_cast<int>(reach / std::max(skip, 1))));
    }
    // add border, if possible
    int bx1 = rqx1 - skip * renderBorder;
    int by1 = rqy1 - skip * renderBorder;
    int bx2 = rqx2 + skip * renderBorder;
    int by2 = rqy2 + skip * renderBorder;
    // clip it to fit into image area
    bx1 = LIM(bx1, 0, parent->fullw - 1);
    by1 = LIM(by1, 0, parent->fullh - 1);
    bx2 = LIM(bx2, 0, parent->fullw - 1);
    by2 = LIM(by2, 0, parent->fullh - 1);
    int bw = bx2 - bx1 + 1;
    int bh = by2 - by1 + 1;

    // determine which part of the source image is required to compute the crop rectangle
    int orx, ory, orw, orh;
    orx = bx1;
    ory = by1;
    orw = bw;
    orh = bh;

    parent->ipf.transCoord(parent->fw, parent->fh, bx1, by1, bw, bh, orx, ory, orw, orh);

    if (parent->ipf.needsTransform(skips(parent->fw, skip), skips(parent->fh, skip), parent->imgsrc->getRotateDegree(), parent->imgsrc->getMetaData())) {
        if (check_need_larger_crop_for_lcp_distortion(parent->fw, parent->fh, orx, ory, orw, orh, *parent->params)) {
            // TODO - this is an estimate of the max distortion relative to the image size. ATM it is hardcoded to be 15%, which seems enough. If not, need to revise
            int dW = int (double (parent->fw) * 0.15 / (2 * skip));
            int dH = int (double (parent->fh) * 0.15 / (2 * skip));
            int x1 = orx - dW;
            int x2 = orx + orw + dW;
            int y1 = ory - dH;
            int y2 = ory + orh + dH;

            if (x1 < 0) {
                x2 += -x1;
                x1 = 0;
            }

            if (x2 > parent->fw) {
                x1 -= x2 - parent->fw;
                x2 = parent->fw;
            }

            if (y1 < 0) {
                y2 += -y1;
                y1 = 0;
            }

            if (y2 > parent->fh) {
                y1 -= y2 - parent->fh;
                y2 = parent->fh;
            }

            orx = max(x1, 0);
            ory = max(y1, 0);
            orw = min(x2 - x1, parent->fw - orx);
            orh = min(y2 - y1, parent->fh - ory);
        }
    }
    leftBorder  = skips(rqx1 - bx1, skip);
    upperBorder = skips(rqy1 - by1, skip);

    PreviewProps cp(orx, ory, orw, orh, skip);
    int orW, orH;
    parent->imgsrc->getSize(cp, orW, orH);

    if (trafx != orx || trafy != ory) {
        trafx = orx;
        trafy = ory;
        changed = true;
    }

    int cw = skips(bw, skip);
    int ch = skips(bh, skip);

    EditType editType = ET_PIPETTE;

    if (const auto editProvider = PipetteBuffer::getDataProvider()) {
        if (const auto editSubscriber = editProvider->getCurrSubscriber()) {
            editType = editSubscriber->getEditingType();
        }
    }

    if (cw != cropw || ch != croph || orW != trafw || orH != trafh) {
      // setWindow can also resize the monitor buffer outside update().
      panFrame_.reset();
      // Out of memory part way through used to leave laboCrop / labnCrop
      // pointing at freed buffers with the new size already recorded, so the
      // next pass skipped this block and copied from freed memory (crash
      // 2026-11-23 in LabImage::CopyFrom after a preview OOM). Null each
      // buffer as it goes, forget the size so the next pass reallocates,
      // and never leave cropMutex locked.
      try {
        cropw = cw;
        croph = ch;
        trafw = orW;
        trafh = orH;

        if (!origCrop) {
            origCrop = new Imagefloat;
        }

        origCrop->allocate(trafw, trafh);  // Resizing the buffer (optimization)

        // if transCrop doesn't exist yet, it'll be created where necessary
        transCropValid = false;

        if (transCrop) {
            transCrop->allocate(cropw, croph);
        }

        if (laboCrop) {
            delete laboCrop;    // laboCrop can't be resized
            laboCrop = nullptr;
        }

        laboCrop = new LabImage(cropw, croph);

        //     if (translabCrop) translabCrop->reallocLab();

        if (labnCrop) {
            delete labnCrop;    // labnCrop can't be resized
            labnCrop = nullptr;
        }

        labnCrop = new LabImage(cropw, croph);

        if (!cropImg) {
            cropImg = new Image8;
        }

        cropImg->allocate(cropw, croph);  // Resizing the buffer (optimization)

        //cieCrop is only used in Crop::update, it is destroyed now but will be allocated on first use
        if (cieCrop) {
            delete cieCrop;
            cieCrop = nullptr;
        }

        if (shbuffer) {
            delete [] shbuffer;
            shbuffer = nullptr;
        }

        if (shbuf_real) {
            delete [] shbuf_real;
            shbuf_real = nullptr;
        }

        shbuffer = new float*[croph];
        shbuf_real = new float[(croph + 2)*cropw];

        for (int i = 0; i < croph; i++) {
            shbuffer[i] = shbuf_real + cropw * i + cropw;
        }

        if (editType == ET_PIPETTE) {
            PipetteBuffer::resize(cropw, croph);
        } else if (PipetteBuffer::bufferCreated()) {
            PipetteBuffer::flush();
        }

        cropAllocated = true;
      } catch (...) {
        cropw = croph = trafw = trafh = -1;
        cropAllocated = false;
        if (!internal) {
            cropMutex.unlock();
        }
        throw;
      }

        changed = true;
    }

    cropx = bx1;
    cropy = by1;

    if (!internal) {
        cropMutex.unlock();
    }

    return changed;
}

/** @brief Look out if a new thread has to be started to process the update
  *
  * @return If true, a new updating thread has to be created. If false, the current updating thread will be used
  */
bool Crop::tryUpdate()
{
    return updateState.request();
}

void Crop::startUpdate()
{
    if (!parent->scheduleCropUpdate(this)) {
        updateState.cancel();
    }
}

/* @brief Handles Crop updating in its own thread
 *
 * This method will cycle updates while a new request is pending. During the processing,
 * intermediary update will be automatically flushed by Crop::tryUpdate.
 *
 * This method is called when the visible part of the crop has changed (resize, zoom, etc..), so it needs a full update
 */
void Crop::fullUpdate()
{
    // Lifetime: the IPC destructor sets destroying, then waits for every
    // task it handed out (cancelProcessingTasks(true)), and scheduleCropUpdate
    // checks destroying under updaterThreadStart before enqueueing. So the
    // parent outlives this call without holding updaterThreadStart through
    // the render. Holding it used to block the GUI thread's startProcessing()
    // and scheduleCropUpdate() for a whole 100% render (~1.3 s).
    {
        MyMutex::MyLock startLock(parent->updaterThreadStart);

        if (parent->destroying) {
            updateState.cancel();
            return;
        }
    }

    // A closing Crop (~Crop) takes this lock to wait out its own render.
    MyMutex::MyLock renderLock(parent->cropRenderMutex);

    if (parent->destroying || closing_) {
        updateState.cancel();
        return;
    }

    ProgressListener* const progress = parent->plistener.load();
    if (progress) {
        progress->setProgressState(true);
    }

    // Release worker ownership in the same critical section that checks for
    // a final request, so a zoom/pan arriving at completion cannot get lost.
    bool outOfMemory = false;

    while (updateState.takePending()) {
        if (parent->destroying || closing_) {
            updateState.cancel();
            break;
        }

        try {
            update(ALL);
        } catch (const std::bad_alloc&) {
            // The canvas keeps its previous render; the next request, with
            // the caches gone (below), has a better chance.
            outOfMemory = true;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Crop update recovered from exception: %s\n", error.what());
        } catch (...) {
            std::fprintf(stderr, "Crop update recovered from unknown exception\n");
        }
    }

    ProgressListener* const progressDone = parent->plistener.load();
    if (progressDone) {
        progressDone->setProgressState(false);
    }

    if (outOfMemory) {
        // Not under the render lock: the coordinator's own trimmer try-locks it.
        renderLock.release();
        std::fprintf(stderr, "Crop update ran out of memory; freeing caches\n");
        if (!MemGuard::trim(1, "crop update out of memory")) {
            MemGuard::logNow("crop update out of memory");
        }
    }
}

int Crop::get_skip()
{
    MyMutex::MyLock lock(cropMutex);
    return skip;
}

int Crop::getLeftBorder()
{
    MyMutex::MyLock lock(cropMutex);
    return leftBorder;
}

int Crop::getUpperBorder()
{
    MyMutex::MyLock lock(cropMutex);
    return upperBorder;
}

}
