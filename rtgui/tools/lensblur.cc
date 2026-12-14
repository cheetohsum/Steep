/** -*- C++ -*-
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
#include "lensblur.h"

#include <algorithm>

#include "editwidgets.h"
#include "eventmapper.h"
#include "rtimage.h"

#include "rtengine/lenscharacter.h"
#ifdef RT_AI_MASKING
#include "rtengine/aimaskinput.h"
#endif
#include "rtengine/procparams.h"

using namespace rtengine;
using namespace rtengine::procparams;

const Glib::ustring LensBlur::TOOL_NAME = "lensblur";

namespace
{
constexpr const char *kLensGroupPrefix = "group:";

bool isLensGroup(const Glib::ustring &id)
{
    return id.compare(0, 6, kLensGroupPrefix) == 0;
}
}

Gdk::RGBA lensHeadingColour(Gtk::Widget &widget)
{
    Gdk::RGBA colour;
    if (!widget.get_style_context()->lookup_color("steep_text_dim", colour)) {
        colour.set_rgba(0.62, 0.64, 0.68, 1.0);
    }
    return colour;
}

LensBlur::LensBlur(): FoldableToolPanel(this, TOOL_NAME, M("TP_LENSBLUR_LABEL"), false, true),
    EditSubscriber(ET_OBJECTS), focusX(-1.0), focusY(-1.0), model(2)
{
    // RGBCURVE: the depth model changes the image the curves are applied to.
    auto m = ProcEventMapper::getInstance();
    EvLensBlurEnabled = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_ENABLED");
    EvLensBlurAmount = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_AMOUNT");
    EvLensBlurShape = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_SHAPE");
    EvLensBlurCatEye = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_CATEYE");
    EvLensBlurBokeh = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_BOKEH");
    EvLensBlurDepth = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_DEPTH");
    EvLensBlurRange = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_RANGE");
    EvLensBlurLens = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_LENS");
    EvLensBlurAperture = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_APERTURE");
    EvLensBlurFocusPoint = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_FOCUSPOINT");
    EvLensBlurFocusMode = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_FOCUSMODE");
    EvLensBlurPlaneAngle = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_PLANEANGLE");
    EvLensBlurGlow = m->newEvent(RGBCURVE, "HISTORY_MSG_LENSBLUR_GLOW");

    auto *summaryBox = getSummaryBox();

    bokehExpanded = false;
    focusExpanded = false;
    shapeUpdating = false;

    // The lens the blur is drawn by. "Custom" leaves the disc to the shape
    // buttons and the cat eye slider below.
    // The lenses are listed by family under a heading row each; a heading is
    // greyed and cannot be chosen.
    lens = Gtk::manage(new MyComboBoxText());
    lens->append("", M("TP_LENSBLUR_LENS_CUSTOM"));
    static const char *const familyKeys[rtengine::lenscharacter::kFamilyCount] = {
        "TP_LENSBLUR_LENSGROUP_MODERN", "TP_LENSBLUR_LENSGROUP_SMOOTH", "TP_LENSBLUR_LENSGROUP_FASTCLASSIC",
        "TP_LENSBLUR_LENSGROUP_VINTAGE", "TP_LENSBLUR_LENSGROUP_CINESPECIAL"
    };
    for (int f = 0; f < rtengine::lenscharacter::kFamilyCount; ++f) {
        lens->append(Glib::ustring::compose("%1%2", kLensGroupPrefix, f), M(familyKeys[f]));
        for (const auto &character : rtengine::lenscharacter::all()) {
            if (static_cast<int>(character.family) == f) {
                lens->append(character.id, character.label);
            }
        }
    }
    {
        const auto cells = lens->get_cells();
        auto *text = cells.empty() ? nullptr : dynamic_cast<Gtk::CellRendererText *>(cells.front());
        if (text) {
            // A greyed row alone is too faint to read as a heading: it takes
            // the theme's secondary text colour, bold and a little smaller,
            // with some air above it.
            const Gdk::RGBA headingColour = lensHeadingColour(*lens);
            lens->set_cell_data_func(*text, [text, headingColour](const Gtk::TreeModel::const_iterator &it) {
                Glib::ustring id;
                it->get_value(1, id);
                const bool heading = isLensGroup(id);
                text->property_sensitive() = !heading;
                text->property_weight() = heading ? Pango::WEIGHT_BOLD : Pango::WEIGHT_NORMAL;
                text->property_scale() = heading ? 0.85 : 1.0;
                text->property_xpad() = heading ? 2 : 10;
                text->property_ypad() = heading ? 5 : 2;
                if (heading) {
                    text->property_foreground_rgba() = headingColour;
                } else {
                    text->property_foreground_set() = false;
                }
            });
        }
    }
    lens->set_active_id("");
    lastLens = "";
    lens->set_tooltip_text(M("TP_LENSBLUR_LENS_TOOLTIP"));
    lensConn = lens->signal_changed().connect(sigc::mem_fun(*this, &LensBlur::lensChanged));
    auto *lensRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    auto *lensLabel = Gtk::manage(new Gtk::Label(M("TP_LENSBLUR_LENS")));
    lensLabel->set_halign(Gtk::ALIGN_START);
    lensRow->pack_start(*lensLabel, Gtk::PACK_SHRINK);
    lensRow->pack_start(*lens, Gtk::PACK_EXPAND_WIDGET);
    summaryBox->pack_start(*lensRow, Gtk::PACK_SHRINK);

    // Main blur amount slider
    amount = Gtk::manage(new Adjuster(M("TP_LENSBLUR_AMOUNT"), 0., 100., 1., 0.));
    amount->setAdjusterListener(this);
    amount->set_tooltip_text(M("TP_LENSBLUR_AMOUNT_TOOLTIP"));
    summaryBox->pack_start(*amount);

    aperture = Gtk::manage(new Adjuster(M("TP_LENSBLUR_APERTURE"), 0.95, 22., 0.05, 1.4));
    aperture->setAdjusterListener(this);
    aperture->set_tooltip_text(M("TP_LENSBLUR_APERTURE_TOOLTIP"));
    summaryBox->pack_start(*aperture);

    // --- Bokeh section (clickable header) ---
    bokehHeader = Gtk::manage(new SectionHeader(M("TP_LENSBLUR_BOKEH_SECTION")));
    bokehHeader->set_halign(Gtk::ALIGN_FILL);
    bokehHeader->set_hexpand(true);
    bokehHeader->set_margin_top(8);
    bokehHeader->set_margin_bottom(2);
    bokehHeader->setOnToggled([this](bool) { toggleBokeh(); });
    summaryBox->pack_start(*bokehHeader, Gtk::PACK_SHRINK);

    // Bokeh content (hidden by default)
    bokehContent = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    bokehContent->set_no_show_all(true);

    // Bokeh shape icon buttons
    Gtk::Box *shapeBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 1));
    shapeBox->set_halign(Gtk::ALIGN_CENTER);

    shapeCircle = Gtk::manage(new Gtk::ToggleButton());
    shapeCircle->add(*Gtk::manage(new RTImage("bokeh-circle", Gtk::ICON_SIZE_BUTTON)));
    shapeCircle->set_tooltip_text(M("TP_LENSBLUR_SHAPE_CIRCLE"));
    shapeCircle->set_active(true);
    shapeCircle->set_relief(Gtk::RELIEF_NONE);

    shape5blade = Gtk::manage(new Gtk::ToggleButton());
    shape5blade->add(*Gtk::manage(new RTImage("bokeh-5blade", Gtk::ICON_SIZE_BUTTON)));
    shape5blade->set_tooltip_text(M("TP_LENSBLUR_SHAPE_5BLADE"));
    shape5blade->set_relief(Gtk::RELIEF_NONE);

    shape6blade = Gtk::manage(new Gtk::ToggleButton());
    shape6blade->add(*Gtk::manage(new RTImage("bokeh-6blade", Gtk::ICON_SIZE_BUTTON)));
    shape6blade->set_tooltip_text(M("TP_LENSBLUR_SHAPE_6BLADE"));
    shape6blade->set_relief(Gtk::RELIEF_NONE);

    shape7blade = Gtk::manage(new Gtk::ToggleButton());
    shape7blade->add(*Gtk::manage(new RTImage("bokeh-7blade", Gtk::ICON_SIZE_BUTTON)));
    shape7blade->set_tooltip_text(M("TP_LENSBLUR_SHAPE_7BLADE"));
    shape7blade->set_relief(Gtk::RELIEF_NONE);

    shape8blade = Gtk::manage(new Gtk::ToggleButton());
    shape8blade->add(*Gtk::manage(new RTImage("bokeh-8blade", Gtk::ICON_SIZE_BUTTON)));
    shape8blade->set_tooltip_text(M("TP_LENSBLUR_SHAPE_8BLADE"));
    shape8blade->set_relief(Gtk::RELIEF_NONE);

    shapeBox->pack_start(*shapeCircle, Gtk::PACK_SHRINK);
    shapeBox->pack_start(*shape5blade, Gtk::PACK_SHRINK);
    shapeBox->pack_start(*shape6blade, Gtk::PACK_SHRINK);
    shapeBox->pack_start(*shape7blade, Gtk::PACK_SHRINK);
    shapeBox->pack_start(*shape8blade, Gtk::PACK_SHRINK);
    bokehContent->pack_start(*shapeBox, Gtk::PACK_SHRINK);

    shapeCircle->signal_toggled().connect(sigc::bind(sigc::mem_fun(*this, &LensBlur::shapeToggled), shapeCircle, Glib::ustring("circle")));
    shape5blade->signal_toggled().connect(sigc::bind(sigc::mem_fun(*this, &LensBlur::shapeToggled), shape5blade, Glib::ustring("5blade")));
    shape6blade->signal_toggled().connect(sigc::bind(sigc::mem_fun(*this, &LensBlur::shapeToggled), shape6blade, Glib::ustring("6blade")));
    shape7blade->signal_toggled().connect(sigc::bind(sigc::mem_fun(*this, &LensBlur::shapeToggled), shape7blade, Glib::ustring("7blade")));
    shape8blade->signal_toggled().connect(sigc::bind(sigc::mem_fun(*this, &LensBlur::shapeToggled), shape8blade, Glib::ustring("8blade")));

    cateye = Gtk::manage(new Adjuster(M("TP_LENSBLUR_CATEYE"), 0., 100., 1., 0.));
    cateye->setAdjusterListener(this);
    bokehContent->pack_start(*cateye);

    bokeh = Gtk::manage(new Adjuster(M("TP_LENSBLUR_BOKEH"), 0., 100., 1., 50.));
    bokeh->setAdjusterListener(this);
    bokehContent->pack_start(*bokeh);

    glow = Gtk::manage(new Adjuster(M("TP_LENSBLUR_GLOW"), 0., 100., 1., 0.));
    glow->setAdjusterListener(this);
    glow->set_tooltip_text(M("TP_LENSBLUR_GLOW_TOOLTIP"));
    bokehContent->pack_start(*glow);

    summaryBox->pack_start(*bokehContent, Gtk::PACK_SHRINK);

    // --- Focus Range section (clickable header) ---
    focusHeader = Gtk::manage(new SectionHeader(M("TP_LENSBLUR_FOCUSRANGE_SECTION")));
    focusHeader->set_halign(Gtk::ALIGN_FILL);
    focusHeader->set_hexpand(true);
    focusHeader->set_margin_top(8);
    focusHeader->set_margin_bottom(2);
    focusHeader->setOnToggled([this](bool) { toggleFocus(); });
    summaryBox->pack_start(*focusHeader, Gtk::PACK_SHRINK);

    // Focus controls open directly beneath the tool heading.
    focusContent = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    focusContent->set_no_show_all(true);

    // What decides how far out of focus each part of the picture is.
    focusMode = Gtk::manage(new MyComboBoxText());
    focusMode->append("0", M("TP_LENSBLUR_FOCUSMODE_DEPTH"));
    focusMode->append("1", M("TP_LENSBLUR_FOCUSMODE_PLANE"));
    focusMode->set_active_id("0");
    focusMode->set_tooltip_text(M("TP_LENSBLUR_FOCUSMODE_TOOLTIP"));
    focusModeConn = focusMode->signal_changed().connect(sigc::mem_fun(*this, &LensBlur::focusModeChanged));
    focusMode->set_hexpand(true);

    // Focus point: click or drag on the photo while the button is down.
    auto *pickRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    pickFocus = Gtk::manage(new Gtk::ToggleButton(M("TP_LENSBLUR_PICKFOCUS")));
    pickFocus->set_image(*Gtk::manage(new RTImage("crosshair-adjust", Gtk::ICON_SIZE_BUTTON)));
    pickFocus->set_always_show_image(true);
    pickFocus->set_tooltip_text(M("TP_LENSBLUR_PICKFOCUS_TOOLTIP"));
    pickConn = pickFocus->signal_toggled().connect(sigc::mem_fun(*this, &LensBlur::pickToggled));
    clearFocus = Gtk::manage(new Gtk::Button());
    clearFocus->set_image(*Gtk::manage(new RTImage("group-reset", Gtk::ICON_SIZE_BUTTON)));
    clearFocus->get_accessible()->set_name(M("TP_LENSBLUR_CLEARFOCUS"));
    clearFocus->set_tooltip_text(M("TP_LENSBLUR_CLEARFOCUS_TOOLTIP"));
    clearFocus->signal_clicked().connect(sigc::mem_fun(*this, &LensBlur::clearFocusPoint));
    pickRow->pack_start(*focusMode, Gtk::PACK_EXPAND_WIDGET);
    pickRow->pack_start(*pickFocus, Gtk::PACK_SHRINK);
    pickRow->pack_start(*clearFocus, Gtk::PACK_SHRINK);
    focusContent->pack_start(*pickRow, Gtk::PACK_SHRINK);

    depth = Gtk::manage(new Adjuster(M("TP_LENSBLUR_DEPTH"), 0., 100., 1., 50.));
    depth->setAdjusterListener(this);
    std::vector<GradientMilestone> depthGrad;
    depthGrad.push_back(GradientMilestone(0.0, 0.15, 0.15, 0.15));
    depthGrad.push_back(GradientMilestone(1.0, 0.85, 0.85, 0.85));
    depth->setSliderGradient(depthGrad);
    depth->set_tooltip_text(M("TP_LENSBLUR_DEPTH_TOOLTIP"));
    focusContent->pack_start(*depth);

    nearFarBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL));
    Gtk::Label *nearLabel = Gtk::manage(new Gtk::Label(M("TP_LENSBLUR_NEAR")));
    nearLabel->set_halign(Gtk::ALIGN_START);
    nearLabel->get_style_context()->add_class("dim-label");
    Gtk::Label *farLabel = Gtk::manage(new Gtk::Label(M("TP_LENSBLUR_FAR")));
    farLabel->set_halign(Gtk::ALIGN_END);
    farLabel->get_style_context()->add_class("dim-label");
    nearFarBox->pack_start(*nearLabel, Gtk::PACK_EXPAND_WIDGET);
    nearFarBox->pack_end(*farLabel, Gtk::PACK_EXPAND_WIDGET);
    focusContent->pack_start(*nearFarBox, Gtk::PACK_SHRINK);

    range = Gtk::manage(new Adjuster(M("TP_LENSBLUR_RANGE"), 0., 100., 1., 30.));
    range->setAdjusterListener(this);
    range->set_tooltip_text(M("TP_LENSBLUR_RANGE_TOOLTIP"));
    focusContent->pack_start(*range);

    planeAngle = Gtk::manage(new Adjuster(M("TP_LENSBLUR_PLANEANGLE"), -90., 90., 1., 0.));
    planeAngle->setAdjusterListener(this);
    planeAngle->set_tooltip_text(M("TP_LENSBLUR_PLANEANGLE_TOOLTIP"));
    focusContent->pack_start(*planeAngle);

    summaryBox->pack_start(*focusContent, Gtk::PACK_SHRINK);
    summaryBox->reorder_child(*focusHeader, 0);
    summaryBox->reorder_child(*focusContent, 1);
    summaryBox->show_all();
    toggleFocus();

    // On the photo: a ring where focus was placed, and the whole frame as
    // the place to click.
    Circle *ring = new Circle();
    ring->datum = Geometry::IMAGE;
    ring->radiusInImageSpace = false;
    ring->radius = 9;
    ring->filled = false;
    ring->innerLineWidth = 2;
    EditSubscriber::visibleGeometry.push_back(ring);
    Circle *dot = new Circle();
    dot->datum = Geometry::IMAGE;
    dot->radiusInImageSpace = false;
    dot->radius = 2;
    dot->filled = true;
    EditSubscriber::visibleGeometry.push_back(dot);
    // The line of focus of a tilted plane.
    Line *focusLine = new Line();
    focusLine->datum = Geometry::IMAGE;
    focusLine->innerLineWidth = 2;
    EditSubscriber::visibleGeometry.push_back(focusLine);

    EditRectangle *frame = new EditRectangle();
    frame->datum = Geometry::IMAGE;
    frame->filled = true;
    EditSubscriber::mouseOverGeometry.push_back(frame);
    for (int side = 0; side < 2; ++side) {
        auto* grip = new Circle();
        grip->datum = Geometry::IMAGE;
        grip->radiusInImageSpace = false;
        grip->radius = 6;
        grip->innerLineWidth = 2;
        grip->filled = true;
        grip->setVisible(false);
        visibleGeometry.push_back(grip);
        auto* hit = new Circle();
        hit->datum = Geometry::IMAGE;
        hit->radiusInImageSpace = false;
        hit->radius = 13;
        hit->filled = true;
        hit->setHoverable(false);
        mouseOverGeometry.push_back(hit);
    }
    for (int side = 0; side < 2; ++side) {
        auto* arm = new Line();
        arm->datum = Geometry::IMAGE;
        arm->innerLineWidth = 10;
        arm->setHoverable(false);
        mouseOverGeometry.push_back(arm);
    }

#ifdef RT_AI_MASKING
    // Opening the depth controls gives session construction a head start
    // without starting any analysis on unrelated photos.
    amount->signal_map().connect([this]() {
        if (!batchMode && getExpanded() && !planeMode()) {
            warmSceneDepthModel();
        }
    });
#endif
    updateSensitivity();
}

LensBlur::~LensBlur()
{
    for (auto *g : visibleGeometry) {
        delete g;
    }
    for (auto *g : mouseOverGeometry) {
        delete g;
    }
}

bool LensBlur::planeMode() const
{
    return focusMode->get_active_id() == "1";
}

void LensBlur::focusModeChanged()
{
#ifdef RT_AI_MASKING
    if (!batchMode && !planeMode()) {
        warmSceneDepthModel();
    }
#endif
    updateSensitivity();
    updateGeometry();
    model = 2;
    autoEnable();
    if (listener && getEnabled()) {
        listener->panelChanged(EvLensBlurFocusMode, focusMode->get_active_text());
    }
}

void LensBlur::lensChanged()
{
    // A heading is not a lens: put the last real choice back.
    if (isLensGroup(lens->get_active_id())) {
        lensConn.block(true);
        lens->set_active_id(lastLens);
        lensConn.block(false);
        return;
    }
    lastLens = lens->get_active_id();
    updateSensitivity();
    model = 2;
    autoEnable();
    if (listener && getEnabled()) {
        listener->panelChanged(EvLensBlurLens, lens->get_active_text());
    }
}

// The shape buttons and the cat eye belong to the Custom lens; a named lens
// brings its own.
void LensBlur::updateSensitivity()
{
    const bool custom = lens->get_active_id().empty();
    Gtk::ToggleButton *allBtns[] = {shapeCircle, shape5blade, shape6blade, shape7blade, shape8blade};
    for (auto *b : allBtns) {
        b->set_sensitive(custom);
    }
    cateye->set_sensitive(custom);
    glow->set_sensitive(custom);
    clearFocus->set_sensitive(focusX >= 0.0 && focusY >= 0.0);
    // Show only the controls that affect the current focus mode.
    const bool plane = planeMode();
    depth->set_visible(!plane);
    nearFarBox->set_visible(!plane);
    planeAngle->set_visible(plane);
}

void LensBlur::setEditProvider(EditDataProvider *provider)
{
    EditSubscriber::setEditProvider(provider);
}

void LensBlur::pickToggled()
{
    rotatingPlane = false;
    if (pickFocus->get_active()) {
        subscribe();
        updateGeometry();
    } else {
        action = Action::NONE;
        unsubscribe();
    }
}

void LensBlur::switchOffEditMode()
{
    rotatingPlane = false;
    if (pickFocus->get_active()) {
        const bool wasBlocked = pickConn.block(true);
        pickFocus->set_active(false);
        if (!wasBlocked) {
            pickConn.block(false);
        }
    }
    EditSubscriber::switchOffEditMode();
}

void LensBlur::updateGeometry()
{
    EditDataProvider *provider = getEditProvider();
    if (!provider) {
        return;
    }

    int imW = 0, imH = 0;
    provider->getImageSize(imW, imH);
    if (imW <= 0 || imH <= 0) {
        return;
    }

    const bool placed = focusX >= 0.0 && focusY >= 0.0;
    const rtengine::Coord centre(static_cast<int>((placed ? focusX : .5) * imW),
                                 static_cast<int>((placed ? focusY : .5) * imH));
    for (int i = 0; i < 2; ++i) {
        static_cast<Circle*>(visibleGeometry.at(i))->center = centre;
        visibleGeometry.at(i)->setVisible(placed || planeMode());
    }
    {
        // Through the focus point, or the middle of the frame, across it.
        Line *focusLine = static_cast<Line*>(visibleGeometry.at(2));
        const double cx = (placed ? focusX : 0.5) * imW;
        const double cy = (placed ? focusY : 0.5) * imH;
        const double a = planeAngle->getValue() * rtengine::RT_PI / 180.0;
        const double reach = std::sqrt(double(imW) * imW + double(imH) * imH);
        focusLine->begin = rtengine::Coord(static_cast<int>(cx - reach * std::cos(a)), static_cast<int>(cy - reach * std::sin(a)));
        focusLine->end = rtengine::Coord(static_cast<int>(cx + reach * std::cos(a)), static_cast<int>(cy + reach * std::sin(a)));
        focusLine->setVisible(planeMode());
        // Intersect each ray with the frame. Keep a grip reachable even
        // when focus is off-centre or the line is nearly vertical.
        for (int side = 0; side < 2; ++side) {
            const double dx = (side ? 1 : -1) * std::cos(a);
            const double dy = (side ? 1 : -1) * std::sin(a);
            double span = reach;
            if (std::abs(dx) > 1e-8) span = std::min(span, (dx < 0. ? -cx : imW - cx) / dx);
            if (std::abs(dy) > 1e-8) span = std::min(span, (dy < 0. ? -cy : imH - cy) / dy);
            const double r = std::min(.28 * reach, .75 * span);
            const rtengine::Coord point(int(cx + r * dx), int(cy + r * dy));
            auto* grip = static_cast<Circle*>(visibleGeometry.at(3 + side));
            auto* hit = static_cast<Circle*>(mouseOverGeometry.at(1 + side));
            const bool show = planeMode() && r > .035 * reach;
            grip->center = hit->center = point;
            grip->setVisible(show);
            hit->setHoverable(show);
            auto* arm = static_cast<Line*>(mouseOverGeometry.at(3 + side));
            arm->begin = rtengine::Coord(int(cx + .45 * r * dx), int(cy + .45 * r * dy));
            arm->end = rtengine::Coord(int(cx + span * dx), int(cy + span * dy));
            arm->setHoverable(show);
        }
    }
    static_cast<EditRectangle*>(mouseOverGeometry.at(0))->setXYWH(0, 0, imW, imH);
}

void LensBlur::setFocusPoint(double x, double y, bool notify)
{
    focusX = x < 0.0 ? -1.0 : std::min(1.0, x);
    focusY = y < 0.0 ? -1.0 : std::min(1.0, y);
    updateGeometry();
    updateSensitivity();

    if (notify) {
        model = 2;
        autoEnable();
        if (listener && getEnabled()) {
            listener->panelChanged(EvLensBlurFocusPoint,
                                   focusX >= 0.0 ? Glib::ustring::compose("%1%%, %2%%",
                                                                           static_cast<int>(focusX * 100.0 + 0.5),
                                                                           static_cast<int>(focusY * 100.0 + 0.5))
                                                 : M("TP_LENSBLUR_FOCUSPOINT_NONE"));
        }
    }
}

void LensBlur::clearFocusPoint()
{
    if (focusX >= 0.0 || focusY >= 0.0) {
        setFocusPoint(-1.0, -1.0, true);
    }
}

CursorShape LensBlur::getCursor(int objectID, int xPos, int yPos) const
{
    return planeMode() && objectID > 0 ? CSMoveRotate : CSCrosshair;
}

bool LensBlur::button1Pressed(int modifierKey)
{
    EditDataProvider *provider = getEditProvider();
    if (!provider || provider->getObject() < 0) {
        return false;
    }

    int imW = 0, imH = 0;
    provider->getImageSize(imW, imH);
    if (imW <= 0 || imH <= 0) {
        return false;
    }

    rotatingPlane = planeMode() && provider->getObject() > 0;
    if (rotatingPlane) {
        startPlaneAngle = planeAngle->getValue();
    } else {
        setFocusPoint(std::max(0.0, double(provider->posImage.x) / imW),
                      std::max(0.0, double(provider->posImage.y) / imH), true);
    }
    EditSubscriber::action = EditSubscriber::Action::DRAGGING;
    return true;
}

bool LensBlur::drag1(int modifierKey)
{
    EditDataProvider *provider = getEditProvider();
    if (!provider) {
        return false;
    }

    int imW = 0, imH = 0;
    provider->getImageSize(imW, imH);
    if (imW <= 0 || imH <= 0) {
        return false;
    }

    if (rotatingPlane) {
        const bool placed = focusX >= 0. && focusY >= 0.;
        const double x = provider->posImage.x - (placed ? focusX : .5) * imW;
        const double y = provider->posImage.y - (placed ? focusY : .5) * imH;
        const double u = x + provider->deltaImage.x;
        const double v = y + provider->deltaImage.y;
        if (u*u + v*v < 4.) return true;
        // Angle from the original pointer vector keeps either handle
        // anchored without snapping to the centre of its hit target.
        double angle = startPlaneAngle + std::atan2(x*v - y*u, x*u + y*v) * 180. / rtengine::RT_PI;
        while (angle > 90.) angle -= 180.;
        while (angle < -90.) angle += 180.;
        angle = std::round(angle);
        if (angle != planeAngle->getValue()) {
            planeAngle->setValue(angle);
            adjusterChanged(planeAngle, angle);
        }
        return true;
    }
    // From where the button went down, not from the last motion.
    setFocusPoint(std::max(0.0, double(provider->posImage.x + provider->deltaImage.x) / imW),
                  std::max(0.0, double(provider->posImage.y + provider->deltaImage.y) / imH), true);
    return true;
}

bool LensBlur::button1Released()
{
    rotatingPlane = false;
    EditSubscriber::action = EditSubscriber::Action::NONE;
    return true;
}

void LensBlur::shapeToggled(Gtk::ToggleButton *btn, const Glib::ustring &shapeName)
{
    if (shapeUpdating) {
        return;
    }

    if (!btn->get_active()) {
        // Clicking the shape already chosen would leave none lit; the
        // aperture always has a shape, so keep it on.
        shapeUpdating = true;
        btn->set_active(true);
        shapeUpdating = false;
        return;
    }

    shapeUpdating = true;

    // Deactivate all other shape buttons
    Gtk::ToggleButton *allBtns[] = {shapeCircle, shape5blade, shape6blade, shape7blade, shape8blade};
    for (auto *b : allBtns) {
        if (b != btn) {
            b->set_active(false);
        }
    }

    shapeUpdating = false;

    autoEnable();
    if (listener && getEnabled()) {
        listener->panelChanged(EvLensBlurShape, shapeName);
    }
}

void LensBlur::read(const ProcParams *pp, const ParamsEdited *pedited)
{
    disableListener();

    if (pedited) {
        amount->setEditedState(pedited->lensBlur.amount ? Edited : UnEdited);
        cateye->setEditedState(pedited->lensBlur.cateye ? Edited : UnEdited);
        bokeh->setEditedState(pedited->lensBlur.bokeh ? Edited : UnEdited);
        depth->setEditedState(pedited->lensBlur.depth ? Edited : UnEdited);
        range->setEditedState(pedited->lensBlur.range ? Edited : UnEdited);
        aperture->setEditedState(pedited->lensBlur.aperture ? Edited : UnEdited);
        glow->setEditedState(pedited->lensBlur.glow ? Edited : UnEdited);
        planeAngle->setEditedState(pedited->lensBlur.planeAngle ? Edited : UnEdited);
        set_inconsistent(multiImage && !pedited->lensBlur.enabled);
    }

    setEnabled(pp->lensBlur.enabled);
    amount->setValue(pp->lensBlur.amount);
    cateye->setValue(pp->lensBlur.cateye);
    bokeh->setValue(pp->lensBlur.bokeh);
    depth->setValue(pp->lensBlur.depth);
    range->setValue(pp->lensBlur.range);
    aperture->setValue(pp->lensBlur.aperture);
    glow->setValue(pp->lensBlur.glow);
    planeAngle->setValue(pp->lensBlur.planeAngle);
    {
        const bool wasBlocked = focusModeConn.block(true);
        focusMode->set_active_id(pp->lensBlur.focusMode == 1 ? "1" : "0");
        if (!wasBlocked) {
            focusModeConn.block(false);
        }
    }
    model = pp->lensBlur.model;
    {
        const bool wasBlocked = lensConn.block(true);
        lens->set_active_id(pp->lensBlur.lens);
        if (lens->get_active_row_number() < 0 || isLensGroup(pp->lensBlur.lens)) {
            // A lens this build does not know: draw it as Custom.
            lens->set_active_id("");
        }
        lastLens = lens->get_active_id();
        if (!wasBlocked) {
            lensConn.block(false);
        }
    }
    setFocusPoint(pp->lensBlur.focusX, pp->lensBlur.focusY, false);

    // Light the stored shape without the toggle handler auto-enabling the tool.
    {
        shapeUpdating = true;
        Gtk::ToggleButton *allBtns[] = {shapeCircle, shape5blade, shape6blade, shape7blade, shape8blade};
        for (auto *b : allBtns) {
            b->set_active(false);
        }
        if (pp->lensBlur.shape == "5blade") shape5blade->set_active(true);
        else if (pp->lensBlur.shape == "6blade") shape6blade->set_active(true);
        else if (pp->lensBlur.shape == "7blade") shape7blade->set_active(true);
        else if (pp->lensBlur.shape == "8blade") shape8blade->set_active(true);
        else shapeCircle->set_active(true);
        shapeUpdating = false;
    }

    enableListener();
}

void LensBlur::write(ProcParams *pp, ParamsEdited *pedited)
{
    pp->lensBlur.amount = amount->getValue();
    pp->lensBlur.cateye = cateye->getValue();
    pp->lensBlur.bokeh = bokeh->getValue();
    pp->lensBlur.depth = depth->getValue();
    pp->lensBlur.range = range->getValue();
    pp->lensBlur.aperture = aperture->getValue();
    pp->lensBlur.glow = glow->getValue();
    pp->lensBlur.planeAngle = planeAngle->getValue();
    pp->lensBlur.focusMode = planeMode() ? 1 : 0;
    pp->lensBlur.lens = lens->get_active_id();
    pp->lensBlur.focusX = focusX;
    pp->lensBlur.focusY = focusY;
    pp->lensBlur.model = model;
    pp->lensBlur.enabled = getEnabled();

    if (shape5blade->get_active()) pp->lensBlur.shape = "5blade";
    else if (shape6blade->get_active()) pp->lensBlur.shape = "6blade";
    else if (shape7blade->get_active()) pp->lensBlur.shape = "7blade";
    else if (shape8blade->get_active()) pp->lensBlur.shape = "8blade";
    else pp->lensBlur.shape = "circle";

    if (pedited) {
        pedited->lensBlur.amount = amount->getEditedState();
        pedited->lensBlur.shape = true;
        pedited->lensBlur.cateye = cateye->getEditedState();
        pedited->lensBlur.bokeh = bokeh->getEditedState();
        pedited->lensBlur.depth = depth->getEditedState();
        pedited->lensBlur.range = range->getEditedState();
        pedited->lensBlur.aperture = aperture->getEditedState();
        pedited->lensBlur.glow = glow->getEditedState();
        pedited->lensBlur.planeAngle = planeAngle->getEditedState();
        pedited->lensBlur.focusMode = true;
        pedited->lensBlur.lens = true;
        pedited->lensBlur.focusX = true;
        pedited->lensBlur.focusY = true;
        pedited->lensBlur.model = true;
        pedited->lensBlur.enabled = !get_inconsistent();
    }
}

void LensBlur::setDefaults(const ProcParams *defParams, const ParamsEdited *pedited)
{
    amount->setDefault(defParams->lensBlur.amount);
    cateye->setDefault(defParams->lensBlur.cateye);
    bokeh->setDefault(defParams->lensBlur.bokeh);
    depth->setDefault(defParams->lensBlur.depth);
    range->setDefault(defParams->lensBlur.range);
    aperture->setDefault(defParams->lensBlur.aperture);
    glow->setDefault(defParams->lensBlur.glow);
    planeAngle->setDefault(defParams->lensBlur.planeAngle);

    if (pedited) {
        amount->setDefaultEditedState(pedited->lensBlur.amount ? Edited : UnEdited);
        cateye->setDefaultEditedState(pedited->lensBlur.cateye ? Edited : UnEdited);
        bokeh->setDefaultEditedState(pedited->lensBlur.bokeh ? Edited : UnEdited);
        depth->setDefaultEditedState(pedited->lensBlur.depth ? Edited : UnEdited);
        range->setDefaultEditedState(pedited->lensBlur.range ? Edited : UnEdited);
        aperture->setDefaultEditedState(pedited->lensBlur.aperture ? Edited : UnEdited);
        glow->setDefaultEditedState(pedited->lensBlur.glow ? Edited : UnEdited);
        planeAngle->setDefaultEditedState(pedited->lensBlur.planeAngle ? Edited : UnEdited);
    } else {
        amount->setDefaultEditedState(Irrelevant);
        cateye->setDefaultEditedState(Irrelevant);
        bokeh->setDefaultEditedState(Irrelevant);
        depth->setDefaultEditedState(Irrelevant);
        range->setDefaultEditedState(Irrelevant);
        aperture->setDefaultEditedState(Irrelevant);
        glow->setDefaultEditedState(Irrelevant);
        planeAngle->setDefaultEditedState(Irrelevant);
    }
}

void LensBlur::adjusterChanged(Adjuster *a, double newval)
{
    if (a == aperture || a == glow || a == planeAngle) {
        // Only the depth model has these.
        model = 2;
    }
    if (a == planeAngle) {
        updateGeometry();
    }
    autoEnable();
    if (listener && getEnabled()) {
        if (a == amount) {
            listener->panelChanged(EvLensBlurAmount, a->getTextValue());
        } else if (a == cateye) {
            listener->panelChanged(EvLensBlurCatEye, a->getTextValue());
        } else if (a == bokeh) {
            listener->panelChanged(EvLensBlurBokeh, a->getTextValue());
        } else if (a == depth) {
            listener->panelChanged(EvLensBlurDepth, a->getTextValue());
        } else if (a == range) {
            listener->panelChanged(EvLensBlurRange, a->getTextValue());
        } else if (a == aperture) {
            listener->panelChanged(EvLensBlurAperture, Glib::ustring("f/") + a->getTextValue());
        } else if (a == glow) {
            listener->panelChanged(EvLensBlurGlow, a->getTextValue());
        } else if (a == planeAngle) {
            listener->panelChanged(EvLensBlurPlaneAngle, a->getTextValue());
        }
    }
}

void LensBlur::toggleBokeh()
{
    bokehExpanded = !bokehExpanded;
    if (bokehExpanded) {
        bokehHeader->setExpanded(true);
        bokehContent->set_no_show_all(false);
        bokehContent->show_all();
        bokehContent->set_no_show_all(true);
    } else {
        bokehHeader->setExpanded(false);
        bokehContent->hide();
    }
}

void LensBlur::toggleFocus()
{
    focusExpanded = !focusExpanded;
    if (focusExpanded) {
        focusHeader->setExpanded(true);
        focusContent->set_no_show_all(false);
        focusContent->show_all();
        focusContent->set_no_show_all(true);
        updateSensitivity();
    } else {
        pickFocus->set_active(false);
        focusHeader->setExpanded(false);
        focusContent->hide();
    }
}

void LensBlur::enabledChanged()
{
    if (listener) {
        if (get_inconsistent()) {
            listener->panelChanged(EvLensBlurEnabled, M("GENERAL_UNCHANGED"));
        } else if (getEnabled()) {
            listener->panelChanged(EvLensBlurEnabled, M("GENERAL_ENABLED"));
        } else {
            listener->panelChanged(EvLensBlurEnabled, M("GENERAL_DISABLED"));
        }
    }
}

void LensBlur::setBatchMode(bool batchMode)
{
    ToolPanel::setBatchMode(batchMode);

    amount->showEditedCB();
    cateye->showEditedCB();
    bokeh->showEditedCB();
    depth->showEditedCB();
    range->showEditedCB();
    aperture->showEditedCB();
    glow->showEditedCB();
    planeAngle->showEditedCB();
}
