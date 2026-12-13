/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>
#include "rtengine/procparams.h"

class Thumbnail;
namespace Gtk { class Widget; }

enum class SteepAutoEditMode { Neutral, Grade, GradeFilm, Match };
enum class SteepLight { Auto, Light, Dark };

enum class AutoGradeScene {
    Neutral,
    Portrait,
    GoldenHour,
    Landscape,
    Night,
    Urban
};

struct AutoGradeFeatures {
    bool valid = false;
    AutoGradeScene scene = AutoGradeScene::Neutral;
    double medianLuma = 0.5;
    double dynamicRange = 0.5;
    double shadowFraction = 0.0;
    double highlightFraction = 0.0;
    double saturation = 0.0;
    double warmFraction = 0.0;
    double brightWarmFraction = 0.0;
    double coolFraction = 0.0;
    double skinFraction = 0.0;
    double skinSaturation = 0.0;
    double centerSkinFraction = 0.0;
    double skyFraction = 0.0;
    double foliageFraction = 0.0;
    double edgeDensity = 0.0;
    double blackPoint = 0, whitePoint = 1, nearClip = 0;
    double night = 0, highKey = 0, portrait = 0, noise = 0;
    double cast = 0, shadowWarmth = 0, lightWarmth = 0;
    double subjectX = 0.5, subjectY = 0.5, subjectLuma = 0.5;
    double radiusX = 0.2, radiusY = 0.2, backlight = 0;
    double cropX = 0, cropY = 0, cropW = 1, cropH = 1;
    double skyLight = 0;
    bool picked = false;
    unsigned iso = 100;
};

// An explicit example stores only numeric scene and style features. No image,
// path, crop, mask or camera metadata is written to the preference file.
struct SteepGradeExample {
    std::array<double, 6> scene{};
    double contrast = 0, warmth = 0, chroma = 0, midtone = 0;
    int stock = -1;
};

struct SteepGradeReference {
    Glib::ustring filename;
    AutoGradeFeatures features;
    rtengine::procparams::ProcParams params;
};

struct SteepAutoSettings {
    SteepLight light = SteepLight::Auto;
    double strength = 1.0;
    bool local = true;
    bool personalize = false;
    std::vector<SteepGradeExample> examples;
    std::shared_ptr<const SteepGradeReference> reference;
    Glib::ustring focusFile;
    double focusX = -1, focusY = -1;
};

// GTK owns the settings. Workers receive an immutable copy per request.
const SteepAutoSettings& steepAutoSettings();
void configureSteepAuto(Gtk::Widget& owner, Thumbnail* photo, const rtengine::procparams::ProcParams& source);

AutoGradeFeatures measureSteepScene(const unsigned char* pixels, int width, int height,
    double scale, unsigned iso, const rtengine::procparams::CropParams& crop,
    double focusX = -1, double focusY = -1);
SteepGradeExample describeSteepGrade(const AutoGradeFeatures& features,
    const rtengine::procparams::ProcParams& params);
void resolveSteepGrade(const AutoGradeFeatures& features, SteepAutoEditMode mode,
    const SteepAutoSettings& settings, rtengine::procparams::ProcParams& measured);

AutoGradeFeatures buildSteepAutoEditParams(
    Thumbnail& thumbnail, SteepAutoEditMode mode,
    const rtengine::procparams::ProcParams& source,
    rtengine::procparams::ProcParams& result,
    const SteepAutoSettings& settings = {});

// Compact metadata for deterministic reference matching. Work in capture
// order, then map results back to the original selection.
struct SteepBurstFrame {
    std::string camera, file;
    long long second = 0;
    double exposure = 0;
    AutoGradeFeatures features;
};
void stabilizeSteepBurst(std::vector<SteepBurstFrame>& frames);
