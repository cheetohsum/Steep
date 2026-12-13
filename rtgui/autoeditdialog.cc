/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
#include "autoedit.h"

#include <algorithm>
#include <cmath>
#include <future>
#include <gtkmm.h>
#include <glibmm/fileutils.h>
#include <glibmm/keyfile.h>

#include "multilangmgr.h"
#include "options.h"
#include "thumbnail.h"
#include "rtengine/iimage.h"

namespace {

Glib::ustring settingsPath()
{
    return Glib::build_filename(Options::rtdir, "auto-edit.ini");
}

SteepAutoSettings loadSettings()
{
    SteepAutoSettings s;
    try {
        Glib::KeyFile file;
        if (!file.load_from_file(settingsPath())) {
            return {};
        }
        const int light = file.get_integer("Auto", "Light");
        const int strength = file.get_integer("Auto", "Strength");
        s.light = light >= 0 && light <= 2 ? static_cast<SteepLight>(light) : SteepLight::Auto;
        s.strength = std::max(0, std::min(100, strength)) / 100.;
        s.local = file.get_boolean("Auto", "Local");
        s.personalize = file.get_boolean("Auto", "Learned");
        const int n = std::min(64, file.get_integer("Auto", "Count"));
        for (int i = 0; i < n; ++i) {
            const std::vector<double> row = file.get_double_list("Examples", std::to_string(i));
            if (row.size() != 11 || !std::all_of(row.begin(), row.end(), [](double v) {
                    return std::isfinite(v) && std::abs(v) <= 8.;
                })) {
                continue;
            }
            SteepGradeExample ex;
            std::copy_n(row.begin(), 6, ex.scene.begin());
            ex.contrast = row[6];
            ex.warmth = row[7];
            ex.chroma = row[8];
            ex.midtone = row[9];
            ex.stock = int(row[10]);
            s.examples.push_back(ex);
        }
    } catch (const Glib::Error&) {
        return {};
    }
    return s;
}

void saveSettings(const SteepAutoSettings& s)
{
    Glib::KeyFile file;
    file.set_integer("Auto", "Light", int(s.light));
    file.set_integer("Auto", "Strength", int(std::round(100 * s.strength)));
    file.set_boolean("Auto", "Local", s.local);
    file.set_boolean("Auto", "Learned", s.personalize);
    file.set_integer("Auto", "Count", int(s.examples.size()));
    int i = 0;
    for (const auto& ex : s.examples) {
        std::vector<double> row(ex.scene.begin(), ex.scene.end());
        row.insert(row.end(), {ex.contrast, ex.warmth, ex.chroma, ex.midtone, double(ex.stock)});
        file.set_double_list("Examples", std::to_string(i++), row);
    }
    Glib::file_set_contents(settingsPath(), file.to_data());
}

SteepAutoSettings& session()
{
    static SteepAutoSettings settings = loadSettings();
    return settings;
}

struct Preview {
    AutoGradeFeatures features;
    Glib::RefPtr<Gdk::Pixbuf> image;
};

Preview loadPreview(Thumbnail* photo, const rtengine::procparams::ProcParams& source)
{
    rtengine::procparams::ProcParams neutral;
    neutral.coarse = source.coarse;
    double scale = 1.;
    std::unique_ptr<rtengine::IImage8> im(photo->processFullThumbImage(neutral, 224, scale));
    if (!im || !im->getData()) {
        return {};
    }
    const int w = im->getWidth(), h = im->getHeight();
    const auto& f = measureSteepScene(im->getData(), w, h, scale, photo->getCacheImageData()->iso, source.crop);
    if (!f.valid) {
        return {};
    }
    auto pix = Gdk::Pixbuf::create_from_data(im->getData(), Gdk::COLORSPACE_RGB, false, 8, w, h, 3 * w);
    auto crop = Gdk::Pixbuf::create_subpixbuf(pix, int(std::round(w * f.cropX)), int(std::round(h * f.cropY)),
        int(std::round(w * f.cropW)), int(std::round(h * f.cropH)));
    const double zoom = std::min(340. / crop->get_width(), 200. / crop->get_height());
    return {f, crop->scale_simple(std::max(1, int(zoom * crop->get_width())),
        std::max(1, int(zoom * crop->get_height())), Gdk::INTERP_BILINEAR)};
}

} // namespace

const SteepAutoSettings& steepAutoSettings()
{
    return session();
}

void configureSteepAuto(Gtk::Widget& owner, Thumbnail* photo, const rtengine::procparams::ProcParams& source)
{
    auto settings = steepAutoSettings();
    Gtk::Dialog dialog(M("AUTOEDIT_OPTIONS"), true);
    if (auto* parent = dynamic_cast<Gtk::Window*>(owner.get_toplevel())) {
        dialog.set_transient_for(*parent);
    }
    auto* box = dialog.get_content_area();
    box->set_border_width(14);
    box->set_spacing(7);
    Gtk::ComboBoxText light;
    for (const auto* key : {"AUTOEDIT_AUTO", "AUTOEDIT_LIGHT", "AUTOEDIT_DARK"}) {
        light.append(M(key));
    }
    light.set_active(int(settings.light));
    Gtk::Label label(M("AUTOEDIT_STRENGTH"), Gtk::ALIGN_START);
    Gtk::Scale strength(Gtk::ORIENTATION_HORIZONTAL);
    strength.set_range(0, 100);
    strength.set_digits(0);
    strength.set_increments(1, 10);
    strength.set_value(settings.strength * 100);
    Gtk::CheckButton local(M("AUTOEDIT_LOCAL"));
    local.set_active(settings.local);
    Gtk::CheckButton personalize(Glib::ustring::compose(M("AUTOEDIT_PERSONAL"), settings.examples.size()));
    personalize.set_active(settings.personalize);
    Gtk::CheckButton reset(M("AUTOEDIT_RESET"));
    reset.set_sensitive(!settings.examples.empty());
    Gtk::Label reference(settings.reference
        ? Glib::ustring::compose(M("AUTOEDIT_CURRENT"), Glib::path_get_basename(settings.reference->filename))
        : M("AUTOEDIT_NONE"), Gtk::ALIGN_START);
    reference.set_max_width_chars(46);
    reference.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    Gtk::Label status(photo ? M("AUTOEDIT_LOADING") : M("AUTOEDIT_SINGLE"));
    Gtk::DrawingArea view;
    Gtk::CheckButton useReference(M("AUTOEDIT_SETREF"));
    Gtk::CheckButton learn(M("AUTOEDIT_LEARN"));
    useReference.set_sensitive(false);
    learn.set_sensitive(false);
    for (Gtk::Widget* widget : std::vector<Gtk::Widget*>{&light, &label, &strength, &local, &personalize,
            &reset, &reference, &status, &view, &useReference, &learn}) {
        box->pack_start(*widget, Gtk::PACK_SHRINK);
    }
    dialog.add_button(M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
    dialog.add_button(M("GENERAL_OK"), Gtk::RESPONSE_OK);
    dialog.set_default_response(Gtk::RESPONSE_OK);
    Preview preview;
    const Glib::ustring filename = photo ? photo->getFileName() : "";
    std::future<Preview> pending;
    sigc::connection timer;
    if (photo) {
        view.set_size_request(340, 200);
        photo->increaseRef();
        auto hold = std::shared_ptr<Thumbnail>(photo, [](Thumbnail* t) { t->decreaseRef(); });
        pending = std::async(std::launch::async, [hold, source]() { return loadPreview(hold.get(), source); });
        timer = Glib::signal_timeout().connect([&]() {
            if (pending.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
                return true;
            }
            try {
                preview = pending.get();
            } catch (...) {
                preview = {};
            }
            status.set_text(M(preview.image ? "AUTOEDIT_PICK" : "AUTOEDIT_FAILED"));
            useReference.set_sensitive(bool(preview.image));
            learn.set_sensitive(bool(preview.image));
            view.queue_draw();
            return false;
        }, 40);
        view.signal_draw().connect([&](const Cairo::RefPtr<Cairo::Context>& cr) {
            if (!preview.image) {
                return true;
            }
            const int w = preview.image->get_width(), h = preview.image->get_height();
            cr->translate((view.get_allocated_width() - w) / 2., (view.get_allocated_height() - h) / 2.);
            Gdk::Cairo::set_source_pixbuf(cr, preview.image, 0, 0);
            cr->paint();
            if (settings.focusFile == filename && settings.focusX >= 0) {
                cr->arc(w * settings.focusX, h * settings.focusY, 7, 0, 6.284);
                cr->set_line_width(4);
                cr->set_source_rgb(0, 0, 0);
                cr->stroke_preserve();
                cr->set_line_width(2);
                cr->set_source_rgb(1, 1, 1);
                cr->stroke();
            }
            return true;
        });
        view.add_events(Gdk::BUTTON_PRESS_MASK);
        view.signal_button_press_event().connect([&](GdkEventButton* event) {
            if (!preview.image) {
                return false;
            }
            const int w = preview.image->get_width(), h = preview.image->get_height();
            const double x = (event->x - (view.get_allocated_width() - w) / 2.) / w;
            const double y = (event->y - (view.get_allocated_height() - h) / 2.) / h;
            if (event->button == 3) {
                settings.focusFile.clear();
                settings.focusX = settings.focusY = -1;
            } else if (event->button == 1 && x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                settings.focusFile = filename;
                settings.focusX = x;
                settings.focusY = y;
                local.set_active(true);
            }
            view.queue_draw();
            return true;
        });
    }
    dialog.show_all();
    const int answer = dialog.run();
    timer.disconnect();
    if (answer != Gtk::RESPONSE_OK) {
        return;
    }
    settings.local = local.get_active();
    settings.light = SteepLight(light.get_active_row_number());
    settings.strength = strength.get_value() / 100.;
    settings.personalize = personalize.get_active();
    if (reset.get_active()) {
        settings.examples.clear();
    }
    if (preview.features.valid && useReference.get_active()) {
        auto ref = std::make_shared<SteepGradeReference>();
        ref->params = source;
        ref->filename = filename;
        ref->features = preview.features;
        settings.reference = ref;
    }
    if (preview.features.valid && learn.get_active()) {
        if (settings.examples.size() >= 64) {
            settings.examples.erase(settings.examples.begin());
        }
        settings.examples.push_back(describeSteepGrade(preview.features, source));
        settings.personalize = true;
    }
    session() = settings;
    try {
        saveSettings(settings);
    } catch (const Glib::Error& error) {
        Gtk::MessageDialog warning(dialog, error.what(), false, Gtk::MESSAGE_WARNING);
        warning.run();
    }
}
