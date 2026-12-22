/* -*- C++ -*-
 *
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
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

// How a lens draws what is out of focus, and the depth-to-blur arithmetic of
// Lens Blur's depth model. Header-only and free of the engine's types, like
// depthscale.h. tools/lensblur_probe.py checks what each lens draws.
namespace rtengine
{

namespace lenscharacter
{

// The out-of-focus signature of one lens, wide open. Modelled on the named
// lens from its published design (formula, blade count) and the way it is
// known to render; a first pass, to be refined against photographs of
// defocused point lights.
// What the lens list is grouped by in the panel, in this order.
enum class Family {
    Modern,       // corrected, even rendering
    Smooth,       // apodised or defocus-controlled: a soft background
    FastClassic,  // fast classics: glow and outline wide open
    Vintage,      // swirl and soap bubbles
    CineSpecial,  // cine, anamorphic, mirror
};
constexpr int kFamilyCount = 5;

struct Character {
    const char* id;          // stored in the pp3; never rename
    const char* label;       // shown as is, not translated
    float focal;             // mm
    float maxAperture;       // f-number wide open
    bool fixedAperture;      // no iris (mirror lens)
    int blades;              // 0 = always circular
    float roundness;         // 1: blades form a circle wide open, 0: straight
    float edge;              // background disc: > 0 bright rim, < 0 feathered
    float frontEdge;         // the same for what is nearer than focus
    float catEye;            // mechanical vignetting at the frame corner, 0..1
    float squeeze;           // anamorphic: disc height over width (1 = spherical)
    float obstruction;       // central obstruction over the aperture radius
    float fringe;            // longitudinal colour: green behind, magenta in front
    float glow;              // spherical aberration wide open: a veil around what is in focus
    Family family;           // where the panel lists it
};

inline const std::vector<Character>& all()
{
    static const std::vector<Character> list = {
        // --- Corrected, even rendering ---
        // The apochromatic reference: even discs, almost no fringe.
        {"zeiss-otus-55-1.4", "Zeiss Otus 55mm f/1.4", 55.f, 1.4f, false, 9, 0.95f, 0.05f, 0.f, 0.35f, 1.f, 0.f, 0.03f, 0.02f, Family::Modern},
        // Very large, round, clean discs nearly out to the corners.
        {"sigma-105-1.4-art", "Sigma 105mm f/1.4 DG HSM Art", 105.f, 1.4f, false, 9, 0.95f, 0.05f, 0.f, 0.20f, 1.f, 0.f, 0.08f, 0.03f, Family::Modern},
        {"canon-ef-85-1.2l", "Canon EF 85mm f/1.2L", 85.f, 1.2f, false, 8, 0.90f, 0.10f, -0.05f, 0.80f, 1.f, 0.f, 0.70f, 0.30f, Family::Modern},
        // The plain fast telephoto: even discs, a mild cat eye.
        {"canon-ef-135-2l", "Canon EF 135mm f/2L", 135.f, 2.f, false, 8, 0.90f, 0.08f, -0.05f, 0.40f, 1.f, 0.f, 0.25f, 0.05f, Family::Modern},

        // --- Built for a soft background ---
        // Apodisation filter: discs that fade out toward their edge.
        {"fujifilm-xf-56-1.2-apd", "Fujifilm XF 56mm f/1.2 R APD", 56.f, 1.2f, false, 7, 0.90f, -0.90f, -0.90f, 0.40f, 1.f, 0.f, 0.15f, 0.10f, Family::Smooth},
        // The first apodisation lens: discs that fade to nothing either side
        // of focus, and no cat eye to speak of.
        {"minolta-stf-135-2.8", "Minolta STF 135mm f/2.8 [T4.5]", 135.f, 2.8f, false, 9, 1.f, -0.90f, -0.90f, 0.05f, 1.f, 0.f, 0.05f, 0.03f, Family::Smooth},
        // Defocus control set for the background: very soft behind, harder
        // in front.
        {"nikon-dc-135-2", "Nikon AF DC-Nikkor 135mm f/2", 135.f, 2.f, false, 9, 0.90f, -0.45f, 0.40f, 0.45f, 1.f, 0.f, 0.45f, 0.30f, Family::Smooth},

        // --- Fast classics: glow and outline wide open ---
        // The double Gauss look: discs with a light outline, a clear cat eye
        // off axis and visible colour fringing wide open.
        {"zeiss-planar-50-1.4", "Zeiss Planar T* 50mm f/1.4", 50.f, 1.4f, false, 9, 0.85f, 0.35f, -0.25f, 0.55f, 1.f, 0.f, 0.50f, 0.25f, Family::FastClassic},
        // Under-corrected spherical aberration by design: a feathered
        // background, a harder foreground.
        {"zeiss-c-sonnar-50-1.5", "Zeiss C Sonnar T* 50mm f/1.5", 50.f, 1.5f, false, 10, 0.90f, -0.30f, 0.30f, 0.50f, 1.f, 0.f, 0.35f, 0.45f, Family::FastClassic},
        {"leica-noctilux-50-1.0", "Leica Noctilux-M 50mm f/1", 50.f, 1.f, false, 10, 0.95f, 0.20f, -0.15f, 0.85f, 1.f, 0.f, 0.45f, 0.50f, Family::FastClassic},
        // Corrected for point lights at night: rounder toward the corners
        // than its speed suggests.
        {"nikon-noct-58-1.2", "Nikon Noct-Nikkor 58mm f/1.2", 58.f, 1.2f, false, 9, 0.75f, 0.15f, -0.10f, 0.45f, 1.f, 0.f, 0.40f, 0.30f, Family::FastClassic},
        // The "dream lens": a heavy veil, hard-rimmed discs, slivers in the
        // corners.
        {"canon-50-0.95", "Canon 50mm f/0.95", 50.f, 0.95f, false, 10, 0.90f, 0.45f, -0.30f, 0.90f, 1.f, 0.f, 0.55f, 0.85f, Family::FastClassic},
        // The wide-open glow this lens is known for, over small busy discs.
        {"leica-summilux-35-1.4-pre-asph", "Leica Summilux-M 35mm f/1.4 (pre-ASPH)", 35.f, 1.4f, false, 10, 0.90f, 0.40f, -0.25f, 0.65f, 1.f, 0.f, 0.35f, 0.75f, Family::FastClassic},
        // Six straight blades: hexagons as soon as it is stopped down.
        {"pentax-takumar-50-1.4", "Pentax Super-Takumar 50mm f/1.4", 50.f, 1.4f, false, 6, 0.55f, 0.30f, -0.20f, 0.55f, 1.f, 0.f, 0.45f, 0.30f, Family::FastClassic},
        // Bright rings and strong colour fringing: the busy modern classic.
        {"voigtlander-nokton-40-1.2", "Voigtlander Nokton 40mm f/1.2", 40.f, 1.2f, false, 10, 0.90f, 0.60f, -0.35f, 0.70f, 1.f, 0.f, 0.60f, 0.40f, Family::FastClassic},

        // --- Swirl and soap bubbles ---
        // Swirl: a Biotar copy whose discs close to slivers toward the corners.
        {"helios-44-2-58-2", "Helios 44-2 58mm f/2", 58.f, 2.f, false, 8, 0.80f, 0.30f, -0.20f, 0.95f, 1.f, 0.f, 0.30f, 0.30f, Family::Vintage},
        // The Helios's parent, longer and faster: a bigger, stronger swirl.
        {"zeiss-biotar-75-1.5", "Carl Zeiss Jena Biotar 75mm f/1.5", 75.f, 1.5f, false, 15, 1.f, 0.35f, -0.25f, 1.f, 1.f, 0.f, 0.40f, 0.40f, Family::Vintage},
        // Swirl with a soap bubble's rim: between the Helios and the Trioplan.
        {"meyer-primoplan-58-1.9", "Meyer-Optik Primoplan 58mm f/1.9", 58.f, 1.9f, false, 14, 1.f, 0.65f, -0.40f, 0.80f, 1.f, 0.f, 0.30f, 0.35f, Family::Vintage},
        // The soap bubble triplet.
        {"meyer-trioplan-100-2.8", "Meyer-Optik Trioplan 100mm f/2.8", 100.f, 2.8f, false, 15, 1.f, 1.f, -0.60f, 0.30f, 1.f, 0.f, 0.25f, 0.35f, Family::Vintage},
        {"petzval-85-2.2", "Petzval 85mm f/2.2", 85.f, 2.2f, false, 0, 1.f, 0.25f, -0.20f, 1.f, 1.f, 0.f, 0.30f, 0.40f, Family::Vintage},

        // --- Cine and special ---
        // Vintage cinema glass: a gentle veil, soft-edged discs, a little swirl.
        {"cooke-speed-panchro-50-2", "Cooke Speed Panchro 50mm T2.3", 50.f, 2.f, false, 12, 1.f, -0.20f, 0.15f, 0.60f, 1.f, 0.f, 0.30f, 0.45f, Family::CineSpecial},
        {"anamorphic-2x-50-2", "Anamorphic 2x cine 50mm T2", 50.f, 2.f, false, 0, 1.f, 0.10f, -0.05f, 0.50f, 2.f, 0.f, 0.20f, 0.15f, Family::CineSpecial},
        // Catadioptric: every disc is a ring.
        {"reflex-nikkor-500-8", "Reflex-Nikkor 500mm f/8", 500.f, 8.f, true, 0, 1.f, 0.30f, 0.30f, 0.10f, 1.f, 0.45f, 0.f, 0.10f, Family::CineSpecial},
    };
    return list;
}

inline const Character* find(const std::string& id)
{
    for (const Character& c : all()) {
        if (id == c.id) {
            return &c;
        }
    }

    return nullptr;
}

// Older profiles retain the Custom shape even when a named lens is
// active. Only an explicit override should replace that lens's own iris.
constexpr char kShapeOverride[] = "override:";

inline bool overridesIris(const std::string& shape)
{
    return shape.compare(0, sizeof(kShapeOverride)-1, kShapeOverride) == 0;
}

inline std::string shapeName(const std::string& shape)
{
    return overridesIris(shape) ? shape.substr(sizeof(kShapeOverride)-1) : shape;
}

// The traits the kernel is drawn from: a lens at a working aperture, or the
// panel's own shape and cat eye when no lens is chosen.
struct Traits {
    int blades = 0;
    float roundness = 1.f;
    float edge = 0.f;
    float frontEdge = 0.f;
    float catEye = 0.f;
    float squeeze = 1.f;
    float obstruction = 0.f;
    float fringe = 0.f;
    float glow = 0.f;
    // Disc size against a 50mm f/1.4 wide open at the same framing: the
    // blur of a far background goes with focal length over f-number.
    float discScale = 1.f;
    float fNumber = 1.4f;   // the aperture in effect
};

constexpr float kReferenceFocal = 50.f;
constexpr float kReferenceAperture = 1.4f;

// `aperture` is the f-number asked for; a lens cannot open wider than its
// maximum. Stopping down shrinks the disc, lets the blades show, opens the
// cat eye back into a disc and evens out the rim, as it does on the lens.
inline Traits traitsOf(const Character& lens, double aperture)
{
    const float wideOpen = lens.maxAperture;
    const float n = lens.fixedAperture ? wideOpen : std::max(wideOpen, static_cast<float>(aperture));
    const float stops = 2.f * std::log2(n / wideOpen);

    Traits t;
    t.blades = lens.blades;
    t.roundness = lens.roundness * std::exp(-0.7f * stops);
    const float open = std::max(0.f, 1.f - stops / 3.f);
    t.edge = lens.edge * (0.25f + 0.75f * open);
    t.frontEdge = lens.frontEdge * (0.25f + 0.75f * open);
    t.catEye = lens.catEye * std::max(0.f, 1.f - stops / 2.5f);
    t.squeeze = lens.squeeze;
    t.obstruction = lens.obstruction;
    t.fringe = lens.fringe * open;
    // Spherical aberration goes with the fourth power of the aperture: one
    // stop down most of the veil is gone.
    t.glow = lens.glow * std::exp(-1.4f * stops);
    t.discScale = (lens.focal / n) / (kReferenceFocal / kReferenceAperture);
    t.fNumber = n;
    return t;
}

// No lens chosen: the panel's shape buttons and cat eye slider, on the
// reference lens.
inline Traits genericTraits(int blades, double catEye, double aperture, double glow = 0.0)
{
    Traits t;
    t.blades = blades;
    t.roundness = blades >= 3 ? 0.f : 1.f;
    t.catEye = static_cast<float>(std::min(1.0, std::max(0.0, catEye)));
    t.fNumber = std::max(kReferenceAperture, static_cast<float>(aperture));
    t.discScale = kReferenceAperture / t.fNumber;
    t.glow = static_cast<float>(std::min(1.0, std::max(0.0, glow)));
    return t;
}

// --- Depth to blur --------------------------------------------------------
//
// For a thin lens the blur disc of a point grows with the difference in
// *inverse* distance between it and the focus plane, which is the depth
// model's native output. `u` is inverse distance scaled so the nearest thing
// in the frame is 1 and infinity is 0.

// The scene map stores d = 0 near .. 1 far, linear in inverse distance, with
// farRatio the farthest inverse distance over the nearest (0: out to
// infinity).
inline float inverseDistance(float d, float farRatio)
{
    return 1.f - std::min(1.f, std::max(0.f, d)) * (1.f - std::min(1.f, std::max(0.f, farRatio)));
}

// Signed blur radius as a fraction of the largest: positive behind the focus
// plane, negative in front. `tolerance` is the stretch of inverse distance
// either side of focus that stays sharp (depth of field); the blur grows
// from its ends, so widening it never makes anything blurrier.
inline float signedBlur(float u, float uFocus, float tolerance)
{
    const float delta = uFocus - u;
    const float beyond = std::fabs(delta) - tolerance;

    if (beyond <= 0.f) {
        return 0.f;
    }

    return delta > 0.f ? beyond : -beyond;
}

// Blur radius, over the frame diagonal, of a point at infinity with focus on
// the nearest thing, at Amount 100 on the reference lens. Amount 50 is about
// what a 50mm f/1.4 gives a head-and-shoulders portrait.
constexpr float kMaxRadiusOverDiagonal = 0.045f;

// Tilted focus plane (a tilt lens, the miniature look): no depth map, the
// plane of focus cuts the picture along a line and everything is as far out
// of focus as it is far from that line. Returns the place of full-frame
// point (x, y) on the same scale signedBlur reads, focus at 0: +1 half a
// diagonal away on the far side (up the frame at angle 0), -1 on the near.
inline float planeOffset(double x, double y, double lineX, double lineY, double angleDegrees, double diagonal)
{
    const double a = angleDegrees * 3.14159265358979323846 / 180.0;
    const double distance = (x - lineX) * std::sin(a) - (y - lineY) * std::cos(a);
    return static_cast<float>(distance / std::max(1.0, 0.5 * diagonal));
}

// Depth of field slider (0..100) to tolerance in inverse distance.
inline float toleranceOf(int range)
{
    // Keep the established default at 30. Give narrow focus bands finer
    // control and let the far end reach the entire inverse-depth interval.
    const float t = std::min(100, std::max(0, range)) / 100.f;
    if (t <= .30f) return t * (.08f + .4f * t);
    const float wide = (t - .30f) / .70f;
    return .06f + wide * (.224f + .716f * wide);
}

// Stopping down deepens what is in focus, on top of shrinking the discs. On a
// lens the depth goes with the f-number. Here the discs' own shrinking already
// gives part of that, so the sharp stretch grows with its square root, and by
// a little even where the slider asks for none. From f/1.4: faster lenses keep
// the slider's own depth.
inline float toleranceAt(int range, float fNumber)
{
    const float growth = std::sqrt(std::max(1.f, fNumber / kReferenceAperture));
    return std::min(1.f, toleranceOf(range) * growth + .02f * (growth - 1.f));
}

} // namespace lenscharacter

} // namespace rtengine
