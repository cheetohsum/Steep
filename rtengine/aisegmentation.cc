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

#include "aisegmentation.h"
#include "aiidlereaper.h"
#include "edittrace.h"
#include "opthelper.h"
#include "rt_math.h"

#include "onnxruntime_compat.h"
#ifdef RT_AI_MASKING_DIRECTML
#include <dml_provider_factory.h>
#endif

#include <algorithm>

#include <glib.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <cstring>
#include <cstdio>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

namespace rtengine
{

namespace
{

// ADE20K class mapping to AISegClass (150 classes)
// Channel order is the standard ADE20K one (0=wall, 2=sky, 4=tree,
// 12=person). Verified against the model actually shipped -- see
// rtdata/models/README.md, which records how it was exported and checked.
AISegClass adeToAIClass(int adeClass)
{
    switch (adeClass) {
        // People and clothing
        case 12: // person
        case 92: // apparel
            return AISegClass::PERSON;

        // Sky
        case 2: // sky
            return AISegClass::SKY;

        // Natural vegetation and terrain
        case 4:  // tree
        case 9:  // grass
        case 16: // mountain
        case 17: // plant
        case 29: // field
        case 66: // flower
        case 68: // hill
        case 72: // palm
        case 94: // land
            return AISegClass::VEGETATION;

        // Architecture and permanent structures
        case 0:  // wall
        case 1:  // building
        case 5:  // ceiling
        case 8:  // windowpane
        case 14: // door
        case 25: // house
        case 32: // fence
        case 38: // railing
        case 40: // base
        case 42: // column
        case 48: // skyscraper
        case 53: // stairs
        case 58: // screen door
        case 59: // stairway
        case 61: // bridge
        case 79: // hovel
        case 84: // tower
        case 86: // awning
        case 88: // booth
        case 95: // bannister
        case 106: // canopy
        case 121: // step
        case 140: // pier
            return AISegClass::BUILDING;

        // Vehicle: cars, buses, trucks, boats, bikes
        case 20:  // car
        case 76:  // boat
        case 80:  // bus
        case 83:  // truck
        case 90:  // airplane
        case 102: // van
        case 103: // ship
        case 116: // minibike
        case 122: // tank
        case 127: // bicycle
            return AISegClass::VEHICLE;

        // Animal
        case 126: // animal
            return AISegClass::ANIMAL;

        // Foreground objects: furniture, appliances and portable subjects
        case 7:  // bed
        case 10: // cabinet
        case 15: // table
        case 18: // curtain
        case 19: // chair
        case 22: // painting
        case 23: // sofa
        case 24: // shelf
        case 27: // mirror
        case 28: // rug
        case 30: // armchair
        case 31: // seat
        case 33: // desk
        case 35: // wardrobe
        case 36: // lamp
        case 37: // bathtub
        case 39: // cushion
        case 41: // box
        case 43: // signboard
        case 44: // chest of drawers
        case 45: // counter
        case 47: // sink
        case 49: // fireplace
        case 50: // refrigerator
        case 55: // case
        case 56: // pool table
        case 57: // pillow
        case 62: // bookcase
        case 63: // blind
        case 64: // coffee table
        case 65: // toilet
        case 67: // book
        case 69: // bench
        case 70: // countertop
        case 71: // stove
        case 73: // kitchen island
        case 74: // computer
        case 75: // swivel chair
        case 77: // bar
        case 78: // arcade machine
        case 81: // towel
        case 82: // light
        case 85: // chandelier
        case 87: // streetlight
        case 89: // television receiver
        case 93: // pole
        case 97: // ottoman
        case 98: // bottle
        case 99: // buffet
        case 100: // poster
        case 101: // stage
        case 104: // fountain
        case 105: // conveyor belt
        case 107: // washer
        case 108: // plaything
        case 110: // stool
        case 111: // barrel
        case 112: // basket
        case 114: // tent
        case 115: // bag
        case 117: // cradle
        case 118: // oven
        case 119: // ball
        case 120: // food
        case 123: // trade name
        case 124: // microwave
        case 125: // pot
        case 129: // dishwasher
        case 130: // screen
        case 131: // blanket
        case 132: // sculpture
        case 133: // hood
        case 134: // sconce
        case 135: // vase
        case 136: // traffic light
        case 137: // tray
        case 138: // ashcan
        case 139: // fan
        case 141: // CRT screen
        case 142: // plate
        case 143: // monitor
        case 144: // bulletin board
        case 145: // shower
        case 146: // radiator
        case 147: // glass
        case 148: // clock
        case 149: // flag
            return AISegClass::FOREGROUND_OBJECT;

        // Background: floors, roads, sidewalks, earth, water, etc.
        default:
            return AISegClass::BACKGROUND;
    }
}

// Max model input dimension. The model was trained on 512x512.
// Higher values give sharper masks at the cost of inference time.
// The model is MIT CSAIL's MobileNetV2dilated + C1_deepsup, trained on ADE20K
// with the SHORT side drawn from {300, 375, 450, 525, 600} and the long side
// capped at 1000. Semantic segmentation is strongly scale-dependent -- a
// network recognises a cat at the size it saw cats -- and feeding it a 1024-px
// long side put a 3:2 photo's short side at 683, half again as large as
// anything it was trained on. Everything looked too close.
//
// The reference implementation also averages the softmax over several scales
// at test time, and a good deal of its published accuracy comes from that.
// Both are fixed here at no extra cost: three passes inside the trained range
// come to fewer pixels than the single oversized pass they replace.
constexpr int MODEL_SHORT_SIDES[] = {300, 450, 600};
constexpr int MODEL_MAX_SIDE = 1000;

// ImageNet normalization constants
constexpr float MEAN_R = 0.485f;
constexpr float MEAN_G = 0.456f;
constexpr float MEAN_B = 0.406f;
constexpr float STD_R = 0.229f;
constexpr float STD_G = 0.224f;
constexpr float STD_B = 0.225f;

constexpr int NUM_ADE_CLASSES = 150;

} // namespace

struct AISegmentationEngine::Impl {
    const OrtApi* api;
    OrtEnv* env;
    OrtSession* session;
    OrtSessionOptions* sessionOptions;
    OrtMemoryInfo* memoryInfo;
    bool initialized;
    bool usingDirectML;
    std::string modelPath;
    // Inference and the idle release take turns on the session.
    std::mutex runMutex;
    std::atomic<long long> lastUse{0};

    // The ONNX Runtime environment, session options and DirectML provider.
    // Built on first use rather than in init(): creating them (DirectML
    // enumerates the adapters) cost every launch about 0.3 s before the
    // window existed, for a model most sessions never run. Caller holds
    // runMutex.
    bool runtimeFailed = false;

    bool buildRuntimeLocked()
    {
        if (env && sessionOptions && memoryInfo) {
            return true;
        }
        if (runtimeFailed) {
            return false;
        }
        runtimeFailed = true;   // until everything below has worked

        api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
        if (!api) {
            return false;
        }

        OrtStatus* status = api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "RawTherapee_AI", &env);
        if (status) {
            api->ReleaseStatus(status);
            return false;
        }

        status = api->CreateSessionOptions(&sessionOptions);
        if (status) {
            api->ReleaseStatus(status);
            return false;
        }

        api->SetSessionGraphOptimizationLevel(sessionOptions, ORT_ENABLE_ALL);

#ifdef RT_AI_MASKING_DIRECTML
        api->DisableMemPattern(sessionOptions);
        api->DisableCpuMemArena(sessionOptions);
        api->SetSessionExecutionMode(sessionOptions, ORT_SEQUENTIAL);
        status = OrtSessionOptionsAppendExecutionProvider_DML(sessionOptions, 0);
        if (status) {
            fprintf(stderr, "AI Masking: DirectML unavailable (%s), using CPU\n",
                    api->GetErrorMessage(status));
            api->ReleaseStatus(status);
        } else {
            usingDirectML = true;
            fprintf(stderr, "AI Masking: using DirectML execution provider\n");
        }
#endif

        if (!usingDirectML) {
            const unsigned int hardwareThreads = std::thread::hardware_concurrency();
            const int inferenceThreads = static_cast<int>(
                std::max(1u, std::min(4u, hardwareThreads > 1 ? hardwareThreads / 2 : 1u)));
            api->SetIntraOpNumThreads(sessionOptions, inferenceThreads);
        }

        // Worker threads otherwise spin after each Run, busy-waiting against
        // the preview's OpenMP team for as long as the session lives.
        {
            OrtStatus* spinStatus = api->AddSessionConfigEntry(sessionOptions,
                                                               "session.intra_op.allow_spinning", "0");
            if (spinStatus) {
                api->ReleaseStatus(spinStatus);
            }
        }

        status = api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memoryInfo);
        if (status) {
            api->ReleaseStatus(status);
            return false;
        }

        runtimeFailed = false;
        return true;
    }

    // Caller holds runMutex.
    bool loadSessionLocked()
    {
        if (session) {
            return true;
        }
        if (modelPath.empty() || !buildRuntimeLocked()) {
            return false;
        }
#ifdef _WIN32
        const int wlen = MultiByteToWideChar(CP_UTF8, 0, modelPath.c_str(), -1, nullptr, 0);
        std::vector<wchar_t> wpath(wlen);
        MultiByteToWideChar(CP_UTF8, 0, modelPath.c_str(), -1, wpath.data(), wlen);
        OrtStatus* status = api->CreateSession(env, wpath.data(), sessionOptions, &session);
#else
        OrtStatus* status = api->CreateSession(env, modelPath.c_str(), sessionOptions, &session);
#endif
        if (status) {
            fprintf(stderr, "AI Masking: failed to reload model: %s\n", api->GetErrorMessage(status));
            api->ReleaseStatus(status);
            session = nullptr;
            return false;
        }
        fprintf(stderr, "AI Masking: reloaded %s\n", modelPath.c_str());
        return true;
    }

    void releaseIfIdle(bool force)
    {
        std::unique_lock<std::mutex> lock(runMutex, std::try_to_lock);
        if (!lock.owns_lock() || !session || (!force && AIIdleReaper::nowMs() - lastUse.load() < AIIdleReaper::kIdleLongMs)) {
            return;
        }
        api->ReleaseSession(session);
        session = nullptr;
        if (force) {
            fprintf(stderr, "AI Masking: model unloaded to free memory\n");
        } else {
            fprintf(stderr, "AI Masking: model unloaded after %lld s idle\n", AIIdleReaper::kIdleLongMs / 1000);
        }
    }
    int reaperId = -1;

    Impl() : api(nullptr), env(nullptr), session(nullptr),
             sessionOptions(nullptr), memoryInfo(nullptr), initialized(false),
             usingDirectML(false)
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

AISegmentationEngine::AISegmentationEngine() : pImpl(new Impl())
{
}

AISegmentationEngine::~AISegmentationEngine()
{
    delete pImpl;
}

bool AISegmentationEngine::init(const std::string& modelPath)
{
    pImpl->modelPath = modelPath;

    // The runtime and the session are both built on first use
    // (loadSessionLocked, the same path that rebuilds the session after the
    // idle reaper frees it). Building them here ran before the window
    // existed and cost every launch 1-3 s (session) and 0.3 s (runtime),
    // often for nothing: unused for a minute, the reaper freed it again.
    if (!g_file_test(modelPath.c_str(), G_FILE_TEST_IS_REGULAR)) {
        fprintf(stderr, "AI Masking: model not found: %s\n", modelPath.c_str());
        return false;
    }

    pImpl->lastUse = AIIdleReaper::nowMs();
    pImpl->initialized = true;
    {
        Impl* const impl = pImpl;
        pImpl->reaperId = AIIdleReaper::watch([impl](bool force) { impl->releaseIfIdle(force); });
    }
    return true;
}

bool AISegmentationEngine::isInitialized() const
{
    return pImpl->initialized;
}

std::string AISegmentationEngine::modelPath() const
{
    return pImpl->initialized ? pImpl->modelPath : std::string();
}

int AISegmentationEngine::getClassCount()
{
    return static_cast<int>(AISegClass::NUM_CLASSES);
}

const char* AISegmentationEngine::getClassName(AISegClass cls)
{
    switch (cls) {
        case AISegClass::BACKGROUND: return "Background";
        case AISegClass::PERSON: return "Person";
        case AISegClass::SKY: return "Sky";
        case AISegClass::VEGETATION: return "Vegetation";
        case AISegClass::BUILDING: return "Building";
        case AISegClass::VEHICLE: return "Vehicle";
        case AISegClass::ANIMAL: return "Animal";
        case AISegClass::FOREGROUND_OBJECT: return "Foreground Object";
        case AISegClass::SUBJECT: return "Subject";
        case AISegClass::NOT_SUBJECT: return "Everything but Subject";
        default: return "Unknown";
    }
}

std::vector<array2D<float>> AISegmentationEngine::segment(
    float* const* rRows, float* const* gRows, float* const* bRows,
    int width, int height, bool multiThread, bool* ok, std::array<aimaskviews::Grid, 2>* closer,
    const std::function<bool()>& stop) const
{
    if (ok) {
        *ok = true;
    }
    const auto failed = [ok]() {
        if (ok) {
            *ok = false;
        }
    };

    // One session, shared by every caller. ONNX Runtime's DirectML provider
    // is not safe for concurrent Run on the same session, and there are now
    // callers on the thumbnail and picker worker pools as well as the
    // coordinator, so inference is serialised here rather than at each of
    // them. Inference is GPU-bound and already internally parallel; the lock
    // costs queueing, not throughput.
    std::lock_guard<std::mutex> inferenceLock(pImpl->runMutex);
    // Freed when idle (AIIdleReaper); back for this photo.
    if (!pImpl->loadSessionLocked()) {
        failed();
        // Empty maps, as every other failure here returns.
        std::vector<array2D<float>> empty(static_cast<int>(AISegClass::NUM_CLASSES));
        for (auto& map : empty) {
            map(width, height, ARRAY2D_CLEAR_DATA);
        }
        return empty;
    }
    pImpl->lastUse = AIIdleReaper::nowMs();

    const int numClasses = static_cast<int>(AISegClass::NUM_CLASSES);
    std::vector<array2D<float>> result(numClasses);

    if (!pImpl->initialized) {
        failed();
        // Return empty probability maps
        for (int c = 0; c < numClasses; ++c) {
            result[c](width, height);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    result[c][y][x] = 0.f;
                }
            }
        }
        return result;
    }

    // The scales to run, as (width, height) pairs: each of the trained short
    // sides, with the long side held under the trained maximum. Duplicates are
    // dropped, which is what keeps a small preview from being segmented three
    // times at the same size.
    std::vector<std::pair<int, int>> passes;
    // A side the network can take: see below.
    const auto whole = [](float side) {
        return 32 * std::max(1, static_cast<int>(std::lround(side / 32.f)));
    };

    for (int shortSide : MODEL_SHORT_SIDES) {
        float k = static_cast<float>(shortSide) / std::min(width, height);

        if (std::max(width, height) * k > MODEL_MAX_SIDE) {
            k = static_cast<float>(MODEL_MAX_SIDE) / std::max(width, height);
        }

        // The network halves its input five times and scales the coarse maps
        // back up to the finest one. On a side that is not a multiple of 32
        // each halving rounds up, so the coarse maps cover a little more
        // than the picture and are squeezed into it: classes land up to a
        // percent of the frame too far left and up, worse away from the corner.
        const int pw = whole(width * k);
        const int ph = whole(height * k);

        if (std::find(passes.begin(), passes.end(), std::make_pair(pw, ph)) == passes.end()) {
            passes.emplace_back(pw, ph);
        }
    }

    // The accumulator every pass adds into, at the caller's resolution.
    for (int c = 0; c < numClasses; ++c) {
        result[c](width, height);

        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                result[c][y][x] = 0.f;
            }
        }
    }

    // sRGB gamma: linear -> sRGB (model was trained on sRGB images)
    static const std::vector<float> srgb = []() {
        std::vector<float> table(65536);
        for (int i = 0; i < 65536; ++i) {
            const float v = i / 65535.f;
            table[i] = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
        }
        return table;
    }();
    const auto linearToSRGB = [](float v) {
        return srgb[v > 0.f ? static_cast<int>(std::min(v, 65535.f) + 0.5f) : 0];
    };
    // Which source pixels, and how much of each, a run of model pixels
    // covers. Point samples would skip pixels when shrinking, and with them
    // the small things the photo is searched for.
    struct Cover {
        std::vector<int> first;
        std::vector<int> count;
        std::vector<float> share;
        int most;
        Cover(int from, int to) : first(to), count(to)
        {
            const double scale = static_cast<double>(from) / to;
            most = static_cast<int>(std::ceil(std::max(1., scale))) + 2;
            share.assign(static_cast<size_t>(to) * most, 0.f);
            for (int i = 0; i < to; ++i) {
                const double middle = (i + .5) * scale;
                const double reach = .5 * std::max(1., scale);
                const double low = std::max(0., middle - reach);
                const double high = std::min<double>(from, middle + reach);
                first[i] = std::min(from - 1, static_cast<int>(low));
                double sum = 0.;
                for (int k = 0; k < most && first[i] + k < from; ++k) {
                    const double part = std::min<double>(high, first[i] + k + 1) - std::max<double>(low, first[i] + k);
                    if (part <= 0.) {
                        break;
                    }
                    share[static_cast<size_t>(i) * most + k] = part;
                    sum += part;
                    count[i] = k + 1;
                }
                for (int k = 0; k < count[i]; ++k) {
                    share[static_cast<size_t>(i) * most + k] /= sum;
                }
            }
        }
    };

    // What each run of the model looks at: the whole photo at every scale,
    // then the close-ups. Those overlap by a quarter and fade into each other.
    struct View {
        int x0, y0, w, h;       // of the photo
        int modelW, modelH;
        int layout;             // -1: the whole photo
        bool left, top, right, bottom;  // has a neighbour there
    };
    std::vector<View> views;

    for (const auto& pass : passes) {
        views.push_back({0, 0, width, height, pass.first, pass.second, -1, false, false, false, false});
    }

    std::array<std::vector<float>, 2> weight;

    if (closer) {
        const auto grid = aimaskviews::gridSize(width, height);

        for (int layout = 0; layout < 2; ++layout) {
            (*closer)[layout].reset(grid.first, grid.second);
            weight[layout].assign(static_cast<size_t>(grid.first) * grid.second, 0.f);
            const int nx = layout && width >= height ? 3 : 2;
            const int ny = layout && width < height ? 3 : 2;
            const float tw = width / (nx - (nx - 1) * .25f);
            const float th = height / (ny - (ny - 1) * .25f);
            const float shortSide = layout ? 512.f : 600.f;

            for (int j = 0; j < ny; ++j) {
                for (int i = 0; i < nx; ++i) {
                    const int x0 = std::lround(i * tw * .75f);
                    const int y0 = std::lround(j * th * .75f);
                    const int w = std::min(width - x0, static_cast<int>(std::lround(tw)));
                    const int h = std::min(height - y0, static_cast<int>(std::lround(th)));

                    if (w < 1 || h < 1) {
                        continue;
                    }

                    const float k = std::min(shortSide / std::min(w, h), static_cast<float>(MODEL_MAX_SIDE) / std::max(w, h));
                    views.push_back({x0, y0, w, h, whole(w * k), whole(h * k), layout, i > 0, j > 0, i < nx - 1, j < ny - 1});
                }
            }
        }
    }

    for (const View& view : views) {
    const int modelW = view.modelW;
    const int modelH = view.modelH;

    std::vector<float> inputTensor(1 * 3 * modelH * modelW);

    if (view.layout >= 0 && stop && stop()) {
        break;
    }

    const long long traceStart = edittrace::enabled() ? edittrace::nowUs() : 0;
    const Cover across(view.w, modelW);
    const Cover down(view.h, modelH);

    fprintf(stderr, "AI Masking: Input %dx%d -> model %dx%d\n", view.w, view.h, modelW, modelH);

#ifdef _OPENMP
    #pragma omp parallel if(multiThread)
#endif
    {
        std::vector<float> row(view.w);
#ifdef _OPENMP
        #pragma omp for
#endif
        for (int y = 0; y < modelH; ++y) {
            float* const* const rows[3] = {rRows, gRows, bRows};
            const float middle[3] = {MEAN_R, MEAN_G, MEAN_B};
            const float spread[3] = {STD_R, STD_G, STD_B};
            for (int c = 0; c < 3; ++c) {
                std::fill(row.begin(), row.end(), 0.f);
                for (int k = 0; k < down.count[y]; ++k) {
                    const float share = down.share[static_cast<size_t>(y) * down.most + k];
                    const float* const source = rows[c][view.y0 + down.first[y] + k] + view.x0;
                    for (int x = 0; x < view.w; ++x) {
                        row[x] += share * source[x];
                    }
                }
                // CHW layout with ImageNet normalization
                float* const out = inputTensor.data() + (static_cast<size_t>(c) * modelH + y) * modelW;
                for (int x = 0; x < modelW; ++x) {
                    const float* const share = across.share.data() + static_cast<size_t>(x) * across.most;
                    float v = 0.f;
                    for (int k = 0; k < across.count[x]; ++k) {
                        v += share[k] * row[across.first[x] + k];
                    }
                    out[x] = (linearToSRGB(v) - middle[c]) / spread[c];
                }
            }
        }
    }

    // 2. Run inference
    const int64_t inputShape[] = {1, 3, modelH, modelW};
    OrtValue* inputOrt = nullptr;
    OrtStatus* status = pImpl->api->CreateTensorWithDataAsOrtValue(
        pImpl->memoryInfo, inputTensor.data(), inputTensor.size() * sizeof(float),
        inputShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inputOrt);

    if (status) {
        pImpl->api->ReleaseStatus(status);
        failed();
        for (int c = 0; c < numClasses; ++c) {
            result[c](width, height);
        }
        return result;
    }

    const char* inputNames[] = {"input"};
    const char* outputNames[] = {"output"};
    OrtValue* outputOrt = nullptr;
    const long long traceRun = traceStart ? edittrace::nowUs() : 0;

    status = pImpl->api->Run(pImpl->session, nullptr,
                             inputNames, &inputOrt, 1,
                             outputNames, 1, &outputOrt);

    if (status && AIIdleReaper::outOfMemory(pImpl->api->GetErrorMessage(status))) {
        // Out of memory -- often another program's, on a GPU it shares.
        // Free every other model and this session's buffers, then once more.
        fprintf(stderr, "AI Masking: out of memory; freeing models and retrying\n");
        pImpl->api->ReleaseStatus(status);
        status = nullptr;
        pImpl->api->ReleaseSession(pImpl->session);
        pImpl->session = nullptr;
        AIIdleReaper::releaseNow(pImpl->reaperId);
        std::this_thread::sleep_for(std::chrono::milliseconds(750));

        if (pImpl->loadSessionLocked()) {
            status = pImpl->api->Run(pImpl->session, nullptr,
                                     inputNames, &inputOrt, 1,
                                     outputNames, 1, &outputOrt);
        }
    }

    pImpl->api->ReleaseValue(inputOrt);

    if (status || !pImpl->session) {
        if (status) {
            fprintf(stderr, "AI Masking: Inference failed: %s\n", pImpl->api->GetErrorMessage(status));
            pImpl->api->ReleaseStatus(status);
        }
        failed();
        for (int c = 0; c < numClasses; ++c) {
            result[c](width, height);
        }
        return result;
    }

    const long long traceDone = traceStart ? edittrace::nowUs() : 0;

    // 3. Postprocess: ADE logits -> softmax -> map to AISegClass -> upscale
    float* outputData = nullptr;
    pImpl->api->GetTensorMutableData(outputOrt, reinterpret_cast<void**>(&outputData));

    if (!outputData) {
        fprintf(stderr, "AI Masking: GetTensorMutableData returned null\n");
        pImpl->api->ReleaseValue(outputOrt);
        failed();
        for (int c = 0; c < numClasses; ++c) {
            result[c](width, height);
        }
        return result;
    }

    OrtTensorTypeAndShapeInfo* typeInfo = nullptr;
    pImpl->api->GetTensorTypeAndShape(outputOrt, &typeInfo);

    if (!typeInfo) {
        fprintf(stderr, "AI Masking: GetTensorTypeAndShape returned null\n");
        pImpl->api->ReleaseValue(outputOrt);
        failed();
        for (int c = 0; c < numClasses; ++c) {
            result[c](width, height);
        }
        return result;
    }

    size_t dimCount = 0;
    pImpl->api->GetDimensionsCount(typeInfo, &dimCount);

    std::vector<int64_t> dims(dimCount);
    pImpl->api->GetDimensions(typeInfo, dims.data(), dimCount);
    pImpl->api->ReleaseTensorTypeAndShapeInfo(typeInfo);

    const int outClasses = (dimCount >= 2) ? static_cast<int>(dims[1]) : NUM_ADE_CLASSES;
    const int outH = (dimCount >= 3) ? static_cast<int>(dims[2]) : modelH;
    const int outW = (dimCount >= 4) ? static_cast<int>(dims[3]) : modelW;

    fprintf(stderr, "AI Masking: Output tensor [%d, %d, %d]\n", outClasses, outH, outW);

    // Softmax and class mapping at model resolution
    std::vector<array2D<float>> modelMaps(numClasses);
    for (int c = 0; c < numClasses; ++c) {
        modelMaps[c](outW, outH);
        for (int y = 0; y < outH; ++y) {
            for (int x = 0; x < outW; ++x) {
                modelMaps[c][y][x] = 0.f;
            }
        }
    }

    std::vector<int> classMap(outClasses);
    for (int c = 0; c < outClasses; ++c) {
        classMap[c] = static_cast<int>(adeToAIClass(c));
    }

    // One softmax pass directly into the broader Steep classes, a row of one
    // class at a time.
#ifdef _OPENMP
    #pragma omp parallel if(multiThread)
#endif
    {
        std::vector<float> top(outW), sum(outW);
#ifdef _OPENMP
        #pragma omp for
#endif
        for (int y = 0; y < outH; ++y) {
            const auto logits = [&](int c) {
                return outputData + (static_cast<size_t>(c) * outH + y) * outW;
            };
            std::copy(logits(0), logits(0) + outW, top.begin());
            for (int c = 1; c < outClasses; ++c) {
                const float* const in = logits(c);
                for (int x = 0; x < outW; ++x) {
                    top[x] = std::max(top[x], in[x]);
                }
            }
            std::fill(sum.begin(), sum.end(), 0.f);
            for (int c = 0; c < outClasses; ++c) {
                const float* const in = logits(c);
                float* const out = modelMaps[classMap[c]][y];
                int x = 0;
#ifdef __SSE2__
                for (; x < outW - 3; x += 4) {
                    const vfloat p = xexpf(LVFU(in[x]) - LVFU(top[x]));
                    STVFU(out[x], LVFU(out[x]) + p);
                    STVFU(sum[x], LVFU(sum[x]) + p);
                }
#endif
                for (; x < outW; ++x) {
                    const float p = std::exp(in[x] - top[x]);
                    out[x] += p;
                    sum[x] += p;
                }
            }
            for (int c = 0; c < numClasses; ++c) {
                float* const out = modelMaps[c][y];
                for (int x = 0; x < outW; ++x) {
                    out[x] /= sum[x];
                }
            }
        }
    }

    if (traceStart) {
        edittrace::logf("[aiMask] view %dx%d prepare=%.0fms run=%.0fms group=%.0fms", modelW, modelH,
                        (traceRun - traceStart) / 1000., (traceDone - traceRun) / 1000., (edittrace::nowUs() - traceDone) / 1000.);
    }

    pImpl->api->ReleaseValue(outputOrt);

    if (view.layout >= 0) {
        aimaskviews::Grid& grid = (*closer)[view.layout];
        std::vector<float>& total = weight[view.layout];
        const float kx = static_cast<float>(width) / grid.w;
        const float ky = static_cast<float>(height) / grid.h;

#ifdef _OPENMP
        #pragma omp parallel for if(multiThread)
#endif
        for (int y = 0; y < grid.h; ++y) {
            const float v = ((y + 0.5f) * ky - view.y0) / view.h;

            if (v <= 0.f || v >= 1.f) {
                continue;
            }

            const float fadeY = std::min({1.f, view.top ? 4.f * v : 1.f, view.bottom ? 4.f * (1.f - v) : 1.f});

            for (int x = 0; x < grid.w; ++x) {
                const float u = ((x + 0.5f) * kx - view.x0) / view.w;

                if (u <= 0.f || u >= 1.f) {
                    continue;
                }

                const float fade = std::max(.0001f, fadeY * std::min({1.f, view.left ? 4.f * u : 1.f, view.right ? 4.f * (1.f - u) : 1.f}));
                const size_t at = static_cast<size_t>(y) * grid.w + x;
                total[at] += fade;

                for (int c = 0; c < numClasses; ++c) {
                    grid.p[c][at] += fade * aimaskviews::sample(static_cast<float**>(modelMaps[c])[0], outW, outH, u * outW - 0.5f, v * outH - 0.5f);
                }
            }
        }

        continue;
    }

    // 4. Upscale probabilities to the preview resolution and add them to what
    // the other scales found. Edge-aware refinement is cached later with the
    // user's per-mask settings instead of being repeated here.
    for (int c = 0; c < numClasses; ++c) {
        const float xScale = static_cast<float>(outW) / width;
        const float yScale = static_cast<float>(outH) / height;

#ifdef _OPENMP
        #pragma omp parallel for if(multiThread)
#endif
        for (int y = 0; y < height; ++y) {
            const float srcYf = std::max(0.f, (y + 0.5f) * yScale - 0.5f);
            const int sy0 = std::min(static_cast<int>(srcYf), outH - 1);
            const int sy1 = std::min(sy0 + 1, outH - 1);
            const float fy = srcYf - sy0;

            for (int x = 0; x < width; ++x) {
                const float srcXf = std::max(0.f, (x + 0.5f) * xScale - 0.5f);
                const int sx0 = std::min(static_cast<int>(srcXf), outW - 1);
                const int sx1 = std::min(sx0 + 1, outW - 1);
                const float fx = srcXf - sx0;

                // Bilinear interpolation
                const float v00 = modelMaps[c][sy0][sx0];
                const float v01 = modelMaps[c][sy0][sx1];
                const float v10 = modelMaps[c][sy1][sx0];
                const float v11 = modelMaps[c][sy1][sx1];

                result[c][y][x] += (1.f - fy) * ((1.f - fx) * v00 + fx * v01)
                                 + fy * ((1.f - fx) * v10 + fx * v11);
            }
        }

    }

    }   // next view

    if (closer) {
        for (int layout = 0; layout < 2; ++layout) {
            for (auto& plane : (*closer)[layout].p) {
                for (size_t i = 0; i < plane.size(); ++i) {
                    plane[i] /= std::max(weight[layout][i], .0001f);
                }
            }
        }
    }

    if (passes.size() > 1) {
        const float inverse = 1.f / static_cast<float>(passes.size());

#ifdef _OPENMP
        #pragma omp parallel for if(multiThread)
#endif
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                for (int c = 0; c < numClasses; ++c) {
                    result[c][y][x] *= inverse;
                }
            }
        }
    }

    return result;
}

// Singleton
static AISegmentationEngine* s_engine = nullptr;

AISegmentationEngine& getAISegmentationEngine()
{
    if (!s_engine) {
        s_engine = new AISegmentationEngine();
    }
    return *s_engine;
}

} // namespace rtengine

#endif // RT_AI_MASKING
