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
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "array2D.h"
#include "colortemp.h"
#include "curves.h"
#include "dcrop.h"
#include "imagesource.h"
#include "improcfun.h"
#include "previewcolorcache.h"
#include "LUT.h"
#include "rtengine.h"

#include "rtgui/threadutils.h"

namespace rtengine
{

using namespace procparams;

class Crop;
struct PartnerDepth;
struct AIDenoiseRequest;
struct AIDenoiseSource;
class TweakOperator;

/** @brief Manages the image processing, espc. of the preview windows
  *
  * There is one ImProcCoordinator per edit panel.
  *
  * The ImProcCoordinator handle an sized down image representation of the full image, that is used when paning
  * and in the Navigator object.
  *
  * Each ImProcCoordinator handles an rtengine::Crop list, which process images too with their own pipeline,
  * but using this class' LUT and other precomputed parameters. The main preview area is displaying a non framed Crop object,
  * while detail windows are framed Crop objects.
  */
class ImProcCoordinator final : public StagedImageProcessor, public HistogramObservable
{

    friend class Crop;
    friend struct MaskFrame;

protected:
    Imagefloat *orig_prev;
    Imagefloat *oprevi;
    /// Persistent result of the geometric transform, plus whether it matches
    /// the current working image. Tone edits change neither the working image
    /// nor the geometry, so the transform is reused rather than re-run.
    Imagefloat *transformedPrev = nullptr;
    /// Locallab's RGB output, kept apart from the cached transform so a spot
    /// is never handed its own result as input on the next pass.
    Imagefloat *locallabPrev = nullptr;
    bool transformedPrevValid = false;
    /// Lens Blur's depth model, applied to the transformed working image.
    /// Kept across passes: a tone or local edit changes nothing it depends
    /// on, and it is the most expensive thing between the transform and the
    /// curves. Valid for the settings in the key and that depth map.
    Imagefloat *lensBlurPrev = nullptr;
    bool lensBlurPrevValid = false;
    std::string lensBlurPrevKey;
    std::shared_ptr<const PartnerDepth> lensBlurPrevDepth;
    Imagefloat *spotprev;
    LabImage *oprevl;
    LabImage *nprevl;
    Imagefloat *filmLabTap; ///< scene-linear working RGB captured in rgbProc for Film Lab V4
    Imagefloat *fattal_11_dcrop_cache; // whole-frame dehaze+Fattal result shared by the detail crops
    /// Zoom step (Crop::skip) the Fattal cache was computed at; -1 when empty.
    int fattalCacheSkip = -1;
    /// The frame the cache held before the last zoom change. Fit <-> 100%
    /// is the common round trip, and one slot recomputed Fattal (seconds on
    /// a 26MP frame) on every return.
    Imagefloat *fattalCachePrev = nullptr;
    int fattalCachePrevSkip = -1;
    /// The source-side stages a cached frame carries ahead of dehaze/Fattal
    /// (Double Exposure, gamut compression, AI Denoise). A frame built under
    /// different ones must not be reused.
    struct FattalSourceKey {
        procparams::DoubleExposureParams doubleExposure;
        procparams::CGParams cg;
        procparams::AIDenoiseParams aiDenoise;
        // Compare identities without retaining another full-size image.
        std::weak_ptr<const Imagefloat> denoiseResult;
        // Spot removal is applied to the cached frame itself (heal/clone
        // only; smart repairs fill in asynchronously and stay uncached).
        procparams::SpotParams spot;
        bool spotFullQuality = false;

        bool operator==(const FattalSourceKey& other) const
        {
            return !denoiseResult.owner_before(other.denoiseResult)
                && !other.denoiseResult.owner_before(denoiseResult)
                && spotFullQuality == other.spotFullQuality
                && aiDenoise == other.aiDenoise
                && cg == other.cg
                && doubleExposure == other.doubleExposure
                && spot == other.spot;
        }
    };
    FattalSourceKey fattalCacheKey;
    FattalSourceKey fattalCachePrevKey;
    void dropFattalCache();

    // Keep color conversion reuse specific to HDR editor updates. Each
    // pipeline owns its slot, trimmed with the other idle HDR caches.
    PreviewColorCache overviewConversion_{16 * 1024 * 1024};
    PreviewColorCache cropConversion_{48 * 1024 * 1024};
    void convertPreviewInput(Imagefloat* image, PreviewColorCache& cache);
#ifdef RT_AI_MASKING
    void requestAIMasksForPass();
#endif
    Image8 *previmg;  // displayed image in monitor color space, showing the output profile as well (soft-proofing enabled, which then correspond to workimg) or not
    Image8 *workimg;  // internal image in output color space for analysis
    // False when workimg holds pixels from an older edit (the conversion is
    // skipped while no histogram, vectorscope or waveform is on screen), so
    // a panel opened mid-drag waits for a fresh buffer instead of charting
    // stale colours.
    bool workimgValid = false;
    CieImage *ncie;

    ImageSource* imgsrc;

    ColorTemp currWB;
    ColorTemp currWBcust;
    ColorTemp autoWB;
    ColorTemp currWBloc;
    ColorTemp autoWBloc;

    double lastAwbEqual;
    StandardObserver lastAwbObserver{ColorTemp::DEFAULT_OBSERVER};
    double lastAwbTempBias;
    Glib::ustring lastAwbauto;

    Glib::ustring monitorProfile;
    RenderingIntent monitorIntent;
    bool softProof;
    bool gamutCheck;
    bool sharpMask;
    bool sharpMaskChanged;
    int scale;
    bool highDetailPreprocessComputed;
    // Per-pass local-adjustment working copies, kept between passes.
    struct OverviewPrefix;
    std::shared_ptr<OverviewPrefix> overviewPrefix_;
    std::unique_ptr<LabImage> locallabReservBuf_;
    std::unique_ptr<LabImage> locallabLastOrigBuf_;
    bool highDetailRawComputed;
    bool filmOverviewDegraded_ = false;
    // A preprocess has run on this source since the last raw-parameter
    // change (any of which carries M_PREPROC and reruns it).
    bool preprocessDone_ = false;
    // A secondary view (the before pane): its passes run with a narrow
    // thread team and never widen the raw stage.
    bool backgroundPriority_ = false;
    // See setFullQualityTwin(); taken by the first pass that needs a
    // full-quality demosaic.
    std::mutex fullQualityTwinMutex;
    std::shared_ptr<FullQualityTwin> fullQualityTwin;
    bool allocated;

    void freeAll();

    // Precomputed values used by DetailedCrop ----------------------------------------------

    float bwAutoR, bwAutoG, bwAutoB;
    float CAMMean;
    LUTf hltonecurve;
    LUTf shtonecurve;
    LUTf tonecurve;

    LUTf lumacurve;
    LUTf chroma_acurve;
    LUTf chroma_bcurve;
    LUTf satcurve;
    LUTf lhskcurve;
    LUTf clcurve;
//    multi_array2D<float, 3> conversionBuffer;
    multi_array2D<float, 4> conversionBuffer;
    LUTf wavclCurve;
    LUTf clToningcurve;
    LUTf cl2Toningcurve;
    LUTf Noisecurve;
    LUTf NoiseCCcurve;

    LUTu vhist16, vhist16bw;
    LUTu lhist16CAM;
    LUTu lhist16CCAM;
    LUTu lhist16RETI;
    LUTu lhist16CLlad, lhist16LClad;
    LUTu histRed, histGreen, histBlue;
    struct RawHistogram {
        LUTu red{256}, green{256}, blue{256};
        RawHistogram() { red.clear(); green.clear(); blue.clear(); }
    };
    // The serialized processing worker owns the reader. Callers on other
    // threads keep an immutable histogram alive through their notification.
    std::function<void(LUTu&, LUTu&, LUTu&)> rawHistogramReader_;
    std::shared_ptr<const RawHistogram> rawHistogram_;
    std::atomic<bool> rawHistogramQueued_{false};
    void updateRawHistogram();
    LUTu histLuma, histToneCurve, histToneCurveBW, histLCurve, histCCurve;
    LUTu histLLCurve, histLCAM, histCCAM, histClad, bcabhist, histChroma, histLRETI;
    bool hist_lrgb_dirty;
    int vectorscopeScale;
    bool vectorscope_hc_dirty, vectorscope_hs_dirty;
    array2D<int> vectorscope_hc, vectorscope_hs;
    /// Waveform's intensity. Same as height of reference image.
    int waveformScale;
    bool waveform_dirty;
    array2D<int> waveformRed, waveformGreen, waveformBlue, waveformLuma;

    LUTf CAMBrightCurveJ, CAMBrightCurveQ;

    LUTf rCurve;
    LUTf gCurve;
    LUTf bCurve;
    ToneCurve customToneCurve1;
    ToneCurve customToneCurve2;
    ColorGradientCurve ctColorCurve;
    OpacityCurve ctOpacityCurve;
    NoiseCurve noiseLCurve;
    NoiseCurve noiseCCurve;
    WavCurve wavCLVCurve;
    WavCurve wavdenoise;
    WavCurve wavdenoiseh;
    Wavblcurve wavblcurve;
    WavOpacityCurveRG waOpacityCurveRG;
    WavOpacityCurveSH waOpacityCurveSH;
    WavOpacityCurveBY waOpacityCurveBY;
    WavOpacityCurveW waOpacityCurveW;
    WavOpacityCurveWL waOpacityCurveWL;
    WavOpacityCurveWL icmOpacityCurveWL;
    RetinextransmissionCurve dehatransmissionCurve;
    RetinexgaintransmissionCurve dehagaintransmissionCurve;

    ColorAppearance customColCurve1;
    ColorAppearance customColCurvered;
    ColorAppearance customColCurvegreen;
    ColorAppearance customColCurveblue;
    ColorAppearance customColCurve2;
    ColorAppearance customColCurve3;
    ToneCurve beforeToneCurveBW;
    ToneCurve afterToneCurveBW;

    LUTu rcurvehist, rcurvehistCropped, rbeforehist;
    LUTu gcurvehist, gcurvehistCropped, gbeforehist;
    LUTu bcurvehist, bcurvehistCropped, bbeforehist;

    // ------------------------------------------------------------------------------------

    int fw, fh, tr, fullw, fullh;
    int pW, pH;

    std::atomic<ProgressListener*> plistener;
    std::atomic<PreviewImageListener*> imageListener;
    std::atomic<AutoExpListener*> aeListener;
    std::atomic<AutoCamListener*> acListener;
    std::atomic<AutoBlackListener*> ablListener;
    std::atomic<AutoBlackxListener*> ablxListener;
    std::atomic<AutoBWListener*> abwListener;
    std::atomic<AutoWBListener*> awbListener;
    std::atomic<FlatFieldAutoClipListener*> flatFieldAutoClipListener;
    std::atomic<AutoContrastListener*> bayerAutoContrastListener;
    std::atomic<AutoContrastListener*> xtransAutoContrastListener;
    std::atomic<AutoContrastListener*> pdSharpenAutoContrastListener;
    std::atomic<AutoRadiusListener*> pdSharpenAutoRadiusListener;
    std::atomic<FrameCountListener*> frameCountListener;
    std::atomic<ImageTypeListener*> imageTypeListener;
    std::atomic<FilmNegListener*> filmNegListener;
    std::atomic<AutoColorTonListener*> actListener;
    std::atomic<AutoprimListener*> primListener;
    std::atomic<AutoChromaListener*> adnListener;
    std::atomic<WaveletListener*> awavListener;
    std::atomic<RetinexListener*> dehaListener;
    std::atomic<CompgamutListener*> acmaxListener;
  
//    LocallabListener* locallListener;

    
    std::atomic<HistogramListener*> hListener;
    std::vector<SizeListener*> sizeListeners;

    std::vector<Crop*> crops;

    bool resultValid;
    SmartRepairJob smartRepairRequest_;
    SmartRepairJob smartRepairPass_;
    std::unique_ptr<ProcParams> repairRequestParams_;
    unsigned int repairGeneration_ = 0;
    void updateSmartRepairRequest(bool force = false);

    MyMutex minit;  // to gain mutually exclusive access to ... to what exactly?

    void backupParams();
    void restoreParams();
    void allocCache (Imagefloat* &imgfloat);
    void notifyHistogramChanged();
    void reallocAll();
    /// Updates L, R, G, and B histograms. Returns true unless not updated.
    bool updateLRGBHistograms();
    /// Updates the H-C vectorscope. Returns true unless not updated.
    bool updateVectorscopeHC();
    /// Updates the H-S vectorscope. Returns true unless not updated.
    bool updateVectorscopeHS();
    /// Updates all waveforms. Returns true unless not updated.
    bool updateWaveforms();
    void setScale(int prevscale);
    void updatePreviewImage (int todo, bool panningRelatedChange, bool sizeOnly);

    MyMutex mProcessing;
    std::shared_ptr<const AIDenoiseSource> denoiseSource_;
    std::unique_ptr<Imagefloat> createDemosaicedImageLocked();
    const std::unique_ptr<ProcParams> params;  // used for the rendering, can be eventually tweaked
    std::unique_ptr<ProcParams> paramsBackup;  // backup of the untweaked procparams
    TweakOperator* tweakOperator;

    // for optimization purpose, the output profile, output rendering intent and
    // output BPC will trigger a regeneration of the profile on parameter change only
    // and automatically
    Glib::ustring lastOutputProfile;
    RenderingIntent lastOutputIntent;
    bool lastOutputBPC;

    // members of the updater:
    struct ProcessingTaskHandle {
        std::shared_future<void> completion;
        std::function<void()> cancel;
    };
    std::vector<ProcessingTaskHandle> processingTasks;
    MyMutex updaterThreadStart;
    // Held by Crop::fullUpdate for the whole render, so two detail crops of
    // this coordinator never share its caches at once. Never taken on the GUI
    // thread except by a closing Crop waiting out its own render; that is
    // what updaterThreadStart used to do, stalling every startProcessing().
    MyMutex cropRenderMutex;
    MyMutex paramsUpdateMutex;
    int  changeSinceLast;
    // Latency instrumentation (see edittrace.h). "pending" is written under
    // paramsUpdateMutex from the GUI thread; "current" is engine-thread only,
    // handed over when process() claims changeSinceLast. Zero when tracing is
    // disabled, which is the only state that costs anything.
    unsigned long long pendingEditSerialFirst_ = 0;
    unsigned long long pendingEditSerialLast_ = 0;
    unsigned long long currentEditSerialFirst_ = 0;
    unsigned long long currentEditSerialLast_ = 0;
    std::atomic<bool> updaterRunning;
    const std::unique_ptr<ProcParams> nextParams;
    std::atomic<bool> destroying;
    bool utili;
    bool autili;
    bool butili;
    bool ccutili;
    bool cclutili;
    bool clcutili;
    bool opautili;
    bool wavcontlutili;
    void startProcessing();
    bool scheduleCropUpdate(Crop* crop);
    void cancelProcessingTasks(bool wait);
    void rememberProcessingTask(
        std::shared_future<void> completion,
        std::function<void()> cancel);
    void process();
    /// True when another parameter change is already queued, so the frame
    /// being finished now will be superseded before anyone sees it.
    bool hasPendingChange();
    /// Hands a long-running pass over to the newer change waiting behind it:
    /// when one is queued (anything but M_VOID and ignoreMask), resumeTodo is
    /// folded into it and the next pass is made to publish. Returns whether
    /// the caller should stop. See standDown in updatePreviewImage.
    bool standDownForNewerChange(int resumeTodo, int ignoreMask);
    /// Set with the above, under paramsUpdateMutex: the next pass repeats
    /// work this one left unfinished and must reach the crops and the screen.
    bool resumeAbandonedPass_ = false;
    /// Pipeline thread only. Two passes never stand down in a row, so a
    /// steady stream of edits still gets a frame from every other pass.
    bool abandonedLastPass_ = false;
    /// The failed retry after running out of memory is reported once.
    bool oomRetryReported_ = false;
    float colourToningSatLimit;
    float colourToningSatLimitOpacity;
    bool highQualityComputed;
    std::atomic<unsigned long long> highDetailPreviewSerial;
    std::atomic<unsigned int> lastInteractivePassMs{0};

    // Armed by the GUI while the masking view is showing; the tail of a
    // preview pass then segments the current image once (Smart Masks).
    std::atomic<bool> smartMaskAnalysisWanted_{false};
    // One-shot: the next pass tail segments regardless of the auto-analyze
    // setting (requestSmartMaskAnalysis). Consumed by the pass that sees it.
    std::atomic<bool> smartMaskAnalysisForced_{false};
    /// When the navigator/histogram image was last refreshed, so interactive
    /// passes can leave it alone between refreshes. Engine thread only.
    std::chrono::steady_clock::time_point lastAnalysisPublish{};
    std::chrono::steady_clock::time_point lastCreativeCrop_{};
    cmsHTRANSFORM customTransformIn;
    cmsHTRANSFORM customTransformOut;
    ImProcFunctions ipf;
    
    //locallab
    std::atomic<LocallabListener*> locallListener;
    LUTf lllocalcurve;
    LUTf cllocalcurve;
    LUTf lclocalcurve;
    LUTf cclocalcurve;
    LUTf rgblocalcurve;
    LUTf exlocalcurve;
    LUTf hltonecurveloc;
    LUTf shtonecurveloc;
    LUTf tonecurveloc;
    LUTf lightCurveloc;
    LUTf lmasklocalcurve;
    LUTf lmaskexplocalcurve;
    LUTf lmaskSHlocalcurve;
    LUTf ghslocalcurve;
    LUTf lmaskviblocalcurve;
    LUTf lmasktmlocalcurve;
    LUTf lmaskretilocalcurve;
    LUTf lmaskcblocalcurve;
    LUTf lmaskbllocalcurve;
    LUTf lmasklclocalcurve;
    LUTf lmaskloglocalcurve;
    LUTf lmasklocal_curve;
    LUTf lmaskcielocalcurve;
    LUTf cielocalcurve;
    LUTf cielocalcurve2;
    LUTf jzlocalcurve;
    LUTf czlocalcurve;
    LUTf czjzlocalcurve;
    
    LocretigainCurve locRETgainCurve;
    LocretitransCurve locRETtransCurve;
    LocretigainCurverab locRETgainCurverab;
    LocLHCurve loclhCurve;
    LocHHCurve lochhCurve;
    LocCHCurve locchCurve;
    LocHHCurve lochhCurvejz;
    LocCHCurve locchCurvejz;
    LocLHCurve loclhCurvejz;
    LocCCmaskCurve locccmasCurve;
    LocLLmaskCurve locllmasCurve;
    LocHHmaskCurve lochhmasCurve;
    LocHHmaskCurve lochhhmasCurve;
    LocHHmaskCurve lochhhmascieCurve;
    LocCCmaskCurve locccmasexpCurve;
    LocLLmaskCurve locllmasexpCurve;
    LocHHmaskCurve lochhmasexpCurve;
    LocCCmaskCurve locccmasSHCurve;
    LocLLmaskCurve locllmasSHCurve;
    LocHHmaskCurve lochhmasSHCurve;
    LocCCmaskCurve locccmasvibCurve;
    LocLLmaskCurve locllmasvibCurve;
    LocHHmaskCurve lochhmasvibCurve;
    LocCCmaskCurve locccmaslcCurve;
    LocLLmaskCurve locllmaslcCurve;
    LocHHmaskCurve lochhmaslcCurve;
    LocCCmaskCurve locccmascbCurve;
    LocLLmaskCurve locllmascbCurve;
    LocHHmaskCurve lochhmascbCurve;
    LocCCmaskCurve locccmasretiCurve;
    LocLLmaskCurve locllmasretiCurve;
    LocHHmaskCurve lochhmasretiCurve;
    LocCCmaskCurve locccmastmCurve;
    LocLLmaskCurve locllmastmCurve;
    LocHHmaskCurve lochhmastmCurve;
    LocCCmaskCurve locccmasblCurve;
    LocLLmaskCurve locllmasblCurve;
    LocHHmaskCurve lochhmasblCurve;
    LocCCmaskCurve locccmas_Curve;
    LocLLmaskCurve locllmas_Curve;
    LocHHmaskCurve lochhmas_Curve;
    LocHHmaskCurve lochhhmas_Curve;
    LocCCmaskCurve locccmaslogCurve;
    LocLLmaskCurve locllmaslogCurve;
    LocHHmaskCurve lochhmaslogCurve;
    LocCCmaskCurve locccmascieCurve;
    LocLLmaskCurve locllmascieCurve;
    LocHHmaskCurve lochhmascieCurve;
    
    LocwavCurve locwavCurve;
    LocwavCurve loclmasCurveblwav;
    LocwavCurve loclmasCurvecolwav;
    LocwavCurve loclmasCurveciewav;
    LocwavCurve loclevwavCurve;
    LocwavCurve locconwavCurve;
    LocwavCurve loccompwavCurve;
    LocwavCurve loccomprewavCurve;
    LocwavCurve locwavCurveden;
    LocwavCurve locedgwavCurve;
    LocwavCurve loclmasCurve_wav;
    LocwavCurve locwavCurvehue;
    LocwavCurve locwavCurvehuecont;
    LocwavCurve locwavCurvejz;

    std::vector<float> huerefs;
    std::vector<float> huerefblurs;
    std::vector<float> chromarefblurs;
    std::vector<float> lumarefblurs;
    std::vector<float> chromarefs;
    std::vector<float> lumarefs;
    std::vector<float> sobelrefs;
    std::vector<float> avgs;
    std::vector<float> meantms;
    std::vector<float> stdtms;
    std::vector<float> meanretis;
    std::vector<float> stdretis;
    
    bool lastspotdup;
    bool previewDeltaE;
    bool showMaskOverlay;
    int locallColorMask;
    int locallColorMaskinv;
    int locallExpMask;
    int locallExpMaskinv;
    int locallSHMask;
    int locallSHMaskinv;
    int locallvibMask;
    int localllcMask;
    int locallcbMask;
    int locallretiMask;
    int locallsoftMask;
    int localltmMask;
    int locallblMask;
    int locallsharMask;
    int localllogMask;
    int locall_Mask;
    int locallcieMask;

public:

    bool isShowingMaskView() const
    {
        return previewDeltaE || showMaskOverlay
            || locallColorMask || locallColorMaskinv || locallExpMask || locallExpMaskinv
            || locallSHMask || locallSHMaskinv || locallvibMask || locallsoftMask
            || locallblMask || localltmMask || locallretiMask || locallsharMask
            || localllcMask || locallcbMask || localllogMask || locall_Mask || locallcieMask;
    }

    unsigned long long getHighDetailPreviewSerial() const
    {
        return highDetailPreviewSerial.load(std::memory_order_acquire);
    }

    /// A pass is running or a change is waiting for one. Any thread; a
    /// change being submitted this instant may be missed.
    bool isPreviewPassBusy();

    /// MemGuard trimmer: frees the Fattal/dehaze frames of every live
    /// coordinator that is not rendering right now.
    static void trimIdleCaches(int level);

    /// Smoothed duration of a recent interactive pass, in ms; 0 until one has
    /// run. The GUI sizes the slider debounce from this.
    unsigned int getInteractivePassMs() const
    {
        return lastInteractivePassMs.load(std::memory_order_relaxed);
    }

    ImProcCoordinator ();
    ~ImProcCoordinator () override;
    void assign     (ImageSource* imgsrc);

    void        getParams (procparams::ProcParams* dst, bool tweaked=false) override;

    void        startProcessing (int changeCode) override;
    void        setSmartMaskAnalysisWanted (bool wanted) override;
    void        requestSmartMaskAnalysis () override;
    std::vector<procparams::SpotEntry> detectDustSpots (int maxSpots) override;
    std::vector<procparams::SpotEntry> detectDustSpots(int maxSpots, double sensitivity);
    std::shared_future<std::vector<procparams::SpotEntry>> requestDustSpots(int maxSpots, double sensitivity) override;
    SmartRepairStatus getSmartRepairStatus() const override;
    void cancelSmartRepairs() override;
    void retrySmartRepairs() override;
    ProcParams* beginUpdateParams () override;
    void        endUpdateParams (ProcEvent change) override;  // must be called after beginUpdateParams, triggers update
    void        endUpdateParams (int changeFlags) override;
    void        setBackgroundPriority (bool background) override { backgroundPriority_ = background; }
    void        stopProcessing () override;
    void        signalStop () override;

    std::string *retistrsav;

    void setPreviewScale    (int scale) override
    {
        setScale(scale);
    }
    void setFullQualityTwin (std::shared_ptr<FullQualityTwin> twin) override;
    int  getPreviewScale    () override
    {
        return scale;
    }

    //void fullUpdatePreviewImage  ();

    int getFullWidth () override
    {
        return fullw;
    }
    int getFullHeight () override
    {
        return fullh;
    }

    int getPreviewWidth () override
    {
        return pW;
    }
    int getPreviewHeight () override
    {
        return pH;
    }

    DetailedCrop* createCrop  (::EditDataProvider *editDataProvider, bool isDetailWindow) override;

    void setTweakOperator (TweakOperator *tOperator) override;
    void unsetTweakOperator (TweakOperator *tOperator) override;
    bool getAutoWB   (double& temp, double& green, double equal, StandardObserver observer, double tempBias) override;
    void getCamWB    (double& temp, double& green, StandardObserver observer) override;
    void getSpotWB   (int x, int y, int rectSize, double& temp, double& green) override;
    void getSpotHSV  (int x, int y, int rectSize, float& h, float& s, float& v) override;
    bool getFilmNegativeSpot(int x, int y, int spotSize, FilmNegativeParams::RGB &refInput, FilmNegativeParams::RGB &refOutput) override;
    void getAutoCrop (double ratio, int &x, int &y, int &w, int &h) override;
    bool getHighQualComputed() override;
    void setHighQualComputed() override;
    void setMonitorProfile (const Glib::ustring& profile, RenderingIntent intent) override;
    void getMonitorProfile (Glib::ustring& profile, RenderingIntent& intent) const override;
    void setSoftProofing   (bool softProof, bool gamutCheck) override;
    void getSoftProofing   (bool &softProof, bool &gamutCheck) override;
    ProcEvent setSharpMask (bool sharpMask) override;
    bool updateTryLock () override
    {
        return updaterThreadStart.trylock();
    }
    void updateUnLock () override
    {
        updaterThreadStart.unlock();
    }

    procparams::ProcParams* tryBeginUpdateParams () override;

    void setLocallabMaskVisibility(bool previewDeltaE, bool showMaskOverlay, int locallColorMask, int locallColorMaskinv, int locallExpMask, int locallExpMaskinv, int locallSHMask, int locallSHMaskinv, int locallvibMask, int locallsoftMask, int locallblMask, int localltmMask, int locallretiMask, int locallsharMask, int localllcMask, int locallcbMask, int localllogMask, int locall_Mask, int locallcieMask) override
    {
        this->previewDeltaE = previewDeltaE;
        this->showMaskOverlay = showMaskOverlay;
        this->locallColorMask = locallColorMask;
        this->locallColorMaskinv = locallColorMaskinv;
        this->locallExpMask = locallExpMask;
        this->locallExpMaskinv = locallExpMaskinv;
        this->locallSHMask = locallSHMask;
        this->locallSHMaskinv = locallSHMaskinv;
        this->locallvibMask = locallvibMask;
        this->locallsoftMask = locallsoftMask;
        this->locallblMask = locallblMask;
        this->localltmMask = localltmMask;
        this->locallretiMask = locallretiMask;
        this->locallsharMask = locallsharMask;
        this->localllcMask = localllcMask;
        this->locallcbMask = locallcbMask;
        this->localllogMask = localllogMask;
        this->locall_Mask = locall_Mask;
        this->locallcieMask = locallcieMask;
    }

    void setProgressListener (ProgressListener* pl) override
    {
        plistener = pl;
    }
    void setPreviewImageListener    (PreviewImageListener* il) override
    {
        imageListener = il;
    }
    void setSizeListener     (SizeListener* il) override
    {
        sizeListeners.push_back(il);
    }
    void delSizeListener     (SizeListener* il) override
    {
        std::vector<SizeListener*>::iterator it = std::find(sizeListeners.begin(), sizeListeners.end(), il);

        if (it != sizeListeners.end()) {
            sizeListeners.erase(it);
        }
    }
    void setAutoExpListener  (AutoExpListener* ael) override
    {
        aeListener = ael;
    }
    void setHistogramListener (HistogramListener *h) override
    {
        HistogramListener* const old = hListener.exchange(h);
        if (old) {
            old->setObservable(nullptr);
        }
        if (h) {
            h->setObservable(this);
        }
    }
    void setAutoCamListener  (AutoCamListener* acl) override
    {
        acListener = acl;
    }
    void setAutoBlackListener  (AutoBlackListener* abl) override
    {
        ablListener = abl;
    }
    void setAutoBlackxListener  (AutoBlackxListener* ablx) override
    {
        ablxListener = ablx;
    }
    
    void setAutoBWListener   (AutoBWListener* abw) override
    {
        abwListener = abw;
    }
    void setAutoWBListener   (AutoWBListener* awb) override
    {
        awbListener = awb;
    }
    void setAutoColorTonListener   (AutoColorTonListener* bwct) override
    {
        actListener = bwct;
    }
    void setAutoprimListener   (AutoprimListener* pri) override
    {
        primListener = pri;
    }
    void setAutoChromaListener  (AutoChromaListener* adn) override
    {
        adnListener = adn;
    }
    void setCompgamutListener  (CompgamutListener* cop) override
    {
        acmaxListener = cop;
    }
    void setRetinexListener  (RetinexListener* adh) override
    {
        dehaListener = adh;
    }
    void setLocallabListener  (LocallabListener* lla) override
    {
        locallListener = lla;
    }
    void setWaveletListener  (WaveletListener* awa) override
    {
        awavListener = awa;
    }

    void setFrameCountListener  (FrameCountListener* fcl) override
    {
        frameCountListener = fcl;
    }

    void setFlatFieldAutoClipListener  (FlatFieldAutoClipListener* ffacl) override
    {
        flatFieldAutoClipListener = ffacl;
    }
    void setBayerAutoContrastListener  (AutoContrastListener* acl) override
    {
        bayerAutoContrastListener = acl;
    }

    void setXtransAutoContrastListener  (AutoContrastListener* acl) override
    {
        xtransAutoContrastListener = acl;
    }

    void setpdSharpenAutoRadiusListener  (AutoRadiusListener* acl) override
    {
        pdSharpenAutoRadiusListener = acl;
    }

    void setpdSharpenAutoContrastListener  (AutoContrastListener* acl) override
    {
        pdSharpenAutoContrastListener = acl;
    }

    void setImageTypeListener  (ImageTypeListener* itl) override
    {
        imageTypeListener = itl;
    }

    void setFilmNegListener  (FilmNegListener* fnl) override
    {
        filmNegListener = fnl;
    }

    void saveInputICCReference (const Glib::ustring& fname, bool apply_wb) override;
    std::unique_ptr<Imagefloat> createDemosaicedImage () override;
    void requestAIDenoise(const std::shared_ptr<AIDenoiseRequest>& request, bool allowRefine = true);

    InitialImage*  getInitialImage () override
    {
        return imgsrc;
    }

    cmsHTRANSFORM& getCustomTransformIn ()
    {
        return customTransformIn;
    }

    cmsHTRANSFORM& getCustomTransformOut ()
    {
        return customTransformOut;
    }

    struct DenoiseInfoStore {
        DenoiseInfoStore() : chM(0), max_r{}, max_b{}, ch_M{}, valid(false)  {}
        float chM;
        float max_r[9];
        float max_b[9];
        float ch_M[9];
        bool valid;

    } denoiseInfoStore;

    void requestUpdateHistogram() override;
    void requestUpdateHistogramRaw() override;
    void requestUpdateVectorscopeHC() override;
    void requestUpdateVectorscopeHS() override;
    void requestUpdateWaveform() override;
};

/// ImProcCoordinator::isPreviewPassBusy() for callers that only hold the
/// interface; false for anything that is not a coordinator.
bool isPreviewPassBusy(StagedImageProcessor* processor);

}
