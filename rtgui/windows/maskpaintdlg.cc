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
#include "maskpaintdlg.h"

#include <algorithm>
#include <cmath>

#include "multilangmgr.h"
#include "../partnerthumb.h"
#include "../maskoverlay.h"
#include "../cachemanager.h"
#include "../cacheimagedata.h"
#include "../thumbnail.h"

#ifdef RT_AI_MASKING
#include "rtengine/partnermaskstore.h"
#endif
#include "rtengine/array2D.h"

namespace
{

// The mask is drawn at this size at most: painting wants to be responsive
// more than it wants to be pixel-exact, and the strokes are stored as
// geometry, so what is replayed at full resolution is not what is shown here.
constexpr int MAX_CANVAS = 1100;

// Past this the picture is only being magnified, but a big brush circle on a
// blurry edge is still easier to place than a small one on a sharp edge.
constexpr double MAX_ZOOM = 8.0;

} // namespace

// ---------------------------------------------------------------------------
// MaskPaintCanvas — the picture with the mask over it, and a brush.
// ---------------------------------------------------------------------------

class MaskPaintCanvas final : public Gtk::DrawingArea
{
public:
    std::function<void()> onStrokes;   // a stroke was added, undone or cleared

    MaskPaintCanvas(const Glib::RefPtr<Gdk::Pixbuf>& picture,
                    const MaskPaintDlg::AutoMask& automatic,
                    const rtengine::MaskPaint& initial,
                    const MaskPaintDlg::Window& window) :
        picture_(picture),
        window_(window)
    {
        set_size_request(520, 380);
        set_hexpand(true);
        set_vexpand(true);
        add_events(Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK | Gdk::POINTER_MOTION_MASK
                   | Gdk::SCROLL_MASK | Gdk::SMOOTH_SCROLL_MASK | Gdk::LEAVE_NOTIFY_MASK);

        width_ = picture_ ? picture_->get_width() : 0;
        height_ = picture_ ? picture_->get_height() : 0;

        if (width_ <= 0 || height_ <= 0) {
            return;
        }

        // A brush the user sizes against what is on screen has to be recorded
        // as a fraction of the whole frame, which is larger when the picture
        // is cropped.
        const double spanX = std::max(1e-6, window_.x1 - window_.x0);
        const double spanY = std::max(1e-6, window_.y1 - window_.y0);
        const int frameW = automatic.valid() ? automatic.width : width_;
        const int frameH = automatic.valid() ? automatic.height : height_;
        radiusToFrame_ = std::min(spanX * frameW, spanY * frameH)
                         / std::max(1, std::min(frameW, frameH));

        // The automatic mask is resampled through that window onto the shown
        // picture, so every buffer here shares one coordinate system: the
        // picture's own.
        automatic_(width_, height_);

        for (int y = 0; y < height_; ++y) {
            for (int x = 0; x < width_; ++x) {
                float value = 0.f;

                if (automatic.valid()) {
                    const double fx = window_.x0 + (x + 0.5) / width_ * spanX;
                    const double fy = window_.y0 + (y + 0.5) / height_ * spanY;
                    const int sx = std::min(automatic.width - 1,
                                            std::max(0, static_cast<int>(fx * automatic.width)));
                    const int sy = std::min(automatic.height - 1,
                                            std::max(0, static_cast<int>(fy * automatic.height)));
                    value = automatic.values[static_cast<size_t>(sy) * automatic.width + sx];
                }

                automatic_[y][x] = value;
            }
        }

        paint_ = toDisplay(initial);

        baked_(width_, height_);
        shown_(width_, height_);
        overlay_.reset(width_, height_);
        rebake();
    }

    // Strokes leave in the frame's coordinates, whatever the window shows.
    rtengine::MaskPaint paint() const
    {
        return toFrame(paint_);
    }

    void setBrush(double radius, double hardness, double strength, bool add, bool lasso)
    {
        radius_ = radius;
        hardness_ = hardness;
        strength_ = strength;
        add_ = add;
        lasso_ = lasso;
        queue_draw();
    }

    void setShowMask(bool show)
    {
        showMask_ = show;
        queue_draw();
    }

    size_t strokeCount() const { return paint_.strokes.size(); }
    bool canRedo() const { return !redo_.empty(); }

    bool cancelStroke()
    {
        if (!drawing_) {
            return false;
        }
        drawing_ = false;
        live_.points.clear();
        lassoDirty_ = false;
        refreshShown();
        queue_draw();
        return true;
    }

    void redo()
    {
        if (drawing_ || redo_.empty()) {
            return;
        }
        live_ = std::move(redo_.back());
        redo_.pop_back();
        drawing_ = true;
        refreshShown();
        commitStroke();
        drawing_ = false;
        queue_draw();
        if (onStrokes) {
            onStrokes();
        }
    }

    bool canUndo() const
    {
        return !paint_.strokes.empty();
    }

    void undo()
    {
        if (paint_.strokes.empty()) {
            return;
        }

        if (cancelStroke()) {
            return;
        }
        redo_.push_back(std::move(paint_.strokes.back()));
        paint_.strokes.pop_back();
        if (patches_.empty()) {
            rebake();
        } else {
            const auto& patch = patches_.back();
            size_t pos = 0;
            for (int y = patch.y0; y < patch.y1; ++y) {
                for (int x = patch.x0; x < patch.x1; ++x) {
                    shown_[y][x] = baked_[y][x] = patch.before[pos++];
                }
            }
            overlay_.invalidate(patch.x0, patch.y0, patch.x1, patch.y1);
            patchPixels_ -= patch.before.size();
            patches_.pop_back();
        }
        queue_draw();

        if (onStrokes) {
            onStrokes();
        }
    }

    void clearAll()
    {
        if (paint_.strokes.empty()) {
            return;
        }

        cancelStroke();
        patches_.clear();
        patchPixels_ = 0;
        redo_.clear();
        paint_.strokes.clear();
        rebake();
        queue_draw();

        if (onStrokes) {
            onStrokes();
        }
    }

private:
    Glib::RefPtr<Gdk::Pixbuf> picture_;
    Cairo::RefPtr<Cairo::Pattern> picturePattern_;
    Cairo::RefPtr<Cairo::ImageSurface> wash_;
    steep::MaskOverlay overlay_;
    MaskPaintDlg::Window window_;
    double radiusToFrame_ = 1.0;   // display-relative radius -> frame-relative
    rtengine::MaskPaint paint_;    // held in the shown picture's coordinates
    array2D<float> automatic_;   // the mask as it arrived
    array2D<float> baked_;       // plus every finished stroke
    array2D<float> shown_;       // plus the one being drawn
    int width_ = 0;
    int height_ = 0;

    double radius_ = 0.08;
    bool lasso_ = false;
    double hardness_ = 0.25;
    double strength_ = 1.0;
    bool add_ = true;
    bool showMask_ = true;

    bool drawing_ = false;
    rtengine::MaskStroke live_;
    rtengine::MaskPaint segment_;
    std::vector<rtengine::MaskStroke> redo_;
    struct Patch {
        int x0, y0, x1, y1;
        std::vector<float> before;
    };
    std::vector<Patch> patches_;
    size_t patchPixels_ = 0;
    bool lassoDirty_ = false;

    // Commit exactly the live mask. Keep a bounded suffix of undo patches.
    // Older strokes are still undoable by deterministic full replay.
    void commitStroke()
    {
        Patch p{width_, height_, 0, 0, {}};
        const int pad = 3 + int(std::ceil(live_.radius * std::min(width_, height_)));
        for (const auto& q : live_.points) {
            const int x = int(q.x * width_), y = int(q.y * height_);
            p.x0 = std::max(0, std::min(p.x0, x-pad));
            p.y0 = std::max(0, std::min(p.y0, y-pad));
            p.x1 = std::min(width_, std::max(p.x1, x+pad+1));
            p.y1 = std::min(height_, std::max(p.y1, y+pad+1));
        }
        // A restored stroke can be entirely outside the current crop.
        p.x1 = std::max(p.x0, p.x1);
        p.y1 = std::max(p.y0, p.y1);
        const size_t pixels = size_t(p.x1-p.x0) * (p.y1-p.y0);
        constexpr size_t budget = 16 * 1024 * 1024 / sizeof(float);
        while (!patches_.empty() && (patchPixels_+pixels > budget || patches_.size() >= 64)) {
            patchPixels_ -= patches_.front().before.size();
            patches_.erase(patches_.begin());
        }
        if (pixels <= budget) {
            p.before.reserve(pixels);
        }
        for (int y = p.y0; y < p.y1; ++y) {
            for (int x = p.x0; x < p.x1; ++x) {
                if (pixels <= budget) {
                    p.before.push_back(baked_[y][x]);
                }
                baked_[y][x] = shown_[y][x];
            }
        }
        if (pixels <= budget) {
            patchPixels_ += pixels;
            patches_.push_back(std::move(p));
        }
        paint_.strokes.push_back(std::move(live_));
    }

    void damage(double x, double y, double x2, double y2)
    {
        const double radius = std::max(radius_, live_.radius);
        const int pad = 6 + int(std::ceil(radius * std::min(width_, height_) * sc_));
        queue_draw_area(int(std::floor(std::min(x,x2))) - pad, int(std::floor(std::min(y,y2))) - pad,
                        int(std::ceil(std::abs(x-x2))) + 2*pad, int(std::ceil(std::abs(y-y2))) + 2*pad);
    }
    double pointerX_ = -1.0;
    double pointerY_ = -1.0;
    bool pointerIn_ = false;

    // picture -> widget, from the last draw
    double sc_ = 1.0;
    double ox_ = 0.0;
    double oy_ = 0.0;

    // 1 is the whole picture in the window; the pan is an offset away from
    // centred, in widget pixels.
    double zoom_ = 1.0;
    double panX_ = 0.0;
    double panY_ = 0.0;
    bool panning_ = false;
    bool spacePan_ = false;
    bool hideOverlay_ = false;
    unsigned panButton_ = 0;
    double panLastX_ = 0.0;
    double panLastY_ = 0.0;

    // The two conversions, and the only places the window is applied to
    // strokes: everything between them is in the shown picture's coordinates.
    rtengine::MaskPaint toDisplay(const rtengine::MaskPaint& frame) const
    {
        if (window_.whole() && radiusToFrame_ == 1.0) {
            return frame;
        }

        const double spanX = std::max(1e-6, window_.x1 - window_.x0);
        const double spanY = std::max(1e-6, window_.y1 - window_.y0);
        rtengine::MaskPaint out = frame;

        for (auto& stroke : out.strokes) {
            stroke.radius /= std::max(1e-6, radiusToFrame_);

            for (auto& point : stroke.points) {
                point.x = (point.x - window_.x0) / spanX;
                point.y = (point.y - window_.y0) / spanY;
            }
        }

        return out;
    }

    rtengine::MaskPaint toFrame(const rtengine::MaskPaint& display) const
    {
        if (window_.whole() && radiusToFrame_ == 1.0) {
            return display;
        }

        const double spanX = std::max(1e-6, window_.x1 - window_.x0);
        const double spanY = std::max(1e-6, window_.y1 - window_.y0);
        rtengine::MaskPaint out = display;

        for (auto& stroke : out.strokes) {
            stroke.radius *= radiusToFrame_;

            for (auto& point : stroke.points) {
                point.x = window_.x0 + point.x * spanX;
                point.y = window_.y0 + point.y * spanY;
            }
        }

        return out;
    }

    void rebake()
    {
        if (width_ <= 0) {
            return;
        }

        for (int y = 0; y < height_; ++y) {
            for (int x = 0; x < width_; ++x) {
                baked_[y][x] = automatic_[y][x];
            }
        }

        paint_.apply(baked_, width_, height_, true);
        refreshShown();
    }

    void refreshShown()
    {
        overlay_.invalidate(0, 0, width_, height_);
        for (int y = 0; y < height_; ++y) {
            for (int x = 0; x < width_; ++x) {
                shown_[y][x] = baked_[y][x];
            }
        }

        if (drawing_ && !live_.points.empty()) {
            rtengine::MaskPaint one;
            one.strokes.push_back(live_);
            one.apply(shown_, width_, height_, true);
        }
    }

    // widget -> normalised picture coordinates
    bool toPicture(double x, double y, double& nx, double& ny) const
    {
        if (sc_ <= 0.0 || width_ <= 0) {
            return false;
        }

        nx = (x - ox_) / sc_ / width_;
        ny = (y - oy_) / sc_ / height_;
        return true;
    }

    void beginStroke(double x, double y, bool add)
    {
        double nx, ny;

        if (!toPicture(x, y, nx, ny)) {
            return;
        }

        drawing_ = true;
        live_ = rtengine::MaskStroke();
        live_.kind = lasso_ ? rtengine::MaskStroke::Kind::LASSO : rtengine::MaskStroke::Kind::BRUSH;
        live_.add = add;
        // A lasso's radius is its soft rim: a quarter of the brush size reads
        // as a hand-drawn edge without turning the outline into a blur.
        live_.radius = lasso_ ? radius_ * 0.25 : radius_;
        live_.hardness = hardness_;
        live_.strength = strength_;
        live_.points.push_back({nx, ny});
        if (live_.kind == rtengine::MaskStroke::Kind::BRUSH) {
            // Between strokes shown_ already equals baked_. A single dab
            // only touches its brush footprint.
            stampBrush();
            damage(x, y, x, y);
        } else {
            queue_draw();
        }
    }

    void stampBrush()
    {
        if (segment_.empty()) {
            segment_.strokes.emplace_back();
        }
        auto& part = segment_.strokes.front();
        part.add = live_.add;
        part.radius = live_.radius;
        part.hardness = live_.hardness;
        part.strength = live_.strength;
        const auto end = live_.points.end();
        part.points.assign(live_.points.size() == 1 ? live_.points.begin() : end - 2, end);
        segment_.apply(shown_, width_, height_, false);
        const auto& a = part.points.front();
        const auto& b = part.points.back();
        const int pad = 3 + int(std::ceil(part.radius * std::min(width_, height_)));
        overlay_.invalidate(int(std::min(a.x, b.x) * width_) - pad,
                            int(std::min(a.y, b.y) * height_) - pad,
                            int(std::max(a.x, b.x) * width_) + pad + 1,
                            int(std::max(a.y, b.y) * height_) + pad + 1);
    }

    void extendStroke(double x, double y, bool finalPoint = false)
    {
        double nx, ny;

        if (!drawing_ || !toPicture(x, y, nx, ny)) {
            return;
        }

        // Skip points the brush has barely moved past: a stroke is stored in
        // the pp3, and a thousand points a pixel apart help nobody.
        const auto& last = live_.points.back();
        const double step = std::hypot((nx - last.x) * width_, (ny - last.y) * height_);
        const double least = lasso_ ? 2.0 : std::max(1.0, radius_ * std::min(width_, height_) * 0.15);

        if (step == 0.0 || (!finalPoint && step < least)) {
            return;
        }

        live_.points.push_back({nx, ny});

        if (live_.kind == rtengine::MaskStroke::Kind::BRUSH) {
            // shown_ already holds the stroke up to the previous point. A
            // brush takes, per pixel, the nearest segment through a falloff
            // that only drops with distance, then max (add) / min (cut): so
            // stamping just the new segment is exactly the whole replay. The
            // full replay copied the mask and re-ran every segment over the
            // stroke's whole box on each motion event -- quadratic in a long
            // stroke, on the GUI thread. A lasso is one polygon and redoes all.
            stampBrush();
            const auto& a = segment_.strokes.front().points.front();
            damage(ox_ + a.x*width_*sc_, oy_ + a.y*height_*sc_, x, y);
        } else {
            // Coalesce polygon rasterization, never the input points.
            lassoDirty_ = true;
            queue_draw();
        }
    }

    void endStroke()
    {
        if (!drawing_) {
            return;
        }

        if (lassoDirty_) {
            refreshShown();
            lassoDirty_ = false;
        }
        drawing_ = false;

        // A lasso needs an area to enclose; two points are a slip, not a selection.
        const bool keep = live_.kind == rtengine::MaskStroke::Kind::LASSO ? live_.points.size() >= 3
                          : !live_.points.empty();

        if (keep) {
            redo_.clear();
            commitStroke();
        } else {
            refreshShown();
        }

        live_.points.clear();
        queue_draw();

        if (onStrokes) {
            onStrokes();
        }
    }

    bool on_button_press_event(GdkEventButton* e) override
    {
        // Both buttons that paint are spoken for, so the middle one moves the
        // picture -- the only way to reach a corner once zoomed in.
        if (!drawing_ && (e->button == 2 || (spacePan_ && e->button == 1))) {
            panButton_ = e->button;
            panning_ = true;
            panLastX_ = e->x;
            panLastY_ = e->y;
            return true;
        }

        if (e->button != 1 && e->button != 3) {
            return false;
        }

        // The right button paints the other way round, which saves crossing
        // the dialog to flip the mode for every correction.
        if (!drawing_) {
            beginStroke(e->x, e->y, e->button == 1 ? add_ : !add_);
        }
        return true;
    }

    bool on_motion_notify_event(GdkEventMotion* e) override
    {
        if (!lasso_ && !panning_) {
            damage(pointerX_, pointerY_, e->x, e->y);
        }
        pointerX_ = e->x;
        pointerY_ = e->y;
        pointerIn_ = true;

        if (panning_) {
            panX_ += e->x - panLastX_;
            panY_ += e->y - panLastY_;
            panLastX_ = e->x;
            panLastY_ = e->y;
            queue_draw();
            return true;
        }

        if (drawing_) {
            extendStroke(e->x, e->y);
        }

        return true;
    }

    bool on_button_release_event(GdkEventButton* e) override
    {
        if (panning_ && e->button == panButton_) {
            panning_ = false;
            return true;
        }

        if (e->button == 1 || e->button == 3) {
            extendStroke(e->x, e->y, true);
            endStroke();
            return true;
        }

        return false;
    }

    bool on_leave_notify_event(GdkEventCrossing*) override
    {
        pointerIn_ = false;
        queue_draw();
        return false;
    }

    bool on_scroll_event(GdkEventScroll* e) override
    {
        double steps = 0.0;

        if (e->direction == GDK_SCROLL_UP) {
            steps = 1.0;
        } else if (e->direction == GDK_SCROLL_DOWN) {
            steps = -1.0;
        } else if (e->direction == GDK_SCROLL_SMOOTH) {
            steps = -e->delta_y;
        }

        if (steps == 0.0) {
            return false;
        }

        // Scrolling moves the view, Ctrl-scrolling changes the tool. Correcting
        // a mask by hand means getting close to an edge far more often than it
        // means resizing the brush, so the plain gesture is the zoom.
        if (e->state & GDK_CONTROL_MASK) {
            if (onBrushResize) {
                onBrushResize(std::pow(1.12, steps));
            }

            return true;
        }

        zoomAt(e->x, e->y, std::pow(1.15, steps));
        return true;
    }

    // Holds the picture point under the pointer still, so the view opens out
    // around what is being looked at rather than around the middle of the frame.
    void zoomAt(double px, double py, double factor)
    {
        const double w = get_allocated_width();
        const double h = get_allocated_height();

        if (sc_ <= 0.0 || width_ <= 0 || w <= 0.0 || h <= 0.0) {
            return;
        }

        const double before = zoom_;
        zoom_ = std::min(MAX_ZOOM, std::max(1.0, zoom_ * factor));

        if (zoom_ == before) {
            return;
        }

        const double imgX = (px - ox_) / sc_;
        const double imgY = (py - oy_) / sc_;
        const double scaled = std::min(w / width_, h / height_) * zoom_;

        panX_ = px - imgX * scaled - (w - width_ * scaled) / 2.0;
        panY_ = py - imgY * scaled - (h - height_ * scaled) / 2.0;
        queue_draw();
    }

public:
    bool shortcut(guint key, bool pressed)
    {
        if (key == GDK_KEY_space) {
            spacePan_ = pressed;
            return true;
        }
        if (key == GDK_KEY_h) {
            hideOverlay_ = pressed;
            queue_draw();
            return true;
        }
        if (pressed && (key == GDK_KEY_bracketleft || key == GDK_KEY_bracketright)) {
            onBrushResize(key == GDK_KEY_bracketleft ? 1. / 1.12 : 1.12);
            return true;
        }
        if (pressed && (key == GDK_KEY_f || key == GDK_KEY_0) && !drawing_) {
            zoom_ = 1.;
            panX_ = panY_ = 0.;
            queue_draw();
            return true;
        }
        return false;
    }

    void releaseShortcuts()
    {
        spacePan_ = hideOverlay_ = panning_ = false;
        queue_draw();
    }

    std::function<void(double)> onBrushResize;   // scroll wheel over the canvas

private:
    bool on_draw(const Cairo::RefPtr<Cairo::Context>& cr) override
    {
        const int w = get_allocated_width();
        const int h = get_allocated_height();

        Gdk::Cairo::set_source_rgba(cr, themeColor(*this, "steep_surface_0", Gdk::RGBA("#0f0f12")));
        cr->rectangle(0, 0, w, h);
        cr->fill();

        if (!picture_ || width_ <= 0) {
            return true;
        }

        sc_ = std::min(static_cast<double>(w) / width_, static_cast<double>(h) / height_) * zoom_;

        // Zoomed in, the picture has to keep covering the window; at the fitted
        // size it sits in the middle. Either way it cannot be pushed off an edge.
        const double drawnW = width_ * sc_;
        const double drawnH = height_ * sc_;
        const double slackX = std::max(0.0, (drawnW - w) / 2.0);
        const double slackY = std::max(0.0, (drawnH - h) / 2.0);
        panX_ = std::min(slackX, std::max(-slackX, panX_));
        panY_ = std::min(slackY, std::max(-slackY, panY_));

        ox_ = (w - drawnW) / 2.0 + panX_;
        oy_ = (h - drawnH) / 2.0 + panY_;

        if (lassoDirty_) {
            refreshShown();
            lassoDirty_ = false;
        }
        double left, top, right, bottom;
        cr->get_clip_extents(left, top, right, bottom);
        // Only the part of the picture the window can actually show needs an
        // overlay built for it. Without this, panning around at 8x would rebuild
        // and rescan every pixel of the frame for each mouse move.
        const int vx0 = std::max(0, static_cast<int>(std::floor((left-ox_) / sc_)) - 1);
        const int vy0 = std::max(0, static_cast<int>(std::floor((top-oy_) / sc_)) - 1);
        const int vx1 = std::min(width_, static_cast<int>(std::ceil((right - ox_) / sc_)) + 1);
        const int vy1 = std::min(height_, static_cast<int>(std::ceil((bottom - oy_) / sc_)) + 1);

        if (vx1 <= vx0 || vy1 <= vy0) {
            return true;
        }

        cr->save();
        cr->translate(ox_, oy_);
        cr->scale(sc_, sc_);
        // Keep Cairo's converted photo too. Re-converting an entire pixbuf
        // on every pointer move defeats the small damage rectangle.
        if (!picturePattern_) {
            Gdk::Cairo::set_source_pixbuf(cr, picture_, 0, 0);
            picturePattern_ = cr->get_source();
        } else {
            cr->set_source(picturePattern_);
        }
        cr->paint();

        if (showMask_ && !hideOverlay_) {
            if (!wash_) {
                wash_ = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, width_, height_);
            }
            wash_->flush();
            const int changed = overlay_.update(
                shown_, reinterpret_cast<std::uint32_t*>(wash_->get_data()), wash_->get_stride() / 4,
                vx0, vy0, vx1, vy1, [&](int x, int y, bool vertical, bool horizontal) {
                    if (vertical) {
                        cr->move_to(x, y);
                        cr->line_to(x, y + 1);
                    }
                    if (horizontal) {
                        cr->move_to(x, y);
                        cr->line_to(x + 1, y);
                    }
                });
            if (changed) {
                wash_->mark_dirty();
            }
            cr->set_source(wash_, 0, 0);
            cr->paint();
            cr->set_line_width(1.0 / std::max(sc_, 0.01));
            cr->set_source_rgba(1.0, 0.96, 0.65, 0.7);
            cr->stroke();
        }
        cr->restore();

        // The lasso being drawn: its outline back to the start, so the user
        // sees what will close.
        if (drawing_ && live_.kind == rtengine::MaskStroke::Kind::LASSO && live_.points.size() >= 2) {
            cr->save();
            cr->translate(ox_, oy_);
            cr->scale(sc_, sc_);
            cr->set_line_width(1.5 / std::max(sc_, 0.01));
            cr->move_to(live_.points.front().x * width_, live_.points.front().y * height_);

            for (size_t i = 1; i < live_.points.size(); ++i) {
                cr->line_to(live_.points[i].x * width_, live_.points[i].y * height_);
            }

            cr->set_source_rgba(1.0, 1.0, 1.0, 0.9);
            cr->stroke_preserve();
            cr->line_to(live_.points.front().x * width_, live_.points.front().y * height_);
            cr->set_source_rgba(1.0, 1.0, 1.0, 0.35);
            cr->set_dash(std::vector<double>{6.0 / std::max(sc_, 0.01), 4.0 / std::max(sc_, 0.01)}, 0);
            cr->stroke();
            cr->restore();
        }

        // Brush outline, so the size means something before the first stroke.
        if (pointerIn_ && sc_ > 0.0 && !lasso_) {
            const double r = radius_ * std::min(width_, height_) * sc_;
            cr->arc(pointerX_, pointerY_, std::max(2.0, r), 0.0, 2.0 * G_PI);
            cr->set_source_rgba(0.0, 0.0, 0.0, 0.7);
            cr->set_line_width(3.0);
            cr->stroke_preserve();

            // Include / exclude read as the theme's success and danger hues.
            Gdk::Cairo::set_source_rgba(cr, (drawing_ ? live_.add : add_)
                                        ? themeColor(*this, "steep_success", Gdk::RGBA("#66ff80"))
                                        : themeColor(*this, "steep_danger", Gdk::RGBA("#ff8066")));

            cr->set_line_width(1.0);
            cr->stroke();
        }

        return true;
    }
};

// ---------------------------------------------------------------------------
// MaskPaintDlg
// ---------------------------------------------------------------------------

MaskPaintDlg::MaskPaintDlg(Gtk::Window* parent,
                           const Glib::ustring& title,
                           const Glib::RefPtr<Gdk::Pixbuf>& picture,
                           const AutoMask& automatic,
                           const rtengine::MaskPaint& initial,
                           const Window& window) :
    Gtk::Dialog(title, true)
{
    if (parent) {
        set_transient_for(*parent);
    }

    set_default_size(1000, 760);

    Glib::RefPtr<Gdk::Pixbuf> shown = picture;

    if (shown && std::max(shown->get_width(), shown->get_height()) > MAX_CANVAS) {
        const double k = static_cast<double>(MAX_CANVAS) / std::max(shown->get_width(), shown->get_height());
        shown = shown->scale_simple(std::max(1, static_cast<int>(shown->get_width() * k)),
                                    std::max(1, static_cast<int>(shown->get_height() * k)),
                                    Gdk::INTERP_BILINEAR);
    }

    Gtk::Box* content = get_content_area();

    canvas_ = Gtk::manage(new MaskPaintCanvas(shown, automatic, initial, window));
    const bool emptySelection = !automatic.valid()
                                || std::none_of(automatic.values.begin(), automatic.values.end(),
                                                [](float v) { return v > 0.5f; });

    canvas_->onBrushResize = [this](double factor) {
        // setValue is silent, so the brush is told directly.
        sizeScale_->setValue(std::min(std::max(sizeScale_->getValue() * factor, 0.5), 50.0));
        onBrushChanged();
    };
    content->pack_start(*canvas_, Gtk::PACK_EXPAND_WIDGET);

    Gtk::Label* hint = Gtk::manage(new Gtk::Label(
        emptySelection ? M("MASKPAINT_EMPTY") : M("MASKPAINT_HINT"), Gtk::ALIGN_START));
    hint->set_xalign(0.f);
    hint->get_style_context()->add_class("dim-label");
    content->pack_start(*hint, Gtk::PACK_SHRINK);

    // The tool panel's setting pill (name and value inside the track).
    auto makeCell = [this](const Glib::ustring& label, Adjuster*& outAdj,
                           double lo, double hi, double step, double def) {
        outAdj = Gtk::manage(new Adjuster(label, lo, hi, step, def));
        outAdj->setAdjusterListener(this);
        outAdj->set_hexpand(true);
        outAdj->set_valign(Gtk::ALIGN_CENTER);
        return outAdj;
    };

    Gtk::Box* brushRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 12));
    brushRow->pack_start(*makeCell(M("MASKPAINT_SIZE"), sizeScale_, 0.5, 50.0, 0.5, 8.0), Gtk::PACK_EXPAND_WIDGET);
    brushRow->pack_start(*makeCell(M("MASKPAINT_HARDNESS"), hardnessScale_, 0.0, 100.0, 0.5, 25.0), Gtk::PACK_EXPAND_WIDGET);
    brushRow->pack_start(*makeCell(M("MASKPAINT_STRENGTH"), strengthScale_, 5.0, 100.0, 0.5, 100.0), Gtk::PACK_EXPAND_WIDGET);
    content->pack_start(*brushRow, Gtk::PACK_SHRINK);

    Gtk::Box* modeRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    includeBtn_ = Gtk::manage(new Gtk::RadioButton(M("MASKPAINT_INCLUDE")));
    excludeBtn_ = Gtk::manage(new Gtk::RadioButton(M("MASKPAINT_EXCLUDE")));
    excludeBtn_->join_group(*includeBtn_);
    includeBtn_->set_mode(false);
    excludeBtn_->set_mode(false);
    includeBtn_->set_active(true);
    Gtk::Box* modeSeg = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
    modeSeg->pack_start(*includeBtn_, Gtk::PACK_SHRINK);
    modeSeg->pack_start(*excludeBtn_, Gtk::PACK_SHRINK);
    makeSegmented(*modeSeg);
    modeRow->pack_start(*modeSeg, Gtk::PACK_SHRINK);

    lassoBtn_ = Gtk::manage(new Gtk::CheckButton(M("MASKPAINT_LASSO")));
    lassoBtn_->set_tooltip_text(M("MASKPAINT_LASSO_TOOLTIP"));
    modeRow->pack_start(*lassoBtn_, Gtk::PACK_SHRINK);

    showMask_ = Gtk::manage(new Gtk::CheckButton(M("MASKPAINT_SHOWMASK")));
    showMask_->set_active(true);
    modeRow->pack_start(*showMask_, Gtk::PACK_SHRINK);

    countLabel_ = Gtk::manage(new Gtk::Label(""));
    countLabel_->get_style_context()->add_class("dim-label");
    modeRow->pack_start(*countLabel_, Gtk::PACK_EXPAND_WIDGET);

    undoBtn_ = Gtk::manage(new Gtk::Button(M("MASKPAINT_UNDO")));
    clearBtn_ = Gtk::manage(new Gtk::Button(M("MASKPAINT_CLEAR")));
    modeRow->pack_end(*clearBtn_, Gtk::PACK_SHRINK);
    auto redo = Gtk::manage(new Gtk::Button(M("MASKPAINT_REDO")));
    modeRow->pack_end(*redo, Gtk::PACK_SHRINK);
    modeRow->pack_end(*undoBtn_, Gtk::PACK_SHRINK);
    redo->set_sensitive(false);
    redo->signal_clicked().connect([this]() { canvas_->redo(); });
    canvas_->onStrokes = [this, redo]() {
        redo->set_sensitive(canvas_->canRedo());
        onStrokesChanged();
    };
    signal_focus_out_event().connect([this](GdkEventFocus*) {
        canvas_->releaseShortcuts();
        return false;
    }, false);
    signal_key_release_event().connect([this](GdkEventKey* event) {
        const bool handled = canvas_->shortcut(gdk_keyval_to_lower(event->keyval), false);
        return handled && !dynamic_cast<Gtk::Entry*>(get_focus());
    }, false);
    signal_key_press_event().connect([this](GdkEventKey* event) {
        if (dynamic_cast<Gtk::Entry*>(get_focus()) || dynamic_cast<Gtk::TextView*>(get_focus())) {
            return false;
        }
        if (!(event->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK))
                && canvas_->shortcut(gdk_keyval_to_lower(event->keyval), true)) {
            return true;
        }
        if (event->keyval == GDK_KEY_Escape) {
            return canvas_->cancelStroke();
        }
        if (!(event->state & GDK_CONTROL_MASK)) {
            return false;
        }
        const auto key = gdk_keyval_to_lower(event->keyval);
        if (key == GDK_KEY_y || (key == GDK_KEY_z && (event->state & GDK_SHIFT_MASK))) {
            canvas_->redo();
            return true;
        }
        if (key == GDK_KEY_z) {
            undo();
            return true;
        }
        return false;
    }, false);
    content->pack_start(*modeRow, Gtk::PACK_SHRINK);

    includeBtn_->signal_toggled().connect(sigc::mem_fun(*this, &MaskPaintDlg::onBrushChanged));
    lassoBtn_->signal_toggled().connect(sigc::mem_fun(*this, &MaskPaintDlg::onBrushChanged));
    showMask_->signal_toggled().connect([this]() { canvas_->setShowMask(showMask_->get_active()); });
    undoBtn_->signal_clicked().connect(sigc::mem_fun(*this, &MaskPaintDlg::undo));
    clearBtn_->signal_clicked().connect(sigc::mem_fun(*this, &MaskPaintDlg::clearAll));

    applyDialogTemplate(*this, M("GENERAL_OK"));

    onBrushChanged();
    updateCounts();
    show_all_children();
}

MaskPaintDlg::~MaskPaintDlg() = default;

rtengine::MaskPaint MaskPaintDlg::getResult() const
{
    return canvas_->paint();
}

void MaskPaintDlg::adjusterChanged(Adjuster* /*a*/, double /*newval*/)
{
    onBrushChanged();
}

void MaskPaintDlg::onBrushChanged()
{
    // Size is a percentage of the frame's short side, which is what the
    // stroke stores, so a brush keeps its size across resolutions.
    canvas_->setBrush(sizeScale_->getValue() / 100.0,
                      hardnessScale_->getValue() / 100.0,
                      strengthScale_->getValue() / 100.0,
                      includeBtn_->get_active(),
                      lassoBtn_->get_active());
}

void MaskPaintDlg::onStrokesChanged()
{
    updateCounts();
}

void MaskPaintDlg::undo()
{
    canvas_->undo();
}

void MaskPaintDlg::clearAll()
{
    canvas_->clearAll();
}

void MaskPaintDlg::updateCounts()
{
    const size_t n = canvas_->strokeCount();
    countLabel_->set_text(n == 0 ? M("MASKPAINT_NOSTROKES")
                                 : Glib::ustring::compose(M("MASKPAINT_STROKES"), n));
    undoBtn_->set_sensitive(n > 0);
    clearBtn_->set_sensitive(n > 0);
}

namespace maskpaint
{

// Where the edit's crop sits inside the coarse-rotated full frame, which is
// the frame the mask covers. Coarse 90/270 turns swap the cached dimensions,
// which are stored EXIF-upright.
MaskPaintDlg::Window cropWindow(const Glib::ustring& path)
{
    MaskPaintDlg::Window window;

    Thumbnail* thumb = CacheManager::getInstance()->getEntry(path);

    if (!thumb) {
        return window;
    }

    const rtengine::procparams::ProcParams params = thumb->getProcParamsCopy();
    const CacheImageData* cfs = thumb->getCacheImageData();

    if (cfs && params.crop.enabled && params.crop.w > 0 && params.crop.h > 0) {
        const int coarse = params.coarse.rotate;
        const bool swap = coarse == 90 || coarse == 270;
        const double fw = swap ? cfs->height : cfs->width;
        const double fh = swap ? cfs->width : cfs->height;

        if (fw > 0.0 && fh > 0.0) {
            window.x0 = std::min(1.0, std::max(0.0, params.crop.x / fw));
            window.y0 = std::min(1.0, std::max(0.0, params.crop.y / fh));
            window.x1 = std::min(1.0, std::max(window.x0, (params.crop.x + params.crop.w) / fw));
            window.y1 = std::min(1.0, std::max(window.y0, (params.crop.y + params.crop.h) / fh));
        }
    }

    thumb->decreaseRef();
    return window;
}

bool refine(Gtk::Window* parent, const Glib::ustring& imagePath,
            const MaskPaintDlg::AutoMask& automatic, rtengine::MaskPaint& paint,
            bool editFraming)
{
    if (imagePath.empty()) {
        return false;
    }

    MaskPaintDlg::Window window;
    Glib::RefPtr<Gdk::Pixbuf> picture;

    if (editFraming) {
        // The photo as the edit shows it -- turned and cropped -- because a
        // mask painted over a picture in a different shape from the one on
        // the canvas is worse than no mask editor at all. The frame the mask
        // itself lives in is the coarse-rotated, UNCROPPED one, so the crop
        // becomes a window onto it rather than a new coordinate system.
        picture = partnerthumb::load(imagePath, 900, false, false);
        window = cropWindow(imagePath);
    } else {
        // A double exposure partner is masked in its own upright full frame,
        // and the engine samples it the same way.
        picture = partnerthumb::load(imagePath, 900, true, false);
    }

    if (!picture) {
        return false;
    }

    MaskPaintDlg dialog(parent, M("MASKPAINT_TITLE"), picture, automatic, paint, window);

    if (dialog.run() != Gtk::RESPONSE_OK) {
        return false;
    }

    const rtengine::MaskPaint result = dialog.getResult();

    if (result == paint) {
        return false;
    }

    paint = result;
    return true;
}

#ifdef RT_AI_MASKING
MaskPaintDlg::AutoMask fromPartner(const std::shared_ptr<const rtengine::PartnerMask>& mask)
{
    MaskPaintDlg::AutoMask out;

    if (!mask || !mask->valid()) {
        return out;
    }

    out.width = mask->width;
    out.height = mask->height;
    out.values.resize(static_cast<size_t>(out.width) * out.height);

    for (int y = 0; y < out.height; ++y) {
        for (int x = 0; x < out.width; ++x) {
            out.values[static_cast<size_t>(y) * out.width + x] = mask->mask[y][x];
        }
    }

    return out;
}
#endif

} // namespace maskpaint
