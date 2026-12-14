/*
 *  This file is part of RawTherapee.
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

#ifdef RT_AI_MASKING

#include "aiinpainting.h"
#include "onnxdims.h"
#include "aiidlereaper.h"
#include "memguard.h"
#include "onnxruntime_compat.h"
#include "repairmath.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#include <glib.h>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace rtengine
{

// LaMa model expects 512x512 input tiles. For larger regions, we tile.
constexpr int LAMA_TILE_SIZE = 512;
constexpr int LAMA_OVERLAP = 32;

struct AIInpaintingEngine::Impl {
    const OrtApi* api;
    OrtEnv* env;
    OrtSession* session;
    OrtSessionOptions* sessionOptions;
    OrtMemoryInfo* memoryInfo;
    std::atomic<bool> initialized;
    std::timed_mutex inferenceMutex;
    int inputWidth = 512, inputHeight = 512;
    // The export declares free height and width: the network is fully
    // convolutional, so it can then run at the region's own size.
    bool freeInputSize = false;
    float calibratedRange = 0.f;
    // Whether the export accepts non-512 input dims: -1 unknown, 1 yes, 0 no.
    // Probed on first use; native-resolution inference beats the 512 squash
    // for anything large (LaMa is fully convolutional).
    std::atomic<int> dynamicDims;
    // Output range of THIS export: 0 unknown, 1 = [0,1], 255 = [0,255].
    // A property of the model, so it is decided once and reused. Deciding
    // per call from the data peak misfires on dark content (a dark tile can
    // peak below the threshold and get scaled 255x wrong) and can disagree
    // between the tiles of one fill.
    std::atomic<int> outputRange;

    // Deferred loading. `available` says a model was handed over; `loading`
    // says a background thread is still building the session for it. inpaint()
    // waits on `ready` rather than refusing, so a fill requested during the
    // load is served late instead of dropped.
    std::atomic<bool> available;
    bool loading;
    std::mutex loadMutex;
    std::condition_variable ready;
    // The deferred load waits for its first use (requestLoad) before building
    // anything: about 3.3 GB and 4.5 s of CPU that competed with the first
    // thumbnails at every launch, for a session the idle reaper frees after a
    // minute anyway. `abandon` lets a destroyed instance skip the load.
    bool startNow = false;
    bool abandon = false;
    std::condition_variable startRequested;

    // Caller holds loadMutex.
    void requestLoadLocked()
    {
        if (loading && !startNow) {
            startNow = true;
            startRequested.notify_all();
        }
    }

    // The session holds about 3.3 GB once built and Remove Object is used
    // rarely, so it is released when idle (AIIdleReaper) and rebuilt on the
    // next fill. inferenceMutex guards the session against both.
    std::string modelPath;
    std::atomic<long long> lastUse{0};
    int reaperId = -1;

    // A model file exported at a fixed 512x512 (what the in-app download and
    // most copies in circulation are) is the same network as the free-size
    // one; only its declared input size differs. Rather than ask for a new
    // 200 MB file, those declarations are rewritten in memory as the model
    // is loaded (onnxdims.h). -1 not looked at yet, 0 load the file as it
    // is, 1 rewrite it. Set back to 0 if the rewritten model then fails to
    // run at another size (see inpaintV2).
    int freeDimsRewrite = -1;

    // Builds the session for `path`. Caller holds inferenceMutex (or is the
    // one-off init).
    OrtStatus* createSession(const std::string& path)
    {
        if (freeDimsRewrite != 0 && !std::getenv("STEEP_LAMA_KEEP_FIXED")) {
            gchar* contents = nullptr;
            gsize length = 0;
            std::string rewritten;
            if (g_file_get_contents(path.c_str(), &contents, &length, nullptr)) {
                const std::string original(contents, length);
                g_free(contents);
                if (onnxFreeImageDimensions(original, rewritten)) {
                    OrtStatus* status = api->CreateSessionFromArray(env, rewritten.data(), rewritten.size(),
                                                                    sessionOptions, &session);
                    if (!status) {
                        if (freeDimsRewrite < 0) {
                            fprintf(stderr, "AI Inpainting: fixed-size model opened for any size\n");
                        }
                        freeDimsRewrite = 1;
                        return nullptr;
                    }
                    fprintf(stderr, "AI Inpainting: could not open the model for any size (%s); using it as exported\n",
                            api->GetErrorMessage(status));
                    api->ReleaseStatus(status);
                    session = nullptr;
                }
            }
            freeDimsRewrite = 0;
        }
#ifdef _WIN32
        const int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::vector<wchar_t> wpath(wlen);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        return api->CreateSession(env, wpath.data(), sessionOptions, &session);
#else
        return api->CreateSession(env, path.c_str(), sessionOptions, &session);
#endif
    }

    // Reads the declared input size of the loaded session.
    bool readInputContract()
    {
        OrtTypeInfo* inputType = nullptr;
        const OrtTensorTypeAndShapeInfo* tensorType = nullptr;
        int64_t dims[4] = {};
        size_t rank = 0;
        OrtStatus* status = api->SessionGetInputTypeInfo(session, 0, &inputType);
        if (!status) status = api->CastTypeInfoToTensorInfo(inputType, &tensorType);
        if (!status && tensorType) status = api->GetDimensionsCount(tensorType, &rank);
        if (!status && rank == 4) status = api->GetDimensions(tensorType, dims, 4);
        if (inputType) api->ReleaseTypeInfo(inputType);
        if (status || rank != 4 || dims[1] != 3 || dims[2] > 2048 || dims[3] > 2048) {
            if (status) api->ReleaseStatus(status);
            return false;
        }
        inputHeight = dims[2] > 0 ? int(dims[2]) : 512;
        inputWidth = dims[3] > 0 ? int(dims[3]) : 512;
        freeInputSize = dims[2] <= 0 && dims[3] <= 0;
        dynamicDims = dims[2] > 0 && dims[3] > 0 ? 0 : -1;
        return true;
    }

    // Caller holds inferenceMutex.
    bool loadSessionLocked()
    {
        if (session) {
            return true;
        }
        if (!api || !env || !sessionOptions || modelPath.empty()) {
            return false;
        }
        OrtStatus* status = createSession(modelPath);
        if (status) {
            fprintf(stderr, "AI Inpainting: failed to reload model: %s\n", api->GetErrorMessage(status));
            api->ReleaseStatus(status);
            session = nullptr;
            return false;
        }
        fprintf(stderr, "AI Inpainting: reloaded %s\n", modelPath.c_str());
        return true;
    }

    void releaseIfIdle(bool force)
    {
        std::unique_lock<std::timed_mutex> lock(inferenceMutex, std::try_to_lock);
        if (!lock.owns_lock() || !session || (!force && AIIdleReaper::nowMs() - lastUse.load() < AIIdleReaper::kIdleMs)) {
            return;
        }
        api->ReleaseSession(session);
        session = nullptr;
        if (force) {
            fprintf(stderr, "AI Inpainting: model unloaded to free memory\n");
        } else {
            fprintf(stderr, "AI Inpainting: model unloaded after %lld s idle\n", AIIdleReaper::kIdleMs / 1000);
        }
    }

    Impl() : api(nullptr), env(nullptr), session(nullptr),
             sessionOptions(nullptr), memoryInfo(nullptr), initialized(false),
             dynamicDims(-1), outputRange(0), available(false), loading(false)
    {
    }

    ~Impl()
    {
        if (api) {
            if (session) api->ReleaseSession(session);
            if (sessionOptions) api->ReleaseSessionOptions(sessionOptions);
            if (memoryInfo) api->ReleaseMemoryInfo(memoryInfo);
            if (env) api->ReleaseEnv(env);
        }
    }
};

AIInpaintingEngine::AIInpaintingEngine()
    : pImpl(new Impl())
{
}

AIInpaintingEngine::~AIInpaintingEngine()
{
    // The deferred loader holds a raw `this`. The process-wide instance is
    // deliberately never deleted so it cannot dangle there, but any other
    // instance must not be destroyed out from under a load in flight.
    std::unique_lock<std::mutex> lock(pImpl->loadMutex);
    pImpl->abandon = true;
    pImpl->startNow = true;
    pImpl->startRequested.notify_all();
    pImpl->ready.wait(lock, [this]() { return !pImpl->loading; });
}

bool AIInpaintingEngine::init(const std::string& modelPath)
{
    pImpl->api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!pImpl->api) {
        fprintf(stderr, "AI Inpainting: Failed to get ONNX Runtime API\n");
        return false;
    }

    OrtStatus* status = pImpl->api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "RawTherapee_Inpaint", &pImpl->env);
    if (status) {
        pImpl->api->ReleaseStatus(status);
        return false;
    }

    status = pImpl->api->CreateSessionOptions(&pImpl->sessionOptions);
    if (status) {
        pImpl->api->ReleaseStatus(status);
        return false;
    }

    {
        const unsigned int hardwareThreads = std::thread::hardware_concurrency();
        const int inferenceThreads = static_cast<int>(
            std::max(1u, std::min(4u, hardwareThreads > 1 ? hardwareThreads / 2 : 1u)));
        pImpl->api->SetIntraOpNumThreads(pImpl->sessionOptions, inferenceThreads);
    }

    // Worker threads otherwise spin after each Run, busy-waiting against
    // the preview's OpenMP team for as long as the session lives.
    {
        OrtStatus* spinStatus = pImpl->api->AddSessionConfigEntry(pImpl->sessionOptions,
                                                                  "session.intra_op.allow_spinning", "0");
        if (spinStatus) {
            pImpl->api->ReleaseStatus(spinStatus);
        }
    }
    pImpl->api->SetSessionGraphOptimizationLevel(pImpl->sessionOptions, ORT_ENABLE_EXTENDED);

    status = pImpl->createSession(modelPath);
    if (status) {
        const char* msg = pImpl->api->GetErrorMessage(status);
        fprintf(stderr, "AI Inpainting: Failed to load model: %s\n", msg);
        pImpl->api->ReleaseStatus(status);
        return false;
    }

    status = pImpl->api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &pImpl->memoryInfo);
    if (status) {
        pImpl->api->ReleaseStatus(status);
        return false;
    }

    if (!pImpl->readInputContract()) {
        fprintf(stderr, "AI Inpainting: unsupported model input contract\n");
        return false;
    }
    pImpl->modelPath = modelPath;
    pImpl->lastUse = AIIdleReaper::nowMs();
    pImpl->initialized = true;
    {
        Impl* const impl = pImpl.get();
        pImpl->reaperId = AIIdleReaper::watch([impl](bool force) { impl->releaseIfIdle(force); });
    }
    fprintf(stderr, "AI Inpainting: LaMa engine initialized successfully\n");
    return true;
}

bool AIInpaintingEngine::isInitialized() const
{
    return pImpl->initialized;
}

bool AIInpaintingEngine::isAvailable() const
{
    return pImpl->available.load() || pImpl->initialized;
}

void AIInpaintingEngine::initDeferred(const std::string& modelPath)
{
    {
        std::lock_guard<std::mutex> lock(pImpl->loadMutex);

        if (pImpl->initialized || pImpl->loading) {
            return;
        }

        pImpl->loading = true;
    }

    pImpl->available = true;

    std::thread([this, modelPath]() {
        bool abandoned = false;
        {
            std::unique_lock<std::mutex> lock(pImpl->loadMutex);
            pImpl->startRequested.wait(lock, [this]() { return pImpl->startNow; });
            abandoned = pImpl->abandon;
        }

        const bool ok = !abandoned && this->init(modelPath);

        {
            std::lock_guard<std::mutex> lock(pImpl->loadMutex);
            pImpl->loading = false;

            if (!ok) {
                // Nothing usable arrived, so stop advertising it. The tools
                // read this and go back to being unavailable.
                pImpl->available = false;
            }
        }

        pImpl->ready.notify_all();
    }).detach();
}

bool AIInpaintingEngine::inpaintLegacy(const float* imageR, const float* imageG, const float* imageB,
                                  const float* mask, int width, int height,
                                  float* outR, float* outG, float* outB)
{
    {
        // A fill asked for while the model is still loading waits for it.
        // The alternative -- refusing -- makes the tool look broken for the
        // first few seconds after startup for no good reason.
        std::unique_lock<std::mutex> lock(pImpl->loadMutex);
        pImpl->requestLoadLocked();
        pImpl->ready.wait(lock, [this]() { return !pImpl->loading; });
    }

    if (!pImpl->initialized) {
        fprintf(stderr, "AI Inpainting: Engine not initialized\n");
        return false;
    }

    // The pipeline hands us scene-linear data, but LaMa is trained on
    // display-referred (gamma-encoded) images. Feed it sRGB-encoded values
    // and decode its output again, or fills come back with wrong tones and
    // color casts.
    const auto srgbEncode = [](float v) -> float {
        v = std::max(0.f, std::min(1.f, v));
        return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
    };
    const auto srgbDecode = [](float v) -> float {
        v = std::max(0.f, std::min(1.f, v));
        return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };

    // Area-average when shrinking (no aliasing confetti), bilinear when
    // growing. The old path truncated coordinates — nearest-neighbor both
    // ways — which aliased fine texture into colored speckle.
    const auto resamplePlane = [](const float* src, int sw, int sh,
                                  float* dst, int dw, int dh) {
        if (dw == sw && dh == sh) {
            std::memcpy(dst, src, static_cast<size_t>(sw) * sh * sizeof(float));
            return;
        }
        if (static_cast<long long>(dw) * dh < static_cast<long long>(sw) * sh) {
            for (int y = 0; y < dh; ++y) {
                const int y0 = static_cast<int>(static_cast<float>(y) * sh / dh);
                const int y1 = std::min(sh, std::max(y0 + 1,
                    static_cast<int>(std::ceil(static_cast<float>(y + 1) * sh / dh))));
                for (int x = 0; x < dw; ++x) {
                    const int x0 = static_cast<int>(static_cast<float>(x) * sw / dw);
                    const int x1 = std::min(sw, std::max(x0 + 1,
                        static_cast<int>(std::ceil(static_cast<float>(x + 1) * sw / dw))));
                    double sum = 0.0;
                    for (int yy = y0; yy < y1; ++yy) {
                        for (int xx = x0; xx < x1; ++xx) {
                            sum += src[yy * sw + xx];
                        }
                    }
                    dst[y * dw + x] = static_cast<float>(sum / ((y1 - y0) * (x1 - x0)));
                }
            }
        } else {
            for (int y = 0; y < dh; ++y) {
                const float sy = dh > 1 ? static_cast<float>(y) * (sh - 1) / (dh - 1) : 0.f;
                const int y0 = std::min(static_cast<int>(sy), sh - 1);
                const int y1 = std::min(y0 + 1, sh - 1);
                const float wy = sy - y0;
                for (int x = 0; x < dw; ++x) {
                    const float sx = dw > 1 ? static_cast<float>(x) * (sw - 1) / (dw - 1) : 0.f;
                    const int x0 = std::min(static_cast<int>(sx), sw - 1);
                    const int x1 = std::min(x0 + 1, sw - 1);
                    const float wx = sx - x0;
                    const float top = src[y0 * sw + x0] + wx * (src[y0 * sw + x1] - src[y0 * sw + x0]);
                    const float bot = src[y1 * sw + x0] + wx * (src[y1 * sw + x1] - src[y1 * sw + x0]);
                    dst[y * dw + x] = top + wy * (bot - top);
                }
            }
        }
    };

    // Encode once at source resolution; resampling then happens in the
    // model's (display-referred) space where interpolation behaves.
    const int srcCount = width * height;
    std::vector<float> encR(srcCount), encG(srcCount), encB(srcCount);
    for (int i = 0; i < srcCount; ++i) {
        encR[i] = srgbEncode(imageR[i] / 65535.f);
        encG[i] = srgbEncode(imageG[i] / 65535.f);
        encB[i] = srgbEncode(imageB[i] / 65535.f);
    }

    // LaMa is fully convolutional, so most exports accept arbitrary /8 input
    // dims. Native-resolution inference keeps large fills sharp where the
    // fixed 512 squash goes soft; probe it once, fall back if the export
    // insists on 512.
    // Capped: LaMa's FFT layers scale badly past ~0.7MP on CPU — a 1.5MP
    // native pass took seconds and made 1:1 panning feel broken.
    const bool nativeWorthIt = width >= 256 && height >= 256
        && static_cast<long long>(width) * height <= 700000;
    const int firstAttempt = (nativeWorthIt && pImpl->dynamicDims != 0) ? 0 : 1;

    for (int attempt = firstAttempt; attempt < 2; ++attempt) {
        const int modelW = attempt == 0 ? ((width + 7) / 8) * 8 : LAMA_TILE_SIZE;
        const int modelH = attempt == 0 ? ((height + 7) / 8) * 8 : LAMA_TILE_SIZE;

        // Prepare image input tensor: (1, 3, modelH, modelW) in [0, 1]
        std::vector<float> imageTensor(3 * modelH * modelW, 0.f);
        // Prepare mask input tensor: (1, 1, modelH, modelW) binary
        std::vector<float> maskTensor(modelH * modelW, 0.f);

        resamplePlane(encR.data(), width, height, &imageTensor[0 * modelH * modelW], modelW, modelH);
        resamplePlane(encG.data(), width, height, &imageTensor[1 * modelH * modelW], modelW, modelH);
        resamplePlane(encB.data(), width, height, &imageTensor[2 * modelH * modelW], modelW, modelH);

        // The caller's mask is soft (feathered stroke). The model wants a
        // binary region: everything the stroke touches gets filled, and the
        // caller blends the result back through the soft values.
        resamplePlane(mask, width, height, maskTensor.data(), modelW, modelH);
        for (int i = 0; i < modelH * modelW; ++i) {
            maskTensor[i] = maskTensor[i] > 0.05f ? 1.f : 0.f;
        }

        // Create ONNX tensors
        const int64_t imageShape[] = {1, 3, modelH, modelW};
        const int64_t maskShape[] = {1, 1, modelH, modelW};

        OrtValue* imageOrt = nullptr;
        OrtValue* maskOrt = nullptr;
        OrtValue* outputOrt = nullptr;

        OrtStatus* status = pImpl->api->CreateTensorWithDataAsOrtValue(
            pImpl->memoryInfo, imageTensor.data(), imageTensor.size() * sizeof(float),
            imageShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &imageOrt);

        if (status) {
            const char* msg = pImpl->api->GetErrorMessage(status);
            fprintf(stderr, "AI Inpainting: Failed to create image tensor: %s\n", msg);
            pImpl->api->ReleaseStatus(status);
            return false;
        }

        status = pImpl->api->CreateTensorWithDataAsOrtValue(
            pImpl->memoryInfo, maskTensor.data(), maskTensor.size() * sizeof(float),
            maskShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &maskOrt);

        if (status) {
            const char* msg = pImpl->api->GetErrorMessage(status);
            fprintf(stderr, "AI Inpainting: Failed to create mask tensor: %s\n", msg);
            pImpl->api->ReleaseStatus(status);
            pImpl->api->ReleaseValue(imageOrt);
            return false;
        }

        // Run inference
        const char* inputNames[] = {"image", "mask"};
        const char* outputNames[] = {"output"};
        OrtValue* inputs[] = {imageOrt, maskOrt};

        status = pImpl->api->Run(pImpl->session, nullptr,
                                 inputNames, inputs, 2,
                                 outputNames, 1, &outputOrt);

        pImpl->api->ReleaseValue(imageOrt);
        pImpl->api->ReleaseValue(maskOrt);

        if (status) {
            const char* msg = pImpl->api->GetErrorMessage(status);
            if (attempt == 0) {
                fprintf(stderr, "AI Inpainting: native-size inference unavailable (%s), using 512 tile\n", msg);
                pImpl->api->ReleaseStatus(status);
                pImpl->dynamicDims = 0;
                continue;
            }
            fprintf(stderr, "AI Inpainting: Inference failed: %s\n", msg);
            pImpl->api->ReleaseStatus(status);
            return false;
        }

        if (attempt == 0) {
            pImpl->dynamicDims = 1;
        }

        // Extract output data
        float* outputData = nullptr;
        pImpl->api->GetTensorMutableData(outputOrt, reinterpret_cast<void**>(&outputData));

        // LaMa exports disagree on the output range: some emit [0,1], the common
        // Carve export emits [0,255]. Sample the output and normalize either way.
        int range = pImpl->outputRange.load();
        if (range == 0) {
            float outPeak = 0.f;
            const int outCount = 3 * modelH * modelW;
            for (int i = 0; i < outCount; i += 7) {
                outPeak = std::max(outPeak, outputData[i]);
            }
            // Only a confident sample decides it: a peak in the ambiguous
            // middle leaves the question open for a later, brighter call
            // rather than locking in a guess from dark content.
            if (outPeak > 8.f) {
                range = 255;
                pImpl->outputRange.store(range);
            } else if (outPeak > 0.f && outPeak <= 1.5f) {
                range = 1;
                pImpl->outputRange.store(range);
            } else {
                range = outPeak > 2.f ? 255 : 1;
            }
        }
        const float outNorm = range == 255 ? (1.f / 255.f) : 1.f;

        // Normalize in place, resample the encoded planes back up (bilinear),
        // then decode to linear [0, 65535]. The whole reconstruction is
        // returned — blending fill against original is the caller's job,
        // using its soft mask.
        const int planeCount = modelH * modelW;
        for (int i = 0; i < 3 * planeCount; ++i) {
            outputData[i] *= outNorm;
        }

        resamplePlane(&outputData[0 * planeCount], modelW, modelH, outR, width, height);
        resamplePlane(&outputData[1 * planeCount], modelW, modelH, outG, width, height);
        resamplePlane(&outputData[2 * planeCount], modelW, modelH, outB, width, height);

        for (int i = 0; i < srcCount; ++i) {
            outR[i] = srgbDecode(outR[i]) * 65535.f;
            outG[i] = srgbDecode(outG[i]) * 65535.f;
            outB[i] = srgbDecode(outB[i]) * 65535.f;
        }

        pImpl->api->ReleaseValue(outputOrt);
        return true;
    }

    return false;
}

namespace
{
// Cost grows with the pixel count (measured 2 s at 512, 9 s at 1024 on four
// threads), and beyond this the network's reach no longer spans a large hole.
constexpr int NATIVE_MAX_SIDE = 1024;
}

void AIInpaintingEngine::prepareIfIdle()
{
    if (!isAvailable() || std::getenv("STEEP_NO_REPAIR_WARMUP")
            || MemGuard::commitHeadroomBytes() < (8ULL << 30)) return;
    std::unique_lock<std::mutex> lock(pImpl->loadMutex, std::try_to_lock);
    if (lock.owns_lock()) pImpl->requestLoadLocked();
}

bool AIInpaintingEngine::ensureLoaded(const SmartRepairJob& job)
{
    std::unique_lock<std::mutex> lock(pImpl->loadMutex);
    pImpl->requestLoadLocked();
    while (pImpl->loading) {
        if (job) job->checkpoint();
        pImpl->ready.wait_for(lock, std::chrono::milliseconds(50));
    }
    return pImpl->initialized;
}

int AIInpaintingEngine::tileSize(int version) const
{
    if (!pImpl->initialized) return 512;
    if (version >= 3 && pImpl->freeInputSize) return NATIVE_MAX_SIDE;
    return std::min(pImpl->inputWidth, pImpl->inputHeight);
}

bool AIInpaintingEngine::inpaint(const float* r, const float* g, const float* b,
                                const float* mask, int w, int h,
                                float* outR, float* outG, float* outB,
                                int version, const SmartRepairJob& job)
{
    if (!ensureLoaded(job) || w < 1 || h < 1) return false;
    std::unique_lock<std::timed_mutex> lock(pImpl->inferenceMutex, std::defer_lock);
    while (!lock.try_lock_for(std::chrono::milliseconds(30))) {
        if (job) job->checkpoint();
    }
    if (job) job->checkpoint();
    // Freed when idle (AIIdleReaper); back for this fill.
    if (!pImpl->loadSessionLocked()) {
        return false;
    }
    pImpl->lastUse = AIIdleReaper::nowMs();
    const struct TouchOnExit {
        Impl* impl;
        // A long fill must not look idle the moment it ends.
        ~TouchOnExit() { impl->lastUse = AIIdleReaper::nowMs(); }
    } touch{pImpl.get()};
    return version >= 2 ? inpaintV2(r, g, b, mask, w, h, outR, outG, outB, version, job)
                        : inpaintLegacy(r, g, b, mask, w, h, outR, outG, outB);
}

bool AIInpaintingEngine::inpaintV2(const float* r, const float* g, const float* b,
                                  const float* mask, int w, int h,
                                  float* outR, float* outG, float* outB, int version, const SmartRepairJob& job)
{
    const auto* api = pImpl->api;
    // Preserve aspect and native pixels when they fit; pad, never stretch.
    // A free-size export runs at the region's own size (sides a multiple of
    // 16: three halvings, then an FFT that needs an even length).
    const bool native = version >= 3 && pImpl->freeInputSize;
    const double scale = native ? std::min(1., double(NATIVE_MAX_SIDE) / std::max(w, h))
                                : std::min({1., double(pImpl->inputWidth) / w, double(pImpl->inputHeight) / h});
    const int rw = std::max(1, int(std::round(w * scale)));
    const int rh = std::max(1, int(std::round(h * scale)));
    const int mw = native ? std::max(64, (rw + 15) / 16 * 16) : pImpl->inputWidth;
    const int mh = native ? std::max(64, (rh + 15) / 16 * 16) : pImpl->inputHeight;
    const int count = mw * mh;
    int boundW = 0, boundH = 0;
    std::vector<float> input, modelMask;

    struct RunResources {
        const OrtApi* api;
        SmartRepairJob job;
        OrtValue *image = nullptr, *mask = nullptr, *output = nullptr;
        OrtRunOptions* options = nullptr;
        ~RunResources() {
            if (job) job->setCancelRun({});
            if (output) api->ReleaseValue(output);
            if (mask) api->ReleaseValue(mask);
            if (image) api->ReleaseValue(image);
            if (options) api->ReleaseRunOptions(options);
        }
    } run{api, job};
    const auto check = [api](OrtStatus* status) {
        if (!status) return true;
        fprintf(stderr, "AI Inpainting: %s\n", api->GetErrorMessage(status));
        api->ReleaseStatus(status);
        return false;
    };
    if (!check(api->CreateRunOptions(&run.options))) return false;
    if (job) {
        job->setCancelRun([api, options = run.options]() {
            if (auto* status = api->RunOptionsSetTerminate(options)) api->ReleaseStatus(status);
        });
        job->checkpoint();
    }
    // The tensors wrap the vectors' storage, so they are made after sizing.
    const auto bind = [&](int tw, int th) {
        if (run.image) { api->ReleaseValue(run.image); run.image = nullptr; }
        if (run.mask) { api->ReleaseValue(run.mask); run.mask = nullptr; }
        boundW = tw;
        boundH = th;
        input.assign(size_t(3) * tw * th, 0.f);
        modelMask.assign(size_t(tw) * th, 0.f);
        const int64_t imageShape[] = {1, 3, th, tw}, maskShape[] = {1, 1, th, tw};
        return check(api->CreateTensorWithDataAsOrtValue(pImpl->memoryInfo, input.data(), input.size() * sizeof(float),
                                                         imageShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &run.image))
            && check(api->CreateTensorWithDataAsOrtValue(pImpl->memoryInfo, modelMask.data(), modelMask.size() * sizeof(float),
                                                         maskShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &run.mask));
    };
    const auto infer = [&]() {
        if (job) job->checkpoint();
        if (run.output) { api->ReleaseValue(run.output); run.output = nullptr; }
        const char* inputNames[] = {"image", "mask"};
        const char* outputNames[] = {"output"};
        OrtValue* inputs[] = {run.image, run.mask};
        const bool ok = check(api->Run(pImpl->session, run.options, inputNames, inputs, 2, outputNames, 1, &run.output));
        if (job) job->checkpoint();
        if (!ok) return false;
        OrtTensorTypeAndShapeInfo* info = nullptr;
        size_t rank = 0;
        int64_t shape[4] = {};
        ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        bool valid = check(api->GetTensorTypeAndShape(run.output, &info));
        if (valid) valid = check(api->GetDimensionsCount(info, &rank)) && rank == 4;
        if (valid) valid = check(api->GetDimensions(info, shape, 4)) && check(api->GetTensorElementType(info, &type));
        if (info) api->ReleaseTensorTypeAndShapeInfo(info);
        return valid && type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT
            && shape[0] == 1 && shape[1] == 3 && shape[2] == boundH && shape[3] == boundW;
    };

    // Calibrate the export contract using a known unmasked neutral, never the
    // user's first (possibly almost black) photograph.
    if (pImpl->calibratedRange == 0.f) {
        // A small neutral is enough when the export takes any size.
        if (!bind(native ? 256 : mw, native ? 256 : mh)) return false;
        std::fill(input.begin(), input.end(), .25f);
        if (!infer()) {
            if (native && pImpl->freeDimsRewrite == 1) {
                // This export does not take other sizes after all (a shape
                // baked into its graph, not just declared). Back to the
                // file as exported, at its own size.
                fprintf(stderr, "AI Inpainting: the model only runs at its exported size; using that\n");
                pImpl->freeDimsRewrite = 0;
                api->ReleaseSession(pImpl->session);
                pImpl->session = nullptr;
                if (!pImpl->loadSessionLocked() || !pImpl->readInputContract() || pImpl->freeInputSize) return false;
                return inpaintV2(r, g, b, mask, w, h, outR, outG, outB, version, job);
            }
            return false;
        }
        float* data = nullptr;
        if (!check(api->GetTensorMutableData(run.output, reinterpret_cast<void**>(&data)))) return false;
        const int samples = 3 * boundW * boundH;
        double mean = 0.;
        for (int i = 0; i < samples; ++i) {
            if (!std::isfinite(data[i])) return false;
            mean += data[i];
        }
        mean /= samples;
        if (std::fabs(mean - .25) < .003) pImpl->calibratedRange = 1.f;
        else if (std::fabs(mean - 63.75) < .75) pImpl->calibratedRange = 255.f;
        else {
            fprintf(stderr, "AI Inpainting: model does not preserve the neutral contract\n");
            return false;
        }
    }

    if (!bind(mw, mh)) return false;
    const int ox = (mw - rw) / 2, oy = (mh - rh) / 2;
    std::vector<float> encoded(size_t(w) * h), resized(rw * rh);
    const float* channels[] = {r, g, b};
    float modelWhite = 65535.f;
    for (int i = 0; i < w * h; ++i) {
        for (const auto* channel : channels) {
            if (!std::isfinite(channel[i])) return false;
            modelWhite = std::max(modelWhite, channel[i]);
        }
    }
    for (int c = 0; c < 3; ++c) {
        for (int i = 0; i < w * h; ++i) {
            const float v = std::max(0.f, channels[c][i] / modelWhite);
            encoded[i] = v <= .0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - .055f;
        }
        repairmath::resample(encoded.data(), w, h, resized.data(), rw, rh);
        for (int y = 0; y < mh; ++y)
            for (int x = 0; x < mw; ++x)
                input[c * count + y * mw + x] = resized[std::max(0, std::min(rh - 1, y - oy)) * rw + std::max(0, std::min(rw - 1, x - ox))];
    }
    repairmath::resample(mask, w, h, resized.data(), rw, rh);
    // A one-model-pixel guard ring prevents foreground fringes from leaking
    // into the generated edge; the caller's blend mask is unchanged.
    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            float m = 0.f;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    m = std::max(m, resized[std::max(0, std::min(rh - 1, y - oy + dy)) * rw + std::max(0, std::min(rw - 1, x - ox + dx))]);
            modelMask[y * mw + x] = m > .001f ? 1.f : 0.f;
        }
    }
    if (job) job->setStage(SmartRepairStage::Generating);
    if (!infer()) return false;
    float* data = nullptr;
    if (!check(api->GetTensorMutableData(run.output, reinterpret_cast<void**>(&data)))) return false;
    float* outputs[] = {outR, outG, outB};
    for (int c = 0; c < 3; ++c) {
        for (int y = 0; y < rh; ++y) {
            for (int x = 0; x < rw; ++x) {
                const float v = data[c * count + (y + oy) * mw + x + ox] / pImpl->calibratedRange;
                if (!std::isfinite(v)) return false;
                resized[y * rw + x] = std::max(0.f, std::min(1.f, v));
            }
        }
        repairmath::resample(resized.data(), rw, rh, outputs[c], w, h);
        for (int i = 0; i < w * h; ++i) {
            const float v = outputs[c][i];
            outputs[c][i] = (v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f)) * modelWhite;
        }
    }
    return true;
}

AIInpaintingEngine& getAIInpaintingEngine()
{
    static auto* engine = new AIInpaintingEngine();
    return *engine;
}

} // namespace rtengine

#endif // RT_AI_MASKING
