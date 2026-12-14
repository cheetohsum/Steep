#pragma once
#include "imagearea.h"

// Per-canvas, display-only brush and dust guides. They never enter history.
struct RetouchView {
    int x = 0, y = 0, sx = 0, sy = 0, radius = 0;
    bool dust = false;
    static RetouchView* get(ImageArea* area, bool create = false) {
        if (!area) return nullptr;
        auto* obj = G_OBJECT(area->gobj());
        auto* guide = static_cast<RetouchView*>(g_object_get_data(obj, "steep-retouch"));
        if (!guide && create) {
            guide = new RetouchView();
            g_object_set_data_full(obj, "steep-retouch", guide, [](gpointer p) { delete static_cast<RetouchView*>(p); });
        }
        return guide;
    }
    void inspect(const Cairo::RefPtr<Cairo::Context>& cr, const Glib::RefPtr<Gdk::Pixbuf>& frame,
                 int px, int py, int r, double x, double y) const {
        if (!frame || px < 0 || py < 0 || px >= frame->get_width() || py >= frame->get_height()) return;
        const int extent = std::min(100,std::max(12,3*r));
        const int left = std::max(0,px-extent), top = std::max(0,py-extent);
        const int w = std::min(frame->get_width(),px+extent)-left;
        const int h = std::min(frame->get_height(),py+extent)-top;
        const auto* in = frame->get_pixels() + top*frame->get_rowstride() + left*frame->get_n_channels();
        auto tile = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB,false,8,w,h);
        int mean = 0;
        for (int j=0; j<h; ++j) {
            for (int i=0; i<w; ++i) {
                const auto* p = in + j*frame->get_rowstride()+i*frame->get_n_channels();
                mean += (p[0]+2*p[1]+p[2])/4;
            }
        }
        mean /= w*h;
        for (int j=0; j<h; ++j) {
            for (int i=0; i<w; ++i) {
                const auto* p = in + j*frame->get_rowstride()+i*frame->get_n_channels();
                auto* out = tile->get_pixels() + j*tile->get_rowstride()+3*i;
                out[0]=out[1]=out[2]=std::min(255,std::max(0,128+6*((p[0]+2*p[1]+p[2])/4-mean)));
            }
        }
        cr->save();
        cr->translate(x,y);
        cr->scale(128./std::max(w,h),128./std::max(w,h));
        Gdk::Cairo::set_source_pixbuf(cr,tile,0.,0.);
        cr->rectangle(0,0,w,h);
        cr->fill();
        cr->restore();
    }
};
