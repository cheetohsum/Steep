#include "samselector.h"
#include "aiidlereaper.h"
#include "edittrace.h"
#include "memguard.h"
#include <future>
#include "imagefloat.h"
#include "iccstore.h"
#include "color.h"
#include "compositemath.h"
#include "guidedfilter.h"
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>
#include <glibmm/convert.h>
#ifdef RT_AI_MASKING
#include "onnxruntime_compat.h"
#include <onnxruntime_cxx_api.h>
#ifdef RT_AI_MASKING_DIRECTML
#include <dml_provider_factory.h>
#endif
#endif

namespace rtengine
{

struct SamSelector::Impl {
    std::mutex mutex;
    // Metadata queries from the UI must not queue behind model setup or inference.
    std::mutex metadataMutex;
    Glib::ustring directory;
    bool haveModels = false;
#ifdef RT_AI_MASKING
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::SessionOptions> options;
    std::unique_ptr<Ort::Session> encoder, decoder;
    bool directml = false;
    struct Embedding {
        std::string id;
        std::vector<Ort::Value> features;
        size_t bytes = 0;
    };
    std::list<Embedding> embeddings;
    size_t embeddingBytes = 0;
    std::atomic<long long> lastUse{0};
    bool watched = false;

    // Frees the sessions and the cached encodings when idle (AIIdleReaper);
    // prepare() brings them back on the next click or refinement.
    int reaperId = -1;
    std::mutex warmMutex;
    std::future<void> warming;

    // Out of memory (the lock held): drop the sessions and encodings, free
    // every other idle model, and leave prepare() to rebuild them.
    void freeForMemory()
    {
        embeddings.clear();
        embeddingBytes = 0;
        encoder.reset();
        decoder.reset();
        AIIdleReaper::releaseNow(reaperId);
        std::this_thread::sleep_for(std::chrono::milliseconds(750));
    }

    void releaseIfIdle(bool force)
    {
        std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
        if (!lock.owns_lock() || !encoder || (!force && AIIdleReaper::nowMs() - lastUse.load() < AIIdleReaper::idleMs())) {
            return;
        }
        embeddings.clear();
        embeddingBytes = 0;
        encoder.reset();
        decoder.reset();
        std::fprintf(stderr, "Click selection: SAM unloaded after %lld s idle\n", AIIdleReaper::idleMs() / 1000);
    }

    void prepare()
    {
        lastUse = AIIdleReaper::nowMs();
        if (!watched) {
            watched = true;
            Impl* const impl = this;
            reaperId = AIIdleReaper::watch([impl](bool force) { impl->releaseIfIdle(force); });
        }
        if (env && encoder && decoder) return;
        if (env) {
            // Unloaded while idle: only the sessions need rebuilding.
            loadSessions();
            return;
        }
        // Check before constructing any ORT wrapper: even a null wrapper's
        // destructor calls through the runtime API table.
        if (!OrtGetApiBase()->GetApi(ORT_API_VERSION))
            throw std::runtime_error("The installed ONNX runtime is too old for click selection");
        env.reset(new Ort::Env(ORT_LOGGING_LEVEL_WARNING, "SteepSelect"));
        options.reset(new Ort::SessionOptions());
#ifdef RT_AI_MASKING_DIRECTML
        options->DisableMemPattern();
        options->DisableCpuMemArena();
        options->SetExecutionMode(ORT_SEQUENTIAL);
        if (OrtStatus* status = OrtSessionOptionsAppendExecutionProvider_DML(*options, 0)) {
            std::fprintf(stderr, "Click selection: DirectML unavailable (%s), using CPU\n",
                         Ort::GetApi().GetErrorMessage(status));
            Ort::GetApi().ReleaseStatus(status);
        } else {
            directml = true;
        }
#endif
        if (!directml) {
            options->SetIntraOpNumThreads(4);
            options->SetInterOpNumThreads(1);
        }
        // No busy-waiting between runs (see aisegmentation.cc).
        options->AddConfigEntry("session.intra_op.allow_spinning", "0");
        options->SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        loadSessions();
    }

    void loadSessions()
    {
        const auto session = [&](const char* file) {
            const auto path = Glib::build_filename(directory, file);
#ifdef _WIN32
            const auto utf16 = Glib::convert(path, "UTF-16LE", "UTF-8");
            std::wstring wide(utf16.size() / 2, L'\0');
            std::memcpy(&wide[0], utf16.data(), utf16.size());
            return std::unique_ptr<Ort::Session>(new Ort::Session(*env, wide.c_str(), *options));
#else
            return std::unique_ptr<Ort::Session>(new Ort::Session(*env, path.c_str(), *options));
#endif
        };
        const auto start = edittrace::nowUs();
        // Construct the two independent sessions together on machines that
        // have room for both optimizers. Publish only a complete pair.
        std::future<std::unique_ptr<Ort::Session>> pending;
        if (MemGuard::commitHeadroomBytes() >= (6ULL << 30) && !std::getenv("STEEP_SERIAL_SAM")) {
            try {
                pending = std::async(std::launch::async, session, "sam2_decoder.onnx");
            } catch (const std::system_error&) {
                // Thread creation failed. Load inline below.
            }
        }
        auto enc = session("sam2_encoder.onnx");
        auto dec = pending.valid() ? pending.get() : session("sam2_decoder.onnx");
        encoder = std::move(enc);
        decoder = std::move(dec);
        if (edittrace::enabled()) edittrace::logf("[sam] sessions=%.1fms", (edittrace::nowUs()-start)/1000.);
    }

    // The picture's encoding, at the front of the cache. Caller holds mutex.
    void ensure(const Imagefloat& src, const std::string& id);
    // The decoder's three candidates for these prompts: masks 3 x 256 x 256, and scores.
    void decode(const std::vector<std::array<float, 3>>& prompts, std::vector<float>& masks, std::array<float, 3>& scores);
#endif
};

SamSelector::SamSelector() : impl(new Impl)
{
}

SamSelector::~SamSelector()
{
#ifdef RT_AI_MASKING
    if (impl->warming.valid()) impl->warming.wait();
#endif
}

void SamSelector::warmUp()
{
#ifdef RT_AI_MASKING
    if (!available() || std::getenv("STEEP_NO_SAM_WARMUP")
            || MemGuard::commitHeadroomBytes() < (4ULL << 30)) return;
    std::unique_lock<std::mutex> gate(impl->warmMutex, std::try_to_lock);
    if (!gate || (impl->warming.valid() &&
            impl->warming.wait_for(std::chrono::seconds(0)) != std::future_status::ready)) return;
    try {
        impl->warming = std::async(std::launch::async, [state = impl.get()] {
            std::unique_lock<std::mutex> lock(state->mutex, std::try_to_lock);
            if (!lock || !state->haveModels || (state->encoder && state->decoder)) return;
            try {
                state->prepare();
            } catch (const std::exception& e) {
                // The normal click path handles retries and reports errors.
                std::fprintf(stderr, "Click selection: setup deferred (%s)\n", e.what());
            }
        });
    } catch (const std::system_error&) {
        // Background setup is optional.
    }
#endif
}

SamSelector& SamSelector::getInstance()
{
    static SamSelector instance;
    return instance;
}

void SamSelector::setModelDirectory(const Glib::ustring& directory)
{
    std::lock_guard<std::mutex> lock(impl->mutex);
    std::lock_guard<std::mutex> config(impl->metadataMutex);
    if (impl->directory != directory) {
#ifdef RT_AI_MASKING
        // Another model: its sessions and the encodings made with the old
        // one go; prepare() rebuilds on the next selection.
        impl->embeddings.clear();
        impl->embeddingBytes = 0;
        impl->encoder.reset();
        impl->decoder.reset();
#endif
    }
    impl->directory = directory;
    impl->haveModels = !directory.empty()
                       && Glib::file_test(Glib::build_filename(directory, "sam2_encoder.onnx"), Glib::FILE_TEST_EXISTS)
                       && Glib::file_test(Glib::build_filename(directory, "sam2_decoder.onnx"), Glib::FILE_TEST_EXISTS);
}

std::string SamSelector::modelTag() const
{
    std::lock_guard<std::mutex> lock(impl->metadataMutex);
    return impl->directory.raw();
}

bool SamSelector::available() const
{
#ifdef RT_AI_MASKING
    std::lock_guard<std::mutex> lock(impl->metadataMutex);
    return impl->haveModels;
#else
    return false;
#endif
}

namespace
{

// Upsample the chosen decoder logits onto the source grid and refine them
// against the colours: a narrow image-guided band follows detail between
// decoder pixels without adding texture to confident interiors.
array2D<float> refineSelection(const Imagefloat& src, const std::vector<float>& logits, int size)
{
    const int w = src.getWidth(), h = src.getHeight();
    array2D<float> seed(w, h), red(w, h), green(w, h), blue(w, h), refined(w, h), mask(w, h);
    struct Position {
        int first, second;
        double fraction;
    };
    const auto position = [size](int at, int length) {
        const double p = std::max(0., std::min(double(size - 1), (at + .5) * size / length - .5));
        const int first = p;
        return Position{first, std::min(size - 1, first + 1), p - first};
    };
    // composite::ease with shape 1, short of its pow().
    const auto ease = [](float t) {
        t = composite::unit(t);
        return t * t * (3.f - 2.f * t);
    };
    std::vector<Position> columns(w);
    for (int x = 0; x < w; ++x) columns[x] = position(x, w);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < h; ++y) {
        const Position row = position(y, h);
        const float* const upper = &logits[row.first * size];
        const float* const lower = &logits[row.second * size];
        for (int x = 0; x < w; ++x) {
            const Position& column = columns[x];
            const float value =
                (upper[column.first] * (1 - column.fraction) + upper[column.second] * column.fraction) * (1 - row.fraction) +
                (lower[column.first] * (1 - column.fraction) + lower[column.second] * column.fraction) * row.fraction;
            seed[y][x] = ease(.5f + value * .25f);
            red[y][x] = std::sqrt(composite::unit(src.r(y, x) / 65535.f));
            green[y][x] = std::sqrt(composite::unit(src.g(y, x) / 65535.f));
            blue[y][x] = std::sqrt(composite::unit(src.b(y, x) / 65535.f));
        }
    }
    if (std::min(w, h) >= 8) {
        const int radius = std::max(2, std::min(24, int(std::ceil(double(std::max(w, h)) / size))));
        guidedFilter(red, green, blue, seed, refined, radius, .0003f, true, radius >= 6 ? 2 : 1);
    } else {
        refined = seed;
    }
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            mask[y][x] = seed[y][x] == 0 || seed[y][x] == 1 ? seed[y][x]
                                                              : ease((refined[y][x] - .08f) / .84f);
    return mask;
}

} // namespace


#ifdef RT_AI_MASKING
void SamSelector::Impl::ensure(const Imagefloat& src, const std::string& id)
{
    prepare();
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto cached = std::find_if(embeddings.begin(), embeddings.end(),
                               [&](const Impl::Embedding& e) { return e.id == id; });
    if (cached != embeddings.end()) {
        embeddings.splice(embeddings.begin(), embeddings, cached);
    } else {
        constexpr int size = 1024;
        std::vector<float> input(3 * size * size);
        // Partners arrive in the base's working profile; the model wants sRGB.
        const auto mat = ICCStore::getInstance()->workingSpaceMatrix("ProPhoto");
        const float mean[] = {.485f, .456f, .406f}, stddev[] = {.229f, .224f, .225f};
#ifdef _OPENMP
        #pragma omp parallel for num_threads(4) schedule(static)
#endif
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                const float sx = (x + .5f) * src.getWidth() / size - .5f,
                            sy = (y + .5f) * src.getHeight() / size - .5f;
                const int x0 = std::max(0, std::min(src.getWidth() - 1, int(std::floor(sx))));
                const int y0 = std::max(0, std::min(src.getHeight() - 1, int(std::floor(sy))));
                const int x1 = std::min(x0 + 1, src.getWidth() - 1), y1 = std::min(y0 + 1, src.getHeight() - 1);
                const float fx = std::max(0.f, sx - x0), fy = std::max(0.f, sy - y0);
                auto at = [&](int c) {
                    auto val = [&](int yy, int xx) {
                        return c == 0 ? src.r(yy, xx) : c == 1 ? src.g(yy, xx) : src.b(yy, xx);
                    };
                    return (val(y0, x0) * (1 - fx) + val(y0, x1) * fx) * (1 - fy) +
                           (val(y1, x0) * (1 - fx) + val(y1, x1) * fx) * fy;
                };
                float X, Y, Z, rgb[3];
                Color::rgbxyz(at(0), at(1), at(2), X, Y, Z, mat);
                Color::xyz2srgb(X, Y, Z, rgb[0], rgb[1], rgb[2]);
                for (int c = 0; c < 3; ++c) {
                    float v = std::max(0.f, std::min(1.f, rgb[c] / 65535.f));
                    v = v <= .0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - .055f;
                    input[c * size * size + y * size + x] = (v - mean[c]) / stddev[c];
                }
            }
        std::array<int64_t, 4> shape = {{1, 3, size, size}};
        auto tensor = Ort::Value::CreateTensor<float>(memory, input.data(), input.size(), shape.data(), shape.size());
        const char* in[] = {"image"};
        const char* out[] = {"high0", "high1", "embedding"};
        auto features = encoder->Run(Ort::RunOptions{nullptr}, in, &tensor, 1, out, 3);
        size_t bytes = 0;
        for (const auto& feature : features)
            bytes += feature.GetTensorTypeAndShapeInfo().GetElementCount() * sizeof(float);
        while (!embeddings.empty() &&
               (embeddingBytes + bytes > 128U * 1024U * 1024U || embeddings.size() >= 4)) {
            embeddingBytes -= embeddings.back().bytes;
            embeddings.pop_back();
        }
        embeddings.push_front({id, std::move(features), bytes});
        embeddingBytes += bytes;
    }
}

void SamSelector::Impl::decode(const std::vector<std::array<float, 3>>& prompts, std::vector<float>& masks,
                           std::array<float, 3>& scores)
{
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<float> xy, labels;
    for (const auto& p : prompts) {
        xy.push_back(std::max(0.f, std::min(1.f, p[0])) * 1024);
        xy.push_back(std::max(0.f, std::min(1.f, p[1])) * 1024);
        labels.push_back(p[2] > .5f ? 1.f : 0.f);
    }
    std::array<int64_t, 3> ps = {{1, int64_t(prompts.size()), 2}};
    std::array<int64_t, 2> ls = {{1, int64_t(prompts.size())}};
    auto pt = Ort::Value::CreateTensor<float>(memory, xy.data(), xy.size(), ps.data(), ps.size());
    auto lb = Ort::Value::CreateTensor<float>(memory, labels.data(), labels.size(), ls.data(), ls.size());
    const char* ins[] = {"high0", "high1", "embedding", "points", "labels"};
    const char* outs[] = {"masks", "scores"};
    std::vector<Ort::Value> inputs;
    for (auto& f : embeddings.front().features) {
        auto shape = f.GetTensorTypeAndShapeInfo().GetShape();
        inputs.push_back(Ort::Value::CreateTensor<float>(memory, f.GetTensorMutableData<float>(),
                                                         f.GetTensorTypeAndShapeInfo().GetElementCount(),
                                                         shape.data(), shape.size()));
    }
    inputs.push_back(std::move(pt));
    inputs.push_back(std::move(lb));
    auto result = decoder->Run(Ort::RunOptions{nullptr}, ins, inputs.data(), inputs.size(), outs, 2);
    const auto shape = result[0].GetTensorTypeAndShapeInfo().GetShape();
    if (shape != std::vector<int64_t>{1, 3, 256, 256})
        throw std::runtime_error("Unsupported SAM 2 decoder shape");
    const float* data = result[0].GetTensorData<float>();
    masks.assign(data, data + 3 * 256 * 256);
    scores = {{0.f, 0.f, 0.f}};

    if (result.size() > 1) {
    const float* sc = result[1].GetTensorData<float>();
    const size_t n = result[1].GetTensorTypeAndShapeInfo().GetElementCount();

    for (size_t k = 0; k < std::min<size_t>(3, n); ++k) {
        scores[k] = sc[k];
    }
    }
}
#endif

std::vector<aimaskviews::Outline> SamSelector::outlines(const Imagefloat& src, const std::string& id,
                                                        const std::vector<aimaskviews::Points>& questions,
                                                        const std::function<bool()>& stop)
{
    std::vector<aimaskviews::Outline> found;
#ifdef RT_AI_MASKING
    if (questions.empty() || src.getWidth() < 2 || src.getHeight() < 2) return found;
    std::lock_guard<std::mutex> lock(impl->mutex);
    if (!impl->haveModels) return found;
    for (int attempt = 0;; ++attempt) try {
        found.clear();
        impl->prepare();
        impl->ensure(src, id);
        std::vector<float> masks;
        std::array<float, 3> scores {{0.f, 0.f, 0.f}};
        for (const auto& points : questions) {
            if (stop && stop()) break;
            impl->decode(points, masks, scores);
            for (int c = 0; c < 3; ++c) {
                aimaskviews::Outline o;
                o.logits.assign(masks.begin() + c * 256 * 256, masks.begin() + (c + 1) * 256 * 256);
                o.score = scores[c];
                if (aimaskviews::usable(o, points.size() == 1)) found.push_back(std::move(o));
            }
        }
        break;
    } catch (const std::exception& e) {
        if (attempt == 0 && AIIdleReaper::outOfMemory(e.what())) {
            std::fprintf(stderr, "Object outlines: out of memory; freeing models and retrying\n");
            impl->freeForMemory();
            continue;
        }
        std::fprintf(stderr, "Object outlines: %s\n", e.what());
        found.clear();
        break;
    }
#else
    (void)src; (void)id; (void)questions; (void)stop;
#endif
    return found;
}

array2D<float> SamSelector::select(const Imagefloat& src, const std::string& id,
                                   const std::vector<std::array<float, 3>>& prompts, int candidate,
                                   const array2D<float>* reference, Candidates* candidates)
{
#ifndef RT_AI_MASKING
    (void)src; (void)id; (void)prompts; (void)candidate; (void)reference; (void)candidates;
    return array2D<float>();
#else
    if (prompts.empty() || prompts.size() > 128 || src.getWidth() < 2 || src.getHeight() < 2) return array2D<float>();
    std::lock_guard<std::mutex> lock(impl->mutex);
    if (!impl->haveModels) return array2D<float>();
    // Out of memory (another program on the GPU, often): free, then once more.
    for (int attempt = 0;; ++attempt) try {
        const auto start = edittrace::nowUs();
        impl->prepare();
        const auto ready = edittrace::nowUs();
        std::vector<float> masks;
        std::array<float, 3> scores {{0.f, 0.f, 0.f}};
        impl->ensure(src, id);
        const auto encoded = edittrace::nowUs();
        impl->decode(prompts, masks, scores);
        if (edittrace::enabled()) edittrace::logf("[sam] prepare=%.1fms encode=%.1fms decode=%.1fms",
            (ready-start)/1000., (encoded-ready)/1000., (edittrace::nowUs()-encoded)/1000.);
        const float* data = masks.data();
        // The decoder offers three candidates (part, object, group); with
        // several prompts its first is the one they jointly describe, with a
        // single click the highest-scoring whole candidate reads best.
        int chosen = 0;
        if (candidates) {
            std::array<std::pair<long, int>, 3> areas;
            for (int c = 0; c < 3; ++c) {
                long n = 0;
                for (int i = 0; i < 256 * 256; ++i) n += data[c * 256 * 256 + i] > 0.f;
                areas[c] = {n, c};
            }
            std::sort(areas.begin(), areas.end());
            for (int rank = 0; rank < 3; ++rank) {
                candidates->share[rank] = areas[rank].first / float(256 * 256);
                candidates->score[rank] = std::isfinite(scores[areas[rank].second]) ? scores[areas[rank].second] : 0.f;
            }
        }
        if (reference && reference->getWidth() == src.getWidth() && reference->getHeight() == src.getHeight()) {
            const int w = src.getWidth(), h = src.getHeight();
            float bestIou = -1.f;
            for (int c = 0; c < 3; ++c) {
                long inter = 0, uni = 0;
                for (int gy = 0; gy < 256; ++gy) {
                    const int sy = std::min(h - 1, int((gy + .5f) * h / 256));
                    for (int gx = 0; gx < 256; ++gx) {
                        const int sx = std::min(w - 1, int((gx + .5f) * w / 256));
                        const bool a = (*reference)[sy][sx] > .5f;
                        const bool b = data[c * 256 * 256 + gy * 256 + gx] > 0.f;
                        inter += a && b;
                        uni += a || b;
                    }
                }
                const float iou = uni ? float(inter) / uni : 0.f;
                if (iou > bestIou) {
                    bestIou = iou;
                    chosen = c;
                }
            }
        } else if (candidate >= 0) {
            // by size: the candidates nest, part in object in group
            std::array<std::pair<long, int>, 3> areas;
            for (int c = 0; c < 3; ++c) {
                long n = 0;
                for (int i = 0; i < 256 * 256; ++i) n += data[c * 256 * 256 + i] > 0.f;
                areas[c] = {n, c};
            }
            std::sort(areas.begin(), areas.end());
            chosen = areas[std::min(candidate, 2)].second;
        } else if (prompts.size() == 1) {
            for (int c = 1; c < 3; ++c)
                if (std::isfinite(scores[c]) && scores[c] > scores[chosen]) chosen = c;
        }
        std::vector<float> logits(data + chosen * 256 * 256, data + (chosen + 1) * 256 * 256);
        if (!std::all_of(logits.begin(), logits.end(), [](float v) { return std::isfinite(v); }))
            throw std::runtime_error("Invalid SAM mask logits");
        return refineSelection(src, logits, 256);
    } catch (const std::exception& e) {
        if (attempt == 0 && AIIdleReaper::outOfMemory(e.what())) {
            std::fprintf(stderr, "Click selection: out of memory; freeing models and retrying\n");
            impl->freeForMemory();
            continue;
        }
        std::fprintf(stderr, "Click selection: %s\n", e.what());
        return array2D<float>();
    }
#endif
}

} // namespace rtengine
