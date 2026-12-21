/*
 *  This file is part of RawTherapee.
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */
#pragma once

#include <algorithm>
#include <array>

enum class SteepAutoEditMode {
    Neutral,    // technical auto edit only
    Grade,      // auto edit + color grade
    GradeFilm,  // auto edit + film stock ("Film Lab")
    GradedFilm  // auto edit + color grade + film stock, harmonized
};

// Snapshot on GTK before dispatch so a batch always uses one look.
struct SteepAutoLook {
    enum class Lighting { Auto, Light, Dark };
    enum class Style { Adaptive, Natural, Portrait, GoldenHour, Landscape, Night, Urban, Count };

    Lighting light = Lighting::Auto;
    int strength = 100;
    int midtones = 0; // signed preference, -100 to +100
    int whiteBalance = 100;
    int shadows = 100;
    int highlights = 100;
    int curve = 100;
    Style style = Style::Adaptive;
    int grade = 100;
    int separation = 100;
    int skin = 100;
    int film = 100;
    int halation = 100;
    bool grainEnabled = false;
    int grain = 20;

    double creativeAmount() const
    {
        return std::max(0, std::min(100, strength)) / 100.0;
    }

    double gradeAmount(SteepAutoEditMode mode) const
    {
        return mode == SteepAutoEditMode::Grade || mode == SteepAutoEditMode::GradedFilm
            ? creativeAmount() * grade / 100.0 : 0.0;
    }

    double filmAmount(SteepAutoEditMode mode) const
    {
        return mode == SteepAutoEditMode::GradeFilm || mode == SteepAutoEditMode::GradedFilm
            ? creativeAmount() * film / 100.0 : 0.0;
    }

    int grainStrength(SteepAutoEditMode mode) const
    {
        const double amount = filmAmount(mode);
        if (!grainEnabled || grain <= 0 || amount <= 0.0) {
            return 0;
        }
        return std::max(1, static_cast<int>(std::min(grain, 100) * amount + 0.5));
    }

    bool operator ==(const SteepAutoLook& other) const
    {
        return sameTone(other) && style == other.style && grade == other.grade
            && separation == other.separation && skin == other.skin && film == other.film
            && halation == other.halation && grainEnabled == other.grainEnabled && grain == other.grain;
    }

    bool sameTone(const SteepAutoLook& other) const
    {
        return light == other.light && strength == other.strength
            && midtones == other.midtones && whiteBalance == other.whiteBalance
            && shadows == other.shadows && highlights == other.highlights && curve == other.curve;
    }
};

// How strongly a frame shows each trait, 0..1, judged independently.
//
// These replace a winner-takes-all label. The six scenes were never mutually
// exclusive -- a portrait can be shot at golden hour, a landscape can be a
// night scene -- but they were tested in a fixed order by an if/else chain, so
// whichever came first swallowed the frame whole and the rest of what the
// picture was got discarded. Scores let a frame be 0.6 of one thing and 0.4 of
// another, and let the look be blended to match.
struct AutoSceneScores {
    double portrait = 0.0;  // faces, present and central
    double lowSun = 0.0;    // warm light, high in the frame: golden hour
    double open = 0.0;      // sky and foliage: landscape
    double dark = 0.0;      // renders low key
    double urban = 0.0;     // dense edges, little foliage

    // The strongest trait and how far it leads. A frame with nothing above the
    // noise floor is simply neutral, and should be graded as one.
    double strongest() const
    {
        double best = portrait;
        best = lowSun > best ? lowSun : best;
        best = open > best ? open : best;
        best = dark > best ? dark : best;
        best = urban > best ? urban : best;
        return best;
    }
};

namespace steep {
namespace autograde {

// Order matches Style after Adaptive. Keep room for neutral on uncertain
// images even if several weak signals happen to add up to one.
using Weights = std::array<double, 6>;

inline Weights weights(const AutoSceneScores& scores, SteepAutoLook::Style style)
{
    Weights mix{};
    if (style > SteepAutoLook::Style::Adaptive && style < SteepAutoLook::Style::Count) {
        mix[static_cast<unsigned>(style) - 1] = 1.0;
        return mix;
    }
    mix = {{0, scores.portrait, scores.lowSun, scores.open, scores.dark, scores.urban}};
    const double best = scores.strongest();
    double sum = 0;
    for (double w : mix) {
        sum += w;
    }
    if (sum <= 0) {
        mix[0] = 1;
        return mix;
    }
    const double confidence = std::min({1.0, sum, best + 0.30 * (sum - best)});
    for (auto& w : mix) {
        w *= confidence / sum;
    }
    mix[0] = 1.0 - confidence;
    return mix;
}

// Reversal stocks have less room for specular highlights and pronounced
// skin colour shifts. Prefer a negative if either risk is appreciable.
inline bool allowSlide(double clipped, double highlights, double portrait)
{
    return clipped < 0.012 && highlights < 0.13 && portrait < 0.40;
}

struct ColorLimits {
    double shadows;
    double midtones;
    double highlights;
    double chroma;
};

inline ColorLimits colorLimits(const SteepAutoLook& look, double saturation, double portrait,
                               double clipped, double highlights)
{
    auto unit = [](double v) { return std::max(0.0, std::min(1.0, v)); };
    const double skin = portrait * look.skin / 100.0;
    // Keep nearly monochrome shots neutral in Adaptive. Explicit styles
    // can still tone a monochrome frame. Roll off colour near channel clips.
    const double color = look.style == SteepAutoLook::Style::Adaptive
        ? unit((saturation - 0.015) / 0.075) : 1.0;
    const double styleScale = look.style == SteepAutoLook::Style::Natural ? 0.55 : 1.0;
    const double chroma = color * styleScale * (1.0 - 0.45 * unit((saturation - 0.32) / 0.25));
    const double hot = std::max(unit((clipped - 0.002) / 0.025), unit((highlights - 0.16) / 0.25));
    return {chroma * (1.0 - 0.30 * skin), chroma * (1.0 - 0.65 * skin),
            chroma * (1.0 - 0.20 * skin) * (1.0 - 0.60 * hot), chroma};
}

} // namespace autograde
} // namespace steep
