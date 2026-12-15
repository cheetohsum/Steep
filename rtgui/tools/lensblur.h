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
#pragma once

#include "editcallbacks.h"
#include "toolpanel.h"
#include "widgets/basic/adjuster.h"
#include "guiutils.h"

#include <gtkmm.h>
#include <vector>

class MyComboBoxText;

// The colour of a heading row in the lens list (the dropdown and panelshot.cc).
Gdk::RGBA lensHeadingColour(Gtk::Widget &widget);

class LensBlur final : public ToolParamBlock, public AdjusterListener, public FoldableToolPanel,
    public EditSubscriber
{
private:
    Adjuster *amount;
    Adjuster *cateye;
    Adjuster *bokeh;
    Adjuster *depth;
    Adjuster *range;
    Adjuster *aperture;
    Adjuster *glow;
    Adjuster *planeAngle;
    MyComboBoxText *lens;
    sigc::connection lensConn;
    Glib::ustring lastLens;   // the last real lens chosen (a heading row puts it back)

    // Debug rig (panelshot.cc): renders this panel offscreen.
    friend bool runSteepPanelShot();
    // "0": blur from the scene depth map. "1": a tilted focus plane.
    MyComboBoxText *focusMode;
    sigc::connection focusModeConn;
    // Scene depth, no point placed: focus on the detected subject.
    Gtk::CheckButton *focusSubject;
    sigc::connection focusSubjectConn;
    Gtk::Box *nearFarBox;

    // Focus point on the canvas: placed by clicking or dragging on the
    // photo while `pickFocus` is down. Negative = none (the Focus distance
    // slider decides).
    Gtk::ToggleButton *pickFocus;
    Gtk::Button *clearFocus;
    sigc::connection pickConn;
    double focusX;
    double focusY;
    bool rotatingPlane = false;
    double startPlaneAngle = 0.;
    // 1 for a photo saved with the original look; anything changed here
    // that only the depth model has moves it to 2.
    int model;

    // Bokeh shape selector
    std::vector<Gtk::RadioButton*> shapeButtons;
    Glib::ustring shape = "circle";

    // Collapsible section containers
    Gtk::Box *bokehContent;
    Gtk::Box *focusContent;
    SectionHeader *bokehHeader;
    SectionHeader *focusHeader;
    bool bokehExpanded;
    bool focusExpanded;
    bool shapeUpdating;

    rtengine::ProcEvent EvLensBlurEnabled;
    rtengine::ProcEvent EvLensBlurAmount;
    rtengine::ProcEvent EvLensBlurShape;
    rtengine::ProcEvent EvLensBlurCatEye;
    rtengine::ProcEvent EvLensBlurBokeh;
    rtengine::ProcEvent EvLensBlurDepth;
    rtengine::ProcEvent EvLensBlurRange;
    rtengine::ProcEvent EvLensBlurLens;
    rtengine::ProcEvent EvLensBlurAperture;
    rtengine::ProcEvent EvLensBlurFocusPoint;
    rtengine::ProcEvent EvLensBlurFocusMode;
    rtengine::ProcEvent EvLensBlurFocusSubject;
    rtengine::ProcEvent EvLensBlurPlaneAngle;
    rtengine::ProcEvent EvLensBlurGlow;

    void updateShape();
    void shapeToggled(size_t index);
    void toggleBokeh();
    void toggleFocus();
    void lensChanged();
    void focusModeChanged();
    void focusSubjectToggled();
    bool planeMode() const;
    void pickToggled();
    void clearFocusPoint();
    void setFocusPoint(double x, double y, bool notify);
    void updateGeometry();
    void updateSensitivity();

public:
    static const Glib::ustring TOOL_NAME;

    LensBlur();
    ~LensBlur() override;

    void read(const rtengine::procparams::ProcParams *pp, const ParamsEdited *pedited = nullptr) override;
    void write(rtengine::procparams::ProcParams *pp, ParamsEdited *pedited = nullptr) override;
    void setDefaults(const rtengine::procparams::ProcParams *defParams, const ParamsEdited *pedited = nullptr) override;
    void setBatchMode(bool batchMode) override;

    void adjusterChanged(Adjuster *a, double newval) override;
    void enabledChanged() override;

    void setEditProvider(EditDataProvider *provider) override;

    // EditSubscriber interface
    CursorShape getCursor(int objectID, int xPos, int yPos) const override;
    bool button1Pressed(int modifierKey) override;
    bool button1Released() override;
    bool drag1(int modifierKey) override;
    void switchOffEditMode() override;
};
