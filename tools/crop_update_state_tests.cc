#include "rtengine/cropupdatestate.h"
#include "rtengine/previewquality.h"
#include "rtengine/previewbox.h"
#include "rtengine/localpreview.h"
#include "rtengine/panpreview.h"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>

void checkAt(bool ok, int line)
{
    if (!ok) {
        std::cerr << "Check failed at line " << line << "\n";
        std::exit(1);
    }
}

#define check(condition) checkAt((condition), __LINE__)

static void previewCacheTests()
{
    rtengine::PreviewBoxes boxes;
    const rtengine::PreviewBoxes::Geometry overview{0, 0, 8, 6, 8, 64, 48};
    const rtengine::PreviewBoxes::Geometry crop{4, 4, 12, 8, 4, 64, 48};
    check(!boxes.acquire(overview) && !boxes.acquire(crop));
    check(!boxes.bytes());
    for (const auto& key : {overview, crop}) {
        auto* entry = boxes.acquire(key);
        check(entry && !entry->reusable(0, 0));
        entry->data[0] = {1.f, 2.f, 3.f};
        entry->finish();
    }
    check(boxes.bytes() == (8 * 6 + 12 * 8) * sizeof(rtengine::PreviewBoxes::RGB));
    boxes.dirty(8, 8, 1, 1);
    boxes.dirty(19, 18, 1, 1);
    for (const auto& key : {overview, crop}) {
        auto* entry = boxes.acquire(key);
        check(entry && entry->data[0].b == 3.f);
        check(entry->reusable(0, 0) && !entry->reusable(8, 8) && !entry->reusable(16, 16));
        check(entry->reusable(24, 24));
        entry->finish();
        check(entry->reusable(8, 8));
    }
    auto moved = crop;
    ++moved.x;
    check(!boxes.acquire(moved));
    boxes.reset();
    check(!boxes.bytes() && !boxes.acquire(crop));
    check(!boxes.acquire({0, 0, 4096, 3072, 2, 8192, 6144}));
    check(!boxes.acquire({0, 0, 4096, 3072, 2, 8192, 6144}));
    check(!boxes.acquire({0, 0, 16, 16, 1, 16, 16}));
    check(!boxes.acquire({0, 0, 16, 16, 1, 16, 16}));

    // Exercise every lane and every possible tail, across all three planes.
    float data[81] = {};
    for (int n = 16; n <= 27; ++n) {
        const auto before = rtengine::localPreviewFingerprint(data, 3 * n);
        for (int i = 0; i < 3 * n; ++i) {
            data[i] = 1.f;
            check(before != rtengine::localPreviewFingerprint(data, 3 * n));
            data[i] = 0.f;
        }
        check(before == rtengine::localPreviewFingerprint(data, 3 * n));
    }
}

static void panOverlapTests()
{
    constexpr int w = 384, h = 41;
    struct Lab {
        int W = w, H = h;
        std::vector<float> samples;
        float* rows[h];
        float **L = rows, **a = rows, **b = rows;
        Lab() : samples(384 * 41) {
            for (int i = 0; i < H; ++i) rows[i] = samples.data() + i * W;
        }
    };
    auto convert = [](const std::vector<float>& lab) {
        std::vector<unsigned char> bytes(3 * lab.size());
        for (std::size_t i = 0; i < lab.size(); ++i) {
            const int v = static_cast<int>(lab[i]);
            for (int c = 0; c < 3; ++c) bytes[3*i+c] = (v >> (c*8)) & 255;
        }
        return bytes;
    };
    Lab before, after;
    for (int i = 0; i < w*h; ++i) before.samples[i] = 100000 + i;
    for (int dx : {-37, 0, 16, 51}) {
        for (int dy : {-4, 0, 1, 6}) {
            rtengine::PanOverlap overlap(w, h, dx, dy);
            for (int i = 0; i < w*h; ++i) after.samples[i] = 100000 + i + dy*w + dx;
            // Different filtered boundary or changed mask within the overlap.
            after.L[7][172] += 41.f;
            if (!dx && !dy) {
                check(!overlap.match(after, before));
                continue;
            }
            check(overlap.match(after, before));
            std::vector<float> packed(w * overlap.packedHeight());
            overlap.pack(after.samples.data(), packed.data());
            auto bytes = convert(before.samples);
            overlap.merge(bytes.data(), convert(packed).data());
            check(bytes == convert(after.samples));
        }
    }
    check(!rtengine::PanOverlap(w, h, w, 0).match(after, before));
    check(!rtengine::PanOverlap(w-1, h, 0, 4).match(after, before));
    std::fill(after.samples.begin(), after.samples.end(), 0.f);
    check(!rtengine::PanOverlap(w, h, 1, 1).match(after, before));
}

int main()
{
    panOverlapTests();
    previewCacheTests();
    check(rtengine::previewThreadCount(0) == 1);
    check(rtengine::previewThreadCount(1) == 1);
    check(rtengine::previewThreadCount(2) == 2);
    check(rtengine::previewThreadCount(4) == 4);
    check(rtengine::previewThreadCount(16) == 4);
    check(rtengine::previewThreadCount(128) == 4);
    check(rtengine::interactiveThreadCount(16, false) == 8);
    // Local work gets the full interactive team. Only the DCT is capped.
    check(rtengine::interactiveThreadCount(16, true) == 8);
    if (!std::getenv("STEEP_FFTW_THREADS")) {
        check(rtengine::fftwThreadCount(8) == 4);
    }
    check(rtengine::fftwThreadCount(1) == 1);
    check(rtengine::fftwThreadCount(0) == 1);
    check(rtengine::interactiveThreadCount(128, false) == 8);
    check(rtengine::interactiveThreadCount(12, false) == 6);
    check(rtengine::interactiveThreadCount(6, false) == 4);
    check(rtengine::interactiveThreadCount(4, false) == 4);
    check(rtengine::interactiveThreadCount(2, false) == 2);
    rtengine::CropUpdateState state;
    check(state.request());
    check(!state.request());
    check(state.takePending());
    check(!state.request());
    check(state.takePending());
    check(!state.takePending());
    check(state.request());
    state.cancel();
    check(state.request());
    check(state.takePending());
    check(!state.takePending());

    // Race the final worker check against a new viewport request. Either
    // the existing worker takes it or the producer claims a new worker.
    for (int i = 0; i < 4000; ++i) {
        check(state.request());
        check(state.takePending());
        std::atomic<bool> ready{false};
        bool newWorker = false;
        std::thread producer([&]() {
            while (!ready.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            newWorker = state.request();
        });
        ready.store(true, std::memory_order_release);
        const bool oldWorkerTookRequest = state.takePending();
        producer.join();
        check(oldWorkerTookRequest != newWorker);
        if (newWorker) {
            check(state.takePending());
        }
        check(!state.takePending());
    }
    std::cout << "Crop update coalescing and 4000 concurrent handoffs passed\n";
}
