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
#include "rtengine/procparams.h"

using namespace rtengine;
using namespace rtengine::procparams;

const Glib::ustring LensBlur::TOOL_NAME = "lensblur";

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

    auto *summaryBox = getSummaryBox();

    bokehExpanded = false;
    focusExpanded = false;
    shapeUpdating = false;

    // The lens the blur is drawn by. "Custom" leaves the disc to the shape
    // buttons and the cat eye slider below.
    lens = Gtk::manage(new MyComboBoxText());
    lens->append("", M("TP_LENSBLUR_LENS_CUSTOM"));
    for (const auto &character : rtengine::lenscharacter::all()) {
        lens->append(character.id, character.label);
    }
    lens->set_active_id("");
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

    summaryBox->pack_start(*bokehContent, Gtk::PACK_SHRINK);

    // --- Focus Range section (clickable header) ---
    focusHeader = Gtk::manage(new SectionHeader(M("TP_LENSBLUR_FOCUSRANGE_SECTION")));
    focusHeader->set_halign(Gtk::ALIGN_FILL);
    focusHeader->set_hexpand(true);
    focusHeader->set_margin_top(8);
    focusHeader->set_margin_bottom(2);
    focusHeader->setOnToggled([this](bool) { toggleFocus(); });
    summaryBox->pack_start(*focusHeader, Gtk::PACK_SHRINK);

    // Focus content (hidden by default)
    focusContent = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    focusContent->set_no_show_all(true);

    // Focus point: click or drag on the photo while the button is down.
    auto *pickRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    pickFocus = Gtk::manage(new Gtk::ToggleButton(M("TP_LENSBLUR_PICKFOCUS")));
    pickFocus->set_image(*Gtk::manage(new RTImage("crosshair-adjust", Gtk::ICON_SIZE_BUTTON)));
    pickFocus->set_always_show_image(true);
    pickFocus->set_tooltip_text(M("TP_LENSBLUR_PICKFOCUS_TOOLTIP"));
    pickConn = pickFocus->signal_toggled().connect(sigc::mem_fun(*this, &LensBlur::pickToggled));
    clearFocus = Gtk::manage(new Gtk::Button(M("TP_LENSBLUR_CLEARFOCUS")));
    clearFocus->set_tooltip_text(M("TP_LENSBLUR_CLEARFOCUS_TOOLTIP"));
    clearFocus->signal_clicked().connect(sigc::mem_fun(*this, &LensBlur::clearFocusPoint));
    pickRow->pack_start(*pickFocus, Gtk::PACK_EXPAND_WIDGET);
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

    Gtk::Box *nearFarBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL));
    Gtk::Label *nearLabel = Gtk::manage(new Gtk::Label(M("TP_LENSBLUR_NEAR")));
    nearLabel->set_halign(Gtk::ALIGN_START);
    nearLabel->get_style_context()->add_class("dim-label");
    Gtk::Label *farLabel = Gtk::manage(new Gtk::Label(M("TP_LENSBLUR_FAR")));
    farLabel->set_halign(Gtk::ALIGN_END);
    farLabel->get_style_context()->add_class("dim-label");
    nearFarBox->pack_start(*nearLabel, Gtk::PACK_EXPAND_WIDGET);
    nearFarBox->pack_end(*farLabel, Gtk::PACK_EXPAND_WIDGET);
    nearFarBox->set_margin_top(-2);
    focusContent->pack_start(*nearFarBox, Gtk::PACK_SHRINK);

    range = Gtk::manage(new Adjuster(M("TP_LENSBLUR_RANGE"), 0., 100., 1., 30.));
    range->setAdjusterListener(this);
    focusContent->pack_start(*range);

    summaryBox->pack_start(*focusContent, Gtk::PACK_SHRINK);

    summaryBox->show_all();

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

    EditRectangle *frame = new EditRectangle();
    frame->datum = Geometry::IMAGE;
    frame->filled = true;
    EditSubscriber::mouseOverGeometry.push_back(frame);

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

void LensBlur::lensChanged()
{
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
    clearFocus->set_sensitive(focusX >= 0.0 && focusY >= 0.0);
}

void LensBlur::setEditProvider(EditDataProvider *provider)
{
    EditSubscriber::setEditProvider(provider);
}

void LensBlur::pickToggled()
{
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
    const rtengine::Coord centre(static_cast<int>(focusX * imW), static_cast<int>(focusY * imH));
    for (auto *g : visibleGeometry) {
        static_cast<Circle*>(g)->center = centre;
        g->setVisible(placed);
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
    return CSCrosshair;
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

    setFocusPoint(std::max(0.0, double(provider->posImage.x) / imW),
                  std::max(0.0, double(provider->posImage.y) / imH), true);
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

    // From where the button went down, not from the last motion.
    setFocusPoint(std::max(0.0, double(provider->posImage.x + provider->deltaImage.x) / imW),
                  std::max(0.0, double(provider->posImage.y + provider->deltaImage.y) / imH), true);
    return true;
}

bool LensBlur::button1Released()
{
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
        set_inconsistent(multiImage && !pedited->lensBlur.enabled);
    }

    setEnabled(pp->lensBlur.enabled);
    amount->setValue(pp->lensBlur.amount);
    cateye->setValue(pp->lensBlur.cateye);
    bokeh->setValue(pp->lensBlur.bokeh);
    depth->setValue(pp->lensBlur.depth);
    range->setValue(pp->lensBlur.range);
    aperture->setValue(pp->lensBlur.aperture);
    model = pp->lensBlur.model;
    {
        const bool wasBlocked = lensConn.block(true);
        lens->set_active_id(pp->lensBlur.lens);
        if (lens->get_active_row_number() < 0) {
            // A lens this build does not know: draw it as Custom.
            lens->set_active_id("");
        }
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

    if (pedited) {
        amount->setDefaultEditedState(pedited->lensBlur.amount ? Edited : UnEdited);
        cateye->setDefaultEditedState(pedited->lensBlur.cateye ? Edited : UnEdited);
        bokeh->setDefaultEditedState(pedited->lensBlur.bokeh ? Edited : UnEdited);
        depth->setDefaultEditedState(pedited->lensBlur.depth ? Edited : UnEdited);
        range->setDefaultEditedState(pedited->lensBlur.range ? Edited : UnEdited);
        aperture->setDefaultEditedState(pedited->lensBlur.aperture ? Edited : UnEdited);
    } else {
        amount->setDefaultEditedState(Irrelevant);
        cateye->setDefaultEditedState(Irrelevant);
        bokeh->setDefaultEditedState(Irrelevant);
        depth->setDefaultEditedState(Irrelevant);
        range->setDefaultEditedState(Irrelevant);
        aperture->setDefaultEditedState(Irrelevant);
    }
}

void LensBlur::adjusterChanged(Adjuster *a, double newval)
{
    if (a == aperture) {
        // Only the depth model has an aperture.
        model = 2;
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
    } else {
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
}
