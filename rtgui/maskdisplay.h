#pragma once
#include <cairomm/cairomm.h>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include "rtengine/maskframe.h"

// The worker owns only immutable snapshots and its mailbox. GTK polls for
// completed frames on the main thread. A new request replaces pending work.
class MaskDisplay {
    using Input = std::shared_ptr<const rtengine::MaskFrame>;
    struct Result {
        Input input;
        Cairo::RefPtr<Cairo::ImageSurface> surface;
        int mode = 0;
    };
    struct Mail {
        std::mutex mutex;
        Input pending;
        int mode = 0;
        bool running = false;
        Result ready;
    };
    std::shared_ptr<Mail> mail = std::make_shared<Mail>();
    std::deque<Result> recent;
    Input requested;
    Result visible;
    int mode = 0;
    static Result build(Input input, int mode) {
        std::vector<unsigned char> mask;
        if (!input->render(mask)) return {};
        const int w = input->width(), h = input->height();
        auto surface = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, w, h);
        auto data = surface->get_data();
        for (int y = 0; y < h; ++y) {
            auto* row = reinterpret_cast<std::uint32_t*>(data + size_t(y) * surface->get_stride());
            for (int x = 0; x < w; ++x) {
                const int i = y * w + x, v = mask[i];
                const bool inside = v >= 128;
                const bool edge = (x && (mask[i-1] >= 128) != inside)
                    || (x+1 < w && (mask[i+1] >= 128) != inside)
                    || (y && (mask[i-w] >= 128) != inside)
                    || (y+1 < h && (mask[i+w] >= 128) != inside);
                const unsigned a = mode == 1 ? 0 : v * (mode == 3 ? 170 : 104) / 255;
                row[x] = mode == 2 ? 0xff000000u | unsigned(v) * 0x010101u
                       : edge ? 0xf0f0f0f0u : (a << 24) | (a << 16) | (a / 5 << 8) | (a / 4);
            }
        }
        surface->mark_dirty();
        return {input, surface, mode};
    }
    static void work(std::shared_ptr<Mail> box) {
        for (;;) {
            Input input;
            int style;
            {
                std::lock_guard<std::mutex> guard(box->mutex);
                if (!box->pending) {
                    box->running = false;
                    return;
                }
                input = std::move(box->pending);
                style = box->mode;
            }
            Result result;
            try { result = build(input, style); } catch (...) {}
            std::lock_guard<std::mutex> guard(box->mutex);
            if (!box->pending) {
                result.input = input;
                box->ready = std::move(result);
            }
        }
    }
public:
    void hide() {
        requested.reset();
        visible = {};
        std::lock_guard<std::mutex> guard(mail->mutex);
        mail->pending.reset();
        mail->ready = {};
    }
    bool ready() const { return bool(visible.surface); }
    bool poll() {
        Result done;
        {
            std::lock_guard<std::mutex> guard(mail->mutex);
            if (!mail->ready.input) return false;
            done = std::move(mail->ready);
        }
        if (done.input != requested || !requested) return false;
        if (!done.surface) {
            visible = {};
            return true;
        }
        recent.push_front(done);
        size_t bytes = 0;
        for (auto it = recent.begin(); it != recent.end(); ++it) {
            bytes += size_t(it->surface->get_stride()) * it->surface->get_height();
            if (bytes > 32 * 1024 * 1024 || it - recent.begin() >= 12) {
                recent.erase(it, recent.end());
                break;
            }
        }
        visible = std::move(done);
        return true;
    }
    bool request(Input input, int style) {
        if (!input || (requested && mode == style && requested->same(*input))) return false;
        // Keep the previous frame for the same row during a slider drag.
        // Row changes and photo switches explicitly call hide() first.
        if (!requested || requested->image != input->image || requested->geometry != input->geometry
                || requested->generation != input->generation || style != mode) hide();
        mode = style;
        requested = input;
        for (const auto& frame : recent) {
            if (frame.mode == style && frame.input->same(*input)) {
                visible = frame;
                return true;
            }
        }
        std::lock_guard<std::mutex> guard(mail->mutex);
        mail->pending = input;
        mail->mode = mode;
        if (!mail->running) {
            mail->running = true;
            std::thread(work, mail).detach();
        }
        return true;
    }
    void paint(const Cairo::RefPtr<Cairo::Context>& cr, double x, double y,
               double w, double h, double cx, double cy, double scale) const {
        if (!visible.surface || scale <= 0) return;
        cr->save();
        cr->rectangle(x, y, w, h);
        cr->clip();
        cr->translate(x - cx * scale, y - cy * scale);
        cr->scale(scale * visible.input->skip, scale * visible.input->skip);
        cr->set_source(visible.surface, 0, 0);
        cr->paint();
        cr->restore();
    }
};
