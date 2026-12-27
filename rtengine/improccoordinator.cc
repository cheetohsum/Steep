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
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "filmlaboptics.h"
#include "improccoordinator.h"
#include "rawimagesource.h"
#include "rawpipeline.h"
#include "editpacing.h"
#include "maskframe.h"
#include "aidenoise.h"
#include "fullqualitytwin.h"

#include "array2D.h"
#include "boxblur.h"
#include "cieimage.h"
#include "color.h"
#include "colortemp.h"
#include "curves.h"
#include "dcp.h"
#include "edittrace.h"
#include "guidedfilter.h"
#include "iccstore.h"
#include "image8.h"
#include "imagefloat.h"
#include "improcfun.h"
#include "metadata.h"
#include "labimage.h"
#include "localpreview.h"
#include "lcp.h"
#include "procparams.h"
#include "previewquality.h"
#include "tweakoperator.h"
#include "refreshmap.h"
#include "previewrefresh.h"
#include "utils.h"
#include "rt_algo.h"
#include "rtgui/labgrid.h"

#include "rtgui/options.h"

#ifdef _OPENMP
#include <omp.h>
#endif

#include "aiidlereaper.h"
#include "memguard.h"
#include "stdimagesource.h"
// Always built: lens blur reads scene depth with or without AI masking.
#include "partnerdepthstore.h"
#ifdef RT_AI_MASKING
#include "aisegmentation.h"
#include "aimaskcache.h"
#include "aimaskinput.h"
#endif

namespace
{

constexpr int VECTORSCOPE_SIZE = 128;

class PreviewProcessingExecutor final
{
public:
    struct TaskHandle {
        std::shared_future<void> completion;
        std::function<void()> cancel;
    };

    static PreviewProcessingExecutor& instance()
    {
        // Process-lifetime service: avoiding shutdown-order dependencies is
        // important because editor processors can be released very late.
        static PreviewProcessingExecutor* executor = new PreviewProcessingExecutor();
        return *executor;
    }

    // `owner` (the coordinator) keeps a coordinator's own tasks strictly one
    // at a time: a crop's fullUpdate reads its coordinator's params, image
    // functions and Fattal cache without the processing lock, which only the
    // old single worker made safe. Tasks of different coordinators (the
    // after and before panes) may now run side by side.
    TaskHandle enqueue(std::function<void()> work, const char* label = "task",
                       const void* owner = nullptr, bool background = false, bool afterOwner = false)
    {
        auto task = std::make_shared<TaskState>(std::move(work), label);
        task->owner = owner;
        task->background = background;
        auto result = task->completion.get_future().share();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            // The visible image wins over stale work from images the user has
            // already left. Remove canceled requests here so a continuous
            // editing session cannot retain an unbounded stale tail.
            for (auto it = tasks_.begin(); it != tasks_.end();) {
                if ((*it)->isCanceled()) {
                    it = tasks_.erase(it);
                } else {
                    ++it;
                }
            }
            // Source snapshots must follow any queued changes for the
            // same photo. Preserve newest-first scheduling otherwise.
            auto position = tasks_.begin();
            if (afterOwner && owner) {
                position = std::find_if(tasks_.rbegin(), tasks_.rend(), [owner](const auto& queued) {
                    return queued->owner == owner;
                }).base();
            }
            tasks_.insert(position, task);
        }
        ready_.notify_one();
        return {result, [task]() { task->cancel(); }};
    }

private:
    struct TaskState {
        TaskState(std::function<void()> work_, const char* label_)
            : work(std::move(work_)),
              label(label_),
              enqueuedUs(rtengine::edittrace::enabled() ? rtengine::edittrace::nowUs() : -1)
        {
        }

        void run()
        {
            if (claimed.exchange(true, std::memory_order_acq_rel)) {
                return;
            }

            if (enqueuedUs >= 0) {
                // A non-trivial wait here means the single shared worker was
                // busy with another coordinator's pass (before-pane, crop
                // fullUpdate) while this edit sat in the queue.
                rtengine::edittrace::logf("executorRun label=%s queueWait=%.1fms",
                                          label, (rtengine::edittrace::nowUs() - enqueuedUs) / 1000.0);
            }

            try {
                work();
                completion.set_value();
            } catch (...) {
                completion.set_exception(std::current_exception());
            }
        }

        void cancel()
        {
            if (!claimed.exchange(true, std::memory_order_acq_rel)) {
                // Release captures immediately. A canceled image-switch task
                // can otherwise retain a processor until another task happens
                // to enter the executor and prune the queue.
                work = {};
                completion.set_value();
            }
        }

        bool isCanceled() const
        {
            return claimed.load(std::memory_order_acquire);
        }

        std::function<void()> work;
        const char* label;
        long long enqueuedUs;
        std::promise<void> completion;
        std::atomic<bool> claimed{false};
        const void* owner = nullptr;
        bool background = false;
    };

    // Two workers: enough for the before pane to render beside the after
    // pane. Process lifetime, like the single worker before them.
    PreviewProcessingExecutor()
        : worker_([this]() { run(); }),
          secondWorker_([this]() { run(); })
    {
    }

    // Caller holds mutex_. The newest task whose coordinator is idle.
    std::deque<std::shared_ptr<TaskState>>::iterator nextRunnableLocked()
    {
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            if (!(*it)->owner || !runningOwners_.count((*it)->owner)) {
                return it;
            }
        }
        return tasks_.end();
    }

    void run()
    {
#ifdef _OPENMP
        // OpenMP's setting is local to this executor thread and its child
        // teams. Batch export and RAW-loading workers keep their own limits.
        const int available = omp_get_max_threads();
        // The starting width; every pass picks its own (updatePreviewImage).
        // The width a crop fullUpdate (which sets none of its own) ran at
        // when it shared one worker with the edit passes: theirs.
        const int defaultWidth = rtengine::interactiveThreadCount(omp_get_num_procs(), false);
        omp_set_num_threads(rtengine::previewThreadCount(available));
        rtengine::edittrace::logf("previewWorker threads=%d available=%d",
                                  omp_get_max_threads(), available);
#endif
        while (true) {
            std::shared_ptr<TaskState> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this]() { return nextRunnableLocked() != tasks_.end(); });
                const auto it = nextRunnableLocked();
                task = std::move(*it);
                tasks_.erase(it);
                if (task->owner) {
                    runningOwners_.insert(task->owner);
                }
            }
#ifdef _OPENMP
            // Every task starts from the worker's width (a crop fullUpdate
            // sets none of its own and would inherit the last task's); the
            // before pane only gets a narrow team -- it should not compete
            // with the photo being edited.
            omp_set_num_threads(task->background ? std::min(2, defaultWidth) : defaultWidth);
#endif
            task->run();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (task->owner) {
                    runningOwners_.erase(task->owner);
                }
            }
            ready_.notify_all();   // that owner's next task may run now
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::shared_ptr<TaskState>> tasks_;
    std::unordered_set<const void*> runningOwners_;
    std::thread worker_;
    std::thread secondWorker_;
};

}

namespace rtengine
{

#ifdef RT_AI_MASKING
/// STEEP_AIMASK_SYNC=1 runs AI mask analysis inside the pass again, holding
/// the pipeline lock for its seconds (the A/B reference for requestAIMasks).
static bool aiMasksInPass()
{
    static const bool value = []() {
        const char* const env = std::getenv("STEEP_AIMASK_SYNC");
        return env != nullptr && env[0] != 0 && env[0] != '0';
    }();

    return value;
}
#endif

/// STEEP_NO_TRANSFORM_CACHE=1 restores the unconditional geometric transform.
static bool neverCacheTransform()
{
    static const bool value = []() {
        const char* const env = std::getenv("STEEP_NO_TRANSFORM_CACHE");
        return env != nullptr && env[0] != 0 && env[0] != '0';
    }();

    return value;
}

bool isPreviewPassBusy(StagedImageProcessor* processor)
{
    auto* const coordinator = dynamic_cast<ImProcCoordinator*>(processor);
    return coordinator && coordinator->isPreviewPassBusy();
}

namespace
{

// Live coordinators, for the memory trimmer. Never destroyed: coordinators
// are torn down from static destructors too.
struct CoordinatorRegistry {
    std::mutex mutex;
    std::vector<ImProcCoordinator*> live;
};

CoordinatorRegistry& coordinatorRegistry()
{
    static CoordinatorRegistry* const registry = []() {
        MemGuard::registerTrimmer("fattal-cache", &ImProcCoordinator::trimIdleCaches);
        return new CoordinatorRegistry();
    }();
    return *registry;
}

}

unsigned long long getSettledPreviewSerial(const StagedImageProcessor* processor)
{
    const auto* coordinator = dynamic_cast<const ImProcCoordinator*>(processor);
    return coordinator ? coordinator->getHighDetailPreviewSerial() : 0;
}

bool isPreviewShowingMask(const StagedImageProcessor* processor)
{
    const auto* coordinator = dynamic_cast<const ImProcCoordinator*>(processor);
    return coordinator && coordinator->isShowingMaskView();
}

bool endSpotSelection(StagedImageProcessor* processor)
{
    const bool render = isPreviewShowingMask(processor);
    processor->endUpdateParams(render ? TONE : M_VOID);
    return render;
}

int rawStageThreadCount(int available)
{
    static const int forced = []() {
        const char* const env = std::getenv("STEEP_RAW_THREADS");
        return env ? std::atoi(env) : 0;
    }();

    if (forced > 0) {
        return forced;
    }

    return available <= 4 ? std::max(1, available) : std::max(4, available - available / 4);
}

RawStageThreads::RawStageThreads(bool widen)
{
#ifdef _OPENMP
    if (widen) {
        const int target = rawStageThreadCount(omp_get_num_procs());

        if (target > omp_get_max_threads()) {
            saved_ = omp_get_max_threads();
            omp_set_num_threads(target);
        }
    }
#else
    (void)widen;
#endif
}

RawStageThreads::~RawStageThreads()
{
#ifdef _OPENMP
    if (saved_ > 0) {
        omp_set_num_threads(saved_);
    }
#endif
}

unsigned int getInteractivePassMs(const StagedImageProcessor* processor)
{
    const auto* coordinator = dynamic_cast<const ImProcCoordinator*>(processor);
    return coordinator ? coordinator->getInteractivePassMs() : 0;
}

// Only one checkpoint per overview. Keep the listener statistics with the
// pixels so replay begins in the same state as a full spot walk.
struct ImProcCoordinator::OverviewPrefix {
    std::unique_ptr<LabImage> pixels;
    procparams::ProcParams key;
    int fullW, fullH, skip, count;
    std::uint64_t generation, source;
    std::vector<float> refs, hue, chroma, luminance, fab;
    std::vector<LocallabListener::locallabRetiMinMax> locallretiminmax;
    std::vector<LocallabListener::locallabcieLC> locallcielc;
    std::vector<LocallabListener::locallabshGHSbw> locallshgshbw;
    std::vector<LocallabListener::locallabshGHSbw2> locallshgshbw2;
    std::vector<LocallabListener::locallabsetLC> locallsetlc;
    std::vector<LocallabListener::locallabcieSIG> locallciesig;
    std::vector<LocallabListener::locallabshMICHbw> locallshmichbw;
};

ImProcCoordinator::ImProcCoordinator() :
    orig_prev(nullptr),
    oprevi(nullptr),
    spotprev(nullptr),
    oprevl(nullptr),
    nprevl(nullptr),
    filmLabTap(nullptr),
    fattal_11_dcrop_cache(nullptr),
    previmg(nullptr),
    workimg(nullptr),
    ncie(nullptr),
    imgsrc(nullptr),
    lastAwbEqual(0.),
    lastAwbTempBias(0.0),
    lastAwbauto(""),
    monitorIntent(RI_RELATIVE),
    softProof(false),
    gamutCheck(false),
    sharpMask(false),
    sharpMaskChanged(false),
    scale(10),
    highDetailPreprocessComputed(false),
    highDetailRawComputed(false),
    allocated(false),
    bwAutoR(-9000.f),
    bwAutoG(-9000.f),
    bwAutoB(-9000.f),
    CAMMean(NAN),
    hltonecurve(65536),
    shtonecurve(65536),
    tonecurve(65536, 0),  //,1);
    lumacurve(32770, 0),  // lumacurve[32768] and lumacurve[32769] will be set to 32768 and 32769 later to allow linear interpolation
    chroma_acurve(65536, 0),
    chroma_bcurve(65536, 0),
    satcurve(65536, 0),
    lhskcurve(65536, 0),
    clcurve(65536, 0),
    conversionBuffer(1, 1),
    wavclCurve(65536, 0),
    clToningcurve(65536, 0),
    cl2Toningcurve(65536, 0),
    Noisecurve(65536, 0),
    NoiseCCcurve(65536, 0),
    vhist16(65536), vhist16bw(65536),
    lhist16CAM(65536),
    lhist16CCAM(65536),
    lhist16RETI(),
    lhist16LClad(65536),
    histRed(256),
    histGreen(256),
    histBlue(256),
    histLuma(256),
    histToneCurve(256),
    histToneCurveBW(256),
    histLCurve(256),
    histCCurve(256),
    histLLCurve(256),

    histLCAM(256),
    histCCAM(256),
    histClad(256),
    bcabhist(256),
    histChroma(256),

    histLRETI(256),

    hist_lrgb_dirty(false),

    vectorscopeScale(0),
    vectorscope_hc_dirty(false),
    vectorscope_hs_dirty(false),
    vectorscope_hc(VECTORSCOPE_SIZE, VECTORSCOPE_SIZE),
    vectorscope_hs(VECTORSCOPE_SIZE, VECTORSCOPE_SIZE),
    waveformScale(0),
    waveform_dirty(false),
    waveformRed(0, 0),
    waveformGreen(0, 0),
    waveformBlue(0, 0),
    waveformLuma(0, 0),

    CAMBrightCurveJ(), CAMBrightCurveQ(),

    rCurve(),
    gCurve(),
    bCurve(),
    ctColorCurve(),
    rcurvehist(256), rcurvehistCropped(256), rbeforehist(256),
    gcurvehist(256), gcurvehistCropped(256), gbeforehist(256),
    bcurvehist(256), bcurvehistCropped(256), bbeforehist(256),
    fw(0), fh(0), tr(0),
    fullw(1), fullh(1),
    pW(-1), pH(-1),
    plistener(nullptr),
    imageListener(nullptr),
    aeListener(nullptr),
    acListener(nullptr),
    ablListener(nullptr),
    abwListener(nullptr),
    awbListener(nullptr),
    flatFieldAutoClipListener(nullptr),
    bayerAutoContrastListener(nullptr),
    xtransAutoContrastListener(nullptr),
    pdSharpenAutoContrastListener(nullptr),
    pdSharpenAutoRadiusListener(nullptr),
    frameCountListener(nullptr),
    imageTypeListener(nullptr),
    filmNegListener(nullptr),
    actListener(nullptr),
    primListener(nullptr),
    adnListener(nullptr),
    awavListener(nullptr),
    dehaListener(nullptr),
    acmaxListener(nullptr),
    hListener(nullptr),
    resultValid(false),
    params(new procparams::ProcParams),
    tweakOperator(nullptr),
    lastOutputProfile("BADFOOD"),
    lastOutputIntent(RI__COUNT),
    lastOutputBPC(false),
    changeSinceLast(0),
    updaterRunning(false),
    nextParams(new procparams::ProcParams),
    destroying(false),
    utili(false),
    autili(false),
    butili(false),
    ccutili(false),
    cclutili(false),
    clcutili(false),
    opautili(false),
    wavcontlutili(false),
    colourToningSatLimit(0.f),
    colourToningSatLimitOpacity(0.f),
    highQualityComputed(false),
    highDetailPreviewSerial(0),
    customTransformIn(nullptr),
    customTransformOut(nullptr),
    ipf(params.get(), true),

    // Locallab
    locallListener(nullptr),
    lllocalcurve(65536, LUT_CLIP_OFF),
    cllocalcurve(65536, LUT_CLIP_OFF),
    lclocalcurve(65536, LUT_CLIP_OFF),
    cclocalcurve(65536, LUT_CLIP_OFF),
    rgblocalcurve(65536, LUT_CLIP_OFF),
    exlocalcurve(65536, LUT_CLIP_OFF),
    hltonecurveloc(65536, LUT_CLIP_OFF), //32768
    shtonecurveloc(65536, LUT_CLIP_OFF),
    tonecurveloc(65536, LUT_CLIP_OFF),
    lightCurveloc(32770, LUT_CLIP_OFF),
    lmasklocalcurve(65536, LUT_CLIP_OFF),
    lmaskexplocalcurve(65536, LUT_CLIP_OFF),
    lmaskSHlocalcurve(65536, LUT_CLIP_OFF),
    ghslocalcurve(65536, LUT_CLIP_OFF),
    lmaskviblocalcurve(65536, LUT_CLIP_OFF),
    lmasktmlocalcurve(65536, LUT_CLIP_OFF),
    lmaskretilocalcurve(65536, LUT_CLIP_OFF),
    lmaskcblocalcurve(65536, LUT_CLIP_OFF),
    lmaskbllocalcurve(65536, LUT_CLIP_OFF),
    lmasklclocalcurve(65536, LUT_CLIP_OFF),
    lmaskloglocalcurve(65536, LUT_CLIP_OFF),
    lmasklocal_curve(65536, LUT_CLIP_OFF),
    lmaskcielocalcurve(65536, LUT_CLIP_OFF),
    cielocalcurve(65536, LUT_CLIP_OFF),
    cielocalcurve2(65536, LUT_CLIP_OFF),
    jzlocalcurve(65536, LUT_CLIP_OFF),
    czlocalcurve(65536, LUT_CLIP_OFF),
    czjzlocalcurve(65536, LUT_CLIP_OFF),
    lastspotdup(false),
    previewDeltaE(false),
    showMaskOverlay(false),
    locallColorMask(0),
    locallColorMaskinv(0),
    locallExpMask(0),
    locallExpMaskinv(0),
    locallSHMask(0),
    locallSHMaskinv(0),
    locallvibMask(0),
    localllcMask(0),
    locallcbMask(0),
    locallretiMask(0),
    locallsoftMask(0),
    localltmMask(0),
    locallblMask(0),
    locallsharMask(0),
    localllogMask(0),
    locall_Mask(0),
    locallcieMask(0),
    retistrsav(nullptr)
{
    MemGuard::objectCreated(MemGuard::Coordinators);
    CoordinatorRegistry& registry = coordinatorRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.live.push_back(this);
}

ImProcCoordinator::~ImProcCoordinator()
{

    destroying = true;
    {
        // Before anything is freed: a trim in progress finishes first, and
        // no later one finds this coordinator.
        CoordinatorRegistry& registry = coordinatorRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        registry.live.erase(std::remove(registry.live.begin(), registry.live.end(), this), registry.live.end());
    }
    MemGuard::objectDestroyed(MemGuard::Coordinators);
#ifdef RT_AI_MASKING
    // Before anything else: a mask analysis finishing now would start a pass.
    cancelAIMaskRequests(this);
    cancelSceneDepthRequests(this);
#endif
    {
        std::lock_guard<std::mutex> lock(fullQualityTwinMutex);
        if (fullQualityTwin) {
            fullQualityTwin->abandon();
            fullQualityTwin.reset();
        }
    }
    cancelProcessingTasks(true);

    mProcessing.lock();
    mProcessing.unlock();
    freeAll();

    dropFattalCache();

    std::vector<Crop*> toDel = crops;

    for (size_t i = 0; i < toDel.size(); i++) {
        delete toDel[i];
    }

    imgsrc->decreaseRef();

    if (customTransformIn) {
        cmsDeleteTransform(customTransformIn);
        customTransformIn = nullptr;
    }

    if (customTransformOut) {
        cmsDeleteTransform(customTransformOut);
        customTransformOut = nullptr;
    }

}

void ImProcCoordinator::convertPreviewInput(Imagefloat* image, PreviewColorCache& cache)
{
    if (params->dehaze.enabled || params->fattal.enabled) {
        if (auto* source = dynamic_cast<StdImageSource*>(imgsrc)) {
            source->convertPreviewColorSpace(image, params->icm, cache);
            return;
        }
    }
    cache.clear();
    imgsrc->convertColorSpace(image, params->icm, currWB);
}

void ImProcCoordinator::dropFattalCache()
{
    delete fattal_11_dcrop_cache;
    fattal_11_dcrop_cache = nullptr;
    fattalCacheSkip = -1;
    delete fattalCachePrev;
    fattalCachePrev = nullptr;
    fattalCachePrevSkip = -1;
}

void ImProcCoordinator::trimIdleCaches(int)
{
    CoordinatorRegistry& registry = coordinatorRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);

    // An AI Denoise result for a photo no editor has open is only kept in
    // case that photo comes back. The open photos keep theirs: without it
    // their preview would change.
    std::vector<Glib::ustring> openPhotos;
    for (const ImProcCoordinator* const coordinator : registry.live) {
        if (coordinator->imgsrc) {
            openPhotos.push_back(coordinator->imgsrc->getFileName());
        }
    }
    AIDenoiseManager::getInstance().clearCacheUnless(openPhotos);

    for (ImProcCoordinator* const coordinator : registry.live) {
        // The frames are read by a preview pass (mProcessing) and by a
        // detail crop's own render (cropRenderMutex). Whoever is busy keeps
        // its cache; it costs seconds to rebuild and is in use.
        if (coordinator->destroying || !coordinator->mProcessing.trylock()) {
            continue;
        }
        if (coordinator->cropRenderMutex.trylock()) {
            coordinator->dropFattalCache();
            coordinator->overviewConversion_.clear();
            coordinator->cropConversion_.clear();
            coordinator->cropRenderMutex.unlock();
        }
        coordinator->mProcessing.unlock();
    }
}

bool ImProcCoordinator::isPreviewPassBusy()
{
    if (updaterRunning) {
        return true;
    }
    if (!paramsUpdateMutex.trylock()) {
        // Somebody is submitting a change right now.
        return true;
    }
    const bool pending = (changeSinceLast & ~M_VOID) != 0;
    paramsUpdateMutex.unlock();
    return pending;
}

bool ImProcCoordinator::standDownForNewerChange(int resumeTodo, int ignoreMask)
{
    // Best effort, like hasPendingChange(): a miss only means the pass runs on.
    if (!paramsUpdateMutex.trylock()) {
        return false;
    }

    const bool newer = (changeSinceLast & ~(M_VOID | ignoreMask)) != 0;

    if (newer) {
        changeSinceLast = mergePreviewRefresh(changeSinceLast, resumeTodo);
        resumeAbandonedPass_ = true;

        // The edits this pass had claimed are still unrendered.
        if (currentEditSerialFirst_ != 0) {
            pendingEditSerialFirst_ = currentEditSerialFirst_;
            if (pendingEditSerialLast_ == 0) {
                pendingEditSerialLast_ = currentEditSerialLast_;
            }
        }
    }

    paramsUpdateMutex.unlock();
    return newer;
}

void ImProcCoordinator::assign(ImageSource* imgsrc)
{
    overviewConversion_.clear();
    cropConversion_.clear();
    rawHistogramReader_ = {};
    std::atomic_store(&rawHistogram_, std::shared_ptr<const RawHistogram>{});
    this->imgsrc = imgsrc;
}

void ImProcCoordinator::getParams(procparams::ProcParams* dst, bool tweaked)
{
    if (!tweaked && paramsBackup.operator bool()) {
        *dst = *paramsBackup;
    } else {
        *dst = *params;
    }
}

void ImProcCoordinator::backupParams()
{
    if (!params) {
        return;
    }

    if (!paramsBackup) {
        paramsBackup.reset(new ProcParams());
    }

    *paramsBackup = *params;
}

void ImProcCoordinator::restoreParams()
{
    if (!paramsBackup || !params) {
        return;
    }

    *params = *paramsBackup;
}

DetailedCrop* ImProcCoordinator::createCrop(::EditDataProvider *editDataProvider, bool isDetailWindow)
{

    return new Crop(this, editDataProvider, isDetailWindow);
}


// todo: bitmask containing desired actions, taken from changesSinceLast
void ImProcCoordinator::updatePreviewImage(int todo, bool panningRelatedChange, bool filmOnly)
{
    // High-quality requests must reach the visible crop even in Sidecar
    // preview mode, where a bare M_HIGHQUAL otherwise skips processing.
    if (todo & M_HIGHQUAL) {
        todo |= M_MONITOR;
    }
    // A repair must start from source pixels, never the previous composite.
    // M_LINDENOISE and M_HDR already rebuild the working image from source
    // (and repair it there), so only a bare M_SPOT needs the promotion; adding
    // M_INIT on top of them would just re-run retinex on every edit.
    if ((todo & M_SPOT) && !(todo & (M_INIT | M_LINDENOISE | M_HDR))) {
        todo |= M_INIT;
    }
    using PreviewClock = std::chrono::steady_clock;
    const bool tracePipeline = std::getenv("STEEP_PIPELINE_TRACE") != nullptr || edittrace::enabled();
    const auto traceStart = PreviewClock::now();
    auto traceLast = traceStart;
    const unsigned long long traceSerial = currentEditSerialFirst_;
    auto traceStage = [&](const char* stage) {
        if (!tracePipeline) {
            return;
        }

        const auto now = PreviewClock::now();
        const auto delta = std::chrono::duration_cast<std::chrono::microseconds>(now - traceLast).count();
        const auto total = std::chrono::duration_cast<std::chrono::microseconds>(now - traceStart).count();
        std::printf("[previewPipeline] stage=%s delta=%.1fms total=%.1fms todo=0x%x serial=%llu file=%s\n",
                    stage,
                    delta / 1000.0,
                    total / 1000.0,
                    todo,
                    traceSerial,
                    imgsrc ? imgsrc->getFileName().c_str() : "");
        std::fflush(stdout);
        traceLast = now;
    };

    // TODO Locallab printf
    MyMutex::MyLock processingLock(mProcessing);
    traceStage("processing-lock");

#ifdef _OPENMP
    {
        // Wider for ordinary passes, narrow when local adjustments run (see
        // interactiveThreadCount). STEEP_PREVIEW_THREADS=<n> forces a width,
        // for tuning; 4 is the previous behaviour.
        static const int forcedThreads = []() {
            const char* const env = std::getenv("STEEP_PREVIEW_THREADS");
            return env ? std::atoi(env) : 0;
        }();
        const bool localAdjustments = params->locallab.enabled && !params->locallab.spots.empty();
        int width = forcedThreads > 0
            ? forcedThreads
            : interactiveThreadCount(omp_get_num_procs(), localAdjustments);
        if (backgroundPriority_) {
            width = std::min(width, 2);   // the before pane: leftover CPU only
        }

        if (width != omp_get_max_threads()) {
            omp_set_num_threads(width);
        }
    }
#endif

    // A pass that has already run for a while and has a newer snapshot
    // waiting behind it may stand down at a stage boundary instead of
    // finishing a frame nobody will see. Deliberately narrow:
    //  - never the first frame of a photo (!resultValid), a settled
    //    refinement (M_HIGHQUAL) or a pass carrying a smart repair;
    //  - never a quick pass: a slider drag wants every frame it can get;
    //  - never twice in a row, so a stream of edits cannot starve the screen;
    //  - inside the pipeline (previewComplete == false) never a pass that
    //    preprocesses or demosaics, and everything it was asked to do --
    //    including the bits added on the way (M_INIT after a demosaic,
    //    TRANSFORM for a crop) -- goes back into the pending change, so the
    //    next pass redoes every stage this one touched, from the top;
    //  - once the preview image is complete only the detail crops and the
    //    publication are left: the crops are told what they missed and the
    //    next pass, which is made to publish, brings them up to date.
    constexpr int kStandDownAfterMs = 300;
    const bool mayStandDown = !abandonedLastPass_;
    abandonedLastPass_ = false;
    const auto standDown = [&](const char* where, bool previewComplete) -> bool {
        if (!mayStandDown || !resultValid || destroying || (todo & M_HIGHQUAL) || smartRepairPass_
                || (!previewComplete && (todo & (M_PREPROC | M_RAW)))
                || PreviewClock::now() - traceStart < std::chrono::milliseconds(kStandDownAfterMs)) {
            return false;
        }
        if (!standDownForNewerChange(previewComplete ? 0 : todo, previewComplete ? (M_CROP | M_MINUPDATE) : 0)) {
            return false;
        }
        abandonedLastPass_ = true;
        if (!previewComplete) {
            // As at the end of a pass: it aliases buffers that outlive it.
            oprevi = nullptr;
        }
        traceStage(where);
        return true;
    };

    const auto prevdemo = App::get().options().prevdemo;
    const bool progressiveInitialPreview =
        prevdemo == PD_Sidecar
        && !resultValid
        && (todo & ALL) == ALL
        && !(todo & M_HIGHQUAL);
    // Interactive edits use the fast preview demosaic even when the user's
    // settled-preview preference is Sidecar. EditorPanel coalesces a single
    // explicit M_HIGHQUAL refinement after the edit stream goes quiet, so
    // sliders stay responsive without changing the final rendered quality.
    bool highDetailNeeded = !progressiveInitialPreview && (todo & M_HIGHQUAL);

    //    printf("metwb=%s \n", params->wb.method.c_str());

    // Check if any detail crops need high detail. If not, take a fast path short cut
    if (!highDetailNeeded) {
        for (size_t i = 0; i < crops.size(); i++) {
            if (crops[i]->get_skip() == 1) {   // skip=1 -> full  resolution
                highDetailNeeded = true;
                break;
            }
        }
    }

    // The overview can run a provisional grade during a fit-zoom drag.
    // Rebuild from oprevl on release, even for a monitor-only refinement.
    const bool overviewReplay = filmOverviewDegraded_ && (todo & (M_HIGHQUAL | M_MONITOR))
        && !(todo & (ALL | M_EFFECTS));
    if (overviewReplay) {
        todo |= LUMINANCECURVE;
    }

    bool fullRaw = highDetailNeeded;
#ifdef RT_AI_MASKING
    // A class map outlives the pass that produced it. Never seed a new
    // analysis with the temporary fast demosaic. Promote only the source
    // stages, so this does not report a settled frame to the watchdog.
    if (!fullRaw && imgsrc->isRAW() && (!highDetailRawComputed || (todo & (M_PREPROC | M_RAW)))
            && getAISegmentationEngine().isInitialized()) {
        const bool active = params->locallab.enabled &&
            std::any_of(params->locallab.spots.begin(), params->locallab.spots.end(),
                        [](const LocallabParams::LocallabSpot& s) { return s.useAIMask; });
        const bool requested = smartMaskAnalysisForced_.load(std::memory_order_relaxed)
            || (resultValid && smartMaskAnalysisWanted_.load(std::memory_order_relaxed)
                && settings->smartMaskAutoAnalyze);
        const bool depthLens = ImProcFunctions::lensBlurSceneNeedsDepth(params->lensBlur);
        bool needInput = depthLens;
        if (!needInput && (active || requested)) {
            const auto key = aiMaskGeometryKey(*params);
            const auto imageId = imgsrc->getFileName().raw();
            auto& cache = AIMaskCache::getInstance();
            // A revisit can use the archived guide and maps even before
            // demosaic. Defer the probe if frame choice or a custom RAW
            // border could change the dimensions during source preparation.
            const bool stableFrame = imgsrc->getFrameCount() <= 1
                && (imgsrc->getSensorType() != ST_BAYER || params->raw.bayersensor.border == 4)
                && (imgsrc->getSensorType() != ST_FUJI_XTRANS || params->raw.xtranssensor.border == 7);
            const bool haveMasks = cache.hasCachedMasks(imageId, key)
                || (stableFrame && restoreArchivedAIMasks(imgsrc, *params, key));
            needInput = !haveMasks || (active && aiMasksNeedDepth(*params) && !cache.hasDepthClasses(imageId, key));
        }
        if (needInput) {
            fullRaw = true;
            if (!highDetailRawComputed) {
                todo |= DEMOSAIC;
            }
            traceStage("full-raw-for-mask");
        }
    }
#endif

    // The first render and source preparation do not predict drag latency.
    const bool measureEdit = resultValid && !highDetailNeeded && !smartRepairPass_
        && !(todo & (M_HIGHQUAL | M_PREPROC | M_RAW | M_INIT));

    // Creative edits need the same full overview replay on release.
    // Deliver the visible crop first and owe the navigator a complete Lab
    // pass at release. Never suppress merged work, repairs or the first frame.
    const bool expensiveEffects = params->filmPresets.enabled || (params->grain.enabled && params->grain.strength > 0);
    const bool toneOrLab = todo == TONE || todo == LUMINANCECURVE;
    const bool canDefer = (toneOrLab || todo == EFFECTS) && expensiveEffects && resultValid
        // CIECAM derives shared adaptation curves from the finished overview.
        && !params->colorappearance.enabled && !smartRepairPass_ && !highDetailNeeded
        && !isShowingMaskView() && !tweakOperator
        && !std::getenv("STEEP_LIVE_SIZE_OVERVIEW")
        && std::any_of(crops.begin(), crops.end(), [](Crop* c) { return c->hasListener(); });
    const bool deferFilmOverview = canDefer && todo == EFFECTS
        && (filmOnly || params->grain.enabled || params->lightEffects.enabled || params->softlight.enabled);
    // A tone edit still needs overview metering, RGB curves and Lab LUTs.
    // Keep the last complete navigator image until release. Do not feed
    // incomplete pixels to the histogram or overwrite the last Lab result.
    const bool deferToneTail = canDefer && toneOrLab && panningRelatedChange;
    if (deferFilmOverview || deferToneTail) {
        filmOverviewDegraded_ = true;
        traceStage("defer-film-overview");
    }
    const bool updateOverview = !deferFilmOverview && (((todo & ALL) == ALL) || (todo & M_MONITOR)
        || panningRelatedChange || (highDetailNeeded && prevdemo != PD_Sidecar));
#ifdef RT_AI_MASKING
    const auto requestLensDepth = [&]() {
        if (ImProcFunctions::lensBlurSceneNeedsDepth(params->lensBlur)) {
            requestSceneDepth(imgsrc, *params, currWB, true, this, [this](bool provisional) {
                if (provisional) {
                    startProcessing(RGBCURVE);
                    return;
                }
                // The map can arrive after the editor's last settle timer.
                // Refresh both views at full quality in that case.
                startProcessing(RGBCURVE | M_HIGHQUAL | M_MONITOR);
            });
        }
    };
#endif

    if (updateOverview) {
        bwAutoR = bwAutoG = bwAutoB = -9000.f;

        if (todo == CROP && ipf.needsPCVignetting()) {
            todo |= TRANSFORM;    // Change about Crop does affect TRANSFORM
        }

        // Invalidate upstream changes before modifying the RAW source.
        // M_INIT alone also covers downstream edits such as spot repairs.
        if (denoiseSource_ && !denoiseSource_->matches(currWB, *params)) {
            denoiseSource_.reset();
        }
        RAWParams rp = params->raw;
        ColorManagementParams cmp = params->icm;
        LCurveParams  lcur = params->labCurve;
        bool spotsDone = false;

        // A source prepared at full quality before this editor got it (a
        // preloaded neighbour, or the background twin of this photo) skips
        // both the fast demosaic now and the full one the settled pass would
        // run. It is only taken when its inputs equal params->raw & co.
        float precomputedRedDeha = 0.f;
        float precomputedGreenDeha = 0.f;
        float precomputedBlueDeha = 0.f;
        double precomputedContrast = 0.0;
        // The twin of this photo, if one is being prepared: adopt its
        // demosaic now, in the pass that would otherwise compute one.
        if (fullRaw && !highDetailRawComputed && imgsrc->isRAW()) {
            std::shared_ptr<FullQualityTwin> twin;
            {
                std::lock_guard<std::mutex> lock(fullQualityTwinMutex);
                twin = std::move(fullQualityTwin);
            }
            if (twin) {
                // Bounded: the twin is only waited for once it is already
                // demosaicing, i.e. closer to done than this pass would be.
                InitialImage* const twinImage = twin->take(3000);
                const bool adopted = twinImage && twinImage->getImageSource()
                    && imgsrc->adoptFullQualityFrom(*twinImage->getImageSource());
                if (twinImage) {
                    // It now holds this source's old fast-demosaic buffers.
                    // A few GUI-thread readers (auto WB, raw values under the
                    // cursor) touch the source without mProcessing, so free
                    // them a little later rather than the instant they swap.
                    std::thread([twinImage]() {
                        std::this_thread::sleep_for(std::chrono::seconds(2));
                        twinImage->decreaseRef();
                    }).detach();
                }
                traceStage(adopted ? "twin-adopted" : "twin-missed");
            }
        }

        const bool usePrecomputed =
            ((todo & (M_PREPROC | M_RAW)) || (fullRaw && !highDetailRawComputed))
            && imgsrc->hasPrecomputedFullQuality()
            && imgsrc->takePrecomputedFullQuality(*params, precomputedRedDeha, precomputedGreenDeha, precomputedBlueDeha, precomputedContrast);
        if (usePrecomputed) {
            fullRaw = true;
            highDetailNeeded = true;
            traceStage("precomputed-full-quality");
        }

        if (!fullRaw) {
            // if below 100% magnification, take a fast path
            if (rp.bayersensor.method != RAWParams::BayerSensor::getMethodString(RAWParams::BayerSensor::Method::NONE) && rp.bayersensor.method != RAWParams::BayerSensor::getMethodString(RAWParams::BayerSensor::Method::MONO)) {
                rp.bayersensor.method = RAWParams::BayerSensor::getMethodString(RAWParams::BayerSensor::Method::FAST);
            }

            //bayerrp.all_enhance = false;

            if (rp.xtranssensor.method != RAWParams::XTransSensor::getMethodString(RAWParams::XTransSensor::Method::NONE) && rp.xtranssensor.method != RAWParams::XTransSensor::getMethodString(RAWParams::XTransSensor::Method::MONO)) {
                rp.xtranssensor.method = RAWParams::XTransSensor::getMethodString(RAWParams::XTransSensor::Method::FAST);
            }

            rp.bayersensor.ccSteps = 0;
            rp.xtranssensor.ccSteps = 0;
            //rp.deadPixelFilter = rp.hotPixelFilter = false;
        }

        FrameCountListener* const frameCount = frameCountListener;
        if (!destroying && frameCount) {
            frameCount->FrameCountChanged(imgsrc->getFrameCount(), params->raw.bayersensor.imageNum);
        }

        // Abort early if this processor is being shut down (e.g. user switched photos)
        if (destroying) {
            return;
        }

        // raw auto CA is bypassed if no high detail is needed, so we have to compute it when high detail is needed
        // The settled pass reran preprocess because the interactive one used
        // the fast demosaic method. Preprocess reads the method only for
        // Bayer green equilibration (rawimagesource.cc), so on X-Trans the
        // rerun was identical work -- ~90 ms with the stuck-pixel scan.
        if (fullRaw && !highDetailPreprocessComputed && !(todo & M_PREPROC)
                && preprocessDone_ && imgsrc->getSensorType() == ST_FUJI_XTRANS) {
            highDetailPreprocessComputed = true;
        }

        // Preprocess and demosaic work on the whole sensor and scale with
        // threads; the 4-thread preview team is sized for small crop stages.
        auto rawStageThreads = std::make_unique<RawStageThreads>(
            !usePrecomputed && !backgroundPriority_
            && ((todo & (M_PREPROC | M_RAW))
                || (fullRaw && !(highDetailPreprocessComputed && highDetailRawComputed))));

        if (usePrecomputed || (todo & M_PREPROC) || (!highDetailPreprocessComputed && fullRaw)) {
            imgsrc->setCurrentFrame(params->raw.bayersensor.imageNum);
            const auto black = usePrecomputed
                ? std::array<float, 3>{{precomputedRedDeha, precomputedGreenDeha, precomputedBlueDeha}}
                : RawPipeline::preprocess(*imgsrc, rp, params->lensProf, params->coarse, params->dirpyrDenoise.enabled);
            if(imgsrc->getSensorType() == ST_BAYER) {//Bayer
                AutoBlackListener* const abl = ablListener;
                if (!destroying && abl) {
                    if(rp.bayersensor.Dehablack) {
                        abl->autoBlackChanged(black[0], black[1], black[2]);
                    }
                }
            } else if(imgsrc->getSensorType() == ST_FUJI_XTRANS) {//X trans
                AutoBlackxListener* const ablx = ablxListener;
                if (!destroying && ablx) {
                    if(rp.xtranssensor.Dehablackx) {
                        ablx->autoBlackxChanged(black[0], black[1], black[2]);
                    }
                }
            }
            FlatFieldAutoClipListener* const flatFieldClip = flatFieldAutoClipListener;
            if (!destroying && flatFieldClip && rp.ff_AutoClipControl) {
                flatFieldClip->flatFieldAutoClipValueChanged(imgsrc->getFlatFieldAutoClipValue());
            }

            // Save the sensor inputs now, before demosaic sets its border.
            // Only a visible RAW scope needs the full sensor scan.
            std::atomic_store(&rawHistogram_, std::shared_ptr<const RawHistogram>{});
            if (auto* rawSource = dynamic_cast<RawImageSource*>(imgsrc)) {
                rawHistogramReader_ = rawSource->rawHistogramReader();
            } else {
                rawHistogramReader_ = {};
            }

            highDetailPreprocessComputed = fullRaw;
            preprocessDone_ = true;
        }
        traceStage("preprocess");

        /*
        Demosaic is kicked off only when
        Detail considerations:
            accurate detail is not displayed yet needed based on preview specifics (driven via fullRaw flag)
        OR
        HLR considerations:
            Color HLR alters rgb output of demosaic, so re-demosaic is needed when Color HLR is being turned off;
            if HLR is enabled and changing method *from* Color to any other method
            OR HLR gets disabled when Color method was selected
            If white balance changed with inpaint opposed, because inpaint opposed depends on the white balance
        */
        // If high detail (=100%) is newly selected, do a demosaic update, since the last was just with FAST

        ImageTypeListener* const imageType = imageTypeListener;
        if (!destroying && imageType) {
            imageType->imageTypeChanged(imgsrc->isRAW(), imgsrc->getSensorType() == ST_BAYER, imgsrc->getSensorType() == ST_FUJI_XTRANS, imgsrc->isMono(), imgsrc->isGainMapSupported());
        }

        bool iscolor = (params->toneCurve.method == "Color" || params->toneCurve.method == "Coloropp");
        if ((todo & M_WB) && params->toneCurve.hrenabled && params->toneCurve.method == "Coloropp") {
            // Opposed recovery depends on the white balance, and it rewrites
            // the demosaiced planes in place. Put back the box it last wrote
            // when that was kept; only otherwise redo the whole demosaic
            // (which the bundled profiles made happen on every WB tick).
            // Verification switch: STEEP_LEGACY_OPPOSED=1 re-demosaics as before.
            static const bool legacyOpposed = []() {
                const char* const value = std::getenv("STEEP_LEGACY_OPPOSED");
                return value != nullptr && value[0] != '\0' && value[0] != '0';
            }();
            if (legacyOpposed || !imgsrc->restoreOpposedSource()) {
                todo |= DEMOSAIC;
            }
        }

        if ((todo & M_RAW)
                || (!highDetailRawComputed && fullRaw)
                // || (params->toneCurve.hrenabled && params->toneCurve.method != "Color" && imgsrc->isRGBSourceModified())
                // || (!params->toneCurve.hrenabled && params->toneCurve.method == "Color" && imgsrc->isRGBSourceModified())) {
                || (params->toneCurve.hrenabled && !iscolor && imgsrc->isRGBSourceModified())
                || (!params->toneCurve.hrenabled && iscolor && imgsrc->isRGBSourceModified())) {
            denoiseSource_.reset();
            if (settings->verbose) {
                if (imgsrc->getSensorType() == ST_BAYER) {
                    printf("Demosaic Bayer image n.%d using method: %s\n", rp.bayersensor.imageNum + 1, rp.bayersensor.method.c_str());
                } else if (imgsrc->getSensorType() == ST_FUJI_XTRANS) {
                    printf("Demosaic X-Trans image with using method: %s\n", rp.xtranssensor.method.c_str());
                }
            }

            if (imgsrc->getSensorType() == ST_BAYER) {
                if (params->raw.bayersensor.method != RAWParams::BayerSensor::getMethodString(RAWParams::BayerSensor::Method::PIXELSHIFT)) {
                    imgsrc->setBorder(params->raw.bayersensor.border);
                } else {
                    imgsrc->setBorder(std::max(params->raw.bayersensor.border, 2));
                }
            } else if (imgsrc->getSensorType() == ST_FUJI_XTRANS) {
                imgsrc->setBorder(params->raw.xtranssensor.border);
            }

            bool autoContrast = imgsrc->getSensorType() == ST_BAYER ? params->raw.bayersensor.dualDemosaicAutoContrast : params->raw.xtranssensor.dualDemosaicAutoContrast;
            double contrastThreshold = imgsrc->getSensorType() == ST_BAYER ? params->raw.bayersensor.dualDemosaicContrast : params->raw.xtranssensor.dualDemosaicContrast;
            if (usePrecomputed) {
                contrastThreshold = precomputedContrast;
            } else {
                imgsrc->demosaic(rp, autoContrast, contrastThreshold, params->pdsharpening.enabled);
            }

            AutoContrastListener* const bayerAutoContrast = bayerAutoContrastListener;
            AutoContrastListener* const xtransAutoContrast = xtransAutoContrastListener;
            if (!destroying && imgsrc->getSensorType() == ST_BAYER && bayerAutoContrast && autoContrast) {
                bayerAutoContrast->autoContrastChanged(contrastThreshold);
            } else if (!destroying && imgsrc->getSensorType() == ST_FUJI_XTRANS && xtransAutoContrast && autoContrast) {

                xtransAutoContrast->autoContrastChanged(contrastThreshold);
            }

            // if a demosaic happened we should also call getimage later, so we need to set the M_INIT flag
            todo |= (M_INIT | M_CSHARP);

        }
        rawStageThreads.reset();
        traceStage("demosaic");

        if (destroying) {
            return;
        }

        if ((todo & (M_RAW | M_CSHARP)) && params->pdsharpening.enabled) {
            double pdSharpencontrastThreshold = params->pdsharpening.contrast;
            double pdSharpenRadius = params->pdsharpening.deconvradius;
            imgsrc->captureSharpening(params->pdsharpening, sharpMask, pdSharpencontrastThreshold, pdSharpenRadius);

            AutoContrastListener* const pdSharpenAutoContrast = pdSharpenAutoContrastListener;
            if (!destroying && pdSharpenAutoContrast && params->pdsharpening.autoContrast) {
                pdSharpenAutoContrast->autoContrastChanged(pdSharpencontrastThreshold);
            }

            AutoRadiusListener* const pdSharpenAutoRadius = pdSharpenAutoRadiusListener;
            if (!destroying && pdSharpenAutoRadius && params->pdsharpening.autoRadius) {
                pdSharpenAutoRadius->autoRadiusChanged(pdSharpenRadius);
            }
        }


        if ((todo & M_RAW)
                || (!highDetailRawComputed && fullRaw)
                //  || (params->toneCurve.hrenabled && params->toneCurve.method != "Color" && imgsrc->isRGBSourceModified())
                //  || (!params->toneCurve.hrenabled && params->toneCurve.method == "Color" && imgsrc->isRGBSourceModified())) {
                || (params->toneCurve.hrenabled && !iscolor && imgsrc->isRGBSourceModified())
                || (!params->toneCurve.hrenabled && iscolor && imgsrc->isRGBSourceModified())) {
            if (fullRaw) {
                highDetailRawComputed = true;
            } else {
                highDetailRawComputed = false;
            }

            if (params->retinex.enabled) {
                lhist16RETI(32768);
                lhist16RETI.clear();

                imgsrc->retinexPrepareBuffers(params->icm, params->retinex, conversionBuffer, lhist16RETI);
            }
        }

        if (todo & (M_INIT | M_LINDENOISE | M_HDR)) {
            if (params->wb.method == "autitcgreen") {
                imgsrc->getrgbloc(0, 0, fh, fw, 0, 0, fh, fw, params->wb);
            }
        }

        if ((todo & (M_RETINEX | M_INIT)) && params->retinex.enabled) {
            bool dehacontlutili = false;
            bool mapcontlutili = false;
            bool useHsl = false;
            LUTf cdcurve(65536, 0);
            LUTf mapcurve(65536, 0);

            imgsrc->retinexPrepareCurves(params->retinex, cdcurve, mapcurve, dehatransmissionCurve, dehagaintransmissionCurve, dehacontlutili, mapcontlutili, useHsl, lhist16RETI, histLRETI);
            float minCD, maxCD, mini, maxi, Tmean, Tsigma, Tmin, Tmax;
            imgsrc->retinex(params->icm, params->retinex,  params->toneCurve, cdcurve, mapcurve, dehatransmissionCurve, dehagaintransmissionCurve, conversionBuffer, dehacontlutili, mapcontlutili, useHsl, minCD, maxCD, mini, maxi, Tmean, Tsigma, Tmin, Tmax, histLRETI);   //enabled Retinex

            RetinexListener* const deha = dehaListener;
            if (!destroying && deha) {
                deha->minmaxChanged(maxCD, minCD, mini, maxi, Tmean, Tsigma, Tmin, Tmax);
            }
        }

       // const bool autowb = (params->wb.method == "autold" || params->wb.method == "autitcgreen");

        if (settings->verbose) {
            printf("automethod=%s \n", params->wb.method.c_str());
        }

        if (todo & (M_INIT | M_LINDENOISE | M_HDR)) {
            MyMutex::MyLock initLock(minit);  // Also used in crop window
            //imgsrc->HLRecovery_Global(params->toneCurve);   // this handles Color HLRecovery


            if (settings->verbose) {
                printf("Applying white balance, color correction & sRBG conversion...\n");
            }

            currWB = ColorTemp(params->wb.temperature, params->wb.green, params->wb.equal, params->wb.method, params->wb.observer);
            int tempnotisraw = 6501;//D65 with Observer 2° - 6473 with Observer 10°
            double greennotisraw = 1.;//D65 with Observer 2° - 0.967 with Observer 10°

            if (!imgsrc->isRAW() && params->wb.method == "autitcgreen") {
                if (params->wb.compat_version == 1) {
                    // ITCWB compatibility version 1 used 5000 K and observer 10
                    // degrees for non-raw files.
                    auto currWBitc = ColorTemp(5000., 1., 1., params->wb.method, StandardObserver::TEN_DEGREES);
                    currWBitc = currWBitc.convertObserver(params->wb.observer);
                    tempnotisraw = currWBitc.getTemp();
                    greennotisraw = currWBitc.getGreen();
                } else {
                    auto currWBitc = imgsrc->getWB();//if jpg TIF with another illuminant
                    currWBitc = currWBitc.convertObserver(params->wb.observer);
                    tempnotisraw = currWBitc.getTemp();
                    greennotisraw = currWBitc.getGreen();
                }
            }

            int dread = 0;
            int bia = 1;
            float studgood = 1000.f;
            int nocam = 0;
            int kcam = 0;
            float minchrom = 1000.f;
            float delta = 0.f;
            int kmin  = 20;
            float minhist = 1000000000.f;
            float maxhist = -1000.f;
            double greenitc = 1.;
            float temp0 = 5000.f;
            bool extra = false;
            bool forcewbgrey = false;

            if (!params->wb.enabled) {
                currWB = ColorTemp();
            } else if (params->wb.method == "Camera") {
                currWB = imgsrc->getWB();
                lastAwbauto = ""; //reinitialize auto
                
            } else if (params->wb.method == "autold") {
                 if (lastAwbEqual != params->wb.equal || lastAwbTempBias != params->wb.tempBias || lastAwbauto != params->wb.method) {
                    double rm, gm, bm;
                    if (params->wb.compat_version == 1 && !imgsrc->isRAW()) {
                        // RGB grey compatibility version 1 used the identity
                        // multipliers plus temperature bias for non-raw files.
                        rm = gm = bm = 1.;
                    } else {
                        imgsrc->getAutoWBMultipliers(rm, gm, bm);
                    }

                    if (rm != -1.) {
                        double bias = params->wb.tempBias;

                        autoWB.update(rm, gm, bm, params->wb.equal, params->wb.observer, bias);
                        lastAwbEqual = params->wb.equal;
                        lastAwbObserver = params->wb.observer;
                        lastAwbTempBias = params->wb.tempBias;
                        lastAwbauto = params->wb.method;
                    } else {
                        lastAwbEqual = -1.;
                        lastAwbObserver = ColorTemp::DEFAULT_OBSERVER;
                        lastAwbTempBias = 0.0;
                        lastAwbauto = "";
                        autoWB.useDefaults(params->wb.equal, params->wb.observer);
                        
                    } 

                    //double rr,gg,bb;
                    //autoWB.getMultipliers(rr,gg,bb);
                }
                currWB = autoWB;               
               // lastAwbauto = ""; //reinitialize auto
            } else if (params->wb.method == "autitcgreen") { //(// autowb) {
                double rm;
                double gm;
                double bm;
                imgsrc->getAutoWBMultipliersItcGreen(
                    *params,
                    forcewbgrey,
                    kcam,
                    greenitc,
                    extra,
                    temp0,
                    delta,
                    bia,
                    dread,
                    nocam,
                    studgood,
                    minchrom,
                    kmin,
                    minhist,
                    maxhist,
                    fh,
                    fw,
                    currWB,
                    tempnotisraw,
                    greennotisraw,
                    lastAwbEqual == params->wb.equal && lastAwbObserver == params->wb.observer && lastAwbTempBias == params->wb.tempBias && lastAwbauto == params->wb.method,
                    autoWB,
                    rm,
                    gm,
                    bm);

                if (imgsrc->isRAW() || lastAwbEqual != params->wb.equal || lastAwbObserver != params->wb.observer || lastAwbTempBias != params->wb.tempBias || lastAwbauto != params->wb.method) {
                    if (rm != -1.) {
                        autoWB.update(rm, gm, bm, params->wb.equal, params->wb.observer);
                        lastAwbEqual = params->wb.equal;
                        lastAwbObserver = params->wb.observer;
                        lastAwbTempBias = params->wb.tempBias;
                        lastAwbauto = params->wb.method;
                    } else {
                        lastAwbEqual = -1.;
                        lastAwbObserver = ColorTemp::DEFAULT_OBSERVER;
                        lastAwbTempBias = 0.0;
                        lastAwbauto = "";
                        autoWB.useDefaults(params->wb.equal, params->wb.observer);
                    }
                }

                currWB = autoWB;
            }

            double rw = 1.;
            double gw = 1.;
            double bw = 1.;
            if (params->wb.enabled) {
                currWB = currWB.convertObserver(params->wb.observer);
                params->wb.temperature = static_cast<int>(currWB.getTemp());
                params->wb.green = currWB.getGreen();

                currWB.getMultipliers(rw, gw, bw);
                imgsrc->wbMul2Camera(rw, gw, bw);
  //              params->wb.itcwb_sampling = false;
                /*
                printf("ra=%f ga=%f ba=%f\n", rw, gw, bw);
                //recalculate temp and green with wb multipliers.
                imgsrc->wbCamera2Mul(rw, gw, bw);
                ColorTemp ct(rw, gw, bw, 1.0, currWB.getObserver());
                //allows to calculate temp and green with multipliers in case of we want in GUI
                float tem = ct.getTemp();
                float gre  = ct.getGreen();
                printf("tem=%f gre=%f \n", (double) tem, (double) gre);
                */
            }

            int met = 0;

            AutoWBListener* const awb = awbListener;
            if (!destroying && awb && params->wb.enabled) {
                if (params->wb.method ==  "autitcgreen"  && imgsrc->isRAW()) {//Raw files
                    if (params->wb.itcwb_sampling) {
                        dread = 1;
                        studgood = 1.f;
                        awb->WBChanged(met, params->wb.temperature, params->wb.green, rw, gw, bw, 0, 1, 0, dread, studgood, 0, 0, 0, 0, AutoWBListener::AWBMode::TEMP_CORRELATION_RAW);

                    } else {
                        minchrom = LIM(minchrom, 0.f, 0.9f);
                        delta = LIM(delta, 0.f, 0.9f);
                        minhist = std::max(minhist, 100.f);
                        maxhist = std::max(maxhist, 1000.f);
                        kmin = std::max(kmin, 18);
                        dread = LIM(dread, 10, 239);
                        awb->WBChanged(met, params->wb.temperature, params->wb.green, rw, gw, bw, temp0, delta, bia, dread, studgood, minchrom, kmin, minhist, maxhist, AutoWBListener::AWBMode::TEMP_CORRELATION_RAW);
                    }
                } else if (params->wb.method ==  "autitcgreen"  && !imgsrc->isRAW()) {//non raw files
                    params->wb.temperature = tempnotisraw;
                    params->wb.green = greennotisraw;
                    currWB = ColorTemp(params->wb.temperature, params->wb.green, params->wb.equal, params->wb.method, params->wb.observer);

                    awb->WBChanged(met, params->wb.temperature, params->wb.green, rw, gw, bw, -1.f,  -1.f, 1, 1, -1.f, -1.f, 1, -1.f, -1.f, AutoWBListener::AWBMode::TEMP_CORRELATION_NON_RAW);//false => hide settings

                } else if (params->wb.method == "autold"){
                    awb->WBChanged(met, params->wb.temperature, params->wb.green, rw, gw, bw, -1.f,  -1.f, 1, 1, -1.f, -1.f, 1, -1.f, -1.f, AutoWBListener::AWBMode::RGB_GREY);
                } else {
                    awb->WBChanged(met, params->wb.temperature, params->wb.green, rw, gw, bw, -1.f,  -1.f, 1, 1, -1.f, -1.f, 1, -1.f, -1.f, AutoWBListener::AWBMode::NONE);
                }
            }

            /*
                    GammaValues g_a;
                    double pwr = 1.0 / params->icm.gampos;
                    double ts = params->icm.slpos;


                    int mode = 0;
                    Color::calcGamma(pwr, ts, mode, g_a); // call to calcGamma with selected gamma and slope
                        printf("ga[0]=%f ga[1]=%f ga[2]=%f ga[3]=%f ga[4]=%f\n", g_a[0],g_a[1],g_a[2],g_a[3],g_a[4]);

                        Glib::ustring datal;
                        datal = "lutsrgb.txt";
                                ofstream fou(datal, ios::out | ios::trunc);

                    for(int i=0; i < 212; i++) {
                        //printf("igamma2=%i\n", (int) 65535.f*Color::igamma2(i/212.0));
                                float gam = Color::igamma2(i/211.0);
                                int lutga = nearbyint(65535.f* gam);
                              //  fou << 65535*(int)Color::igamma2(i/212.0) << endl;
                                fou << i << " " << lutga << endl;

                    }
                            fou.close();
            */
            int tr = getCoarseBitMask(params->coarse);

            imgsrc->getFullSize(fw, fh, tr);

            // Will (re)allocate the preview's buffers
            setScale(scale);
            PreviewProps pp(0, 0, fw, fh, scale);
            // Tells to the ImProcFunctions' tools what is the preview scale, which may lead to some simplifications
            ipf.setScale(scale);
            imgsrc->getImage(currWB, tr, orig_prev, pp, params->toneCurve, params->raw);

            // Only now is the effective white balance known.
            if (denoiseSource_ && !denoiseSource_->matches(currWB, *params)) {
                denoiseSource_.reset();
            }

            // AI Denoise, at the same point the detail crop and the export
            // blend it, so the fit view and navigator show it too.
            if (params->aiDenoise.enabled && params->aiDenoise.blend > 0) {
                auto& aidm = AIDenoiseManager::getInstance();
                if (const auto dn = aidm.getCachedResult(imgsrc->getFileName(), *params, currWB)) {
                    ImProcFunctions::blendAIDenoise(orig_prev, dn.get(),
                        params->aiDenoise.blend / 100.0, 0, 0, scale);
                }
            }

            delete spotprev;
            spotprev = nullptr;

            if (params->spot.enabled && !params->spot.entries.empty()) {
                spotsDone = true;
                PreviewProps pp(0, 0, fw, fh, scale);
                // Only a settled pass may build a generative fill's
                // full-resolution repair; interactive passes reuse a cached
                // one or fall back to the per-view repair, so opening a photo
                // with gen fill on it does not wait on the model.
                ipf.removeSpots(orig_prev, imgsrc, params->spot.entries, pp, currWB, nullptr, tr,
                                highDetailNeeded, smartRepairPass_);
            }

            denoiseInfoStore.valid = false;
            //ColorTemp::CAT02 (orig_prev, &params) ;
            //   printf("orig_prevW=%d\n  scale=%d",orig_prev->width, scale);
            /* Issue 2785, disabled some 1:1 tools
                    if (todo & M_LINDENOISE) {
                        DirPyrDenoiseParams denoiseParams = params->dirpyrDenoise;
                        if (denoiseParams.enabled && (scale==1)) {
                            Imagefloat *calclum = NULL ;

                            denoiseParams.getCurves(noiseLCurve,noiseCCurve);
                            int nbw=6;//nb tile W
                            int nbh=4;//

                            float ch_M[nbw*nbh];
                            float max_r[nbw*nbh];
                            float max_b[nbw*nbh];

                            if (denoiseParams.Lmethod == "CUR") {
                                if (noiseLCurve)
                                    denoiseParams.luma = 0.5f;
                                else
                                    denoiseParams.luma = 0.0f;
                            } else if (denoiseParams.Lmethod == "SLI")
                                noiseLCurve.Reset();


                            if (noiseLCurve || noiseCCurve){//only allocate memory if enabled and scale=1
                                // we only need image reduced to 1/4 here
                                calclum = new Imagefloat ((pW+1)/2, (pH+1)/2);//for luminance denoise curve
                                for(int ii=0;ii<pH;ii+=2){
                                    for(int jj=0;jj<pW;jj+=2){
                                        calclum->r(ii>>1,jj>>1) = orig_prev->r(ii,jj);
                                        calclum->g(ii>>1,jj>>1) = orig_prev->g(ii,jj);
                                        calclum->b(ii>>1,jj>>1) = orig_prev->b(ii,jj);
                                    }
                                }
                                imgsrc->convertColorSpace(calclum, params->icm, currWB);//calculate values after colorspace conversion
                            }

                            int kall=1;
                            ipf.RGB_denoise(kall, orig_prev, orig_prev, calclum, ch_M, max_r, max_b, imgsrc->isRAW(), denoiseParams, imgsrc->getDirPyrDenoiseExpComp(), noiseLCurve, noiseCCurve, chaut, redaut, blueaut, maxredaut, maxblueaut, nresi, highresi);
                        }
                    }
            */

            if (params->filmNegative.enabled) {

                // Process film negative AFTER colorspace conversion
                if (params->filmNegative.colorSpace != FilmNegativeParams::ColorSpace::INPUT) {
                    convertPreviewInput(orig_prev, overviewConversion_);
                }

                // Perform negative inversion. If needed, upgrade filmNegative params for backwards compatibility with old profiles
                FilmNegListener* const filmNeg = filmNegListener;
                if (ipf.filmNegativeProcess(orig_prev, orig_prev, params->filmNegative, params->raw, imgsrc, currWB) && !destroying && filmNeg) {
                    filmNeg->filmRefValuesChanged(params->filmNegative.refInput, params->filmNegative.refOutput);
                }

                // Process film negative BEFORE colorspace conversion (legacy mode)
                if (params->filmNegative.colorSpace == FilmNegativeParams::ColorSpace::INPUT) {
                    convertPreviewInput(orig_prev, overviewConversion_);
                }

            } else {
                convertPreviewInput(orig_prev, overviewConversion_);
            }

            // Double exposure: fold partner frames into the scene-linear base
            // before the histogram / auto-exposure and all tone processing.
            if (params->doubleExposure.enabled && !params->doubleExposure.layers.empty()) {
                ipf.doubleExposure(orig_prev, params->doubleExposure, params->icm.workingProfile, fw, fh, 0, 0, scale, false);
            }

             if (params->cg.enabled) {//gamut compression
                float mac = 0.f;
                float mac0 = 0.f;
                float mac1 = 0.f;
                float mac2 = 0.f;
                bool auto_dc = params->cg.autodc;
                bool auto_dm = params->cg.autodm;
                bool auto_dy = params->cg.autody;
                int beginend = 0;
                ipf.gamutcompr(orig_prev, orig_prev, beginend, mac, mac0, mac1, mac2);
                CompgamutListener* const acmax = acmaxListener;
                if (!destroying && acmax) {
                   acmax->achromaticChanged((double) mac, mac0, mac1, mac2, auto_dc, auto_dm, auto_dy);
                }
            }


            ipf.firstAnalysis(orig_prev, *params, vhist16);

        }
        traceStage("source-to-working");
  
        oprevi = orig_prev;

        if (destroying) {
            return;
        }

        if ((todo & M_SPOT) && !spotsDone) {
            if (params->spot.enabled && !params->spot.entries.empty()) {
                allocCache(spotprev);
                orig_prev->copyData(spotprev);
                PreviewProps pp(0, 0, fw, fh, scale);
                ipf.removeSpots(spotprev, imgsrc, params->spot.entries, pp, currWB, &params->icm, tr,
                                highDetailNeeded, smartRepairPass_);
            } else {
                if (spotprev) {
                    delete spotprev;
                    spotprev = nullptr;
                }
            }
        }

        if (spotprev) {
            spotprev->copyData(orig_prev);
        }

        // Whenever the working image was just rebuilt from source it no longer
        // carries dehaze/Fattal, which are applied to it in place -- the settled
        // refinement's re-demosaic brings M_INIT alone, and used to leave the
        // image without them until an edit happened to carry M_HDR.
        if ((todo & (M_INIT | M_LINDENOISE | M_HDR)) && (params->fattal.enabled || params->dehaze.enabled)) {
            dropFattalCache();

            ipf.dehaze(orig_prev, params->dehaze);
            ipf.ToneMapFattal02(orig_prev, params->fattal, 3, 0, nullptr, 0, 0, 0, false);

            if (oprevi != orig_prev) {
                delete oprevi;
            }
        }
        traceStage("hdr-dehaze");
        if (standDown("stood-down-before-transform", false)) {
            return;
        }

        // Remove transformation if unneeded
        bool needstransform = ipf.needsTransform(fw, fh, imgsrc->getRotateDegree(), imgsrc->getMetaData());

        const bool cam02 = params->colorappearance.modelmethod == "02" && params->colorappearance.enabled;
      //  if ((needstransform || ((todo & (M_TRANSFORM | M_RGBCURVE))  && params->dirpyrequalizer.cbdlMethod == "bef" && params->dirpyrequalizer.enabled && !params->colorappearance.enabled))) {
        const bool cbdlBefore = (todo & (M_TRANSFORM | M_RGBCURVE))
            && params->dirpyrequalizer.cbdlMethod == "bef"
            && params->dirpyrequalizer.enabled && !cam02;

        if (needstransform || cbdlBefore) {
            // Forking the image. The fork is a persistent buffer rather than a
            // fresh allocation per pass: the transform depends only on the
            // working image and the geometry parameters, neither of which a
            // tone edit touches, so its result is reused until one of them
            // actually changes. The cbdl "bef" branch further down writes back
            // into this buffer, so whenever it runs the transform is redone
            // from the working image and the cache is marked spent.
            assert(oprevi);
            Imagefloat *op = oprevi;

            const bool sizeChanged = !transformedPrev
                || transformedPrev->getWidth() != pW || transformedPrev->getHeight() != pH;

            if (sizeChanged) {
                delete transformedPrev;
                transformedPrev = new Imagefloat(pW, pH);
                transformedPrevValid = false;
            }

            const bool transformDirty = !transformedPrevValid
                || cbdlBefore
                || sizeChanged
                || (todo & (M_PREPROC | M_RAW | M_INIT | M_LINDENOISE | M_HDR | M_SPOT | M_TRANSFORM))
                || neverCacheTransform();

            if (transformDirty) {
                if (needstransform)
                    ipf.transform(op, transformedPrev, 0, 0, 0, 0, pW, pH, fw, fh,
                                  imgsrc->getMetaData(), imgsrc->getRotateDegree(), false);
                else {
                    op->copyData(transformedPrev);
                }

                transformedPrevValid = !cbdlBefore;
            }

            oprevi = transformedPrev;
        }

        for (int sp = 0; sp < (int)params->locallab.spots.size(); sp++) {
            if(params->locallab.spots.at(sp).expsharp  && params->dirpyrequalizer.cbdlMethod == "bef") {
                if(params->locallab.spots.at(sp).shardamping < 1) {
                    params->locallab.spots.at(sp).shardamping = 1;
                }
            }
        }

     //   if ((todo & (M_TRANSFORM | M_RGBCURVE))  && params->dirpyrequalizer.cbdlMethod == "bef" && params->dirpyrequalizer.enabled && !params->colorappearance.enabled) {
        if ((todo & (M_TRANSFORM | M_RGBCURVE))  && params->dirpyrequalizer.cbdlMethod == "bef" && params->dirpyrequalizer.enabled && !cam02) {
            const int W = oprevi->getWidth();
            const int H = oprevi->getHeight();
            LabImage labcbdl(W, H);
            ipf.rgb2lab(*oprevi, labcbdl, params->icm.workingProfile);
            ipf.dirpyrequalizer(&labcbdl, scale);
            ipf.lab2rgb(labcbdl, *oprevi, params->icm.workingProfile);
        }
        traceStage("transform-and-precurve-detail");
        if (standDown("stood-down-before-autoexp", false)) {
            return;
        }

        if (todo & M_AUTOEXP) {
            if (params->toneCurve.autoexp) {
                LUTu aehist;
                int aehistcompr;
                imgsrc->getAutoExpHistogram(aehist, aehistcompr);
                ipf.getAutoExp(aehist, aehistcompr, params->toneCurve.clip, params->toneCurve.expcomp,
                               params->toneCurve.brightness, params->toneCurve.contrast, params->toneCurve.black, params->toneCurve.hlcompr, params->toneCurve.hlcomprthresh);

                AutoExpListener* const ae = aeListener;
                if (!destroying && ae) {
                    ae->autoExpChanged(params->toneCurve.expcomp, params->toneCurve.brightness, params->toneCurve.contrast,
                                       params->toneCurve.black, params->toneCurve.hlcompr, params->toneCurve.hlcomprthresh, params->toneCurve.hrenabled);
                }
            }

            if (params->toneCurve.histmatching ) {
                bool exectrcexp = false;//store if Abstract profile enabled
                exectrcexp = params->icm.trcExp;
                if (!params->toneCurve.fromHistMatching) {
                    if(params->icm.trcExp) {
                        params->icm.trcExp = false;//disabled Abstract profile, if hismatching
                    }
                    imgsrc->getAutoMatchedToneCurve(params->icm, params->raw, params->wb.observer, params->toneCurve.curve);
                    params->icm.trcExp = exectrcexp;//restore Abstract profile 
                }

                if (params->toneCurve.autoexp) {
                    params->toneCurve.expcomp = 0.0;
                }

                params->toneCurve.autoexp = false;
                params->toneCurve.curveMode = ToneCurveMode::FILMLIKE;
                params->toneCurve.curve2 = { 0 };
                params->toneCurve.brightness = 0;
                params->toneCurve.contrast = 0;
                params->toneCurve.black = 0;
                params->toneCurve.fromHistMatching = true;

                AutoExpListener* const ae = aeListener;
                if (!destroying && ae) {
                    ae->autoMatchedToneCurveChanged(params->toneCurve.curveMode, params->toneCurve.curve);
                }
            }
            traceStage("auto-exposure-and-histogram-match");

            // Encoding log with locallab and SE capture sharpening
            if (params->locallab.enabled && !params->locallab.spots.empty()) {
                const int sizespot = (int)params->locallab.spots.size();
                const LocallabParams::LocallabSpot defSpot;
                std::vector<LocallabListener::locallabcieBEF> locallciebef;
                std::vector<LocallabListener::locallabsharBEF> locallsharbef;

                const std::unique_ptr<float[]> sourcegOwner(new float[sizespot]);
                float *sourceg = sourcegOwner.get();
                const std::unique_ptr<float[]> sourceabOwner(new float[sizespot]);
                float *sourceab = sourceabOwner.get();
                const std::unique_ptr<float[]> targetgOwner(new float[sizespot]);
                float *targetg = targetgOwner.get();
                const std::unique_ptr<bool[]> logOwner(new bool[sizespot]);
                bool *log = logOwner.get();
                const std::unique_ptr<bool[]> cieOwner(new bool[sizespot]);
                bool *cie = cieOwner.get();
                const std::unique_ptr<bool[]> sharOwner(new bool[sizespot]);
                bool *shar = sharOwner.get();
                const std::unique_ptr<bool[]> autocomputOwner(new bool[sizespot]);
                bool *autocomput = autocomputOwner.get();
                const std::unique_ptr<float[]> blackevOwner(new float[sizespot]);
                float *blackev = blackevOwner.get();
                const std::unique_ptr<float[]> whiteevOwner(new float[sizespot]);
                float *whiteev = whiteevOwner.get();
                const std::unique_ptr<bool[]> AutogrOwner(new bool[sizespot]);
                bool *Autogr = AutogrOwner.get();
                const std::unique_ptr<bool[]> autocieOwner(new bool[sizespot]);
                bool *autocie = autocieOwner.get();
                const std::unique_ptr<int[]> whitsOwner(new int[sizespot]);
                int *whits = whitsOwner.get();
                const std::unique_ptr<int[]> blacksOwner(new int[sizespot]);
                int *blacks = blacksOwner.get();
                const std::unique_ptr<int[]> whitslogOwner(new int[sizespot]);
                int *whitslog = whitslogOwner.get();
                const std::unique_ptr<int[]> blackslogOwner(new int[sizespot]);
                int *blackslog = blackslogOwner.get();
                const std::unique_ptr<bool[]> blackreduOwner(new bool[sizespot]);
                bool *blackredu = blackreduOwner.get();
                const std::unique_ptr<bool[]> autoradiusOwner(new bool[sizespot]);
                bool *autoradius = autoradiusOwner.get();
                const std::unique_ptr<float[]> capradOwner(new float[sizespot]);
                float *caprad = capradOwner.get();

                const std::unique_ptr<float[]> locxOwner(new float[sizespot]);
                float *locx = locxOwner.get();
                const std::unique_ptr<float[]> locyOwner(new float[sizespot]);
                float *locy = locyOwner.get();
                const std::unique_ptr<float[]> locxLOwner(new float[sizespot]);
                float *locxL = locxLOwner.get();
                const std::unique_ptr<float[]> locyTOwner(new float[sizespot]);
                float *locyT = locyTOwner.get();
                const std::unique_ptr<float[]> centxOwner(new float[sizespot]);
                float *centx = centxOwner.get();
                const std::unique_ptr<float[]> centyOwner(new float[sizespot]);
                float *centy = centyOwner.get();

                for (int sp = 0; sp < sizespot; sp++) {
                    log[sp] = params->locallab.spots.at(sp).explog;
                    cie[sp] = params->locallab.spots.at(sp).expcie;
                    shar[sp] = params->locallab.spots.at(sp).expsharp;
                    autocomput[sp] = params->locallab.spots.at(sp).autocompute;
                    autocie[sp] = params->locallab.spots.at(sp).Autograycie;
                    blackev[sp] = params->locallab.spots.at(sp).blackEv;
                    whiteev[sp] = params->locallab.spots.at(sp).whiteEv;
                    sourceg[sp] = params->locallab.spots.at(sp).sourceGray;
                    sourceab[sp] = params->locallab.spots.at(sp).sourceabs;
                    whits[sp] = params->locallab.spots.at(sp).whitescie;
                    blacks[sp] = params->locallab.spots.at(sp).blackscie;
                    whitslog[sp] = params->locallab.spots.at(sp).whiteslog;
                    blackslog[sp] = params->locallab.spots.at(sp).blackslog;
                    Autogr[sp] = params->locallab.spots.at(sp).Autogray;
                    targetg[sp] = params->locallab.spots.at(sp).targetGray;
                    locx[sp] = params->locallab.spots.at(sp).loc.at(0) / 2000.0;
                    locy[sp] = params->locallab.spots.at(sp).loc.at(2) / 2000.0;
                    locxL[sp] = params->locallab.spots.at(sp).loc.at(1) / 2000.0;
                    locyT[sp] = params->locallab.spots.at(sp).loc.at(3) / 2000.0;
                    centx[sp] = params->locallab.spots.at(sp).centerX / 2000.0 + 0.5;
                    centy[sp] = params->locallab.spots.at(sp).centerY / 2000.0 + 0.5;
                    blackredu[sp] = (params->locallab.spots.at(sp).smoothciemet == "gamnorol") || (params->locallab.spots.at(sp).smoothciemet == "gam") || (params->locallab.spots.at(sp).smoothciemet == "level") || (params->locallab.spots.at(sp).smoothciemet == "sigm") || (params->locallab.spots.at(sp).sigq12) || (params->locallab.spots.at(sp).sigjz12);

                   // const bool fullimstd = params->locallab.spots.at(sp).fullimage;//for log encoding standard
                   // const bool fullimjz = true;//always force fullimage in log encoding Jz - always possible to put a checkbox if need

                    //to auto sharp Capture
                    autoradius[sp] = params->locallab.spots.at(sp).deconvAutoRadius;
                    caprad[sp] = params->locallab.spots.at(sp).capradius;
                    float kradreduc = 1.f;
                    if(params->pdsharpening.enabled) {// reduce value if Capture Sharpening RAW used
                        kradreduc = 0.9f;
                    }
                    if (shar[sp] && autoradius[sp]){//calculate auto radius deconvolution.
                        float rad = -1.f;
                        if (imgsrc->getDeconvAutoRadius_capturesharpening_SE(&rad)) {//To call Capture Sharpening from Selective Editing
                            caprad[sp] = kradreduc * rad;
                        } else {
                            rad = -1.f;
                        }
                       
                    }
                        params->locallab.spots.at(sp).capradius = caprad[sp];
                        params->locallab.spots.at(sp).deconvAutoRadius = autoradius[sp];
                        
                        
                        
                 //       params->locallab.spots.at(sp).deconvAutoshar = autocontrast[sp];
 
                       
                        LocallabListener::locallabsharBEF locsharbef;
                        locsharbef.capradiusbef = caprad[sp];
                        locsharbef.autoradiusbef = autoradius[sp];
                        locallsharbef.push_back(locsharbef);
 
                        LocallabListener* const locall = locallListener;
                        if (!destroying && locall) {
                            locall->sharbefChanged(locallsharbef,params->locallab.selspot);
                        }
                        
                    
                    //end sharp capture
                    if ((log[sp] && autocomput[sp]) || (cie[sp] && autocie[sp])) {
                        constexpr int SCALE = 10;
                        int fw, fh, tr = TR_NONE;
                        imgsrc->getFullSize(fw, fh, tr);
                        PreviewProps pp(0, 0, fw, fh, SCALE);
                        const bool fullimstd = params->locallab.spots.at(sp).fullimage;//for log encoding standard
                        const bool fullimjz = true;//always force fullimage in log encoding Jz - always possible to put a checkbox if need

                        float ysta = std::max(static_cast<float>(centy[sp] - locyT[sp]), 0.f);
                        float yend = std::min(static_cast<float>(centy[sp] + locy[sp]), 1.f);
                        float xsta = std::max(static_cast<float>(centx[sp] - locxL[sp]), 0.f);
                        float xend = std::min(static_cast<float>(centx[sp] + locx[sp]), 1.f);

                        if (fullimstd  && (log[sp] && autocomput[sp])) {
                            ysta = 0.f;
                            yend = 1.f;
                            xsta = 0.f;
                            xend = 1.f;
                        }

                        if (fullimjz  && (cie[sp] && autocie[sp])) {
                            ysta = 0.f;
                            yend = 1.f;
                            xsta = 0.f;
                            xend = 1.f;
                        }
                        ipf.getAutoLogloc(sp, imgsrc, sourceg, blackev, whiteev, blackredu, Autogr, sourceab, whits, blacks, whitslog, blackslog, fw, fh, xsta, xend, ysta, yend, SCALE);
                        params->locallab.spots.at(sp).blackEv = blackev[sp];
                        params->locallab.spots.at(sp).whiteEv = whiteev[sp];
                        params->locallab.spots.at(sp).blackEvjz = blackev[sp];
                        params->locallab.spots.at(sp).whiteEvjz = whiteev[sp];
                        params->locallab.spots.at(sp).sourceGray = sourceg[sp];
                        params->locallab.spots.at(sp).sourceabs = sourceab[sp];
                        params->locallab.spots.at(sp).sourceGraycie = sourceg[sp];
                        params->locallab.spots.at(sp).sourceabscie = sourceab[sp];
                        params->locallab.spots.at(sp).whitescie = whits[sp];
                        params->locallab.spots.at(sp).blackscie = blacks[sp];
                        params->locallab.spots.at(sp).whiteslog = whitslog[sp];
                        params->locallab.spots.at(sp).blackslog = blackslog[sp];
                        float jz1 = defSpot.jz100;
 
                        LocallabListener::locallabcieBEF locciebef;
                        locciebef.blackevbef = blackev[sp];
                        locciebef.whiteevbef = whiteev[sp];
                        locciebef.sourcegbef = sourceg[sp];
                        locciebef.sourceabbef = sourceab[sp];
                        locciebef.targetgbef = targetg[sp];
                        locciebef.autocomputbef = autocomput[sp];
                        locciebef.autociebef = autocie[sp];
                        locciebef.jz1bef = jz1;
                        locallciebef.push_back(locciebef);

                        LocallabListener* const locall = locallListener;
                        if (!destroying && locall) {
                            locall->ciebefChanged(locallciebef,params->locallab.selspot);
                        }
                    }
                }


            }
        }
        traceStage("auto-and-local-setup");
        if (standDown("stood-down-before-local-adjustments", false)) {
            return;
        }


        if (destroying) {
            return;
        }

        // Lens Blur's depth model: on the scene-linear working image, in the
        // frame the depth map is of (after the transform), before local
        // adjustments and every curve.
        if (ImProcFunctions::lensBlurSceneActive(params->lensBlur)) {
#ifdef RT_AI_MASKING
            requestLensDepth();
#endif
            const auto sceneDepth = PartnerDepthStore::getInstance().peekSceneDepth(
                imgsrc->getFileName().raw(), fw, fh, params->icm.workingProfile);
            const std::string key = ImProcFunctions::lensBlurSceneKey(params->lensBlur, params->toneCurve.expcomp);
            const bool sizeChanged = !lensBlurPrev
                || lensBlurPrev->getWidth() != oprevi->getWidth() || lensBlurPrev->getHeight() != oprevi->getHeight();
            // Anything but the stages after this one may have changed the
            // image it is made from.
            constexpr int downstream = M_AUTOEXP | M_RGBCURVE | M_LUMACURVE | M_LUMINANCE | M_COLOR | M_EFFECTS
                                       | M_MONITOR | M_HIGHQUAL | M_MINUPDATE | M_CROP | M_BLURMAP | M_VOID;
            const bool dirty = sizeChanged || !lensBlurPrevValid || (todo & ~downstream) || cbdlBefore
                || key != lensBlurPrevKey || sceneDepth != lensBlurPrevDepth;

            if (dirty) {
                if (sizeChanged) {
                    delete lensBlurPrev;
                    lensBlurPrev = nullptr;    // never dangling if the new throws
                    lensBlurPrev = new Imagefloat(oprevi->getWidth(), oprevi->getHeight());
                }

                lensBlurPrevValid = ipf.lensBlurScene(oprevi, lensBlurPrev, params->lensBlur, params->toneCurve.expcomp,
                                                      fw, fh, 0, 0, std::max(scale, 1), sceneDepth.get());
                lensBlurPrevKey = key;
                lensBlurPrevDepth = sceneDepth;
            }

            if (lensBlurPrevValid) {
                oprevi = lensBlurPrev;
            }
        } else if (lensBlurPrev) {
            delete lensBlurPrev;
            lensBlurPrev = nullptr;
            lensBlurPrevValid = false;
            lensBlurPrevDepth.reset();
        }
        traceStage("lens-blur");

        if ((todo & (M_AUTOEXP | M_RGBCURVE | M_CROP)) && params->locallab.enabled && !params->locallab.spots.empty()) {

            ipf.rgb2lab(*oprevi, *oprevl, params->icm.workingProfile);

            //  int maxspot = 1;
            //*************************************************************
            // locallab
            //*************************************************************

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
             *  along with RawTherapee.  If not, see <http://www.gnu.org/licenses/>.
             *  2017 2018 Jacques Desmis <jdesmis@gmail.com>
             *  2019 Pierre Cabrera <pierre.cab@gmail.com>
             */
            const std::unique_ptr<LabImage>& reserv = reuseLabCopy(locallabReservBuf_, *oprevl);
            std::unique_ptr<LabImage> savenormdr;
            std::unique_ptr<LabImage> savenormtm;
            std::unique_ptr<LabImage> savenormreti;
            float **shbuffer = nullptr;
            int sca = 1;
            double huere, chromare, lumare, huerefblu, chromarefblu, lumarefblu, sobelre;
            float avge, meantme, stdtme, meanretie, stdretie;
            //std::vector<LocallabListener::locallabRef> locallref;
            std::vector<LocallabListener::locallabRetiMinMax> locallretiminmax;
            std::vector<LocallabListener::locallabcieLC> locallcielc;
            std::vector<LocallabListener::locallabshGHSbw> locallshgshbw;
            std::vector<LocallabListener::locallabshGHSbw2> locallshgshbw2;
            std::vector<LocallabListener::locallabsetLC> locallsetlc;
            std::vector<LocallabListener::locallabcieSIG> locallciesig;
            std::vector<LocallabListener::locallabshMICHbw> locallshmichbw;

            huerefs.resize(params->locallab.spots.size());
            huerefblurs.resize(params->locallab.spots.size());
            chromarefblurs.resize(params->locallab.spots.size());
            lumarefblurs.resize(params->locallab.spots.size());
            chromarefs.resize(params->locallab.spots.size());
            lumarefs.resize(params->locallab.spots.size());
            sobelrefs.resize(params->locallab.spots.size());
            avgs.resize(params->locallab.spots.size());
            meantms.resize(params->locallab.spots.size());
            stdtms.resize(params->locallab.spots.size());
            meanretis.resize(params->locallab.spots.size());
            stdretis.resize(params->locallab.spots.size());
            const int sizespot = (int)params->locallab.spots.size();

            const std::unique_ptr<float[]> huerefpOwner(new float[sizespot]);
            float *huerefp = huerefpOwner.get();
            const std::unique_ptr<float[]> chromarefpOwner(new float[sizespot]);
            float *chromarefp = chromarefpOwner.get();
            const std::unique_ptr<float[]> lumarefpOwner(new float[sizespot]);
            float *lumarefp = lumarefpOwner.get();
            const std::unique_ptr<float[]> fabrefpOwner(new float[sizespot]);
            float *fabrefp = fabrefpOwner.get();
            //new controls mainfp and scopefp with multi spots
            const std::unique_ptr<int[]> mainfpOwner(new int[sizespot]);
            int *mainfp = mainfpOwner.get();
            const std::unique_ptr<int[]> scopefpOwner(new int[sizespot]);
            int *scopefp = scopefpOwner.get();
            
            const std::unique_ptr<bool[]> autocontrastOwner(new bool[sizespot]);
            bool *autocontrast = autocontrastOwner.get();

#ifdef RT_AI_MASKING
            // Compute AI segmentation masks once for all spots (if any spot uses AI masking)
            if (getAISegmentationEngine().isInitialized()) {
                bool needAIMask = false;
                for (int s = 0; s < sizespot && !needAIMask; ++s) {
                    needAIMask = params->locallab.spots.at(s).useAIMask;
                }
                if (needAIMask) {
                    requestAIMasksForPass();
                }
            }
#endif

            const int selected = params->locallab.selspot;
            const bool canReuse = selected > 0 && selected < sizespot && !isShowingMaskView()
                && !std::getenv("STEEP_NO_LOCALLAB_PREFIX") && !std::getenv("STEEP_NO_OVERVIEW_PREFIX")
                && size_t(pW) * pH <= 4000000;
            std::uint64_t source = 0;
            std::uint64_t generation = 0;
            int firstSpot = 0;
            const auto references = [&]() {
                std::vector<float> values;
                for (const auto* v : {&huerefs, &huerefblurs, &chromarefblurs, &lumarefblurs, &chromarefs,
                                      &lumarefs, &sobelrefs, &avgs, &meantms, &stdtms, &meanretis, &stdretis}) {
                    values.insert(values.end(), v->begin(), v->begin() + selected);
                }
                return values;
            };
            std::unique_ptr<procparams::ProcParams> key;
            if (canReuse) {
                source = localPreviewFingerprint(*oprevl);
#ifdef RT_AI_MASKING
                generation = AIMaskCache::getInstance().getGeneration();
#endif
                key.reset(new procparams::ProcParams(*params));
                key->locallab.spots.resize(selected);
                if (overviewPrefix_) {
                    const auto& c = *overviewPrefix_;
                    if (c.count == sizespot && c.skip == scale && c.fullW == fw && c.fullH == fh
                            && c.pixels->W == pW && c.pixels->H == pH && c.source == source
                            && c.generation == generation && c.key == *key && c.refs == references()) {
                        std::copy(c.hue.begin(), c.hue.end(), huerefp);
                        std::copy(c.chroma.begin(), c.chroma.end(), chromarefp);
                        std::copy(c.luminance.begin(), c.luminance.end(), lumarefp);
                        std::copy(c.fab.begin(), c.fab.end(), fabrefp);
                        locallretiminmax = c.locallretiminmax;
                        locallcielc = c.locallcielc;
                        locallshgshbw = c.locallshgshbw;
                        locallshgshbw2 = c.locallshgshbw2;
                        locallsetlc = c.locallsetlc;
                        locallciesig = c.locallciesig;
                        locallshmichbw = c.locallshmichbw;
                        firstSpot = selected;
                        traceStage("overview-prefix-hit");
                    }
                }
            }
            if (!firstSpot) {
                overviewPrefix_.reset();
            }
            LabImage* startImage = firstSpot ? overviewPrefix_->pixels.get() : oprevl;
            nprevl->CopyFrom(startImage);
            // Lab_Local only reads lastorig for Merge with previous (mfou).
            // The first spot already has an immutable input, including on a hit.
            LabImage* lastorigimp = startImage;
            for (int sp = firstSpot; sp < sizespot; ++sp) {
                if (canReuse && !firstSpot && sp == selected) {
                    // Some legacy local tools rewrite their own parameters
                    // during evaluation. Never cache across those mutations.
                    if (std::equal(key->locallab.spots.begin(), key->locallab.spots.end(),
                                   params->locallab.spots.begin())) {
                        auto checkpoint = std::make_shared<OverviewPrefix>();
                        auto& c = *checkpoint;
                        c.pixels.reset(new LabImage(*nprevl, true));
                        c.key = *key;
                        c.count = sizespot;
                        c.skip = scale;
                        c.fullW = fw;
                        c.fullH = fh;
                        c.source = source;
                        c.generation = generation;
                        c.refs = references();
                        c.hue.assign(huerefp, huerefp + sp);
                        c.chroma.assign(chromarefp, chromarefp + sp);
                        c.luminance.assign(lumarefp, lumarefp + sp);
                        c.fab.assign(fabrefp, fabrefp + sp);
                        c.locallretiminmax = locallretiminmax;
                        c.locallcielc = locallcielc;
                        c.locallshgshbw = locallshgshbw;
                        c.locallshgshbw2 = locallshgshbw2;
                        c.locallsetlc = locallsetlc;
                        c.locallciesig = locallciesig;
                        c.locallshmichbw = locallshmichbw;
                        overviewPrefix_ = std::move(checkpoint);
                    }
                }

                if (params->locallab.spots.at(sp).equiltm  && params->locallab.spots.at(sp).exptonemap) {
                    savenormtm.reset(new LabImage(*oprevl, true));
                }

                if (params->locallab.spots.at(sp).equilret  && params->locallab.spots.at(sp).expreti) {
                    savenormreti.reset(new LabImage(*oprevl, true));
                }
                
               // if(params->locallab.spots.at(sp).colorscope != 30) {//compatibility with old method in controlspotpanel to change scope - default value 30
               //     scopefp[sp]= params->locallab.spots.at(sp).colorscope;
               // }
                
                // Set local curves of current spot to LUT
                locRETgainCurve.Set(params->locallab.spots.at(sp).localTgaincurve);
                locRETtransCurve.Set(params->locallab.spots.at(sp).localTtranscurve);
                const bool LHutili = loclhCurve.Set(params->locallab.spots.at(sp).LHcurve);
                const bool HHutili = lochhCurve.Set(params->locallab.spots.at(sp).HHcurve);
                const bool CHutili = locchCurve.Set(params->locallab.spots.at(sp).CHcurve);
                const bool HHutilijz = lochhCurvejz.Set(params->locallab.spots.at(sp).HHcurvejz);
                const bool CHutilijz = locchCurvejz.Set(params->locallab.spots.at(sp).CHcurvejz);
                const bool LHutilijz = loclhCurvejz.Set(params->locallab.spots.at(sp).LHcurvejz);
                const bool lcmasutili = locccmasCurve.Set(params->locallab.spots.at(sp).CCmaskcurve);
                const bool llmasutili = locllmasCurve.Set(params->locallab.spots.at(sp).LLmaskcurve);
                const bool lhmasutili = lochhmasCurve.Set(params->locallab.spots.at(sp).HHmaskcurve);
                const bool lhhmasutili = lochhhmasCurve.Set(params->locallab.spots.at(sp).HHhmaskcurve);
                const bool lhhmascieutili = lochhhmascieCurve.Set(params->locallab.spots.at(sp).HHhmaskciecurve);
                const bool llmasexputili = locllmasexpCurve.Set(params->locallab.spots.at(sp).LLmaskexpcurve);
                const bool lcmasexputili = locccmasexpCurve.Set(params->locallab.spots.at(sp).CCmaskexpcurve);
                const bool lhmasexputili = lochhmasexpCurve.Set(params->locallab.spots.at(sp).HHmaskexpcurve);
                const bool llmasSHutili = locllmasSHCurve.Set(params->locallab.spots.at(sp).LLmaskSHcurve);
                const bool lcmasSHutili = locccmasSHCurve.Set(params->locallab.spots.at(sp).CCmaskSHcurve);
                const bool lhmasSHutili = lochhmasSHCurve.Set(params->locallab.spots.at(sp).HHmaskSHcurve);
                const bool llmasvibutili = locllmasvibCurve.Set(params->locallab.spots.at(sp).LLmaskvibcurve);
                const bool lcmasvibutili = locccmasvibCurve.Set(params->locallab.spots.at(sp).CCmaskvibcurve);
                const bool lhmasvibutili = lochhmasvibCurve.Set(params->locallab.spots.at(sp).HHmaskvibcurve);
                const bool llmascbutili = locllmascbCurve.Set(params->locallab.spots.at(sp).LLmaskcbcurve);
                const bool lcmascbutili = locccmascbCurve.Set(params->locallab.spots.at(sp).CCmaskcbcurve);
                const bool lhmascbutili = lochhmascbCurve.Set(params->locallab.spots.at(sp).HHmaskcbcurve);
                const bool llmaslcutili = locllmaslcCurve.Set(params->locallab.spots.at(sp).LLmasklccurve);
                const bool lcmaslcutili = locccmaslcCurve.Set(params->locallab.spots.at(sp).CCmasklccurve);
                const bool lhmaslcutili = lochhmaslcCurve.Set(params->locallab.spots.at(sp).HHmasklccurve);
                const bool llmasretiutili = locllmasretiCurve.Set(params->locallab.spots.at(sp).LLmaskreticurve);
                const bool lcmasretiutili = locccmasretiCurve.Set(params->locallab.spots.at(sp).CCmaskreticurve);
                const bool lhmasretiutili = lochhmasretiCurve.Set(params->locallab.spots.at(sp).HHmaskreticurve);
                const bool llmastmutili = locllmastmCurve.Set(params->locallab.spots.at(sp).LLmasktmcurve);
                const bool lcmastmutili = locccmastmCurve.Set(params->locallab.spots.at(sp).CCmasktmcurve);
                const bool lhmastmutili = lochhmastmCurve.Set(params->locallab.spots.at(sp).HHmasktmcurve);
                const bool llmasblutili = locllmasblCurve.Set(params->locallab.spots.at(sp).LLmaskblcurve);
                const bool lcmasblutili = locccmasblCurve.Set(params->locallab.spots.at(sp).CCmaskblcurve);
                const bool lhmasblutili = lochhmasblCurve.Set(params->locallab.spots.at(sp).HHmaskblcurve);
                const bool llmaslogutili = locllmaslogCurve.Set(params->locallab.spots.at(sp).LLmaskcurveL);
                const bool lcmaslogutili = locccmaslogCurve.Set(params->locallab.spots.at(sp).CCmaskcurveL);
                const bool lhmaslogutili = lochhmaslogCurve.Set(params->locallab.spots.at(sp).HHmaskcurveL);
                const bool llmascieutili = locllmascieCurve.Set(params->locallab.spots.at(sp).LLmaskciecurve);
                const bool lcmascieutili = locccmascieCurve.Set(params->locallab.spots.at(sp).CCmaskciecurve);
                const bool lhmascieutili = lochhmascieCurve.Set(params->locallab.spots.at(sp).HHmaskciecurve);
                const bool lcmas_utili = locccmas_Curve.Set(params->locallab.spots.at(sp).CCmask_curve);
                const bool llmas_utili = locllmas_Curve.Set(params->locallab.spots.at(sp).LLmask_curve);
                const bool lhmas_utili = lochhmas_Curve.Set(params->locallab.spots.at(sp).HHmask_curve);
                const bool lhhmas_utili = lochhhmas_Curve.Set(params->locallab.spots.at(sp).HHhmask_curve);
                const bool lmasutiliblwav = loclmasCurveblwav.Set(params->locallab.spots.at(sp).LLmaskblcurvewav);
                const bool lmasutilicolwav = loclmasCurvecolwav.Set(params->locallab.spots.at(sp).LLmaskcolcurvewav);
                const bool lmasutiliciewav = loclmasCurveciewav.Set(params->locallab.spots.at(sp).LLmaskciecurvewav);
                const bool locwavutili = locwavCurve.Set(params->locallab.spots.at(sp).locwavcurve);
                const bool locwavutilijz = locwavCurvejz.Set(params->locallab.spots.at(sp).locwavcurvejz);
                const bool loclevwavutili = loclevwavCurve.Set(params->locallab.spots.at(sp).loclevwavcurve);
                const bool locconwavutili = locconwavCurve.Set(params->locallab.spots.at(sp).locconwavcurve);
                const bool loccompwavutili = loccompwavCurve.Set(params->locallab.spots.at(sp).loccompwavcurve);
                const bool loccomprewavutili = loccomprewavCurve.Set(params->locallab.spots.at(sp).loccomprewavcurve);
                const bool locwavhueutili = locwavCurvehue.Set(params->locallab.spots.at(sp).locwavcurvehue);
                const bool locwavhueutilicont = locwavCurvehuecont.Set(params->locallab.spots.at(sp).locwavcurvehuecont);
                const bool locwavdenutili = locwavCurveden.Set(params->locallab.spots.at(sp).locwavcurveden);
                const bool locedgwavutili = locedgwavCurve.Set(params->locallab.spots.at(sp).locedgwavcurve);
                const bool lmasutili_wav = loclmasCurve_wav.Set(params->locallab.spots.at(sp).LLmask_curvewav);
                const bool locallutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).llcurve, lllocalcurve, sca);
                const bool localclutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).clcurve, cllocalcurve, sca);
                const bool locallcutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).lccurve, lclocalcurve, sca);
                const bool localcutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).cccurve, cclocalcurve, sca);
                const bool localrgbutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).rgbcurve, rgblocalcurve, sca);
                const bool localexutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).excurve, exlocalcurve, sca);
                const bool localmaskutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskcurve, lmasklocalcurve, sca);
                const bool localmaskexputili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskexpcurve, lmaskexplocalcurve, sca);
                const bool localmaskSHutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).LmaskSHcurve, lmaskSHlocalcurve, sca);
              //  const bool localghsutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).ghscurve, ghslocalcurve, sca);
                const bool localmaskvibutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskvibcurve, lmaskviblocalcurve, sca);
                const bool localmasktmutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmasktmcurve, lmasktmlocalcurve, sca);
                const bool localmaskretiutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskreticurve, lmaskretilocalcurve, sca);
                const bool localmaskcbutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskcbcurve, lmaskcblocalcurve, sca);
                const bool localmaskblutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskblcurve, lmaskbllocalcurve, sca);
                const bool localmasklcutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmasklccurve, lmasklclocalcurve, sca);
                const bool localmasklogutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).LmaskcurveL, lmaskloglocalcurve, sca);
                const bool localmask_utili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmask_curve, lmasklocal_curve, sca);
                const bool localmaskcieutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).Lmaskciecurve, lmaskcielocalcurve, sca);
                const bool localcieutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).ciecurve, cielocalcurve, sca);
                const bool localcieutili2 = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).ciecurve2, cielocalcurve2, sca);
                const bool localjzutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).jzcurve, jzlocalcurve, sca);
                const bool localczutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).czcurve, czlocalcurve, sca);
                const bool localczjzutili = CurveFactory::diagonalCurve2Lut(params->locallab.spots.at(sp).czjzcurve, czjzlocalcurve, sca);
                double ecomp = params->locallab.spots.at(sp).expcomp;
                double black = params->locallab.spots.at(sp).black;
                double hlcompr = params->locallab.spots.at(sp).hlcompr;
                double hlcomprthresh = params->locallab.spots.at(sp).hlcomprthresh;
                double shcompr = params->locallab.spots.at(sp).shcompr;
                double br = params->locallab.spots.at(sp).lightness;
                double cont = params->locallab.spots.at(sp).contrast;
                float contsig = params->locallab.spots.at(sp).contsigqcie;
            
                float lightsig = params->locallab.spots.at(sp).lightsigqcie;
          
                if (black < 0. && params->locallab.spots.at(sp).expMethod == "pde") {
                    black *= 1.5;
                }

                // Reference parameters computation
                if (params->locallab.spots.at(sp).spotMethod == "exc") {
                    ipf.calc_ref(sp, reserv.get(), reserv.get(), 0, 0, pW, pH, scale, huerefblu, chromarefblu, lumarefblu, huere, chromare, lumare, sobelre, avge, locwavCurveden, locwavdenutili);
                } else {
                    ipf.calc_ref(sp, nprevl, nprevl, 0, 0, pW, pH, scale, huerefblu, chromarefblu, lumarefblu, huere, chromare, lumare, sobelre, avge, locwavCurveden, locwavdenutili);
                }

                meantme = 0.f;
                stdtme = 0.f;
                meanretie = 0.f;
                stdretie = 0.f;
                float fab = 1.f;
                float maxicam = -1000.f;
                float rdx, rdy, grx, gry, blx, bly = 0.f;
                float meanx, meany, meanxe, meanye, maxdat = 0.f;
                int ill = 2;
                int prim = 3;
                bool istm = params->locallab.spots.at(sp).equiltm  && params->locallab.spots.at(sp).exptonemap;
                bool isreti = params->locallab.spots.at(sp).equilret  && params->locallab.spots.at(sp).expreti;
                //preparation for mean and sigma on current RT-spot
                float locx = 0.f;
                float locy = 0.f;
                float locxl = 0.f;
                float locyt = 0.f;
                float centx = 0.f;
                float centy = 0.f;
                float ysta = 0.f;
                float yend = 1.f;
                float xsta = 0.f;
                float xend = 1.f;

                if (istm || isreti) {
                    locx = params->locallab.spots.at(sp).loc.at(0) / 2000.0;
                    locy = params->locallab.spots.at(sp).loc.at(2) / 2000.0;
                    locxl = params->locallab.spots.at(sp).loc.at(1) / 2000.0;
                    locyt = params->locallab.spots.at(sp).loc.at(3) / 2000.0;
                    centx = params->locallab.spots.at(sp).centerX / 2000.0 + 0.5;
                    centy = params->locallab.spots.at(sp).centerY / 2000.0 + 0.5;
                    ysta = std::max(static_cast<float>(centy - locyt), 0.f);
                    yend = std::min(static_cast<float>(centy + locy), 1.f);
                    xsta = std::max(static_cast<float>(centx - locxl), 0.f);
                    xend = std::min(static_cast<float>(centx + locx), 1.f);
                }

                int ww = nprevl->W;
                int hh = nprevl->H;
                int xxs = xsta * ww;
                int xxe = xend * ww;
                int yys = ysta * hh;
                int yye = yend * hh;

                if (istm) { //calculate mean and sigma on full image for RT-spot use by normalize_mean_dt
                    ipf.mean_sig(nprevl->L, meantme, stdtme, xxs, xxe, yys, yye);
                }

                if (isreti) { //calculate mean and sigma on full image for RT-spot use by normalize_mean_dt
                    ipf.mean_sig(nprevl->L, meanretie, stdretie, xxs, xxe, yys, yye) ;
                }

                double huerblu = huerefblurs[sp] = huerefblu;
                double chromarblu = chromarefblurs[sp] = chromarefblu;
                double lumarblu = lumarefblurs[sp] = lumarefblu;
                double huer = huerefs[sp] = huere;
                double chromar = chromarefs[sp] = chromare;
                double lumar = lumarefs[sp] = lumare ;
                double sobeler = sobelrefs[sp] = sobelre;
                float avg = avgs[sp] = avge;
                float meantm = meantms[sp] = meantme;
                float stdtm = stdtms[sp] = stdtme;
                float meanreti = meanretis[sp] = meanretie;
                float stdreti = stdretis[sp] = stdretie;
                huerefp[sp] = huer;
                chromarefp[sp] = chromar;
                lumarefp[sp] = lumar;
                
                autocontrast[sp] = params->locallab.spots.at(sp).deconvAutoshar;


                CurveFactory::complexCurvelocal(ecomp, black / 65535., hlcompr, hlcomprthresh, shcompr, br, cont, lumar,
                                                hltonecurveloc, shtonecurveloc, tonecurveloc, lightCurveloc, avg,
                                                sca);

                // Save Locallab mask curve references for current spot
                // Locallab tools computation
                /* Notes:
                 * - shbuffer is used as nullptr
                 */

                // Locallab mask is only showed in detailed image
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
                float sharc = 0.f;
                float denocont = 0.f;
                int ghsbpwp[2] = {0, 0};
                float ghsbpwpvalue[2] = {0.f, 1.f};                
                float savmadl[21];//just to intialize, not used here - but in dcrop.cc
                float ghsbwslider[2] = {0.f, 1.f};// Black and white point auto sliders
                float ghssym = 0.f;//info symmetry point
                float ghsmid = 0.f;//info estimated men luminance (Mid grey) %
                float ghsmaxrgb = 0.f;//info maximum RGB data after GHS
                float ghs3sig = 0.f;//Info 3 standard deviations
                float ghscolor[4] = {0.f, 0.f, 0.f, 0.f};
                bool ghsauto = params->locallab.spots.at(sp).ghs_autobw;
                bool ghsautsp = false;//SP auto
                float michbwslider[2] = {0.f, 1.f};// Black and white point auto sliders : added to facilitate a possible modification requested by users, but is not currently in use

                Glib::ustring prof = params->icm.workingProfile;
                if(params->locallab.spots.at(sp).complexcie == 2) {
                    params->locallab.spots.at(sp).primMethod = prof;//in Basic mode set to Working profile
                }
                float slopeg = 1.f;
                bool linkrgb = true;
                    
                ipf.Lab_Local(3, sp, (float**)shbuffer, nprevl, nprevl, reserv.get(), savenormtm.get(), savenormreti.get(), lastorigimp, fw, fh, 0, 0, pW, pH, pW, pH, pW, pH,  scale, locRETgainCurve, locRETtransCurve,
                              lllocalcurve, locallutili,
                              cllocalcurve, localclutili,
                              lclocalcurve, locallcutili,
                              loclhCurve,  lochhCurve, locchCurve,
                              lochhCurvejz, locchCurvejz, loclhCurvejz,
                              lmasklocalcurve, localmaskutili,
                              lmaskexplocalcurve, localmaskexputili,
                              lmaskSHlocalcurve, localmaskSHutili,
                              lmaskviblocalcurve, localmaskvibutili,
                              lmasktmlocalcurve, localmasktmutili,
                              lmaskretilocalcurve, localmaskretiutili,
                              lmaskcblocalcurve, localmaskcbutili,
                              lmaskbllocalcurve, localmaskblutili,
                              lmasklclocalcurve, localmasklcutili,
                              lmaskloglocalcurve, localmasklogutili,
                              lmasklocal_curve, localmask_utili,
                              lmaskcielocalcurve, localmaskcieutili,
                              cielocalcurve, localcieutili,
                              cielocalcurve2, localcieutili2,
                              jzlocalcurve, localjzutili,
                              czlocalcurve, localczutili,
                              czjzlocalcurve, localczjzutili,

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
                              locccmascieCurve, lcmascieutili, locllmascieCurve, llmascieutili, lochhmascieCurve, lhmascieutili,

                              lochhhmas_Curve, lhhmas_utili,
                              loclmasCurveblwav, lmasutiliblwav,
                              loclmasCurvecolwav, lmasutilicolwav,
                              loclmasCurveciewav, lmasutiliciewav,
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
                              loclmasCurve_wav, lmasutili_wav,
                              LHutili, HHutili, CHutili, HHutilijz, CHutilijz, LHutilijz, cclocalcurve, localcutili, rgblocalcurve, localrgbutili, localexutili, exlocalcurve, hltonecurveloc, shtonecurveloc, tonecurveloc, lightCurveloc,
                              huerblu, chromarblu, lumarblu, huer, chromar, lumar, sobeler, lastsav,
                              // Main preview: always pass false/0 for mask visibility flags.
                              // Mask overlays are only shown in the detail crop (dcrop.cc).
                              // Passing real values here would replace actual edits with mask visualizations.
                              false, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                              0, 0, 0,
                              minCD, maxCD, mini, maxi, Tmean, Tsigma, Tmin, Tmax,
                              meantm, stdtm, meanreti, stdreti, fab, maxicam, rdx, rdy, grx, gry, blx, bly, meanx, meany, meanxe, meanye, maxdat, prim, ill, contsig, lightsig, slopeg, linkrgb,
                              resi, sharc, denocont, ghsbpwp, ghsbpwpvalue, savmadl, ghsbwslider, ghssym, ghsautsp, ghscolor, ghsmid, ghsmaxrgb, ghs3sig, michbwslider);

                fabrefp[sp] = fab;
                //Illuminant
                float w_x = 0.3f;
                float w_y = 0.3f;
                if(ill == 2) {
                    w_x = 0.3457f;
                    w_y = 0.3585f;
                } else if(ill == 4) {
                    w_x = 0.3217f;
                    w_y = 0.3377f;
                } else if(ill == 5) {
                    w_x = 0.3127f;
                    w_y = 0.3290f;
                } else if(ill == 1) {
                    w_x = 0.376137f;
                    w_y = 0.374021f;
                } else if(ill == 3) {
                    w_x = 0.332424f;
                    w_y = 0.347426f;
                } else if(ill == 6) {
                    w_x = 0.293756f;
                    w_y = 0.309185f;
                } else if(ill == 7) {//D120
                    w_x = 0.269669f;                 
                    w_y = 0.28078f;
                } else if(ill == 8) {//stdA
                    w_x = 0.447573f;
                    w_y = 0.407440f;
                } else if(ill == 9) {//2000K
                    w_x = 0.526591f;
                    w_y = 0.41331f;
                } else if(ill == 10) {//1500K
                    w_x = 0.585703f;
                    w_y = 0.393157f;
                } else if(ill == 20) {
                    w_x = 0.333333f;
                    w_y = 0.333333f;
                }
                //move white-point in GUI
                double refin = params->locallab.spots.at(sp).refi;
                double arefi = (w_y - meany) / (w_x - meanx);
                double brefi = w_y - arefi * w_x;
                double scalrefi = meanx - w_x;
                w_x = w_x + scalrefi * refin;
                w_y = w_x * arefi + brefi;
              
      
      
                if (istm) { //calculate mean and sigma on full image for use by normalize_mean_dt
                    float meanf = 0.f;
                    float stdf = 0.f;
                    ipf.mean_sig(savenormtm->L, meanf, stdf, xxs, xxe, yys, yye);

                    //using 2 unused variables  noiselumc and softradiustm
                    params->locallab.spots.at(sp).noiselumc = (int) meanf;
                    params->locallab.spots.at(sp).softradiustm = stdf ;
                }

                if (isreti) { //calculate mean and sigma on full image for use by normalize_mean_dt
                    float meanf = 0.f;
                    float stdf = 0.f;
                    ipf.mean_sig(savenormreti->L, meanf, stdf, xxs, xxe, yys, yye);
                    //using 2 unused variables  sensihs and sensiv
                    params->locallab.spots.at(sp).sensihs = (int) meanf;
                    params->locallab.spots.at(sp).sensiv = (int) stdf;
                }


                if (sp + 1u < params->locallab.spots.size()
                        && params->locallab.spots[sp + 1].merMethod == "mfou") {
                    lastorigimp = reuseLabCopy(locallabLastOrigBuf_, *nprevl).get();
                }

                // Save Locallab Retinex min/max for current spot
                LocallabListener::locallabRetiMinMax retiMinMax;
                retiMinMax.cdma = maxCD;
                retiMinMax.cdmin = minCD;
                retiMinMax.mini = mini;
                retiMinMax.maxi = maxi;
                retiMinMax.Tmean = Tmean;
                retiMinMax.Tsigma = Tsigma;
                retiMinMax.Tmin = Tmin;
                retiMinMax.Tmax = Tmax;
                locallretiminmax.push_back(retiMinMax);

                //save Locallab CIE primaries and white for current spot
                LocallabListener::locallabcieLC loccielc;
                loccielc.redxlc = rdx;
                loccielc.redylc = rdy;
                loccielc.grexlc = grx;
                loccielc.greylc = gry;
                loccielc.bluxlc = blx;
                loccielc.bluylc = bly;
                loccielc.wxlc = w_x;
                loccielc.wylc = w_y;
                loccielc.meanxlc = meanx;
                loccielc.meanylc = meany;
                loccielc.meanxelc = meanxe;
                loccielc.meanyelc = meanye;
                loccielc.slopeglc = slopeg;
                loccielc.linkrgblc = linkrgb;
                locallcielc.push_back(loccielc);

                LocallabListener::locallabcieSIG locciesig;
                locciesig.contsigq = contsig;
                locciesig.lightsigq = lightsig;
                locallciesig.push_back(locciesig);

                LocallabListener::locallabshGHSbw2 locshghsbw2;//ghs sliders Black and white point
                    for(int j = 0; j < 2; j++) {
                        locshghsbw2.ghsbw_slider[j] = ghsbwslider[j];
                    }
                    locshghsbw2.ghs_auto = ghsauto;
                locallshgshbw2.push_back(locshghsbw2);



                LocallabListener::locallabshGHSbw locshghsbw;//ghs Black and white point infos, SP, middle grey, max RGB
                    for(int j = 0; j < 2; j++) {
                        locshghsbw.ghsbw[j] = ghsbpwp[j];
                        locshghsbw.ghsbwvalue[j] = ghsbpwpvalue[j];
                    }
                    locshghsbw.ghs_sym = ghssym;
                    locshghsbw.ghs_mid = ghsmid;
                    locshghsbw.ghs_maxrgb = ghsmaxrgb;
                    locshghsbw.ghs_3sig = ghs3sig;
                    locshghsbw.ghs_color[0] = ghscolor[0];
                    locshghsbw.ghs_color[1] = ghscolor[1];
                    locshghsbw.ghs_color[2] = ghscolor[2];
                    locshghsbw.ghs_color[3] = ghscolor[3];
                    locshghsbw.autoSP =  ghsautsp;//SP auto
                    locshghsbw.ghs_auto = ghsauto;
                locallshgshbw.push_back(locshghsbw);

                const bool michblack = params->locallab.spots.at(sp).mich_black;//Linear Subtract Black point
                const bool michwhite = params->locallab.spots.at(sp).mich_white;//Linear White point
                bool calculatbw = false;
                calculatbw = michblack || michwhite;

                LocallabListener::locallabshMICHbw locshmich_bw;
                    for(int j = 0; j < 2; j++) {
                        locshmich_bw.mich_slider[j] = michbwslider[j];
                    }
                    locshmich_bw.mich_auto = calculatbw;

                locallshmichbw.push_back(locshmich_bw);

                // Recalculate references after
                if (params->locallab.spots.at(sp).spotMethod == "exc") {
                    ipf.calc_ref(sp, reserv.get(), reserv.get(), 0, 0, pW, pH, scale, huerefblu, chromarefblu, lumarefblu, huer, chromar, lumar, sobeler, avg, locwavCurveden, locwavdenutili);
                } else {
                    ipf.calc_ref(sp, nprevl, nprevl, 0, 0, pW, pH, scale, huerefblu, chromarefblu, lumarefblu, huer, chromar, lumar, sobeler, avg, locwavCurveden, locwavdenutili);
                }

                // Update Locallab reference values according to recurs parameter
                if (params->locallab.spots.at(sp).recurs) {
                    huerefp[sp] = huer;
                    chromarefp[sp] = chromar;
                    lumarefp[sp] = lumar;
                    fabrefp[sp] = fab;

                }
                
                // new used linked to global and scope 
                mainfp[sp] = 0;
                if (params->locallab.spots.at(sp).spotMethod == "main") {
                    mainfp[sp] = 3;
                } else if (params->locallab.spots.at(sp).spotMethod == "full") {
                    mainfp[sp] = 2;
                }
                //keep using tools
                bool iscolor = params->locallab.spots.at(sp).expcolor;
                bool issh = params->locallab.spots.at(sp).expshadhigh;
                bool isvib = params->locallab.spots.at(sp).expvibrance;
                bool isexpos = params->locallab.spots.at(sp).expexpose;
                bool issoft = params->locallab.spots.at(sp).expsoft;
                bool isblur = params->locallab.spots.at(sp).expblur;
                bool istom = params->locallab.spots.at(sp).exptonemap;
                bool isret = params->locallab.spots.at(sp).expreti;
                bool issharp = params->locallab.spots.at(sp).expsharp;
                bool iscont = params->locallab.spots.at(sp).expcontrast;
                bool iscbdl = params->locallab.spots.at(sp).expcbdl;
                bool islog = params->locallab.spots.at(sp).explog;
                bool ismas = params->locallab.spots.at(sp).expmask;
                bool isci = params->locallab.spots.at(sp).expcie;
              // bool isset = iscolor || issh || isvib;
                
                //set select spot settings 
                LocallabListener::locallabsetLC locsetlc;
                locsetlc.mainf = mainfp[sp];
                locsetlc.iscolo = iscolor;
                locsetlc.iss = issh;
                locsetlc.isvi = isvib;
                locsetlc.isexpo = isexpos;
                locsetlc.issof = issoft;
                locsetlc.isblu = isblur;
                locsetlc.isto = istom;
                locsetlc.isre = isret;
                locsetlc.isshar = issharp;
                locsetlc.iscon = iscont;
                locsetlc.iscbd = iscbdl;
                locsetlc.islo = islog;
                locsetlc.isma = ismas;
                locsetlc.isci = isci;
                locallsetlc.push_back(locsetlc);
                
                LocallabListener* const locall = locallListener;
                if (!destroying && locall) {
                    locall->refChanged2(huerefp, chromarefp, lumarefp, fabrefp, params->locallab.selspot);
                    locall->minmaxChanged(locallretiminmax, params->locallab.selspot);
                    if (params->locallab.spots.at(sp).expprecam) {
                        locall->cieChanged(locallcielc,params->locallab.selspot);
                    }
                    locall->sigChanged(locallciesig,params->locallab.selspot);

                    if (params->locallab.spots.at(sp).expshadhigh && params->locallab.spots.at(sp).shMethod == "ghs") {
                        locall->ghsbw2Changed(locallshgshbw2,params->locallab.selspot);//Black and White point slider
                    }

                    if (params->locallab.spots.at(sp).expshadhigh && params->locallab.spots.at(sp).shMethod == "ghs") {
                        locall->ghsbwChanged(locallshgshbw,params->locallab.selspot);//Black and White point infos, SP auto, Middle grey, max RGB
                    }

                    if (params->locallab.spots.at(sp).expshadhigh && params->locallab.spots.at(sp).shMethod == "micha") {
                        locall->michbwChanged(locallshmichbw,params->locallab.selspot);//Subtract Black and White point infos - Michaelis
                    }

                    /*
                    if(params->locallab.spots.at(sp).colorscope != 0) {//compatibility with old method in controlspotpanel
                            locallListener->scopeChangedcol(scopefp[sp], params->locallab.selspot, iscolor);
                            locallListener->scopeChangedsh(scopefp[sp], params->locallab.selspot, issh);
                            locallListener->scopeChangedvib(scopefp[sp], params->locallab.selspot, isvib);
                            locallListener->scopeChangedset(scopefp[sp], params->locallab.selspot, isset);
                            //params->locallab.spots.at(sp).colorscope = 30;
                    }
                   */
                   // if (mainfp[sp] >= 0) {//minimize call to idle register 
                        //used by Global fullimage.
                    locall->maiChanged(locallsetlc,params->locallab.selspot);
                   // }

                }
                
            }

            
            // Same trap as dcrop: oprevi may BE the cached transform buffer,
            // and writing locallab's result over it lets the next pass feed
            // the spot its own output. Give the result its own buffer instead
            // of invalidating the cache, so the transform stays reusable.
            // Always to its own buffer -- oprevi may alias orig_prev just as
            // easily as the transform cache, and both outlive the pass.
            if (!locallabPrev || locallabPrev->getWidth() != pW || locallabPrev->getHeight() != pH) {
                delete locallabPrev;
                locallabPrev = new Imagefloat(pW, pH);
            }

            ipf.lab2rgb(*nprevl, *locallabPrev, params->icm.workingProfile);
            oprevi = locallabPrev;
            //*************************************************************
            // end locallab
            //*************************************************************

        }
        traceStage("local-adjustments");
        if (standDown("stood-down-before-rgb-curves", false)) {
            return;
        }

        if (destroying) {
            return;
        }

        if ((todo & M_RGBCURVE) || (todo & M_CROP)) {
            //complexCurve also calculated pre-curves histogram depending on crop
            CurveFactory::complexCurve(params->toneCurve.expcomp, params->toneCurve.black / 65535.0,
                                       params->toneCurve.hlcompr, params->toneCurve.hlcomprthresh,
                                       params->toneCurve.shcompr, params->toneCurve.brightness, params->toneCurve.contrast,
                                       params->toneCurve.curve, params->toneCurve.curve2,
                                       vhist16, hltonecurve, shtonecurve, tonecurve, histToneCurve, customToneCurve1, customToneCurve2, 1);

            CurveFactory::RGBCurve(params->rgbCurves.rcurve, rCurve, 1);
            CurveFactory::RGBCurve(params->rgbCurves.gcurve, gCurve, 1);
            CurveFactory::RGBCurve(params->rgbCurves.bcurve, bCurve, 1);


            opautili = false;

            if (params->colorToning.enabled) {
                TMatrix wprof = ICCStore::getInstance()->workingSpaceMatrix(params->icm.workingProfile);
                double wp[3][3] = {
                    {wprof[0][0], wprof[0][1], wprof[0][2]},
                    {wprof[1][0], wprof[1][1], wprof[1][2]},
                    {wprof[2][0], wprof[2][1], wprof[2][2]}
                };
                params->colorToning.getCurves(ctColorCurve, ctOpacityCurve, wp, opautili);
                CurveFactory::diagonalCurve2Lut(params->colorToning.clcurve, clToningcurve, scale == 1 ? 1 : 16);
                CurveFactory::diagonalCurve2Lut(params->colorToning.cl2curve, cl2Toningcurve, scale == 1 ? 1 : 16);
            }

            if (params->blackwhite.enabled) {
                CurveFactory::curveBW(params->blackwhite.beforeCurve, params->blackwhite.afterCurve, vhist16bw, histToneCurveBW, beforeToneCurveBW, afterToneCurveBW, 1);
            }

            colourToningSatLimit = float (params->colorToning.satProtectionThreshold) / 100.f * 0.7f + 0.3f;
            colourToningSatLimitOpacity = 1.f - (float (params->colorToning.saturatedOpacity) / 100.f);

            int satTH = 80;
            int satPR = 30;
            int indi = 0;

            if (params->colorToning.enabled  && params->colorToning.autosat && params->colorToning.method != "LabGrid") { //for colortoning evaluation of saturation settings
                float moyS = 0.f;
                float eqty = 0.f;
                ipf.moyeqt(oprevi, moyS, eqty); //return image : mean saturation and standard dev of saturation
                //printf("moy=%f ET=%f\n", moyS,eqty);
                float satp = ((moyS + 1.5f * eqty) - 0.3f) / 0.7f; //1.5 sigma ==> 93% pixels with high saturation -0.3 / 0.7 convert to Hombre scale

                if (satp >= 0.92f) {
                    satp = 0.92f;    //avoid values too high (out of gamut)
                }

                if (satp <= 0.15f) {
                    satp = 0.15f;    //avoid too low values
                }

                //satTH=(int) 100.f*satp;
                //satPR=(int) 100.f*(moyS-0.85f*eqty);//-0.85 sigma==>20% pixels with low saturation
                colourToningSatLimit = 100.f * satp;
                satTH = (int) 100.f * satp;

                colourToningSatLimitOpacity = 100.f * (moyS - 0.85f * eqty); //-0.85 sigma==>20% pixels with low saturation
                satPR = (int) 100.f * (moyS - 0.85f * eqty);
            }

            AutoColorTonListener* const act = actListener;
            if (!destroying && act && params->colorToning.enabled) {
                if (params->blackwhite.enabled && params->colorToning.autosat) {
                    act->autoColorTonChanged(0, satTH, satPR);    //hide sliders only if autosat
                    indi = 0;
                } else {
                    if (params->colorToning.autosat) {
                        if (params->colorToning.method == "Lab") {
                            indi = 1;
                        } else if (params->colorToning.method == "RGBCurves") {
                            indi = 1;
                        } else if (params->colorToning.method == "RGBSliders") {
                            indi = 1;
                        } else if (params->colorToning.method == "Splico") {
                            indi = 2;
                        } else if (params->colorToning.method == "Splitlr") {
                            indi = 2;
                        }
                    }
                }
            }

            // NOTE: AI mask baseline save moved to end of processing pipeline (after all global steps)

            // if it's just crop we just need the histogram, no image updates
            if (todo & M_RGBCURVE) {
                //initialize rrm bbm ggm different from zero to avoid black screen in some cases
                double rrm = 33.;
                double ggm = 33.;
                double bbm = 33.;

                DCPProfileApplyState as;
                DCPProfile *dcpProf = imgsrc->getDCP(params->icm, as);

                if (destroying) {
                    return;
                }

                static std::mutex s_rgbProcMutex;
                std::lock_guard<std::mutex> rgbProcLock(s_rgbProcMutex);

                if (destroying) {
                    return;
                }

                const bool wantFilmTap = params->filmPresets.enabled && params->filmPresets.modelVersion >= 4;
                if (wantFilmTap) {
                    if (!filmLabTap || filmLabTap->getWidth() != oprevi->getWidth() || filmLabTap->getHeight() != oprevi->getHeight()) {
                        delete filmLabTap;
                        filmLabTap = new Imagefloat(oprevi->getWidth(), oprevi->getHeight());
                    }
                } else if (filmLabTap) {
                    delete filmLabTap;
                    filmLabTap = nullptr;
                }

                ipf.rgbProc(oprevi, oprevl, nullptr, hltonecurve, shtonecurve, tonecurve, params->toneCurve.saturation,
                            rCurve, gCurve, bCurve, colourToningSatLimit, colourToningSatLimitOpacity, ctColorCurve, ctOpacityCurve, opautili, clToningcurve, cl2Toningcurve, customToneCurve1, customToneCurve2, beforeToneCurveBW, afterToneCurveBW, rrm, ggm, bbm, bwAutoR, bwAutoG, bwAutoB, params->toneCurve.expcomp, params->toneCurve.hlcompr, params->toneCurve.hlcomprthresh, dcpProf, as, histToneCurve, 1, false, filmLabTap);

                AutoBWListener* const abw = abwListener;
                if (!destroying && params->blackwhite.enabled && params->blackwhite.autoc && abw) {
                    if (settings->verbose) {
                        printf("ImProcCoordinator / Auto B&W coefs:   R=%.2f   G=%.2f   B=%.2f\n", static_cast<double>(bwAutoR), static_cast<double>(bwAutoG), static_cast<double>(bwAutoB));
                    }

                    abw->BWChanged((float) rrm, (float) ggm, (float) bbm);
                }

                AutoColorTonListener* const act = actListener;
                if (!destroying && params->colorToning.enabled && params->colorToning.autosat && act) {
                    act->autoColorTonChanged(indi, (int) colourToningSatLimit, (int)colourToningSatLimitOpacity);  //change sliders autosat
                }

                // correct GUI black and white with value
            }
            traceStage("rgb-curves");

            //  ipf.Lab_Tile(oprevl, oprevl, scale);

            // compute L channel histogram
            int x1, y1, x2, y2;
            params->crop.mapToResized(pW, pH, scale, x1, x2,  y1, y2);
        }

//    lhist16(32768);
        if (todo & (M_LUMACURVE | M_CROP)) {
            LUTu lhist16(32768);
            lhist16.clear();
#ifdef _OPENMP
            const int numThreads = min(max(pW * pH / (int)lhist16.getSize(), 1), omp_get_max_threads());
            #pragma omp parallel num_threads(numThreads) if (numThreads>1)
#endif
            {
                LUTu lhist16thr(lhist16.getSize());
                lhist16thr.clear();
#ifdef _OPENMP
                #pragma omp for nowait
#endif

                for (int x = 0; x < pH; x++)
                    for (int y = 0; y < pW; y++) {
                        int pos = (int)(oprevl->L[x][y]);
                        lhist16thr[pos]++;
                    }

#ifdef _OPENMP
                #pragma omp critical
#endif
                lhist16 += lhist16thr;
            }
#ifdef _OPENMP
            static_cast<void>(numThreads);  // to silence cppcheck warning
#endif
            CurveFactory::complexLCurve(params->labCurve.brightness, params->labCurve.contrast, params->labCurve.lcurve, lhist16, lumacurve, histLCurve, scale == 1 ? 1 : 16, utili);
        }

        if (todo & M_LUMACURVE) {

            clcutili = CurveFactory::diagonalCurve2Lut(params->labCurve.clcurve, clcurve, scale == 1 ? 1 : 16);

            CurveFactory::complexsgnCurve(autili, butili, ccutili, cclutili, params->labCurve.acurve, params->labCurve.bcurve, params->labCurve.cccurve,
                                          params->labCurve.lccurve, chroma_acurve, chroma_bcurve, satcurve, lhskcurve, scale == 1 ? 1 : 16);
        }

        //scale = 1;

        if (standDown("stood-down-before-lab-detail", false)) {
            return;
        }

        if (!deferToneTail && ((todo & (M_LUMINANCE + M_COLOR)) || (todo & M_AUTOEXP))) {
            nprevl->CopyFrom(oprevl);
            histCCurve.clear();
            histLCurve.clear();

            if (params->colorToning.enabled && params->colorToning.method == "LabGrid") {
                ipf.colorToningLabGrid(nprevl, 0, nprevl->W, 0, nprevl->H, false);
            }

            ipf.colorGrading(nprevl, 0, nprevl->W, 0, nprevl->H, true);

            ipf.shadowsHighlights(nprevl, params->sh.enabled, params->sh.lab, params->sh.highlights, params->sh.shadows, params->sh.radius, scale, params->sh.htonalwidth, params->sh.stonalwidth);

            if (params->localContrast.enabled) {
                // Alberto's local contrast
                ipf.localContrast(nprevl, nprevl->L, params->localContrast, false, scale);
            }

            if (params->texture.enabled) {
                ipf.textureContrast(nprevl, params->texture, scale);
            }

            if (params->clarity.enabled) {
                ipf.clarityContrast(nprevl, params->clarity, scale);
            }

            if (params->lensBlur.enabled) {
                // The original look only (the depth model ran on the working
                // image, before the curves): a depth map some AI mask
                // already paid for, never estimated here.
                const auto sceneDepth = PartnerDepthStore::getInstance().peekSceneDepth(
                    imgsrc->getFileName().raw(), fw, fh, params->icm.workingProfile);
                ipf.lensBlur(nprevl, params->lensBlur, fw, fh, 0, 0, std::max(scale, 1), sceneDepth.get());
            }

            ipf.chromiLuminanceCurve(nullptr, pW, nprevl, nprevl, chroma_acurve, chroma_bcurve, satcurve, lhskcurve, clcurve, lumacurve, utili, autili, butili, ccutili, cclutili, clcutili, histCCurve, histLCurve);
            ipf.vibrance(nprevl, params->vibrance, params->toneCurve.hrenabled, params->icm.workingProfile);
            ipf.labColorCorrectionRegions(nprevl);

         //   if ((params->colorappearance.enabled && !params->colorappearance.tonecie) || (!params->colorappearance.enabled)) {
            if ((params->colorappearance.enabled && !params->colorappearance.tonecie) || (!cam02)) {
                ipf.EPDToneMap(nprevl, 0, scale);
            }

            if (params->dirpyrequalizer.cbdlMethod == "aft") {
              //  if (((params->colorappearance.enabled && !settings->autocielab) || (!params->colorappearance.enabled))) {
                if (((params->colorappearance.enabled && !settings->autocielab) || (!cam02))) {
                    ipf.dirpyrequalizer(nprevl, scale);
                }
            }

            wavcontlutili = CurveFactory::diagonalCurve2Lut(params->wavelet.wavclCurve, wavclCurve, scale == 1 ? 1 : 16);

            if ((params->wavelet.enabled)) {
                WaveletParams WaveParams = params->wavelet;
                WaveParams.getCurves(wavCLVCurve, wavdenoise, wavdenoiseh, wavblcurve, waOpacityCurveRG, waOpacityCurveSH, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL);
                int kall = 0;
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
                    //   WaveParams.showmask = false;
                    //   WaveParams.expclari = true;
                }

                if (WaveParams.softrad > 0.f) {
                    provradius.reset(new LabImage(*nprevl, true));
                }

                if ((WaveParams.ushamethod == "sharp" || WaveParams.ushamethod == "clari") && WaveParams.expclari && WaveParams.CLmethod != "all") {
                    provis = params->wavelet.CLmethod;
                    params->wavelet.CLmethod = "all";
                    ipf.ip_wavelet(nprevl, nprevl, kall, WaveParams, wavCLVCurve, wavdenoise, wavdenoiseh, wavblcurve, waOpacityCurveRG, waOpacityCurveSH, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL, wavclCurve, scale);
                    unshar.reset(new LabImage(*nprevl, true));

                    params->wavelet.CLmethod = provis;

                    WaveParams.expcontrast = false;
                    WaveParams.expchroma = false;
                    WaveParams.expedge = false;
                    WaveParams.expfinal = false;
                    WaveParams.exptoning = false;
                    WaveParams.expnoise = false;
                }

                ipf.ip_wavelet(nprevl, nprevl, kall, WaveParams, wavCLVCurve, wavdenoise, wavdenoiseh, wavblcurve, waOpacityCurveRG, waOpacityCurveSH, waOpacityCurveBY, waOpacityCurveW, waOpacityCurveWL, wavclCurve, scale);


                if ((WaveParams.ushamethod == "sharp" || WaveParams.ushamethod == "clari") && WaveParams.expclari && WaveParams.CLmethod != "all") {
                    WaveParams.expcontrast = procont;
                    WaveParams.expchroma = prochro;
                    WaveParams.expedge = proedge;
                    WaveParams.expfinal = profin;
                    WaveParams.exptoning = proton;
                    WaveParams.expnoise = pronois;

                    if (WaveParams.softrad > 0.f) {

                        array2D<float> ble(pW, pH);
                        array2D<float> guid(pW, pH);
                        std::unique_ptr<Imagefloat> tmpImageOwner(new Imagefloat(pW, pH));
                        Imagefloat *const tmpImage = tmpImageOwner.get();

#ifdef _OPENMP
                        #pragma omp parallel for
#endif

                        for (int ir = 0; ir < pH; ir++)
                            for (int jr = 0; jr < pW; jr++) {
                                float X, Y, Z;
                                float L = provradius->L[ir][jr];
                                float a = provradius->a[ir][jr];
                                float b = provradius->b[ir][jr];
                                Color::Lab2XYZ(L, a, b, X, Y, Z);

                                guid[ir][jr] = Y / 32768.f;
                                float La = nprevl->L[ir][jr];
                                float aa = nprevl->a[ir][jr];
                                float ba = nprevl->b[ir][jr];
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

                        float blur = 10.f / scale * (0.5f + 0.8f * WaveParams.softrad);
                        // rtengine::guidedFilter(guid, ble, ble, blur, 0.001, multiTh);
                        rtengine::guidedFilter(guid, ble, ble, blur, epsil, false);



#ifdef _OPENMP
                        #pragma omp parallel for
#endif

                        for (int ir = 0; ir < pH; ir++)
                            for (int jr = 0; jr < pW; jr++) {
                                float X = tmpImage->r(ir, jr);
                                float Y = 32768.f * ble[ir][jr];
                                float Z = tmpImage->b(ir, jr);
                                float L, a, b;
                                Color::XYZ2Lab(X, Y, Z, L, a, b);
                                nprevl->L[ir][jr] =  L;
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
                        mL = - 1.5f * mL;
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

                    if (WaveParams.showmask) {
                        mL0 = mC0 = -1.f;
                        indic = -1.f;
                        mL = fabs(mL);
                        mC = fabs(mC);
                        show = 1;
                    }

#ifdef _OPENMP
                    #pragma omp parallel for
#endif

                    for (int x = 0; x < pH; x++)
                        for (int y = 0; y < pW; y++) {
                            nprevl->L[x][y] = LIM((1.f + mL0) * (unshar->L[x][y]) + show * background - mL * indic * nprevl->L[x][y], 0.f, 32768.f);
                            nprevl->a[x][y] = (1.f + mC0) * (unshar->a[x][y]) - mC * indic * nprevl->a[x][y];
                            nprevl->b[x][y] = (1.f + mC0) * (unshar->b[x][y]) - mC * indic * nprevl->b[x][y];
                        }

                    unshar.reset();


                    /*
                                        if (WaveParams.softrad > 0.f) {
                                            array2D<float> ble(pW, pH);
                                            array2D<float> guid(pW, pH);
                    #ifdef _OPENMP
                                            #pragma omp parallel for
                    #endif

                                            for (int ir = 0; ir < pH; ir++)
                                                for (int jr = 0; jr < pW; jr++) {
                                                    ble[ir][jr] = (nprevl->L[ir][jr]  - provradius->L[ir][jr]) / 32768.f;
                                                    guid[ir][jr] = provradius->L[ir][jr] / 32768.f;
                                                }
                                            double epsilmax = 0.001;
                                            double epsilmin = 0.0001;
                                            double aepsil = (epsilmax - epsilmin) / 90.f;
                                            double bepsil = epsilmax - 100.f * aepsil;
                                            double epsil = aepsil * WaveParams.softrad + bepsil;

                                            float blur = 10.f / scale * (0.001f + 0.8f * WaveParams.softrad);
                                            // rtengine::guidedFilter(guid, ble, ble, blur, 0.001, multiTh);
                                            rtengine::guidedFilter(guid, ble, ble, blur, epsil, false);



                    #ifdef _OPENMP
                                            #pragma omp parallel for
                    #endif

                                            for (int ir = 0; ir < pH; ir++)
                                                for (int jr = 0; jr < pW; jr++) {
                                                    nprevl->L[ir][jr] =  provradius->L[ir][jr] + 32768.f * ble[ir][jr];
                                                }
                                        }
                    */
                    if (WaveParams.softrad > 0.f) {

                        provradius.reset();

                    }


                }

            }

            {
                FilmLabContext filmLabContext(0, 0, fw, fh, std::max(scale, 1), ImProcFunctions::filmLabSeed(imgsrc->getFileName()));
                filmLabContext.sceneTap = filmLabTap;
                if (imgsrc->getMetaData()) {
                    filmLabContext.clipLuminance = filmoptics::clipLuminance(static_cast<float>(imgsrc->getMetaData()->getFNumber()), static_cast<float>(imgsrc->getMetaData()->getShutterSpeed()), static_cast<float>(imgsrc->getMetaData()->getISOSpeed()));
                }
                filmLabContext.rgbSnapshot = oprevl;
                filmLabContext.interactive = resultValid && !highDetailNeeded && !crops.empty()
                    && !smartRepairPass_ && scale >= 2 && !std::getenv("STEEP_FULL_FILM_OVERVIEW");
                ipf.filmPresets(nprevl, params->filmPresets, filmLabContext);
                filmOverviewDegraded_ = filmLabContext.reducedOptics;
            }
            ipf.softLight(nprevl, params->softlight);

            // After the Lab curves and the film stage: those rewrite a/b, so
            // halation's warm tint was being flattened out when this ran
            // earlier alongside grain.
            if (params->lightEffects.enabled) {
                ipf.lightEffects(nprevl, params->lightEffects, fw, fh, std::max(scale, 1), &params->filmPresets);
            }

            // Grain is the last texture laid down: earlier, sharpening, the
            // Lab curves and Film Lab's diffusion all reshaped it.
            if (params->grain.enabled) {
                ipf.grainEffect(nprevl, params->grain, fw, fh, 0, 0, std::max(scale, 1), &params->filmPresets);
            }
            traceStage("film-lab");


            if (params->icm.workingTRC != ColorManagementParams::WorkingTrc::NONE && params->icm.trcExp) {
                const int GW = nprevl->W;
                const int GH = nprevl->H;
                std::unique_ptr<LabImage> provis;
                const float pres = 0.01f * params->icm.preser;
                if(params->icm.trcExp) {//local contrast
                    int level_hr = 7;
                    int maxlevpo = 9;
                    bool wavcurvecont = false;
                    WaveletParams WaveParams = params->wavelet;
                    ColorManagementParams Colparams = params->icm;
                    Colparams.getCurves(icmOpacityCurveWL);
                    ipf.complete_local_contrast(nprevl, nprevl, WaveParams,Colparams, icmOpacityCurveWL, scale, level_hr, maxlevpo, wavcurvecont);
                }

                if (pres > 0.f && params->icm.wprim != ColorManagementParams::Primaries::DEFAULT) {
                    provis.reset(new LabImage(GW, GH));
                    provis->CopyFrom(nprevl);
                }

                std::unique_ptr<Imagefloat> tmpImage1(new Imagefloat(GW, GH));
                std::unique_ptr<Imagefloat> tmpImage2(new Imagefloat(GW, GH));



                ipf.lab2rgb(*nprevl, *tmpImage1, params->icm.workingProfile);
                tmpImage1.get()->copyData(tmpImage2.get());

                const float gamtone = params->icm.wGamma;
                const float slotone = params->icm.wSlope;
                int illum = toUnderlying(params->icm.will);
                const int prim = toUnderlying(params->icm.wprim);

                Glib::ustring prof = params->icm.workingProfile;
                
                cmsHTRANSFORM dummy = nullptr;
                int ill = 0;
                bool gamutcontrol = params->icm.gamut;
                int catc = toUnderlying(params->icm.wcat);
                int locprim = 0;
                float rdx, rdy, grx, gry, blx, bly = 0.f;
                float meanx, meany, meanxe, meanye, maxdat = 0.f;
                const int midton = params->icm.wmidtcie;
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
                    ipf.toneEqualizer(tmpImage1.get(), params, prof, scale, false);
                }
                double p[6] = {0., 0., 0., 0., 0., 0.};

                ipf.workingtrc(0, tmpImage1.get(), tmpImage1.get(), GW, GH, -5, prof, 2.4, 12.92310, 0, ill, 0, 0,  rdx, rdy, grx, gry, blx, bly, meanx, meany, meanxe, meanye, maxdat,  p, dummy, true, false, false, false);
                ipf.workingtrc(0, tmpImage1.get(), tmpImage1.get(), GW, GH, 5, prof, gamtone, slotone, catc, illum, prim, locprim,  rdx, rdy, grx, gry, blx, bly, meanx, meany, meanxe, meanye, maxdat, p, dummy, false, true, true, gamutcontrol);
                float satu = params->icm.wapsat;
                if(satu > 0.f) {
                    ipf.apsatur(0, tmpImage1.get(), tmpImage2.get(), GW, GH, satu) ;      
                }
 
                const float smoothisli = params->icm.wsmoothciesli;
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
                    ipf.toneEqualizer(tmpImage1.get(), params, prof, scale, false);
                }

                float maxdata = 0.f;
#ifdef _OPENMP
        #   pragma omp parallel for reduction(max:maxdata)
#endif
                for (int i = 0; i < GH; ++i){
                    for (int j = 0; j < GW; ++j) {
                        const float r = tmpImage1->r(i, j);
                        const float g = tmpImage1->g(i, j);
                        const float b = tmpImage1->b(i, j);
                        float maxrgb2 = rtengine::max(r, g, b);
                        if(maxrgb2 > maxdata){
                            maxdata = maxrgb2;
                        }
                    }
                }
                maxdat = maxdata / 65535.f;

                AutoprimListener* const autoPrim = primListener;
                if (!destroying && autoPrim) {
                    autoPrim->maxdatawtrc(maxdat);
                }

                ipf.rgb2lab(*tmpImage1, *nprevl, params->icm.workingProfile);

                //nprevl and provis
                if (provis) {
                    ipf.preserv(nprevl, provis.get(), GW, GH);
                }

                if (params->icm.fbw) {
#ifdef _OPENMP
                    #pragma omp parallel for
#endif

                    for (int x = 0; x < GH; x++)
                        for (int y = 0; y < GW; y++) {
                            nprevl->a[x][y] = 0.f;
                            nprevl->b[x][y] = 0.f;
                        }
                }

                tmpImage1.reset();

                if (prim == 14) {//pass red gre blue xy in function of area data Ciexy  - prim = 14 correspond to ColorManagementParams::Primaries::CUSTOM_GRID
                    float redgraphx =  params->icm.labgridcieALow;
                    float redgraphy =  params->icm.labgridcieBLow;
                    float blugraphx =  params->icm.labgridcieAHigh;
                    float blugraphy =  params->icm.labgridcieBHigh;
                    float gregraphx =  params->icm.labgridcieGx;
                    float gregraphy =  params->icm.labgridcieGy;
                    constexpr float INV_OFFSET_MODIFIER = 1.f / OFFSET_MODIFIER;
                    float redxx = INV_OFFSET_MODIFIER * (redgraphx + 1.f) - CIExy_MARGIN;
                    redxx = rtengine::LIM(redxx, 0.41f, 1.f);
                    float redyy = INV_OFFSET_MODIFIER * (redgraphy + 1.f) - CIExy_MARGIN;
                    redyy = rtengine::LIM(redyy, 0.f, 0.7f);
                    float bluxx = INV_OFFSET_MODIFIER * (blugraphx + 1.f) - CIExy_MARGIN;
                    bluxx = rtengine::LIM(bluxx, -0.1f, 0.5f);
                    float bluyy = INV_OFFSET_MODIFIER * (blugraphy + 1.f) - CIExy_MARGIN;
                    bluyy = rtengine::LIM(bluyy, -0.1f, 0.5f);
                    float grexx = INV_OFFSET_MODIFIER * (gregraphx + 1.f) - CIExy_MARGIN;
                    grexx = rtengine::LIM(grexx, -0.1f, 0.4f);
                    float greyy = INV_OFFSET_MODIFIER * (gregraphy + 1.f) - CIExy_MARGIN;
                    greyy = rtengine::LIM(greyy, 0.5f, 1.f);
                    AutoprimListener* const autoPrim = primListener;
                    if (!destroying && autoPrim) {
                        autoPrim->primChanged(redxx, redyy, bluxx, bluyy, grexx, greyy);
                    }
                } else {//all other cases - pass Cie xy to update graph Ciexy
                    float r_x =  params->icm.redx;
                    float r_y =  params->icm.redy;
                    float b_x =  params->icm.blux;
                    float b_y =  params->icm.bluy;
                    float g_x =  params->icm.grex;
                    float g_y =  params->icm.grey;
                    //printf("rx=%f ry=%f \n", (double) r_x, (double) r_y);
                    float wx = 0.33f;
                    float wy = 0.33f;

                    switch (illum) {
                        case 1://D41
                            wx = 0.37798f;
                            wy = 0.38123f;
                            break;

                        case 2://D50
                            wx = 0.3457f;
                            wy = 0.3585f;
                            break;

                        case 3://D55
                            wx = 0.3324f;
                            wy = 0.3474f;
                            break;

                        case 4://D60
                            wx = 0.3217f;
                            wy = 0.3377f;
                            break;

                        case 5://D65
                            wx = 0.3127f;
                            wy = 0.3290f;
                            break;

                        case 6://D80
                            wx = 0.2937f;
                            wy = 0.3092f;
                            break;

                        case 7://D120
                            wx = 0.2697f;
                            wy = 0.2808f;
                            break;

                        case 8://stdA
                            wx = 0.4476f;
                            wy = 0.4074f;
                            break;

                        case 9://2000K
                            wx = 0.5266f;
                            wy = 0.4133f;
                            break;

                        case 10://1500K
                            wx = 0.5857f;
                            wy = 0.3932f;
                            break;
                    }
                    
                   
                    //move white point in GUI
                    double refin = params->icm.refi;
                    double arefi = (wy - meany) / (wx - meanx);
                    double brefi = wy - arefi * wx;
                    double scalrefi = meanx - wx;
                    wx = wx + scalrefi * refin;
                    wy = wx * arefi + brefi;

                    AutoprimListener* const autoPrim = primListener;
                    if (!destroying && autoPrim) {
                        if( params->icm.wprim != ColorManagementParams::Primaries::CUSTOM_POL) {
                            autoPrim->iprimChanged(r_x, r_y, b_x, b_y, g_x, g_y, wx, wy, meanx, meany);
                        } else {
                            autoPrim->iprimChanged(p[0], p[1], p[4] ,p[5], p[2], p[3], wx, wy, meanx, meany);
                        }
                    }
                }
            }

            if (params->colorappearance.enabled) {
                // L histo  and Chroma histo for ciecam
                // histogram will be for Lab (Lch) values, because very difficult to do with J,Q, M, s, C
                int x1, y1, x2, y2;
                params->crop.mapToResized(pW, pH, scale, x1, x2,  y1, y2);
                lhist16CAM.clear();
                lhist16CCAM.clear();

                if (!params->colorappearance.datacie) {
                    for (int x = 0; x < pH; x++)
                        for (int y = 0; y < pW; y++) {
                            int pos = CLIP((int)(nprevl->L[x][y]));
                            int posc = CLIP((int)sqrt(nprevl->a[x][y] * nprevl->a[x][y] + nprevl->b[x][y] * nprevl->b[x][y]));
                            lhist16CAM[pos]++;
                            lhist16CCAM[posc]++;
                        }
                }

                CurveFactory::curveLightBrightColor(params->colorappearance.curve, params->colorappearance.curvered, params->colorappearance.curvegreen, params->colorappearance.curveblue, params->colorappearance.curve2, params->colorappearance.curve3,
                                                    lhist16CAM, histLCAM, lhist16CCAM, histCCAM,
                                                    customColCurve1, customColCurvered, customColCurvegreen, customColCurveblue, customColCurve2, customColCurve3, 1);

                const FramesMetaData* metaData = imgsrc->getMetaData();
                float fnum = metaData->getFNumber();          // F number
                float fiso = metaData->getISOSpeed() ;        // ISO
                float fspeed = metaData->getShutterSpeed() ;  // Speed
                double fcomp = metaData->getExpComp();        // Compensation +/-
                double adap;

                if (fnum < 0.3f || fiso < 5.f || fspeed < 0.00001f) { //if no exif data or wrong
                    adap = 2000.;
                } else {
                    double E_V = fcomp + log2(double ((fnum * fnum) / fspeed / (fiso / 100.f)));
                    double kexp = 0.;
                    E_V += kexp * params->toneCurve.expcomp;// exposure compensation in tonecurve ==> direct EV
                    E_V += 0.5 * log2(params->raw.expos);  // exposure raw white point ; log2 ==> linear to EV
                    adap = pow(2.0, E_V - 3.0);  // cd / m2
                    // end calculation adaptation scene luminosity
                }

                if (params->colorappearance.catmethod == "symg") { //force abolute luminance scenescene to 400 in symmetric
                    adap = 400.;
                }

                float d, dj, yb;
                bool execsharp = false;

                if (!ncie) {
                    ncie = new CieImage(pW, pH);
                }

                if (!CAMBrightCurveJ && (params->colorappearance.algo == "JC" || params->colorappearance.algo == "JS" || params->colorappearance.algo == "ALL")) {
                    CAMBrightCurveJ(32768, 0);
                }

                if (!CAMBrightCurveQ && (params->colorappearance.algo == "QM" || params->colorappearance.algo == "ALL")) {
                    CAMBrightCurveQ(32768, 0);
                }

                // Issue 2785, only float version of ciecam02 for navigator and pan background
                CAMMean = NAN;
                CAMBrightCurveJ.dirty = true;
                CAMBrightCurveQ.dirty = true;

                ipf.ciecam_02float(ncie, float (adap), pW, 2, nprevl, params.get(), customColCurve1, customColCurvered, customColCurvegreen, customColCurveblue, customColCurve2, customColCurve3, histLCAM, histCCAM, CAMBrightCurveJ, CAMBrightCurveQ, CAMMean, 0, scale, execsharp, d, dj, yb, 1);

                //call listener
                AutoCamListener* const ac = acListener;
                if (!destroying && (params->colorappearance.autodegree || params->colorappearance.autodegreeout) && ac && params->colorappearance.enabled) {
                    if (params->colorappearance.catmethod == "symg") { //force chromatic adaptation to 90 in symmetric
                        d = 0.9;
                        dj = 0.9;
                    }

                    ac->autoCamChanged(100.* (double)d, 100.* (double)dj);
                }

                AutoCamListener* const acAdap = acListener;
                if (!destroying && params->colorappearance.autoadapscen && acAdap && params->colorappearance.enabled) {
                    acAdap->adapCamChanged(adap);    //real value of adapt scene, force to 400 in symmetric
                }

                AutoCamListener* const acYb = acListener;
                if (!destroying && params->colorappearance.autoybscen && acYb && params->colorappearance.enabled) {
                    if (params->colorappearance.catmethod == "symg") { //force yb scene to 18 in symmetric
                        yb = 18;
                    }

                    acYb->ybCamChanged((int) yb);    //real value Yb scene
                }

                double tempsym = 5003.;
                double greensym = 1.;
                int wmodel = 0;//wmodel allows - arbitrary - choice of illuminant and temp with choice

                if (params->colorappearance.wbmodel == "RawT") {
                    wmodel = 0;
                } else if (params->colorappearance.wbmodel == "RawTCAT02") {
                    wmodel = 1;
                } else if (params->colorappearance.wbmodel == "free") {
                    wmodel = 2;//force white balance in symmetric
                }

                if (params->colorappearance.catmethod == "symg" && wmodel == 2) {
                    tempsym = params->wb.temperature;//force white balance in symmetric
                } else if(params->colorappearance.autotempout) {
                    if (params->colorappearance.illum == "iA") {//otherwise force illuminant source
                        tempsym = 2856.;
                        greensym = 1.;
                    } else if (params->colorappearance.illum == "i41") {
                        tempsym = 4100.;
                        greensym = 1.;
                    } else if (params->colorappearance.illum == "i50") {
                        tempsym = 5003.;
                        greensym = 1.;
                    } else if (params->colorappearance.illum == "i55") {
                        tempsym = 5503.;
                    } else if (params->colorappearance.illum == "i60") {
                        tempsym = 6000. ;
                        greensym = 1.;
                    } else if (params->colorappearance.illum == "i65") {
                        tempsym = 6504.;
                        greensym = 1.;
                    } else if (params->colorappearance.illum == "i75") {
                        tempsym = 7504.;
                        greensym = 1.;
                    } else if (params->colorappearance.illum == "ifree") {
                        tempsym = params->wb.temperature;//force white balance in symmetric
                        greensym = 1.;
                    }
                } else {
                    tempsym = params->colorappearance.tempout;
                    greensym = params->colorappearance.greenout;
                }
                AutoCamListener* const acWb = acListener;
                if (!destroying && params->colorappearance.enabled && acWb) {
                    acWb->wbCamChanged(tempsym, greensym, params->colorappearance.autotempout);    //real temp and tint.
                }

            } else {
                // CIECAM is disabled, we free up its image buffer to save some space
                if (ncie) {
                    delete ncie;
                }

                ncie = nullptr;

                if (CAMBrightCurveJ) {
                    CAMBrightCurveJ.reset();
                }

                if (CAMBrightCurveQ) {
                    CAMBrightCurveQ.reset();
                }
            }
        
            bool exec = params->icm.wgamut != ColorManagementParams::Wwgamut::NONE  || params->icm.wgamgain != 0.f;
            bool gamgain = false;
            float maxdatend = 0.f;
            float satdatend = 0.f;
           
            if (params->icm.workingTRC != ColorManagementParams::WorkingTrc::NONE && params->icm.trcExp  && exec) {
                //compression gamut and gain at the end of process
                gamgain = true;

                const int GW = nprevl->W;
                const int GH = nprevl->H;
                TMatrix wprof = ICCStore::getInstance()->workingSpaceMatrix(params->icm.workingProfile);
                    const double wp[3][3] = {
                        {wprof[0][0], wprof[0][1], wprof[0][2]},
                        {wprof[1][0], wprof[1][1], wprof[1][2]},
                        {wprof[2][0], wprof[2][1], wprof[2][2]}
                    };
                TMatrix wiprof = ICCStore::getInstance()->workingSpaceInverseMatrix(params->icm.workingProfile);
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
                        Color::Lab2XYZ(nprevl->L[i][j], nprevl->a[i][j], nprevl->b[i][j] , X, Y, Z);
                        Color::xyz2rgb(X, Y, Z, provcomp->r(i, j), provcomp->g(i, j), provcomp->b(i, j), wp);
                    }
                }

                const float gainev = pow_F(2.f, (float) params->icm.wgamgain);
                if (params->icm.wgamgain != 0.f) {//Final gain in Ev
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
                if ( params->icm.wgamut != ColorManagementParams::Wwgamut::NONE) {
                    ipf.gamutcompr(provcomp, provcomp, beginend, mac, mac0, mac1, mac2);
                }

                float rgbmax = 0.f;
                float satmax = 0.f;
#ifdef _OPENMP
        #   pragma omp parallel for reduction(max:rgbmax) reduction(max:satmax)
#endif
                for (int i = 0; i < GH; ++i){
                    for (int j = 0; j < GW; ++j) {
                        const float r = provcomp->r(i, j);
                        const float g = provcomp->g(i, j);
                        const float b = provcomp->b(i, j);
                        float maxrgbend = rtengine::max(r, g, b);
                        if(maxrgbend> rgbmax){//RGB Max
                            rgbmax = maxrgbend;
                        }
                        float h, s, l = 0.f;
                        Color::rgb2hsl(r, g, b, h, s, l);
                        float maxsatend = s;
                        if(maxsatend> satmax){//Saturation max
                            satmax = maxsatend;
                        }
                    }
                }
                maxdatend = rgbmax / 65535.f;
                satdatend = satmax;

#ifdef _OPENMP
        #   pragma omp parallel for
#endif
                for (int i = 0; i < GH; ++i){
                    for (int j = 0; j < GW; ++j) {
                        float x, y, z = 0.f;
                        Color::rgbxyz (provcomp->r(i, j), provcomp->g(i, j), provcomp->b(i, j), x, y, z, wip);
                        Color::XYZ2Lab(x, y, z, nprevl->L[i][j], nprevl->a[i][j], nprevl->b[i][j]);
                    }
                }
                provcompOwner.reset();
            }
            AutoprimListener* const autoPrim = primListener;
            if (!destroying && autoPrim) {
                autoPrim->maxdataend(maxdatend, satdatend, gamgain);
            }

        }

        // Update the monitor color transform if necessary
        traceStage("post-film-processing");
        if ((todo & M_MONITOR) || (lastOutputProfile != params->icm.outputProfile) || lastOutputIntent != params->icm.outputIntent || lastOutputBPC != params->icm.outputBPC) {
            lastOutputProfile = params->icm.outputProfile;
            lastOutputIntent = params->icm.outputIntent;
            lastOutputBPC = params->icm.outputBPC;
            ipf.updateColorProfiles(monitorProfile, monitorIntent, softProof, gamutCheck);
        }
    }

// process crop, if needed
    int settledCropsRendered = 0;

    traceStage("preview-done-before-crops");

    bool cropsAbandoned = false;
    // Once the overview is complete, a fresh pixel edit can supersede
    // refinement. A pan, monitor change, selection or another request for
    // quality alone must still leave the current refinement intact.
    std::function<bool()> superseded;
    if ((todo & M_HIGHQUAL) && highDetailNeeded && mayStandDown && resultValid && !smartRepairPass_
            && !std::getenv("STEEP_KEEP_REFINEMENT")) {
        superseded = [&]() {
            if (!cropsAbandoned && !destroying && standDownForNewerChange(0, ~(ALL | M_EFFECTS))) {
                cropsAbandoned = true;
                abandonedLastPass_ = true;
                traceStage("superseded-refinement");
            }
            return cropsAbandoned;
        };
    }

    // For expensive fit-view edits, a newer pixel change can interrupt
    // the creative tail. Let the first frame through. Thereafter bound
    // cancellation to every other pass so continuous drags make progress.
    if (!highDetailNeeded && mayStandDown && measureEdit && expensiveEffects
            && (todo == TONE || todo == EFFECTS) && crops.size() == 1
            && !std::getenv("STEEP_KEEP_INTERMEDIATE")) {
        superseded = [&]() {
            if (!cropsAbandoned && !destroying
                    && traceStart - lastCreativeCrop_ < std::chrono::milliseconds(250)
                    && standDownForNewerChange(0, ~(ALL | M_EFFECTS))) {
                cropsAbandoned = true;
                abandonedLastPass_ = true;
                traceStage("superseded-creative-tail");
            }
            return cropsAbandoned;
        };
    }

    // An overview-only refinement must not force an unchanged detail
    // crop through the entire Lab pipeline. Crop::update tracks any
    // provisional source, optics or lens work independently.
    const int cropTodo = overviewReplay && !params->colorappearance.enabled && !(todo & (ALL & ~LUMINANCECURVE))
        ? todo & ~LUMINANCECURVE : todo;
    for (size_t i = 0; i < crops.size(); i++) {
        if (!cropsAbandoned && ((superseded && superseded()) || standDown("stood-down-before-crop", true))) {
            cropsAbandoned = true;
        }
        if (cropsAbandoned) {
            crops[i]->noteSkippedUpdate(todo);
            continue;
        }

        const bool listening = crops[i]->hasListener();
        const bool wanted = panningRelatedChange
            || (highDetailNeeded && prevdemo != PD_Sidecar)
            || (todo & (M_MONITOR | M_RGBCURVE | M_LUMACURVE))
            || crops[i]->get_skip() == 1;

        if (listening && wanted) {
            crops[i]->update(cropTodo, superseded, progressiveInitialPreview && !highDetailNeeded
                             && imgsrc->isRAW() && !highDetailRawComputed && !smartRepairPass_);     // may call ourselves
            if (!cropsAbandoned) {
                ++settledCropsRendered;
            }
        } else {
            // Its next update -- the settled refinement at the latest --
            // still owes this pass's work.
            crops[i]->noteSkippedUpdate(todo);
        }
    }

    if (settledCropsRendered && measureEdit && expensiveEffects && !cropsAbandoned) {
        lastCreativeCrop_ = PreviewClock::now();
    } else if (!measureEdit || !expensiveEffects) {
        lastCreativeCrop_ = {};
    }
    traceStage("crops-done");

#ifdef RT_AI_MASKING
    // Preparing a cold depth input can be expensive. Let the first canvas
    // update through before starting it, without waiting for slider release.
    if (!updateOverview && !destroying && !cropsAbandoned && (todo & M_RGBCURVE)) {
        requestLensDepth();
    }
#endif

    // The visible canvas is painted by the detail crops, but imageReady()
    // below reports success off the whole-image preview alone. A settled pass
    // that renders no crop therefore tells the editor's refinement watchdog
    // "published" while leaving the canvas on the previous, coarser render —
    // exactly the "stops improving, stuck at low res" symptom. Flag it.
    if (highDetailNeeded && settledCropsRendered == 0 && !cropsAbandoned) {
        std::fprintf(
            stderr,
            "Settled preview rendered no detail crop (crops=%d) for '%s'; canvas keeps the previous render.\n",
            static_cast<int>(crops.size()),
            imgsrc ? imgsrc->getFileName().c_str() : "");
    }

    // Everything below feeds the navigator thumbnail and the histogram /
    // vectorscope / waveform -- never the canvas, which the detail crops above
    // have already published. It is also the most expensive part of an
    // interactive pass (measured ~9ms of ~31ms, mostly the output-profile
    // conversion for the analysis image). When another edit is already queued
    // this frame's readouts are about to be replaced unseen, so computing them
    // only steals time from the edit the user is waiting on. Skip it and let
    // the next pass -- or the final settled refinement --
    // publish them.
    //
    // Two ways to know this frame's readouts are not worth the time: another
    // edit is already queued (so they would be replaced unseen), or one was
    // published very recently. A histogram that refreshes ~12 times a second
    // reads as live, while the canvas keeps every frame the engine can make.
    // The last settled pass is never skipped, so whatever the drag leaves behind is
    // corrected as soon as the edit stream goes quiet.
    constexpr long long kAnalysisMinIntervalUs = 80000;
    const auto nowSteady = PreviewClock::now();
    const long long sinceLastAnalysisUs =
        std::chrono::duration_cast<std::chrono::microseconds>(
            nowSteady - lastAnalysisPublish).count();

    const bool analysisSupersededSoon =
        deferFilmOverview || deferToneTail || cropsAbandoned
        || (resultValid && !highDetailNeeded
            && (hasPendingChange() || sinceLastAnalysisUs < kAnalysisMinIntervalUs));

    if (analysisSupersededSoon) {
        traceStage("preview-publish-skipped");
    } else {
        lastAnalysisPublish = nowSteady;
    }

    if (!analysisSupersededSoon && (panningRelatedChange || (todo & M_MONITOR))) {
        if ((todo != CROP && todo != MINUPDATE) || (todo & M_MONITOR)) {
            MyMutex::MyLock prevImgLock(previmg->getMutex());

            try {
                if (destroying) {
                    return;
                }

                // Computing the preview image, i.e. converting from WCS->Monitor color space (soft-proofing disabled) or WCS->Printer profile->Monitor color space (soft-proofing enabled)
                auto* displayLab = nprevl;
                ipf.lab2monitorRgb(displayLab, previmg);

                // Export force-neutralises B&W after its own conversion
                // ("Force BW" in simpleprocess.cc); without the same step here
                // the preview shows whatever tint colour grading or film split
                // toning put back after the conversion, none of which survives
                // in the exported file.
                if (ImProcFunctions::bwForced(*params, autili, butili)) {
                    ImProcFunctions::forceBWNeutral(previmg);
                }

                if (destroying) {
                    return;
                }

                // The analysis image (output colour space) feeds only the
                // histogram, vectorscopes and waveform. Like the crop's own
                // analysis buffer it costs a full-precision LCMS pass, so
                // build it when a panel is actually showing one -- or on a
                // settled pass, which guarantees a fresh buffer once the edit
                // stream goes quiet.
                const HistogramListener* const histWanter = hListener;
                const bool analysisWanted =
                    highDetailNeeded
                    || (histWanter
                        && (histWanter->updateHistogram()
                            || histWanter->updateVectorscopeHC()
                            || histWanter->updateVectorscopeHS()
                            || histWanter->updateWaveform()));

                if (analysisWanted) {
                    // Computing the internal image for analysis, i.e. conversion from WCS->Output profile
                    delete workimg;
                    workimg = nullptr;

                    workimg = ipf.lab2rgb(displayLab, 0, 0, pW, pH, params->icm);

                    if (ImProcFunctions::bwForced(*params, autili, butili)) {
                        // Histogram, vectorscope and waveform must describe
                        // the neutral image the export produces, not the
                        // pre-force chroma.
                        ImProcFunctions::forceBWNeutral(workimg);
                    }

                    workimgValid = true;
                } else {
                    // Stale pixels must never reach a histogram: drop the
                    // buffer rather than let a panel opened mid-drag read an
                    // earlier edit's colours.
                    workimgValid = false;
                }
            } catch (std::exception& error) {
                // Returning here skips imageReady() and the settled-preview
                // serial bump below, so the editor's deferred high-quality
                // refinement never sees progress and eventually gives up with
                // the canvas stuck at fast-demosaic quality. Say so: this used
                // to fail completely silently.
                std::fprintf(
                    stderr,
                    "Monitor conversion failed, preview left unpublished for '%s': %s\n",
                    imgsrc ? imgsrc->getFileName().c_str() : "",
                    error.what());
                return;
            }
            traceStage("monitor-conversion");
        }

        if (!resultValid) {
            resultValid = true;

            PreviewImageListener* const preview = imageListener;
            if (!destroying && preview) {
                preview->setImage(previmg, scale, params->crop);
            }
        }

        PreviewImageListener* const previewReady = imageListener;
        if (!destroying && previewReady)
            // TODO: The WB tool should be advertised too in order to get the AutoWB's temp and green values
        {
            previewReady->imageReady(params->crop, smartRepairPass_);
            if (highDetailNeeded) {
                highDetailPreviewSerial.fetch_add(1, std::memory_order_release);
                edittrace::logf("settledPublished engine=%.1fms crops=%d file=%s",
                    std::chrono::duration<double, std::milli>(PreviewClock::now() - traceStart).count(),
                    settledCropsRendered, imgsrc->getFileName().c_str());
            }

            if (currentEditSerialFirst_ != 0) {
                edittrace::logf("previewPublished serial=%llu..%llu oldestAge=%.1fms newestAge=%.1fms highDetail=%d",
                                currentEditSerialFirst_, currentEditSerialLast_,
                                edittrace::ageMs(currentEditSerialFirst_),
                                edittrace::ageMs(currentEditSerialLast_),
                                static_cast<int>(highDetailNeeded));
            }

            if (edittrace::dumpDir() != nullptr && previmg && previmg->getData()) {
                edittrace::dumpFrame("prev", reinterpret_cast<const unsigned char*>(previmg->getData()),
                                     previmg->getWidth(), previmg->getHeight(), 3 * previmg->getWidth());
            }
        }

        hist_lrgb_dirty = vectorscope_hc_dirty = vectorscope_hs_dirty = waveform_dirty = true;

        HistogramListener* const histListener = hListener;

        if (histListener && !destroying) {
            if (histListener->updateHistogram()) {
                updateLRGBHistograms();
            }

            if (!destroying && rawHistogramReader_ && histListener->updateHistogramRaw()) {
                updateRawHistogram();
            }

            if (!destroying && histListener->updateVectorscopeHC()) {
                updateVectorscopeHC();
            }

            if (!destroying && histListener->updateVectorscopeHS()) {
                updateVectorscopeHS();
            }

            if (!destroying && histListener->updateWaveform()) {
                updateWaveforms();
            }

            if (!destroying && hListener.load() == histListener) {
                notifyHistogramChanged();
            }
        }
        traceStage("preview-and-histograms");
    }

#ifdef RT_AI_MASKING
    // Smart Masks proactive analysis: while the GUI has the masking view
    // showing (setSmartMaskAnalysisWanted), segment the current image once at
    // the tail of a pass — after the preview has been published — so the
    // first AI mask press is instant and the class dropdown can say what the
    // photo contains. Bounded cost: one inference per image — the cache
    // check makes every later pass a no-op.
    // A forced request (requestSmartMaskAnalysis) rides the same tail but
    // ignores the auto-analyze setting; this pass consumes it either way.
    // A request may arrive while the first fast preview is being built.
    // Leave it queued for the full source instead of caching a fast mask.
    const bool analysisSourceReady = !imgsrc->isRAW() || highDetailRawComputed;
    const bool forcedAnalysis = analysisSourceReady && smartMaskAnalysisForced_.exchange(false, std::memory_order_relaxed);
    if (analysisSourceReady && (forcedAnalysis
         || (smartMaskAnalysisWanted_.load(std::memory_order_relaxed)
             && settings->smartMaskAutoAnalyze))
            && !destroying && oprevi && pW > 0 && pH > 0
            && getAISegmentationEngine().isInitialized()) {
        const std::string imageId = imgsrc->getFileName().raw();
        if (!AIMaskCache::getInstance().hasCachedMasks(imageId, aiMaskGeometryKey(*params))) {
            if (edittrace::enabled()) {
                edittrace::logf("[aiMask] %s analyze img=%s",
                                forcedAnalysis ? "requested" : "proactive", imageId.c_str());
            }
            if (aiMasksInPass()) {
                ensureAIMasks(imgsrc, *params, currWB, true);
            } else {
                // Nothing on screen depends on the maps yet: no repaint.
                requestAIMasks(imgsrc, *params, currWB, true, this, {});
            }
        }
    }
#endif

    // oprevi either aliases orig_prev or the persistent transform buffer;
    // neither may be freed here. It is reassigned at the top of every pass.
    oprevi = nullptr;

    // Publish how long an interactive pass costs, so the GUI can size the
    // slider debounce to what this pipeline can actually deliver instead of a
    // fixed guess. Settled passes are excluded: they are a one-off refinement,
    // not the rate the user is dragging against.
    if (measureEdit && !cropsAbandoned) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 PreviewClock::now() - traceStart).count();
        // Light smoothing: one slow pass (a first render, a background hiccup)
        // must not lock the UI into a sluggish cadence for the rest of a drag.
        const unsigned int previous = lastInteractivePassMs.load(std::memory_order_relaxed);
        const unsigned int sample = static_cast<unsigned int>(std::max<long long>(0, elapsed));
        lastInteractivePassMs.store(editpacing::update(previous, sample),
                                    std::memory_order_relaxed);
    }
}

std::vector<procparams::SpotEntry> ImProcCoordinator::detectDustSpots(int maxSpots)
{
    return detectDustSpots(maxSpots, 50.);
}

std::shared_future<std::vector<procparams::SpotEntry>> ImProcCoordinator::requestDustSpots(int maxSpots, double sensitivity)
{
    auto promise = std::make_shared<std::promise<std::vector<procparams::SpotEntry>>>();
    auto future = promise->get_future().share();
    updaterThreadStart.lock();
    if (destroying) {
        promise->set_value({});
    } else {
        auto task = PreviewProcessingExecutor::instance().enqueue([this, promise, maxSpots, sensitivity]() {
            try { promise->set_value(destroying ? std::vector<procparams::SpotEntry>{} : detectDustSpots(maxSpots, sensitivity)); }
            catch (...) { promise->set_exception(std::current_exception()); }
        }, "dustScan", this, backgroundPriority_);
        rememberProcessingTask(std::move(task.completion), std::move(task.cancel));
    }
    updaterThreadStart.unlock();
    return future;
}

std::vector<procparams::SpotEntry> ImProcCoordinator::detectDustSpots(int maxSpots, double sensitivity)
{
    // Sensor dust: small dark blobs sitting in otherwise smooth areas. A
    // background estimate (box blur) gives the residual; candidates must be
    // clearly darker than their surroundings AND sit where the local activity
    // is low, or every leaf and window becomes a "speck".
    std::vector<procparams::SpotEntry> found;

    MyMutex::MyLock lock(mProcessing);

    if (destroying || !orig_prev || pW <= 8 || pH <= 8 || scale <= 0) {
        return found;
    }

    const int w = pW;
    const int h = pH;
    const int scale = this->scale;

    array2D<float> lum(w, h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            lum[y][x] = (orig_prev->r(y, x) + orig_prev->g(y, x) + orig_prev->b(y, x)) / 3.f;
        }
    }
    lock.release(); // Detection owns its snapshot, not the rendering pipeline.

    const int blurRadius = std::max(3, std::min(8, 48 / scale + 2));
    array2D<float> background(w, h);
    boxblur(static_cast<float**>(lum), static_cast<float**>(background), blurRadius, w, h, true);

    array2D<float> deviation(w, h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            deviation[y][x] = std::fabs(lum[y][x] - background[y][x]);
        }
    }
    array2D<float> activity(w, h);
    boxblur(static_cast<float**>(deviation), static_cast<float**>(activity), blurRadius, w, h, true);

    // Dark residual, relative to the local background, in a calm neighborhood.
    std::vector<char> candidate(static_cast<size_t>(w) * h, 0);
    for (int y = 1; y < h - 1; ++y) {
        for (int x = 1; x < w - 1; ++x) {
            const float resid = background[y][x] - lum[y][x];
            const float factor = float(1.35 - .007 * std::max(0., std::min(100., sensitivity)));
            const float need = factor * std::max(0.06f * background[y][x] + 250.f, 3.5f * activity[y][x]);
            if (resid > need) {
                candidate[static_cast<size_t>(y) * w + x] = 1;
            }
        }
    }

    // Connected components; dust is small and roughly round.
    const int maxArea = std::max(6, std::min(400, (120 / scale + 2) * (120 / scale + 2)));
    std::vector<int> label(static_cast<size_t>(w) * h, 0);
    std::vector<int> stack;

    struct Blob {
        float strength;
        int cx, cy, radius;
    };
    std::vector<Blob> blobs;

    int labelCount = 0;
    for (int seed = 0; seed < w * h; ++seed) {
        if (destroying) return {};
        if (!candidate[seed] || label[seed]) {
            continue;
        }
        ++labelCount;
        stack.assign(1, seed);
        label[seed] = labelCount;
        int minX = w, minY = h, maxX = 0, maxY = 0;
        long sumX = 0, sumY = 0;
        float strength = 0.f;
        int area = 0;
        while (!stack.empty()) {
            const int p = stack.back();
            stack.pop_back();
            const int y = p / w;
            const int x = p % w;
            ++area;
            sumX += x;
            sumY += y;
            minX = std::min(minX, x); maxX = std::max(maxX, x);
            minY = std::min(minY, y); maxY = std::max(maxY, y);
            strength = std::max(strength, background[y][x] - lum[y][x]);
            const auto visit = [&](int q) {
                if (candidate[q] && !label[q]) {
                    label[q] = labelCount;
                    stack.push_back(q);
                }
            };
            if (y > 0) visit(p - w);
            if (y < h - 1) visit(p + w);
            if (x > 0) visit(p - 1);
            if (x < w - 1) visit(p + 1);
        }

        const int bbW = maxX - minX + 1;
        const int bbH = maxY - minY + 1;
        if (area < 2 || area > maxArea) {
            continue;
        }
        if (bbW > 3 * bbH || bbH > 3 * bbW) {
            continue; // elongated = edge or wire, not a speck
        }

        Blob b;
        b.strength = strength;
        b.cx = static_cast<int>(sumX / area);
        b.cy = static_cast<int>(sumY / area);
        b.radius = std::max(bbW, bbH) / 2 + 2;
        blobs.push_back(b);
    }

    std::sort(blobs.begin(), blobs.end(),
              [](const Blob& a, const Blob& b) { return a.strength > b.strength; });

    const int count = std::min<int>(blobs.size(), std::max(0, maxSpots));

    // Find somewhere clean to heal each speck from. Handing back
    // sourcePos == targetPos, as this used to, leaves the healer copying the
    // speck onto itself -- which is why dust was filled with the surrounding
    // average instead, and why it came out looking like a blurred patch
    // rather than removed. A real source lets HEAL carry the surrounding
    // grain and texture across.
    const auto findSource = [&](const Blob& blob, int& sx, int& sy) -> bool {
        // The entry radius below is clamped up to at least 8 full-image
        // pixels, so a small speck ends up with a circle wider than the blob
        // that produced it. Size the search off that clamped radius, or the
        // source circle can overlap the target and heal copies part of the
        // speck straight back.
        const int rEntry = LIM(blob.radius * scale, 8, 200);
        const int r = std::max(blob.radius, (rEntry + scale - 1) / scale);
        // Ring radii: far enough out that the circles cannot touch, close
        // enough that the background is still the same background.
        const int distances[] = { r * 3, r * 5, r * 8 };
        // Eight directions is enough to find clean ground without turning this
        // into a search; dust sits in smooth areas by definition.
        const double angles[] = { 0.0, 0.7853981, 1.5707963, 2.3561944,
                                  3.1415926, 3.9269908, 4.7123889, 5.4977871 };

        double bestScore = -1.0;
        bool haveBest = false;

        for (const int dist : distances) {
            for (const double angle : angles) {
                const int cx = blob.cx + static_cast<int>(dist * std::cos(angle));
                const int cy = blob.cy + static_cast<int>(dist * std::sin(angle));

                if (cx - r < 0 || cy - r < 0 || cx + r >= w || cy + r >= h) {
                    continue;
                }

                // Score the patch: it should be flat (no edge running through
                // it) and sit at the same brightness as the speck's
                // surroundings, or the repair shows as a patch.
                double residual = 0.0;
                double mean = 0.0;
                int n = 0;

                for (int y = cy - r; y <= cy + r; ++y) {
                    for (int x = cx - r; x <= cx + r; ++x) {
                        if (candidate[size_t(y) * w + x]) { residual += 65535.; }
                        residual += std::fabs(background[y][x] - lum[y][x]);
                        mean += lum[y][x];
                        ++n;
                    }
                }

                if (n == 0) {
                    continue;
                }

                residual /= n;
                mean /= n;

                const double target = background[blob.cy][blob.cx];
                const double mismatch = std::fabs(mean - target);
                // Lower is better on both counts; invert so the best patch
                // scores highest and one comparison covers both.
                const double score = -(residual * 2.0 + mismatch);

                if (!haveBest || score > bestScore) {
                    bestScore = score;
                    haveBest = true;
                    sx = cx;
                    sy = cy;
                }
            }
        }

        return haveBest;
    };

    for (int i = 0; i < count; ++i) {
        int sx = 0;
        int sy = 0;

        if (!findSource(blobs[i], sx, sy)) {
            // Nowhere clean within reach -- too close to an edge, most likely.
            // Skip rather than emit a spot that heals from itself and appears
            // to do nothing.
            continue;
        }

        procparams::SpotEntry entry;
        entry.method = procparams::SpotMethod::AI_DUST;
        entry.targetPos.set(blobs[i].cx * scale + scale / 2, blobs[i].cy * scale + scale / 2);
        entry.sourcePos.set(sx * scale + scale / 2, sy * scale + scale / 2);
        entry.radius = LIM(blobs[i].radius * scale, 8, 200);
        entry.opacity = 1.f;
        entry.repairVersion = procparams::SpotEntry::currentRepairVersion;
        found.push_back(entry);
    }

    return found;
}

#ifdef RT_AI_MASKING
// For a pass that draws with the AI maps (an AI-masked spot). The
// analysis runs on the AI mask worker, not here: until it lands this pass
// draws those spots as editing nothing (AIMaskCache's pending placeholder),
// and the worker starts one more pass when the maps are in.
void ImProcCoordinator::requestAIMasksForPass()
{
    // Depth is estimated only for a mask that splits by it.
    const bool needDepth = aiMasksNeedDepth(*params);
    if (aiMasksInPass()) {
        ensureAIMasks(imgsrc, *params, currWB, true, needDepth);
        return;
    }

    const AIMaskRequest state = requestAIMasks(imgsrc, *params, currWB, true, this, [this]() {
        // TONE re-runs local adjustments; the detail crops
        // follow. Never params, so safe off the GUI thread.
        startProcessing(TONE);
    }, needDepth);
    if (state == AIMaskRequest::PENDING && edittrace::enabled()) {
        edittrace::logf("[aiMask] pass drew without AI masks (pending) img=%s",
                        imgsrc->getFileName().c_str());
    }
}
#endif

void ImProcCoordinator::setSmartMaskAnalysisWanted(bool wanted)
{
#ifdef RT_AI_MASKING
    const bool was = smartMaskAnalysisWanted_.exchange(wanted);

    if (wanted && !was && !destroying
            && settings->smartMaskAutoAnalyze
            && getAISegmentationEngine().isInitialized()
            && imgsrc
            && !AIMaskCache::getInstance().hasCachedMasks(imgsrc->getFileName().raw())) {
        // Cheap monitor-only pass; the analysis rides its tail.
        startProcessing(M_MONITOR);
    }
#else
    (void)wanted;
#endif
}

void ImProcCoordinator::requestSmartMaskAnalysis()
{
#ifdef RT_AI_MASKING
    if (destroying || !imgsrc
            || !getAISegmentationEngine().isInitialized()
            || AIMaskCache::getInstance().hasCachedMasks(imgsrc->getFileName().raw())) {
        return;
    }
    smartMaskAnalysisForced_.store(true, std::memory_order_relaxed);
    // Cheap monitor-only pass; the analysis rides its tail.
    startProcessing(M_MONITOR);
#endif
}

void ImProcCoordinator::setTweakOperator(TweakOperator *tOperator)
{
    if (tOperator) {
        tweakOperator = tOperator;
    }
}

void ImProcCoordinator::unsetTweakOperator(TweakOperator *tOperator)
{
    if (tOperator && tOperator == tweakOperator) {
        tweakOperator = nullptr;
    }
}

void ImProcCoordinator::freeAll()
{

    if (allocated) {
        if (spotprev && spotprev != oprevi) {
            delete spotprev;
        }

        spotprev = nullptr;

        oprevi    = nullptr;
        delete transformedPrev;
        transformedPrev = nullptr;
        transformedPrevValid = false;
        delete locallabPrev;
        locallabPrev = nullptr;
        delete lensBlurPrev;
        lensBlurPrev = nullptr;
        lensBlurPrevValid = false;
        lensBlurPrevDepth.reset();
        delete orig_prev;
        orig_prev = nullptr;
        delete oprevl;
        oprevl    = nullptr;
        delete nprevl;
        nprevl    = nullptr;
        delete filmLabTap;
        filmLabTap = nullptr;

        if (ncie) {
            delete ncie;
        }

        ncie      = nullptr;

        PreviewImageListener* const preview = imageListener;
        if (preview) {
            preview->delImage(previmg);
        } else {
            delete previmg;
        }

        previmg = nullptr;

        delete workimg;
        workimg = nullptr;
        workimgValid = false;

    }

    allocated = false;
}

void ImProcCoordinator::allocCache(Imagefloat* &imgfloat)
{
    if (imgfloat == nullptr) {
        imgfloat = new Imagefloat(pW, pH);
    } else {
        imgfloat->allocate(pW, pH);
    }
}

/** @brief Handles image buffer (re)allocation and trigger sizeChanged of SizeListener[s]
 * If the scale change, this method will free all buffers and reallocate ones of the new size.
 * It will then tell to the SizeListener that size has changed (sizeChanged)
 *
 * @param prevscale New Preview's scale.
 */
void ImProcCoordinator::setScale(int prevscale)
{

    tr = getCoarseBitMask(params->coarse);

    int nW, nH;
    imgsrc->getFullSize(fw, fh, tr);

    prevscale++;

    do {
        prevscale--;
        PreviewProps pp(0, 0, fw, fh, prevscale);
        imgsrc->getSize(pp, nW, nH);
    } while (nH < 400 && prevscale > 1 && (nW * nH < 1000000));  // actually hardcoded values, perhaps a better choice is possible

    if (nW != pW || nH != pH) {

        freeAll();

        pW = nW;
        pH = nH;

        // Out of memory here must not leave the new size recorded with
        // half the buffers missing: the next pass would skip this block.
        try {
            orig_prev = new Imagefloat(pW, pH);
            oprevi = orig_prev;
            oprevl = new LabImage(pW, pH);
            nprevl = new LabImage(pW, pH);

            //ncie is only used in ImProcCoordinator::updatePreviewImage, it will be allocated on first use and deleted if not used anymore
            previmg = new Image8(pW, pH);
            workimg = new Image8(pW, pH);
            workimgValid = false;

            allocated = true;
        } catch (...) {
            allocated = true;    // let freeAll release what was made
            freeAll();
            pW = pH = -1;
            throw;
        }
    }

    scale = prevscale;
    resultValid = false;
    fullw = fw;
    fullh = fh;

    if (!sizeListeners.empty())
        for (size_t i = 0; i < sizeListeners.size(); i++) {
            sizeListeners[i]->sizeChanged(fullw, fullh, fw, fh);
        }
}


void ImProcCoordinator::notifyHistogramChanged()
{
    HistogramListener* const histListener = hListener;
    if (!destroying && histListener) {
        // Scope changes can request a different histogram on the GUI
        // thread while a new RAW histogram is being computed.
        static const RawHistogram empty;
        const auto snapshot = std::atomic_load(&rawHistogram_);
        const auto& raw = snapshot ? *snapshot : empty;
        histListener->histogramChanged(
            histRed,
            histGreen,
            histBlue,
            histLuma,
            histToneCurve,
            histLCurve,
            histCCurve,
            histLCAM,
            histCCAM,
            raw.red,
            raw.green,
            raw.blue,
            histChroma,
            histLRETI,
            vectorscopeScale,
            vectorscope_hc,
            vectorscope_hs,
            waveformScale,
            waveformRed,
            waveformGreen,
            waveformBlue,
            waveformLuma
        );
    }
}

bool ImProcCoordinator::updateLRGBHistograms()
{

    if (!hist_lrgb_dirty || !workimgValid) {
        return false;
    }

    int x1, y1, x2, y2;
    params->crop.mapToResized(pW, pH, scale, x1, x2, y1, y2);

#ifdef _OPENMP
    #pragma omp parallel sections
#endif
    {
#ifdef _OPENMP
        #pragma omp section
#endif
        {
            histChroma.clear();

            for (int i = y1; i < y2; i++)
                for (int j = x1; j < x2; j++)
                {
                    histChroma[(int)(sqrtf(SQR(nprevl->a[i][j]) + SQR(nprevl->b[i][j])) / 188.f)]++;      //188 = 48000/256
                }
        }
#ifdef _OPENMP
        #pragma omp section
#endif
        {
            histLuma.clear();

            for (int i = y1; i < y2; i++)
                for (int j = x1; j < x2; j++)
                {
                    histLuma[(int)(nprevl->L[i][j] / 128.f)]++;
                }
        }
#ifdef _OPENMP
        #pragma omp section
#endif
        {
            histRed.clear();
            histGreen.clear();
            histBlue.clear();

            for (int i = y1; i < y2; i++)
            {
                int ofs = (i * pW + x1) * 3;

                for (int j = x1; j < x2; j++) {
                    int r = workimg->data[ofs++];
                    int g = workimg->data[ofs++];
                    int b = workimg->data[ofs++];

                    histRed[r]++;
                    histGreen[g]++;
                    histBlue[b]++;
                }
            }
        }
    }

    hist_lrgb_dirty = false;
    return true;

}

bool ImProcCoordinator::updateVectorscopeHC()
{
    if (!workimg || !workimgValid || !vectorscope_hc_dirty) {
        return false;
    }

    int x1, y1, x2, y2;
    params->crop.mapToResized(pW, pH, scale, x1, x2, y1, y2);

    constexpr int size = VECTORSCOPE_SIZE;
    constexpr float norm_factor = size / (128.f * 655.36f);
    vectorscope_hc.fill(0);

    vectorscopeScale = (x2 - x1) * (y2 - y1);

    const std::unique_ptr<float[]> a(new float[vectorscopeScale]);
    const std::unique_ptr<float[]> b(new float[vectorscopeScale]);
    const std::unique_ptr<float[]> L(new float[vectorscopeScale]);
    ipf.rgb2lab(*workimg, x1, y1, x2 - x1, y2 - y1, L.get(), a.get(), b.get(), params->icm);
#ifdef _OPENMP
    #pragma omp parallel
#endif
    {
        array2D<int> vectorscopeThr(size, size, ARRAY2D_CLEAR_DATA);
#ifdef _OPENMP
        #pragma omp for nowait
#endif

        for (int i = y1; i < y2; ++i) {
            for (int j = x1, ofs_lab = (i - y1) * (x2 - x1); j < x2; ++j, ++ofs_lab) {
                const int col = norm_factor * a[ofs_lab] + size / 2 + 0.5f;
                const int row = norm_factor * b[ofs_lab] + size / 2 + 0.5f;

                if (col >= 0 && col < size && row >= 0 && row < size) {
                    vectorscopeThr[row][col]++;
                }
            }
        }

#ifdef _OPENMP
        #pragma omp critical
#endif
        {
            vectorscope_hc += vectorscopeThr;
        }
    }

    vectorscope_hc_dirty = false;
    return true;
}

bool ImProcCoordinator::updateVectorscopeHS()
{
    if (!workimg || !workimgValid || !vectorscope_hs_dirty) {
        return false;
    }

    int x1, y1, x2, y2;
    params->crop.mapToResized(pW, pH, scale, x1, x2, y1, y2);

    constexpr int size = VECTORSCOPE_SIZE;
    vectorscope_hs.fill(0);

    vectorscopeScale = (x2 - x1) * (y2 - y1);

#ifdef _OPENMP
    #pragma omp parallel
#endif
    {
        array2D<int> vectorscopeThr(size, size, ARRAY2D_CLEAR_DATA);
#ifdef _OPENMP
        #pragma omp for nowait
#endif

        for (int i = y1; i < y2; ++i) {
            int ofs = (i * pW + x1) * 3;

            for (int j = x1; j < x2; ++j) {
                const float red = 257.f * workimg->data[ofs++];
                const float green = 257.f * workimg->data[ofs++];
                const float blue = 257.f * workimg->data[ofs++];
                float h, s, l;
                Color::rgb2hslfloat(red, green, blue, h, s, l);
                const auto sincosval = xsincosf(2.f * RT_PI_F * h);
                const int col = s * sincosval.y * (size / 2) + size / 2;
                const int row = s * sincosval.x * (size / 2) + size / 2;

                if (col >= 0 && col < size && row >= 0 && row < size) {
                    vectorscopeThr[row][col]++;
                }
            }
        }

#ifdef _OPENMP
        #pragma omp critical
#endif
        {
            vectorscope_hs += vectorscopeThr;
        }
    }

    vectorscope_hs_dirty = false;
    return true;
}

bool ImProcCoordinator::updateWaveforms()
{
    if (!workimg || !workimgValid) {
        // free memory
        waveformRed.free();
        waveformGreen.free();
        waveformBlue.free();
        waveformLuma.free();
        return true;
    }

    if (!waveform_dirty) {
        return false;
    }

    int x1, y1, x2, y2;
    params->crop.mapToResized(pW, pH, scale, x1, x2, y1, y2);
    int waveform_width = waveformRed.getWidth();

    if (waveform_width != x2 - x1) {
        // Resize waveform arrays.
        waveform_width = x2 - x1;
        waveformRed(waveform_width, 256);
        waveformGreen(waveform_width, 256);
        waveformBlue(waveform_width, 256);
        waveformLuma(waveform_width, 256);
    }

    // Start with zero.
    waveformRed.fill(0);
    waveformGreen.fill(0);
    waveformBlue.fill(0);
    waveformLuma.fill(0);

    constexpr float luma_factor = 255.f / 32768.f;

    for (int i = y1; i < y2; i++) {
        int ofs = (i * pW + x1) * 3;
        float* L_row = nprevl->L[i] + x1;

        for (int j = 0; j < waveform_width; j++) {
            waveformRed[workimg->data[ofs++]][j]++;
            waveformGreen[workimg->data[ofs++]][j]++;
            waveformBlue[workimg->data[ofs++]][j]++;
            waveformLuma[LIM<int>(L_row[j] * luma_factor, 0, 255)][j]++;
        }
    }

    waveformScale = y2 - y1;
    waveform_dirty = false;
    return true;
}

bool ImProcCoordinator::getAutoWB(double& temp, double& green, double equal, StandardObserver observer, double tempBias)
{

    if (imgsrc) {
        if (lastAwbEqual != equal || lastAwbObserver != observer || lastAwbTempBias != tempBias || lastAwbauto != params->wb.method) {
// Issue 2500            MyMutex::MyLock lock(minit);  // Also used in crop window
            double rm, gm, bm;
            params->wb.method = "autold";//same result as before multiple Auto WB

            // imgsrc->getAutoWBMultipliers(rm, gm, bm);
            double tempitc = 5000.;
            double greenitc = 1.;
            int dread = 0;
            int bia = 0;
            float temp0 = 5000.f;
            float studgood = 1000.f;
            int nocam = 0;
            int kcam = 0;
            float minchrom = 1000.f;
            float delta = 0.f;
            int kmin = 20;
            float minhist = 10000000.f;
            float maxhist = -1000.f;
            double tempref, greenref;
            bool extra = false;
            imgsrc->getAutoWBMultipliersitc(extra, tempref, greenref, tempitc, greenitc, temp0, delta, bia, dread, kcam, nocam, studgood, minchrom, kmin, minhist, maxhist, 0, 0, fh, fw, 0, 0, fh, fw, rm, gm, bm,  params->wb, params->icm, params->raw, params->toneCurve);

            if (rm != -1) {
                autoWB.update(rm, gm, bm, equal, observer, tempBias);
                lastAwbEqual = equal;
                lastAwbObserver = observer;
                lastAwbTempBias = tempBias;
                lastAwbauto = params->wb.method;
            } else {
                lastAwbEqual = -1.;
                lastAwbObserver = ColorTemp::DEFAULT_OBSERVER;
                autoWB.useDefaults(equal, observer);
                lastAwbauto = "";
                lastAwbTempBias = 0.0;
            }
        }

        temp = autoWB.getTemp();
        green = autoWB.getGreen();
        return true;
    } else {
        //temp = autoWB.getTemp();
        temp = -1.0;
        green = -1.0;
        return false;
    }
}

void ImProcCoordinator::getCamWB(double& temp, double& green, StandardObserver observer)
{

    if (imgsrc) {
        const ColorTemp color_temp = imgsrc->getWB().convertObserver(observer);
        temp = color_temp.getTemp();
        green = color_temp.getGreen();
    }
}

void ImProcCoordinator::getSpotWB(int x, int y, int rect, double& temp, double& tgreen)
{

    ColorTemp ret;

    {
        MyMutex::MyLock lock(mProcessing);
        std::vector<Coord2D> points, red, green, blue;

        for (int i = y - rect; i <= y + rect; i++)
            for (int j = x - rect; j <= x + rect; j++) {
                points.push_back(Coord2D(j, i));
            }

        ipf.transCoord(fw, fh, points, red, green, blue);

        int tr = getCoarseBitMask(params->coarse);

        ret = imgsrc->getSpotWB(red, green, blue, tr, params->wb.equal, params->wb.observer);
        currWB = ColorTemp(params->wb.temperature, params->wb.green, params->wb.equal, params->wb.method, params->wb.observer);
        //double rr,gg,bb;
        //currWB.getMultipliers(rr,gg,bb);

    } // end of mutex lockong

    if (ret.getTemp() > 0) {
        temp = ret.getTemp();
        tgreen = ret.getGreen();
    } else {
        temp = currWB.getTemp();
        tgreen = currWB.getGreen();
    }
}



void ImProcCoordinator::getSpotHSV(int x, int y, int rectSize, float& hOut, float& sOut, float& vOut)
{
    MyMutex::MyLock lock(mProcessing);

    // Point Color keys off the hue rgbProc computes, so sample what rgbProc is
    // handed: oprevi is the working image after the transform (rotation, lens,
    // perspective), Double Exposure, dehaze and local edits, at the canvas's
    // own coordinates. orig_prev sat before the transform, so on a rotated or
    // lens-corrected photo the pick read a different pixel. Then replay the
    // rgbProc steps ahead of Point Color that are cheap to reproduce: channel
    // mixer, exposure/highlight compression, black, the main tone curve,
    // saturation and the HSV equaliser's hue curve. The custom tone curves
    // and DCP look table are left out (they bend hue the least).
    const Imagefloat* src = (oprevi && oprevi->getWidth() == pW && oprevi->getHeight() == pH) ? oprevi : orig_prev;

    // Scale image coords to preview coords
    int px = x / scale;
    int py = y / scale;

    if (!src || px < 0 || py < 0 || px >= pW || py >= pH) {
        hOut = sOut = vOut = 0.f;
        return;
    }

    // Average a small rect
    int x1 = std::max(0, px - rectSize);
    int y1 = std::max(0, py - rectSize);
    int x2 = std::min(pW - 1, px + rectSize);
    int y2 = std::min(pH - 1, py + rectSize);

    const auto& mix = params->chmixer;
    const bool mixchannels = mix.enabled;
    const double expcomp = params->toneCurve.expcomp;
    const float exp_scale = std::pow(2.0, expcomp);
    const float comp = (std::max(0.0, expcomp) + 1.0) * params->toneCurve.hlcompr / 100.0;
    const float shoulder = ((65536.f / std::max(1.0f, exp_scale)) * (params->toneCurve.hlcomprthresh / 200.f)) + 0.1f;
    const float hlrange = 65536.f - shoulder;
    const bool useHl = static_cast<bool>(hltonecurve);
    const bool useSh = params->toneCurve.black != 0 && static_cast<bool>(shtonecurve);
    const bool useTc = static_cast<bool>(tonecurve);

    float rSum = 0.f, gSum = 0.f, bSum = 0.f;
    int count = 0;
    for (int i = y1; i <= y2; ++i) {
        for (int j = x1; j <= x2; ++j) {
            float r = src->r(i, j);
            float g = src->g(i, j);
            float b = src->b(i, j);

            if (mixchannels) {
                const float rm = (r * mix.red[0] + g * mix.red[1] + b * mix.red[2]) / 1000.f;
                const float gm = (r * mix.green[0] + g * mix.green[1] + b * mix.green[2]) / 1000.f;
                const float bm = (r * mix.blue[0] + g * mix.blue[1] + b * mix.blue[2]) / 1000.f;
                r = rm;
                g = gm;
                b = bm;
            }

            if (useHl) {
                const auto hl = [&](float v) {
                    return v < MAXVALF ? hltonecurve[std::max(v, 0.f)] : CurveFactory::hlcurve(exp_scale, comp, hlrange, v);
                };
                const float tonefactor = (hl(r) + hl(g) + hl(b)) / 3.f;
                r *= tonefactor;
                g *= tonefactor;
                b *= tonefactor;
            }

            if (useSh) {
                const float tonefactor = shtonecurve[std::max(0.f, 0.299f * r + 0.587f * g + 0.114f * b)];
                r *= tonefactor;
                g *= tonefactor;
                b *= tonefactor;
            }

            if (useTc) {
                r = tonecurve[LIM(r, 0.f, 65535.f)];
                g = tonecurve[LIM(g, 0.f, 65535.f)];
                b = tonecurve[LIM(b, 0.f, 65535.f)];
            }

            rSum += r;
            gSum += g;
            bSum += b;
            ++count;
        }
    }

    if (count > 0) {
        float h, s, v;
        Color::rgb2hsvtc(std::max(rSum / count, 0.f), std::max(gSum / count, 0.f), std::max(bSum / count, 0.f), h, s, v);
        h /= 6.f;

        const float sat = params->toneCurve.saturation / 100.f;
        if (sat > 0.f) {
            s = std::max(0.f, intp(sat, 1.f - SQR(SQR(1.f - std::min(s, 1.0f))), s));
        } else {
            s *= 1.f + sat;
        }

        if (params->hsvequalizer.enabled
                && static_cast<FlatCurveType>(params->hsvequalizer.hcurve.at(0)) > FCT_Linear) {
            const FlatCurve hCurve(params->hsvequalizer.hcurve);
            if (!hCurve.isIdentity()) {
                h = (hCurve.getVal(h) - 0.5) * 2.0 + static_cast<double>(h);
                if (h > 1.f) {
                    h -= 1.f;
                } else if (h < 0.f) {
                    h += 1.f;
                }
            }
        }

        hOut = LIM(h, 0.f, 1.f);
        sOut = LIM(s, 0.f, 1.f);
        vOut = LIM(v, 0.f, 1.f);
    } else {
        hOut = sOut = vOut = 0.f;
    }
}

void ImProcCoordinator::getAutoCrop(double ratio, int &x, int &y, int &w, int &h)
{

    MyMutex::MyLock lock(mProcessing);

    LensCorrection *pLCPMap = nullptr;

    if (params->lensProf.useLcp() && imgsrc->getMetaData()->getFocalLen() > 0) {
        const std::shared_ptr<LCPProfile> pLCPProf = LCPStore::getInstance()->getProfile(params->lensProf.lcpFile);

        if (pLCPProf) pLCPMap = new LCPMapper(pLCPProf, imgsrc->getMetaData()->getFocalLen(), imgsrc->getMetaData()->getFocalLen35mm(), imgsrc->getMetaData()->getFocusDist(),
                                                  0, false, params->lensProf.useDist, fullw, fullh, params->coarse, imgsrc->getRotateDegree());
    }

    double fillscale = ipf.getTransformAutoFill(fullw, fullh, pLCPMap);

    if (ratio > 0) {
        w = fullw * fillscale;
        h = w / ratio;

        if (h > fullh * fillscale) {
            h = fullh * fillscale;
            w = h * ratio;
        }
    } else {
        w = fullw * fillscale;
        h = fullh * fillscale;
    }

    x = (fullw - w) / 2;
    y = (fullh - h) / 2;
}

void ImProcCoordinator::setMonitorProfile(const Glib::ustring& profile, RenderingIntent intent)
{
    monitorProfile = profile;
    monitorIntent = intent;
}

void ImProcCoordinator::getMonitorProfile(Glib::ustring& profile, RenderingIntent& intent) const
{
    profile = monitorProfile;
    intent = monitorIntent;
}

void ImProcCoordinator::setSoftProofing(bool softProof, bool gamutCheck)
{
    this->softProof = softProof;
    this->gamutCheck = gamutCheck;
}

void ImProcCoordinator::getSoftProofing(bool &softProof, bool &gamutCheck)
{
    softProof = this->softProof;
    gamutCheck = this->gamutCheck;
}

ProcEvent ImProcCoordinator::setSharpMask(bool sharpMask)
{
    if (this->sharpMask != sharpMask) {
        sharpMaskChanged = true;
        this->sharpMask = sharpMask;
        return params->pdsharpening.enabled ? rtengine::EvPdShrMaskToggled : rtengine::EvShrEnabled;
    } else {
        sharpMaskChanged = false;
        return rtengine::EvShrEnabled;
    }
}

void ImProcCoordinator::saveInputICCReference(const Glib::ustring& fname, bool apply_wb)
{

    MyMutex::MyLock lock(mProcessing);

    int fW, fH;
    std::unique_ptr<ProcParams> validParams(new ProcParams());
    getParams(validParams.get());

    int tr = getCoarseBitMask(validParams->coarse);

    imgsrc->getFullSize(fW, fH, tr);
    PreviewProps pp(0, 0, fW, fH, 1);
    ProcParams ppar = *validParams;
    ppar.toneCurve.hrenabled = false;
    ppar.icm.inputProfile = "(none)";
    Imagefloat* im = new Imagefloat(fW, fH);
    RawPipeline::preprocess(*imgsrc, ppar.raw, ppar.lensProf, ppar.coarse, false);
    double dummy = 0.0;
    imgsrc->demosaic(ppar.raw, false, dummy);
    ColorTemp currWB = ColorTemp(validParams->wb.temperature, validParams->wb.green, validParams->wb.equal, validParams->wb.method, validParams->wb.observer);

    if (validParams->wb.method == "Camera") {
        currWB = imgsrc->getWB();
    } else if (validParams->wb.method == "autold") {
        if (lastAwbEqual != validParams->wb.equal || lastAwbObserver != validParams->wb.observer || lastAwbTempBias != validParams->wb.tempBias) {
            double rm, gm, bm;
            imgsrc->getAutoWBMultipliers(rm, gm, bm);

            if (rm != -1.) {
                autoWB.update(rm, gm, bm, validParams->wb.equal, validParams->wb.observer, validParams->wb.tempBias);
                lastAwbEqual = validParams->wb.equal;
                lastAwbObserver = validParams->wb.observer;
                lastAwbTempBias = validParams->wb.tempBias;
            } else {
                lastAwbEqual = -1.;
                lastAwbObserver = ColorTemp::DEFAULT_OBSERVER;
                lastAwbTempBias = 0.0;
                autoWB.useDefaults(validParams->wb.equal, validParams->wb.observer);
            }
        }

        currWB = autoWB;
    }

    if (!apply_wb) {
        currWB = ColorTemp(); // = no white balance
    }

    imgsrc->getImage(currWB, tr, im, pp, ppar.toneCurve, ppar.raw);
    ImProcFunctions ipf(&ppar, true);

    if (ipf.needsTransform(fW, fH, imgsrc->getRotateDegree(), imgsrc->getMetaData())) {
        Imagefloat* trImg = new Imagefloat(fW, fH);
        ipf.transform(im, trImg, 0, 0, 0, 0, fW, fH, fW, fH,
                      imgsrc->getMetaData(), imgsrc->getRotateDegree(), true);
        delete im;
        im = trImg;
    }

    if (validParams->crop.enabled) {
        Imagefloat *tmpim = new Imagefloat(validParams->crop.w, validParams->crop.h);
        int cx = validParams->crop.x;
        int cy = validParams->crop.y;
        int cw = validParams->crop.w;
        int ch = validParams->crop.h;
#ifdef _OPENMP
        #pragma omp parallel for
#endif

        for (int i = cy; i < cy + ch; i++) {
            for (int j = cx; j < cx + cw; j++) {
                tmpim->r(i - cy, j - cx) = im->r(i, j);
                tmpim->g(i - cy, j - cx) = im->g(i, j);
                tmpim->b(i - cy, j - cx) = im->b(i, j);
            }
        }

        delete im;
        im = tmpim;
    }

    // image may contain out of range samples, clip them to avoid wrap-arounds
#ifdef _OPENMP
    #pragma omp parallel for
#endif

    for (int i = 0; i < im->getHeight(); i++) {
        for (int j = 0; j < im->getWidth(); j++) {
            im->r(i, j) = CLIP(im->r(i, j));
            im->g(i, j) = CLIP(im->g(i, j));
            im->b(i, j) = CLIP(im->b(i, j));
        }
    }

    int imw, imh;
    double tmpScale = ipf.resizeScale(validParams.get(), fW, fH, imw, imh);

    if (tmpScale != 1.0) {
        Imagefloat* tempImage = new Imagefloat(imw, imh);
        ipf.resize(im, tempImage, tmpScale);
        delete im;
        im = tempImage;
    }

    im->setMetadata(Exiv2Metadata(imgsrc->getFileName(), false));

    im->saveTIFF(fname, 16, false, true);
    delete im;

    ProgressListener* const progress = plistener;
    if (progress) {
        progress->setProgressState(false);
    }

    //im->saveJPEG (fname, 85);
}

void requestAIDenoise(StagedImageProcessor* processor, const std::shared_ptr<AIDenoiseRequest>& request)
{
    if (auto* coordinator = dynamic_cast<ImProcCoordinator*>(processor)) {
        coordinator->requestAIDenoise(request);
    } else {
        request->done(false, {});
    }
}

void ImProcCoordinator::requestAIDenoise(const std::shared_ptr<AIDenoiseRequest>& request, bool allowRefine)
{
    // Use the coordinator's serialized executor. Closing a photo cancels
    // queued tasks and waits for any active source reader, as for dust scans.
    MyMutex::MyLock startLock(updaterThreadStart);
    if (destroying) {
        request->done(false, {});
        return;
    }
    auto task = PreviewProcessingExecutor::instance().enqueue([this, request, allowRefine]() {
        if (request->cancelled || destroying) {
            return;
        }
        try {
            // This runs on the serialized owner executor. Never seed a
            // long-lived denoise from a provisional demosaic. Coalesce
            // with the pending refinement, then queue one retry behind it.
            if (allowRefine && imgsrc && imgsrc->isRAW() && !highDetailRawComputed) {
                startProcessing(M_HIGHQUAL);
                requestAIDenoise(request, false);
                return;
            }
            const long long start = edittrace::enabled() ? edittrace::nowUs() : 0;
            auto& manager = AIDenoiseManager::getInstance();
            std::shared_ptr<const AIDenoiseSource> source;
            std::unique_ptr<Imagefloat> input;
            int iso = 0;
            bool reused = false;
            {
                MyMutex::MyLock lock(mProcessing);
                if (request->cancelled || destroying) {
                    return;
                }
                if (imgsrc && imgsrc->getFileName() == request->path && params
                        && (!imgsrc->isRAW() || highDetailRawComputed)) {
                    if (!denoiseSource_ || !denoiseSource_->matches(currWB, *params)) {
                        denoiseSource_ = std::make_shared<AIDenoiseSource>(currWB, *params);
                    }
                    source = denoiseSource_;
                    reused = manager.canReuse(*request, source);
                    if (!reused) {
                        input = createDemosaicedImageLocked();
                        if (const auto* md = imgsrc->getMetaData()) {
                            iso = md->getISOSpeed();
                        }
                    }
                }
            }
            if (request->cancelled || destroying) {
                return;
            }
            if (edittrace::enabled()) {
                edittrace::logf("aiDenoise prepare=%.1fms reused=%d", (edittrace::nowUs()-start)/1000., int(reused));
            }
            if (reused) {
                request->done(true, {});
            } else if (input && input->getWidth() > 0 && input->getHeight() > 0) {
                manager.startDenoising(request, source, std::move(input), iso);
            } else {
                request->done(false, {});
            }
        } catch (...) {
            request->done(false, {});
        }
    }, "denoiseInput", this, backgroundPriority_, true);
    rememberProcessingTask(std::move(task.completion), std::move(task.cancel));
}

std::unique_ptr<Imagefloat> ImProcCoordinator::createDemosaicedImage()
{
    MyMutex::MyLock lock(mProcessing);
    return createDemosaicedImageLocked();
}

std::unique_ptr<Imagefloat> ImProcCoordinator::createDemosaicedImageLocked()
{

    if (destroying || !imgsrc || !params) {
        return nullptr;
    }

    int fW, fH;
    int tr = getCoarseBitMask(params->coarse);
    imgsrc->getFullSize(fW, fH, tr);

    std::unique_ptr<Imagefloat> im(new Imagefloat(fW, fH));
    PreviewProps pp(0, 0, fW, fH, 1);
    imgsrc->getImage(currWB, tr, im.get(), pp, params->toneCurve, params->raw);

    return im;
}

void ImProcCoordinator::stopProcessing()
{

    destroying = true;
    cancelProcessingTasks(true);
}

void ImProcCoordinator::signalStop()
{
    destroying = true;
    cancelProcessingTasks(false);
}

void ImProcCoordinator::cancelProcessingTasks(bool wait)
{
    cancelSmartRepairs();
    std::vector<ProcessingTaskHandle> tasks;
    updaterThreadStart.lock();
    if (wait) {
        tasks.swap(processingTasks);
    } else {
        tasks = processingTasks;
    }
    updaterThreadStart.unlock();

    for (auto& task : tasks) {
        if (task.cancel) {
            task.cancel();
        }
    }
    if (wait) {
        for (auto& task : tasks) {
            if (task.completion.valid()) {
                task.completion.wait();
            }
        }
    }
}

void ImProcCoordinator::rememberProcessingTask(
    std::shared_future<void> completion,
    std::function<void()> cancel)
{
    processingTasks.erase(
        std::remove_if(
            processingTasks.begin(),
            processingTasks.end(),
            [](const ProcessingTaskHandle& task) {
                return task.completion.valid()
                    && task.completion.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            }),
        processingTasks.end());
    processingTasks.push_back({std::move(completion), std::move(cancel)});
}

void ImProcCoordinator::setFullQualityTwin(std::shared_ptr<FullQualityTwin> twin)
{
    std::shared_ptr<FullQualityTwin> previous;
    {
        std::lock_guard<std::mutex> lock(fullQualityTwinMutex);
        previous = std::move(fullQualityTwin);
        // Too late once the raw is already demosaiced at full quality.
        fullQualityTwin = destroying ? nullptr : std::move(twin);
    }
    if (previous) {
        previous->abandon();
    }
}

void ImProcCoordinator::startProcessing()
{
    if (destroying) {
        return;
    }

    updaterThreadStart.lock();
    if (!destroying && !updaterRunning) {
        updaterRunning = true;
        auto task = PreviewProcessingExecutor::instance().enqueue([this]() { process(); }, "preview", this, backgroundPriority_);
        rememberProcessingTask(std::move(task.completion), std::move(task.cancel));
    }

    updaterThreadStart.unlock();
}

bool ImProcCoordinator::scheduleCropUpdate(Crop* crop)
{
    updaterThreadStart.lock();
    if (destroying) {
        updaterThreadStart.unlock();
        return false;
    }

    auto task = PreviewProcessingExecutor::instance().enqueue([crop]() { crop->fullUpdate(); }, "cropFullUpdate", this, backgroundPriority_);
    rememberProcessingTask(std::move(task.completion), std::move(task.cancel));
    updaterThreadStart.unlock();
    return true;
}

void ImProcCoordinator::startProcessing(int changeCode)
{
    paramsUpdateMutex.lock();
    changeSinceLast = mergePreviewRefresh(changeSinceLast, changeCode);
    paramsUpdateMutex.unlock();

    startProcessing();
}

void ImProcCoordinator::process()
{
    ProgressListener* progress = plistener;
    if (!destroying && progress) {
        progress->setProgressState(true);
    }

    paramsUpdateMutex.lock();

    while (true) {
        if (destroying) {
            changeSinceLast = 0;
            updaterThreadStart.lock();
            updaterRunning = false;
            updaterThreadStart.unlock();
            paramsUpdateMutex.unlock();

            // Balance the setProgressState(true) sent when this thread
            // started. Skipping it leaves the listener's processing flag
            // wedged true, which blocks the editor's deferred high-quality
            // refinement for the next image.
            progress = plistener;
            if (progress) {
                progress->setProgressState(false);
            }
            return;
        }

        if (!changeSinceLast) {
            paramsUpdateMutex.unlock();

            progress = plistener;
            if (progress) {
                progress->setProgressState(false);
            }

            paramsUpdateMutex.lock();

            if (changeSinceLast && !destroying) {
                paramsUpdateMutex.unlock();

                progress = plistener;
                if (!destroying && progress) {
                    progress->setProgressState(true);
                }

                paramsUpdateMutex.lock();
                continue;
            }

            updaterThreadStart.lock();
            if (changeSinceLast && !destroying) {
                updaterThreadStart.unlock();
                paramsUpdateMutex.unlock();

                progress = plistener;
                if (progress) {
                    progress->setProgressState(true);
                }

                paramsUpdateMutex.lock();
                continue;
            }
            updaterRunning = false;
            updaterThreadStart.unlock();
            paramsUpdateMutex.unlock();
            return;
        }

        const bool filmOnly = changeSinceLast == EFFECTS && !tweakOperator
            && !resumeAbandonedPass_ && !sharpMaskChanged
            && nextParams->filmPresets.enabled && nextParams->filmPresets.modelVersion >= 5
            && !(params->filmPresets == nextParams->filmPresets)
            && params->softlight == nextParams->softlight
            && params->lightEffects == nextParams->lightEffects && params->grain == nextParams->grain;

        const bool panningRelatedChange =
            params->toneCurve.isPanningRelatedChange(nextParams->toneCurve)
            || params->labCurve != nextParams->labCurve
            || params->locallab != nextParams->locallab
            || params->localContrast != nextParams->localContrast
            || params->rgbCurves != nextParams->rgbCurves
            || params->colorToning != nextParams->colorToning
            || params->vibrance != nextParams->vibrance
            //     || params->wb != nextParams->wb //isPanningRelatedChange(nextParams->wb)
            || params->wb.isPanningRelatedChange(nextParams->wb)
            || params->colorappearance != nextParams->colorappearance
            || params->epd != nextParams->epd
            || params->fattal != nextParams->fattal
            || params->sh != nextParams->sh
            || params->toneEqualizer != nextParams->toneEqualizer
            || params->crop != nextParams->crop
            || params->coarse != nextParams->coarse
            || params->commonTrans != nextParams->commonTrans
            || params->rotate != nextParams->rotate
            || params->distortion != nextParams->distortion
            || params->lensProf != nextParams->lensProf
            || params->perspective != nextParams->perspective
            || params->gradient != nextParams->gradient
            || params->pcvignette != nextParams->pcvignette
            || params->cacorrection != nextParams->cacorrection
            || params->vignetting != nextParams->vignetting
            || params->chmixer != nextParams->chmixer
            || params->blackwhite != nextParams->blackwhite
            || params->aiDenoise != nextParams->aiDenoise
            || params->icm != nextParams->icm
            || params->hsvequalizer != nextParams->hsvequalizer
            || params->pointcolor != nextParams->pointcolor
            || params->filmSimulation != nextParams->filmSimulation
            || params->filmPresets != nextParams->filmPresets
            // In particular, disabling the last effect needs to remove
            // it from the navigator even when no other slider moved.
            || params->grain != nextParams->grain
            || params->lightEffects != nextParams->lightEffects
            || params->softlight != nextParams->softlight
            || params->raw != nextParams->raw
            || params->retinex != nextParams->retinex
            || params->wavelet != nextParams->wavelet
            || params->dirpyrequalizer != nextParams->dirpyrequalizer
            || params->dehaze != nextParams->dehaze
            || params->pdsharpening != nextParams->pdsharpening
            || params->filmNegative != nextParams->filmNegative
            || params->doubleExposure != nextParams->doubleExposure
            || params->spot.enabled != nextParams->spot.enabled
            || sharpMaskChanged
            // The pass before this one stood down: this one publishes for it.
            || resumeAbandonedPass_;

        sharpMaskChanged = false;
        resumeAbandonedPass_ = false;

        *params = *nextParams;
        smartRepairPass_ = std::atomic_load(&smartRepairRequest_);
        int change = changeSinceLast;
        changeSinceLast = 0;

        // Claim the stamped edits along with the flags: everything submitted
        // up to this point is satisfied by the pass we are about to run.
        currentEditSerialFirst_ = pendingEditSerialFirst_;
        currentEditSerialLast_ = pendingEditSerialLast_;
        pendingEditSerialFirst_ = 0;
        pendingEditSerialLast_ = 0;

        if (currentEditSerialFirst_ != 0) {
            edittrace::logf("passStart serial=%llu..%llu flags=0x%x queued=%.1fms",
                            currentEditSerialFirst_, currentEditSerialLast_, change,
                            edittrace::ageMs(currentEditSerialFirst_));
        }

        if (tweakOperator) {
            // TWEAKING THE PROCPARAMS FOR THE SPOT ADJUSTMENT MODE
            backupParams();
            tweakOperator->tweakParams(*params);
        } else if (paramsBackup) {
            paramsBackup.release();
        }

        paramsUpdateMutex.unlock();

        // M_VOID means no update, and is a bit higher that the rest
        if (change & (~M_VOID)) {
            try {
                updatePreviewImage(change, panningRelatedChange, filmOnly);
                // A first frame is on screen: the twin may now take cores
                // for its demosaic without delaying it.
                std::lock_guard<std::mutex> lock(fullQualityTwinMutex);
                if (fullQualityTwin) {
                    fullQualityTwin->releasePrecompute();
                }
            } catch (const SmartRepairCancelled&) {
                // The next queued parameter snapshot owns the replacement.
            } catch (const std::bad_alloc&) {
                // Out of memory, usually for a moment -- another program
                // loading onto the GPU it shares. Free the AI models and run
                // the pass once more rather than leave a stale preview.
                std::fprintf(
                    stderr,
                    "Preview processing ran out of memory for '%s'; freeing caches and AI models and retrying\n",
                    imgsrc ? imgsrc->getFileName().c_str() : "");
                // Drops the caches that are cheap to rebuild along with the
                // idle models. Refused when a trim ran moments ago, in which
                // case the models are still worth a try on their own.
                if (!MemGuard::trim(1, "preview pass out of memory")) {
                    AIIdleReaper::releaseNow();
                    MemGuard::logNow("preview pass out of memory");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                // One retry, never a loop: if it fails too the stale preview
                // stays until the next edit, and that is said once.
                const auto retryFailed = [this](const char* what) {
                    if (oomRetryReported_) {
                        return;
                    }
                    oomRetryReported_ = true;
                    std::fprintf(stderr, "Preview processing retry failed for '%s': %s; keeping the previous preview\n",
                                 imgsrc ? imgsrc->getFileName().c_str() : "", what);
                    MemGuard::logNow("preview retry failed after running out of memory");
                };
                try {
                    updatePreviewImage(change, panningRelatedChange, filmOnly);
                } catch (const SmartRepairCancelled&) {
                } catch (const std::exception& error) {
                    if (smartRepairPass_ && !smartRepairPass_->cancelled) smartRepairPass_->stage = SmartRepairStage::Failed;
                    retryFailed(error.what());
                } catch (...) {
                    retryFailed("unknown exception");
                }
            } catch (const std::exception& error) {
                if (smartRepairPass_ && !smartRepairPass_->cancelled) smartRepairPass_->stage = SmartRepairStage::Failed;
                std::fprintf(
                    stderr,
                    "Preview processing recovered from exception for '%s': %s\n",
                    imgsrc ? imgsrc->getFileName().c_str() : "",
                    error.what());
            } catch (...) {
                std::fprintf(
                    stderr,
                    "Preview processing recovered from unknown exception for '%s'\n",
                    imgsrc ? imgsrc->getFileName().c_str() : "");
            }
        }

        paramsUpdateMutex.lock();
    }
}

ProcParams* ImProcCoordinator::beginUpdateParams()
{
    paramsUpdateMutex.lock();

    return nextParams.get();
}

std::shared_ptr<MaskFrame> MaskFrame::capture(StagedImageProcessor* processor, int index, int limit)
{
    auto* ipc = dynamic_cast<ImProcCoordinator*>(processor);
    if (!ipc || !ipc->paramsUpdateMutex.trylock()) return {};
    struct Release {
        MyMutex& mutex;
        ~Release() { mutex.unlock(); }
    } release{ipc->paramsUpdateMutex};
    const auto& params = *ipc->nextParams;
    if (index < 0) index = params.locallab.selspot;
    if (index < 0 || index >= int(params.locallab.spots.size()) || !ipc->imgsrc) return {};
    auto frame = std::make_shared<MaskFrame>();
    frame->local.enabled = true;
    frame->local.selspot = 0;
    frame->local.spots.push_back(params.locallab.spots[index]);
    frame->image = ipc->imgsrc->getFileName().raw();
    ipc->imgsrc->getFullSize(frame->fw, frame->fh, getCoarseBitMask(params.coarse));
    if (frame->fw <= 0 || frame->fh <= 0) return {};
    frame->skip = std::max(1, (std::max(frame->fw, frame->fh) + limit - 1) / limit);
#ifdef RT_AI_MASKING
    if (frame->local.spots.front().useAIMask) {
        frame->geometry = aiMaskGeometryKey(params);
        frame->generation = AIMaskCache::getInstance().getGeneration();
    }
#endif
    return frame;
}

ProcParams* ImProcCoordinator::tryBeginUpdateParams()
{
    if (!paramsUpdateMutex.trylock()) {
        return nullptr;
    }

    return nextParams.get();
}

void ImProcCoordinator::endUpdateParams(ProcEvent change)
{
    int action = RefreshMapper::getInstance()->getAction(change);
    endUpdateParams(action);
}

void ImProcCoordinator::endUpdateParams(int changeFlags)
{
    updateSmartRepairRequest();
    changeSinceLast = mergePreviewRefresh(changeSinceLast, changeFlags);

    // Stamp the edit so a single slider tick can be followed from here to the
    // painted pixels. Two serials are kept per batch: the oldest edit still
    // unrendered (the true worst-case latency a user perceives) and the
    // newest (what the next published frame will actually contain).
    const unsigned long long serial = edittrace::noteSubmit();

    if (serial != 0) {
        if (pendingEditSerialFirst_ == 0) {
            pendingEditSerialFirst_ = serial;
        }

        pendingEditSerialLast_ = serial;
        edittrace::logf("submit serial=%llu flags=0x%x pendingSince=%llu",
                        serial, changeFlags, pendingEditSerialFirst_);
    }

    paramsUpdateMutex.unlock();
    startProcessing();
}

void ImProcCoordinator::updateSmartRepairRequest(bool force)
{
    // Called under paramsUpdateMutex. Compare against the last submitted
    // snapshot, never the parameters currently being read by a worker.
    if (!force && repairRequestParams_
        && repairRequestParams_->spot == nextParams->spot
        && repairRequestParams_->raw == nextParams->raw
        && repairRequestParams_->wb == nextParams->wb
        && repairRequestParams_->coarse == nextParams->coarse
        && repairRequestParams_->icm == nextParams->icm
        && repairRequestParams_->toneCurve.hrenabled == nextParams->toneCurve.hrenabled
        && repairRequestParams_->toneCurve.method == nextParams->toneCurve.method
        && repairRequestParams_->toneCurve.hlbl == nextParams->toneCurve.hlbl
        && repairRequestParams_->toneCurve.hlth == nextParams->toneCurve.hlth) return;
    cancelSmartRepairs();
    repairRequestParams_.reset(new ProcParams(*nextParams));
    unsigned int methods = 0;
    if (nextParams->spot.enabled) {
        for (const auto& entry : nextParams->spot.entries) {
            const int m = int(entry.method) - int(procparams::SpotMethod::AI_REMOVE);
            if (m >= 0 && m < 4) methods |= 1u << m;
        }
    }
    SmartRepairJob request;
    if (methods) request = std::make_shared<SmartRepairControl>(++repairGeneration_, methods);
    std::atomic_store(&smartRepairRequest_, std::move(request));
}

SmartRepairStatus ImProcCoordinator::getSmartRepairStatus() const
{
    auto job = std::atomic_load(&smartRepairRequest_);
    return job ? job->status() : SmartRepairStatus{};
}

void ImProcCoordinator::cancelSmartRepairs()
{
    auto job = std::atomic_load(&smartRepairRequest_);
    if (job) {
        job->cancel();
        auto suspended = std::make_shared<SmartRepairControl>(job->generation, job->methods);
        suspended->suspended = true;
        suspended->stage = SmartRepairStage::Cancelled;
        std::atomic_compare_exchange_strong(&smartRepairRequest_, &job, suspended);
    }
}

void ImProcCoordinator::retrySmartRepairs()
{
    paramsUpdateMutex.lock();
    updateSmartRepairRequest(true);
    paramsUpdateMutex.unlock();
    startProcessing(SPOTADJUST | M_HIGHQUAL);
}

bool ImProcCoordinator::hasPendingChange()
{
    // Best-effort peek: a miss just means we do the work we could have skipped.
    if (!paramsUpdateMutex.trylock()) {
        return false;
    }

    const bool pending = changeSinceLast != 0;
    paramsUpdateMutex.unlock();

    return pending;
}

bool ImProcCoordinator::getHighQualComputed()
{
    // this function may only be called from detail windows
    if (!highQualityComputed) {
        if (App::get().options().prevdemo == PD_Sidecar) {
            // we already have high quality preview
            setHighQualComputed();
        } else {
            for (size_t i = 0; i < crops.size() - 1; ++i) { // -1, because last entry is the freshly created detail window
                if (crops[i]->get_skip() == 1) {   // there is at least one crop with skip == 1 => we already have high quality preview
                    setHighQualComputed();
                    break;
                }
            }
        }
    }

    return highQualityComputed;
}

void ImProcCoordinator::setHighQualComputed()
{
    highQualityComputed = true;
}

void ImProcCoordinator::requestUpdateWaveform()
{
    HistogramListener* const histListener = hListener.load();
    if (!histListener) {
        return;
    }

    bool updated = updateWaveforms();

    if (updated) {
        notifyHistogramChanged();
    }
}

void ImProcCoordinator::requestUpdateHistogram()
{
    HistogramListener* const histListener = hListener.load();
    if (!histListener) {
        return;
    }

    bool updated = updateLRGBHistograms();

    if (updated) {
        notifyHistogramChanged();
    }
}

// Run only under mProcessing on the serialized owner executor. Consume the
// latest pending inputs once and publish all three channels together.
void ImProcCoordinator::updateRawHistogram()
{
    if (rawHistogramReader_) {
        auto result = std::make_shared<RawHistogram>();
        rawHistogramReader_(result->red, result->green, result->blue);
        rawHistogramReader_ = {};
        std::atomic_store(&rawHistogram_, std::shared_ptr<const RawHistogram>(std::move(result)));
    }
}

void ImProcCoordinator::requestUpdateHistogramRaw()
{
    // Scope switches originate on GTK. Queue behind pending photo changes
    // without forcing another preview pass or waiting for a render lock.
    MyMutex::MyLock startLock(updaterThreadStart);
    if (destroying || !hListener.load() || rawHistogramQueued_.exchange(true)) {
        return;
    }

    auto task = PreviewProcessingExecutor::instance().enqueue([this]() {
        MyMutex::MyLock lock(mProcessing);
        rawHistogramQueued_ = false;
        auto* listener = hListener.load();
        if (destroying || !listener || !listener->updateHistogramRaw()) {
            return;
        }
        updateRawHistogram();
        if (!destroying && hListener.load() == listener && listener->updateHistogramRaw()) {
            notifyHistogramChanged();
        }
    }, "rawHistogram", this, backgroundPriority_, true);
    rememberProcessingTask(std::move(task.completion), std::move(task.cancel));
}

void ImProcCoordinator::requestUpdateVectorscopeHC()
{
    HistogramListener* const histListener = hListener.load();
    if (!histListener) {
        return;
    }

    bool updated = updateVectorscopeHC();

    if (updated) {
        notifyHistogramChanged();
    }
}

void ImProcCoordinator::requestUpdateVectorscopeHS()
{
    HistogramListener* const histListener = hListener.load();
    if (!histListener) {
        return;
    }

    bool updated = updateVectorscopeHS();

    if (updated) {
        notifyHistogramChanged();
    }
}

}
