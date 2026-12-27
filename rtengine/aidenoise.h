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
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <glibmm/ustring.h>

#include "colortemp.h"
#include "imagefloat.h"
#include "procparams.h"
#include "rtgui/threadutils.h"

namespace rtengine
{

class StagedImageProcessor;
// The processor is the sole long-lived owner. Inference and the cache
// keep weak references so they cannot revive a superseded input.
struct AIDenoiseSource {
    ColorTemp wb;
    procparams::CoarseTransformParams coarse;
    procparams::ToneCurveParams tone;
    procparams::RAWParams raw;
    procparams::LensProfParams lens;
    procparams::CaptureSharpeningParams sharpen;
    procparams::RetinexParams retinex;
    Glib::ustring workingProfile;

    AIDenoiseSource(const ColorTemp& current, const procparams::ProcParams& params);
    bool matches(const ColorTemp& current, const procparams::ProcParams& params) const;
};

// One cancellable request spans the source-preparation task and inference.
// Callbacks use weak references so a closed editor cannot be kept alive.
struct AIDenoiseRequest {
    Glib::ustring path;
    procparams::AIDenoiseParams params;
    std::atomic<bool> cancelled{false};
    std::function<void(double)> progress;
    std::function<void(bool, const Glib::ustring&)> done;
};

void requestAIDenoise(StagedImageProcessor* processor, const std::shared_ptr<AIDenoiseRequest>& request);

// AIDenoiseManager runs RawRefinery's TreeNet denoise model natively via
// ONNX Runtime (with DirectML acceleration on Windows). There is no Python
// interpreter, external RawRefinery installation, or subprocess involved.
//
// The inference pipeline mirrors rawrefinery_cli.py:
//   1. Receive Steep's demosaiced image directly in memory
//   2. Tile to 256x256 with stride 64 (75% overlap)
//   3. Run model(rgb_tile, iso_cond) in bounded batches
//   4. Stream the tiles into a cosine-weighted output buffer
//   5. Remove position-dependent tile bias and preserve highlights
//
// The session is reused across invocations and lazily reset on GPU/CPU mode
// change. The model is shipped in Steep's data bundle, with the historical
// RawRefinery user-data location retained as a compatibility fallback.
class AIDenoiseManager
{
public:
    static AIDenoiseManager& getInstance();

    bool isAvailable() const { return available_; }
    bool isDetecting() const { return detecting_; }
    void detect();
    void setDetectDoneCallback(std::function<void(bool)> cb) { detectDoneCb_ = cb; }

    void startDenoising(const std::shared_ptr<AIDenoiseRequest>& request,
                        const std::shared_ptr<const AIDenoiseSource>& source,
                        std::unique_ptr<Imagefloat> inputImage, int iso);
    bool canReuse(const AIDenoiseRequest& request, const std::shared_ptr<const AIDenoiseSource>& source) const;

    // Runs the same denoise on the calling thread and hands the result back
    // without touching the cache, so an export of a photo the cache does not
    // hold still gets it. Works without detect(); nullptr on failure.
    std::unique_ptr<Imagefloat> denoiseNow(
        const procparams::AIDenoiseParams& params,
        const Imagefloat& input,
        int iso,
        Glib::ustring* error = nullptr);

    // Validate and acquire the same immutable image in one critical section.
    std::shared_ptr<const Imagefloat> getCachedResult(const Glib::ustring& rawPath,
        const procparams::ProcParams& params, const ColorTemp& wb) const;
    // Identity probe for the edit benchmark only. Never use for rendering.
    std::shared_ptr<const Imagefloat> getCachedResult() const;

    void clearCache();
    // The result is a full-resolution float image (~300 MB at 26 MP) that
    // nothing else frees. Dropped when its photo is closed...
    void clearCacheFor(const Glib::ustring& rawPath);
    // ...and by the memory trimmer when it belongs to none of `keep`.
    void clearCacheUnless(const std::vector<Glib::ustring>& keep);

private:
    AIDenoiseManager();
    ~AIDenoiseManager();

    AIDenoiseManager(const AIDenoiseManager&) = delete;
    AIDenoiseManager& operator=(const AIDenoiseManager&) = delete;

    // Find the model file on disk; empty string if not found.
    Glib::ustring findModelPath() const;

    // The inference itself, shared by the background and synchronous entry
    // points. Serialised on the ONNX session.
    std::unique_ptr<Imagefloat> runInference(
        const procparams::AIDenoiseParams& params,
        const Imagefloat& input,
        int iso,
        const std::function<void(double)>& progressCb,
        const std::atomic<bool>* cancel,
        Glib::ustring& error);

    // PIMPL: ONNX Runtime types are kept out of the header so callers don't
    // need to include onnxruntime headers.
    struct Impl;
    std::unique_ptr<Impl> impl_;

    std::atomic<bool> available_;
    std::atomic<bool> detecting_;
    std::atomic<bool> running_;

    std::function<void(bool)> detectDoneCb_;

    // Result cache
    mutable MyMutex cacheMutex_;
    std::shared_ptr<Imagefloat> cachedResult_;
    Glib::ustring cachedRawPath_;
    double cachedIso_;
    bool cachedGpu_ = false;
    std::weak_ptr<const AIDenoiseSource> cachedSource_;
    bool setCachedResult(std::unique_ptr<Imagefloat> result, const AIDenoiseRequest& request,
                         const std::weak_ptr<const AIDenoiseSource>& source);
};

} // namespace rtengine
