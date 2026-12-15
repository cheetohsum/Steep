// Standalone C++14 regression tests. No GTK, photo library or application startup.
// Release build checks must exercise the assertions too.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../rtgui/autoeditlook.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using Style = SteepAutoLook::Style;
using Mode = SteepAutoEditMode;
using namespace steep::autograde;

int main()
{
    SteepAutoLook defaults;
    auto changed = defaults;
    for (auto field : {&SteepAutoLook::strength, &SteepAutoLook::midtones,
                       &SteepAutoLook::whiteBalance, &SteepAutoLook::shadows,
                       &SteepAutoLook::highlights, &SteepAutoLook::curve}) {
        changed = defaults;
        --(changed.*field);
        assert(!defaults.sameTone(changed));
    }
    changed = defaults;
    changed.light = SteepAutoLook::Lighting::Dark;
    assert(!defaults.sameTone(changed));
    changed = defaults;
    changed.style = Style::Night;
    changed.grade = 40;
    changed.film = 60;
    changed.separation = 120;
    changed.halation = 0;
    changed.skin = 50;
    assert(defaults.sameTone(changed));
    changed.strength = 50;
    assert(changed.gradeAmount(Mode::Neutral) == 0);
    assert(changed.filmAmount(Mode::Neutral) == 0);
    assert(changed.gradeAmount(Mode::GradeFilm) == 0);
    assert(changed.filmAmount(Mode::Grade) == 0);
    assert(changed.gradeAmount(Mode::GradedFilm) == 0.2);
    assert(changed.filmAmount(Mode::GradedFilm) == 0.3);
    changed.grade = 0;
    assert(changed.gradeAmount(Mode::GradedFilm) == 0);
    assert(changed.filmAmount(Mode::GradedFilm) == changed.filmAmount(Mode::GradeFilm));
    changed.strength = 0;
    assert(changed.filmAmount(Mode::GradedFilm) == 0);

    for (auto mode : {Mode::GradeFilm, Mode::GradedFilm}) {
        assert(defaults.grainStrength(mode) == 0);
        auto filmLook = defaults;
        filmLook.grainEnabled = true;
        assert(filmLook.grainStrength(mode) == 20);
        assert(filmLook.grainStrength(Mode::Grade) == 0);
        assert(filmLook.grainStrength(Mode::Neutral) == 0);
        filmLook.grain = 50;
        filmLook.film = 60;
        assert(defaults.sameTone(filmLook));
        filmLook.strength = 50;
        assert(filmLook.grainStrength(mode) == 15);
        filmLook.film = 0;
        assert(filmLook.grainStrength(mode) == 0);
        filmLook.film = 100;
        filmLook.strength = 0;
        assert(filmLook.grainStrength(mode) == 0);
    }

    const AutoSceneScores ambiguous{0.2, 0.2, 0.2, 0.2, 0.2};
    assert(weights({}, Style::Adaptive)[0] == 1);
    assert(weights(ambiguous, Style::Adaptive)[0] > 0.5);
    for (int i = 1; i < int(Style::Count); ++i) {
        const auto fixed = weights(ambiguous, static_cast<Style>(i));
        for (unsigned j = 0; j < fixed.size(); ++j) {
            assert(fixed[j] == (j == unsigned(i - 1) ? 1.0 : 0.0));
        }
    }
    for (int i = 0; i <= 100; ++i) {
        for (int j = 0; j <= 100; ++j) {
            const auto mix = weights({i / 100., j / 100., 0, 0, 0}, Style::Adaptive);
            assert(std::abs(mix[0] + mix[1] + mix[2] - 1.0) < 1e-10);
            assert(mix[0] >= 0 && mix[1] >= 0 && mix[2] >= 0);
            if (i > j) assert(mix[1] > mix[2]);
        }
    }

    assert(allowSlide(0.001, 0.10, 0));
    assert(!allowSlide(0.02, 0.10, 0));
    assert(!allowSlide(0.001, 0.20, 0));
    assert(!allowSlide(0.001, 0.10, 0.75));

    const auto plain = colorLimits(defaults, 0.2, 0, 0, 0);
    const auto face = colorLimits(defaults, 0.2, 1, 0, 0);
    const auto hot = colorLimits(defaults, 0.2, 0, 0.03, 0);
    assert(face.midtones < face.shadows && face.shadows < plain.shadows);
    assert(hot.highlights < plain.highlights && hot.shadows == plain.shadows);
    assert(colorLimits(defaults, 0.6, 0, 0, 0).chroma < plain.chroma);
    assert(colorLimits(defaults, 0, 0, 0, 0).chroma == 0);
    changed.skin = 0;
    assert(colorLimits(changed, 0.2, 1, 0, 0).midtones == plain.midtones);
    assert(colorLimits(changed, 0, 0, 0, 0).chroma > 0);
    changed.style = Style::Natural;
    assert(colorLimits(changed, 0.2, 0, 0, 0).chroma < plain.chroma);
    std::puts("Auto Edit look tests passed");
}
