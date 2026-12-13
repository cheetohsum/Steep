/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
// Link in place of rtgui/main.cc in the GUI target. Run beside the application
// with isolated RT_SETTINGS and RT_CACHE. Optional arguments are photo paths.
// No source photo or sidecar is modified.
#include <gtkmm.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "autoedit.h"
#include "cachemanager.h"
#include "options.h"
#include "thumbnail.h"
#include "rtengine/curves.h"
#include "rtengine/iimage.h"

namespace {
using P = rtengine::procparams::ProcParams;
using Mode = SteepAutoEditMode;
using Light = SteepLight;

void require(bool ok, const char* message)
{
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void checkCurve(const std::vector<double>& points)
{
    rtengine::DiagonalCurve curve(points);
    double last = -1;
    for (int i = 0; i <= 1024; ++i) {
        const double y = curve.getVal(i / 1024.);
        require(std::isfinite(y) && y >= 0 && y <= 1 && y >= last - 1e-7, "curve reversed or out of gamut");
        last = y;
    }
}

P develop(const AutoGradeFeatures& f, Mode mode, SteepAutoSettings s)
{
    P p;
    p.toneCurve.autoexp = true;
    p.toneCurve.expcomp = .8;
    resolveSteepGrade(f, mode, s, p);
    require(!p.toneCurve.autoexp && std::isfinite(p.toneCurve.expcomp), "unresolved exposure");
    require(p.rgbCurves.enabled, "missing master curve");
    checkCurve(p.rgbCurves.mastercurve);
    checkCurve(p.rgbCurves.rcurve);
    checkCurve(p.rgbCurves.gcurve);
    checkCurve(p.rgbCurves.bcurve);
    return p;
}

void testScenes()
{
    std::vector<unsigned char> rgb(128 * 96 * 3);
    P source;
    auto measure = [&](double x = -1., double y = -1.) {
        return measureSteepScene(rgb.data(), 128, 96, 1., 100, source.crop, x, y);
    };
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 128; ++x) {
            const auto i = (y * 128 + x) * 3;
            const bool subject = x >= 48 && x < 80 && y >= 24 && y < 72;
            rgb[i] = subject ? 110 : 242;
            rgb[i+1] = subject ? 78 : 242;
            rgb[i+2] = subject ? 63 : 242;
        }
    }
    const auto portrait = measure();
    require(portrait.portrait > .6 && portrait.backlight > .4, "backlit subject missed");
    const auto local = develop(portrait, Mode::Neutral, {});
    require(local.locallab.enabled && !local.locallab.spots.empty(), "no editable local adjustment");
    auto disabled = SteepAutoSettings{};
    disabled.local = false;
    require(!develop(portrait, Mode::Neutral, disabled).locallab.enabled, "mask opt-out ignored");
    source.crop.enabled = true;
    source.crop.x = 48;
    source.crop.y = 24;
    source.crop.w = 32;
    source.crop.h = 48;
    require(measure().medianLuma < .4 && portrait.medianLuma > .85, "crop ignored");
    source.crop.enabled = false;
    std::fill(rgb.begin(), rgb.end(), 21);
    const auto low = measure();
    std::fill_n(rgb.begin(), 128 * 4 * 3, 255);
    auto night = measure();
    require(night.night > low.night && night.nearClip > .03, "night lighting and clipping");
    require(!develop(night, Mode::Grade, {}).colorGrading.enabled, "neutral scene tinted");
    require(!develop(night, Mode::Neutral, {}).locallab.enabled, "silhouette lifted");
    auto picked = develop(measure(.75, .5), Mode::Neutral, {});
    require(picked.locallab.enabled && picked.locallab.spots.front().centerX == 500, "picked subject lost");
    const auto& spot = picked.locallab.spots.front();
    require(spot.expexpose && spot.expcomp > 0, "subject exposure missing");
    const auto file = Glib::build_filename(Options::rtdir, "auto-edit-test.pp3");
    picked.save(file);
    P reopened;
    require(!reopened.load(file) && reopened.locallab.enabled && !reopened.locallab.spots.empty()
        && reopened.locallab.spots.front().expcomp == spot.expcomp, "local mask roundtrip");
    for (auto mode : {Mode::Neutral, Mode::Grade, Mode::GradeFilm}) {
        for (int i = 0; i <= 32; ++i) {
            auto f = portrait;
            f.medianLuma = i / 32.;
            f.highKey = f.medianLuma;
            f.shadowFraction = 1 - f.highKey;
            f.night = f.shadowFraction;
            f.whitePoint = std::min(1., f.medianLuma + .35);
            f.nearClip = f.highKey * .2;
            f.saturation = .29;
            SteepAutoSettings s;
            s.light = Light::Light;
            const auto light = develop(f, mode, s);
            s.light = Light::Dark;
            const auto dark = develop(f, mode, s);
            require(light.rgbCurves.mastercurve[8] > dark.rgbCurves.mastercurve[8], "intent ordering");
            require(light.toneCurve.expcomp == dark.toneCurve.expcomp, "creative intent changed metering");
            s.strength = 0;
            const auto zero = develop(f, mode, s);
            require(!zero.filmPresets.enabled && !zero.colorGrading.enabled, "zero strength");
        }
    }
    auto noisy = portrait;
    noisy.noise = 1;
    const auto print = develop(portrait, Mode::GradeFilm, {});
    require(print.filmPresets.enabled && print.filmPresets.modelVersion == 2, "stock selection");
    require(develop(noisy, Mode::GradeFilm, {}).filmPresets.grain < print.filmPresets.grain, "noise response");
    auto ref = std::make_shared<SteepGradeReference>();
    ref->features = portrait;
    ref->params = print;
    ref->params.toneCurve.expcomp = 3.;
    ref->params.crop.enabled = true;
    SteepAutoSettings opts;
    opts.reference = ref;
    const auto match = develop(portrait, Mode::Match, opts);
    require(match.filmPresets.preset == print.filmPresets.preset && match.rgbCurves == print.rgbCurves
        && !match.crop.enabled && match.toneCurve.expcomp != 3., "reference copied geometry or exposure");
    require(!develop(night, Mode::Match, opts).filmPresets.enabled, "reference crossed lighting change");
    auto approved = print;
    approved.toneCurve.contrast = 40;
    opts.examples.push_back(describeSteepGrade(portrait, approved));
    const auto baseline = develop(portrait, Mode::Grade, opts);
    opts.personalize = true;
    require(develop(portrait, Mode::Grade, opts).toneCurve.contrast > baseline.toneCurve.contrast, "learning ignored");

    std::vector<SteepBurstFrame> frames{
        {"A", "1", 100, .2, portrait}, {"A", "2", 101, .3, portrait},
        {"A", "3", 102, .4, portrait}, {"A", "4", 103, .6, night},
        {"B", "5", 100, .5, portrait}, {"A", "6", 911, .1, portrait}
    };
    auto reversed = frames;
    std::reverse(reversed.begin(), reversed.end());
    stabilizeSteepBurst(frames);
    stabilizeSteepBurst(reversed);
    require(frames[0].exposure > .2 && frames[2].exposure < .4, "burst not stabilized");
    require(frames[3].exposure == .6 && frames[4].exposure == .5 && frames[5].exposure == .1,
            "burst crossed a camera, lighting or time boundary");
    for (size_t i = 0; i < frames.size(); ++i) {
        require(frames[i].exposure == reversed[frames.size() - i - 1].exposure, "order-dependent burst");
    }
    std::fill(rgb.begin(), rgb.end(), 55);
    for (int i = 0; i < 128 * 32; ++i) {
        rgb[3*i] = 149;
        rgb[3*i+1] = 206;
        rgb[3*i+2] = 250;
    }
    const auto sky = develop(measure(), Mode::Neutral, {});
    require(sky.locallab.enabled && sky.locallab.spots.front().expcomp < 0, "sky recovery");
    require(!measureSteepScene(nullptr, 0, 0, 1., 100, source.crop).valid, "null image");
    std::puts("Scene, crop, curve, intent, mask, film, reference and learning tests passed.");
}


void testSettings(Thumbnail* photo, const P& source)
{
    Gtk::Window owner;
    int attempts = 0;
    bool updated = false;
    const auto watcher = Glib::signal_timeout().connect([&]() {
        for (auto* window : Gtk::Window::list_toplevels()) {
            auto* d = dynamic_cast<Gtk::Dialog*>(window);
            if (!d || !d->get_visible()) {
                continue;
            }
            int enabled = 0;
            for (auto* w : d->get_content_area()->get_children()) {
                if (auto* c = dynamic_cast<Gtk::ComboBoxText*>(w)) {
                    c->set_active(2);
                }
                if (auto* c = dynamic_cast<Gtk::CheckButton*>(w)) {
                    if (c->get_sensitive()) {
                        c->set_active(true);
                        ++enabled;
                    }
                }
            }
            if (enabled >= 4 || ++attempts > 300) {
                updated = enabled >= 4;
                d->response(updated ? Gtk::RESPONSE_OK : Gtk::RESPONSE_CANCEL);
                return false;
            }
        }
        return true;
    }, 50);
    configureSteepAuto(owner, photo, source);
    const auto& s = steepAutoSettings();
    require(updated && s.light == Light::Dark && s.reference && s.personalize && !s.examples.empty(),
        "GTK settings capture failed");
    require(s.reference->filename == photo->getFileName(), "wrong reference photo");
}

void testPhotos(int n, char** paths)
{
    std::vector<Thumbnail*> photos;
    std::vector<P> source(n), single(n), batch(n);
    for (int i = 0; i < n; ++i) {
        auto* t = CacheManager::getInstance()->getEntry(paths[i]);
        require(t, "photo unavailable");
        photos.push_back(t);
        source[i].coarse.rotate = 90;
        source[i].crop.enabled = true;
        source[i].crop.x = source[i].crop.y = 0;
        source[i].crop.w = 512 + i;
        source[i].crop.h = 768;
    }
    for (auto mode : {Mode::Neutral, Mode::Grade, Mode::GradeFilm}) {
        for (int i = 0; i < n; ++i) {
            require(buildSteepAutoEditParams(*photos[i], mode, source[i], single[i]).valid, "analysis failed");
        }
        const auto start = std::chrono::steady_clock::now();
#ifdef _OPENMP
        #pragma omp parallel for schedule(dynamic, 1) num_threads(2)
#endif
        for (int i = 0; i < n; ++i) {
            buildSteepAutoEditParams(*photos[i], mode, source[i], batch[i]);
        }
        std::printf("mode %d, %d photos, %.2f ms\n", int(mode), n,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        for (int i = 0; i < n; ++i) {
            auto& p = batch[i];
            const auto path = Glib::build_filename(Options::rtdir, "recipe-" + std::to_string(i) + ".pp3");
            p.save(path);
            P loaded;
            require(!loaded.load(path) && loaded.crop.w == p.crop.w
                && loaded.rgbCurves.mastercurve == p.rgbCurves.mastercurve
                && loaded.filmPresets.preset == p.filmPresets.preset
                && loaded.colorGrading == p.colorGrading, "saved recipe mismatch");
            require(p == single[i] && p.colorGrading == single[i].colorGrading, "batch mismatch");
            require(p.crop == source[i].crop && p.coarse.rotate == 90, "geometry changed");
            double scale = 1.;
            std::unique_ptr<rtengine::IImage8> image(photos[i]->processFullThumbImage(p, 160, scale));
            require(image && image->getData(), "preview failed");
        }
    }
    if (std::getenv("STEEP_TEST_LOOK_DIALOG")) {
        testSettings(photos.front(), single.front());
    }
    for (auto* photo : photos) {
        photo->decreaseRef();
    }
}
} // namespace

int main(int argc, char** argv)
{
    if (!std::getenv("RT_SETTINGS") || !std::getenv("RT_CACHE")) {
        std::fputs("Use a temporary RT_SETTINGS and RT_CACHE.\n", stderr);
        return 2;
    }
    Gtk::Main gui(&argc, &argv);
    std::setlocale(LC_NUMERIC, "C");
    App::get().setArgv0(Glib::path_get_dirname(Glib::canonicalize_filename(argv[0])));
    Options::load();
    CacheManager::getInstance()->init();
    try {
        testScenes();
        if (argc > 1) {
            testPhotos(argc - 1, argv + 1);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
