/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2019 Jean-Christophe FRISCH <natureh.510@gmail.com>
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
 *  along with RawTherapee.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _SPOT_H_
#define _SPOT_H_

#include "editwidgets.h"
#include "guiutils.h"
#include "motion.h"
#include "toolpanel.h"
#include "widgets/basic/adjuster.h"

#include "rtengine/procparams.h"
#include "rtengine/tweakoperator.h"

#include <gtkmm.h>

#include <atomic>
#include <functional>
#include <future>
#include "rtengine/smartrepair.h"

/**
 * @brief The brush cursor ring. Draws the normal dashed circle, and while
 * a smart tool is computing adds a rotating arc around it so the pointer
 * itself says "still working" — the OS busy cursor is unavailable here
 * because brush mode hides the system pointer.
 */
class BrushCursorRing final : public Circle
{
public:
    /// Rotation phase in turns; negative means idle (no spinner).
    float busyPhase = -1.f;

    void drawInnerGeometry (Cairo::RefPtr<Cairo::Context> &cr, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;
};

/**
 * @brief Brush-stroke area overlay: renders the swept stroke (points +
 * brush diameter) as a translucent fill with an opaque border around the
 * whole highlighted region, instead of Polyline's opaque spine.
 */
class BrushAreaOverlay final : public Polyline
{
public:
    void drawOuterGeometry (Cairo::RefPtr<Cairo::Context> &cr, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;
    void drawInnerGeometry (Cairo::RefPtr<Cairo::Context> &cr, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;
    void drawToMOChannel (Cairo::RefPtr<Cairo::Context> &cr, unsigned short id, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;
};

/**
 * @brief What a Remove Object click selected, painted over the picture while
 * the fill is computed: the object tinted and outlined, the margin that is
 * replaced along with it tinted more faintly. Without it a pick removed
 * whatever the selection model chose, sight unseen.
 */
class ObjectPickOverlay final : public Geometry
{
public:
    void setReport (const rtengine::SmartRepairReport& report);
    void clear ();
    bool hasGrid () const { return bool(surface_); }
    int clickX () const { return clickX_; }
    int clickY () const { return clickY_; }

    void drawOuterGeometry (Cairo::RefPtr<Cairo::Context> &cr, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;
    void drawInnerGeometry (Cairo::RefPtr<Cairo::Context> &cr, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;
    void drawToMOChannel (Cairo::RefPtr<Cairo::Context> &cr, unsigned short id, ObjectMOBuffer *objectBuffer, EditCoordSystem &coordSystem) override;

private:
    Cairo::RefPtr<Cairo::ImageSurface> surface_;
    int x_ = 0, y_ = 0, width_ = 0, height_ = 0;   // picture rectangle the surface covers
    int clickX_ = -1, clickY_ = -1;
};

/**
 * @brief Let the user create/edit/delete points for Spot Removal tool
 */

class Spot : public ToolParamBlock, public FoldableToolPanel, public AdjusterListener, public rtengine::TweakOperator, public EditSubscriber
{

private:
    enum class DraggedSide {
        NONE,
        SOURCE,
        TARGET
    };

    DraggedSide draggedSide;       // tells which of source or target is being dragged
    int lastObject;                // current object that is hovered
    int activeSpot;                // currently active spot, being edited
    std::vector<rtengine::procparams::SpotEntry> spots; // list of edited spots
    OPIcon sourceIcon;             // to show the source location
    Circle sourceCircle;           // to show and change the Source radius
    Circle sourceMODisc;           // to change the Source position
    Circle targetCircle;           // to show and change the Target radius
    Circle targetMODisc;           // to change the Target position
    Circle sourceFeatherCircle;    // to show the Feather radius at the Source position
    Circle targetFeatherCircle;    // to show the Feather radius at the Target position
    Line link;                     // to show the link between the Source and Target position

    // Phase 2: cursor preview circle
    BrushCursorRing cursorPreviewCircle;

    // Phase 4: stroke preview
    BrushAreaOverlay strokePreviewLine;
    bool isStrokeDragging = false;
    // After a brush stroke commits, its spine stays visible briefly so the
    // user can see where the (asynchronous) repair is landing.
    bool strokeLingerActive_ = false;
    sigc::connection strokeLingerConn_;
    std::vector<rtengine::Coord> currentStrokePoints;

    OPIcon *getActiveSpotIcon ();
    void updateGeometry ();
    void createGeometry ();
    void addNewEntry ();
    void deleteSelectedEntry ();
    void resetPressed ();
    void releaseEdit();
    void methodChanged ();

    // Phase 1: method toggle buttons
    int getActiveMethod() const;
    /// True for the paint-a-stroke methods (Erase + the AI brushes), where
    /// the on-canvas ring replaces the OS pointer.
    bool isBrushMethod() const;
    /// Put away any armed smart tool (used when the section is collapsed).
    void deselectSmartTools();

    // --- Smart-tool progress feedback ---
    bool awaitingSmartResult_ = false;   // a smart stroke was committed, result pending
    bool busySeenActive_ = false;        // ignore a stale idle from the previous render
    float busyPhase_ = 0.f;
    steep::motion::Handle busyAnim_;
    void queueBusyArcRedraw();
    sigc::connection busyTimeoutConn_;
    void startBusyIndicator();
    void stopBusyIndicator();
    void finishSmartResult();
    void queueCanvasRedraw();
    void setActiveMethod(int index);
    Gtk::Stack* smartStatus_[4] = {};
    Gtk::Spinner* smartSpinner_[4] = {};
    Gtk::EventBox* smartStatusHit_[4] = {};
    Gtk::Button *smartCancel_ = nullptr, *smartRetry_ = nullptr, *smartUpgrade_ = nullptr;
    Adjuster *dustSensitivity_ = nullptr, *repairFeather_ = nullptr, *reflectionStrength_ = nullptr;
    // Remove Object by picking: a plain click selects the whole object.
    Gtk::CheckButton *pickObject_ = nullptr, *pickShadow_ = nullptr;
    // Large fills through the diffusion remover, when its models are installed.
    Gtk::CheckButton* highQuality_ = nullptr;
    Adjuster* objectGrow_ = nullptr;
    // Part / object / group: which of the selector's readings a pick takes.
    Gtk::ComboBoxText* objectSize_ = nullptr;
    sigc::connection objectSizeConn_;
    // Why the last large fill did not use the high-quality model, if so.
    std::atomic<int> comparing_{-1};
    Gtk::CheckButton* dustReview_ = nullptr;
    Gtk::Button* reuseDust_ = nullptr;
    std::string sensor_, dustOrientation_;
    std::string savedSensor_;
    std::vector<rtengine::procparams::SpotEntry> savedDust_;
    Gtk::CheckButton *reviewPick_ = nullptr, *alignSource_ = nullptr, *lockSource_ = nullptr;
    Gtk::Button *applyPick_ = nullptr, *brushPick_ = nullptr, *discardPick_ = nullptr;
    Gtk::Box *reviewBox_ = nullptr, *dustBox_ = nullptr;
    Gtk::Label *dustNote_ = nullptr;
    Adjuster *repairOpacity_ = nullptr;
    bool sourceSet_ = false;
    rtengine::Coord sourceAnchor_, sourceOffset_;
    std::vector<rtengine::procparams::SpotEntry> dustCandidates_;
    int dustIndex_ = 0;
    void reviewDust(int step);
    void setPickState(int action);
    void syncPickActions();
    Gtk::Label* fillNote_ = nullptr;
    Gtk::Expander* details_ = nullptr;
    Gtk::Label* detailsText_ = nullptr;
    ObjectPickOverlay objectOverlay_;
    unsigned int reportSerial_ = 0;
    void applyRepairReport(const rtengine::SmartRepairReport& report);
    void syncHighQualityAvailability();
    int strokeModifier_ = 0;             // modifier keys held when the stroke began
    /// The newest Remove Object entry made by picking, or null.
    rtengine::procparams::SpotEntry* lastPickedObject();
    sigc::connection statusPollConn_, dustPollConn_;
    std::function<rtengine::SmartRepairStatus()> smartStatusProvider_;
    std::function<void()> cancelRepair_, retryRepair_;
    std::shared_future<std::vector<rtengine::procparams::SpotEntry>> dustFuture_;
    bool dustScanning_ = false;
    void pollSmartStatus();
    void startStatusPolling();
    void applyDustCandidates(const std::vector<rtengine::procparams::SpotEntry>& candidates);
    void blockMethodButtons(bool block);
    void onMethodButtonToggled(Gtk::ToggleButton* button, int methodIndex);

    // Phase 3: dynamic size preview widget
    class SpotSizePreview : public Gtk::DrawingArea {
    public:
        SpotSizePreview();
        void setValue(int radius);
    protected:
        bool on_draw(const Cairo::RefPtr<Cairo::Context>& cr) override;
    private:
        int currentRadius = 25;
    };

protected:
    Gtk::Box* labelBox;
    Gtk::CheckButton* editedCheckBox;
    Gtk::Label* countLabel;
    Gtk::ToggleButton* edit;
    Gtk::Button* reset;
    Adjuster* spotSize;

    // Phase 1: icon toggle buttons replacing MyComboBoxText
    Gtk::ToggleButton* btnClone;
    Gtk::ToggleButton* btnHeal;
    Gtk::ToggleButton* btnErase;
    Gtk::ToggleButton* btnRedEye;
    Gtk::ToggleButton* btnAIRemove = nullptr;   // Smart Tools: AI object removal brush
    Gtk::Button* btnAIRemoveReset = nullptr;    // clears every AI removal, shown once applied
    Gtk::Button* btnAIDust = nullptr;           // Smart Tools: one-press dust scan
    Gtk::Button* btnAIDustReset = nullptr;      // clears every auto dust spot
    Gtk::ToggleButton* btnAIReflect = nullptr;  // Smart Tools: glare-reduction brush
    Gtk::Button* btnAIReflectReset = nullptr;
    Gtk::ToggleButton* btnAIFill = nullptr;     // Smart Tools: large-area AI fill brush
    Gtk::Button* btnAIFillReset = nullptr;
    std::function<std::shared_future<std::vector<rtengine::procparams::SpotEntry>>(int, double)> dustDetector_;
    Gtk::Box* methodBox;
    bool blockMethodSignal = false;
    sigc::connection cloneConn, healConn, eraseConn, redeyeConn, aiRemoveConn, aiReflectConn, aiFillConn;

    // Phase 3: size preview
    SpotSizePreview* sizePreview;

    AdvancedSection* aiSection;
    sigc::connection editConn, editedConn;

    void editToggled ();
    void updateSmartToolIndicators ();
    void resetEntriesOfMethod (rtengine::procparams::SpotMethod method);
    void onRemoveDustPressed ();
    void editedToggled ();
    Geometry* getVisibleGeometryFromMO (int MOID);

public:
    static const Glib::ustring TOOL_NAME;

    Spot ();
    ~Spot ();

    /// Told by the editor whether the pipeline is busy, so a committed
    /// smart-tool stroke can show progress until its result actually lands
    /// instead of guessing with a fixed timer.
    void setProcessingActive (bool active);

    /// Provider for the one-press dust scan (wired by ToolPanelCoordinator).
    void setDustSensor(const std::string& sensor) {
        sensor_ = sensor;
        sourceSet_ = false;
        reuseDust_->set_sensitive(!sensor.empty() && savedSensor_ == sensor + dustOrientation_ && !savedDust_.empty());
    }
    void setDustDetector (std::function<std::shared_future<std::vector<rtengine::procparams::SpotEntry>>(int, double)> detector)
    {
        dustDetector_ = std::move(detector);
        if (btnAIDust) {
            btnAIDust->set_sensitive(static_cast<bool>(dustDetector_));
        }
    }

    void setSmartRepairProvider(std::function<rtengine::SmartRepairStatus()> status,
                               std::function<void()> cancel, std::function<void()> retry) {
        smartStatusProvider_ = std::move(status);
        cancelRepair_ = std::move(cancel);
        retryRepair_ = std::move(retry);
        startStatusPolling();
    }

    void read (const rtengine::procparams::ProcParams* pp, const ParamsEdited* pedited = nullptr) override;
    void write (rtengine::procparams::ProcParams* pp, ParamsEdited* pedited = nullptr) override;

    void enabledChanged () override;

    void setEditProvider (EditDataProvider* provider) override;

    void setBatchMode (bool batchMode) override;

    // AdjusterListener interface
    void adjusterChanged (Adjuster* a, double newval) override;

    // EditSubscriber interface
    CursorShape getCursor (int objectID, int xPos, int yPos) const override;
    bool mouseOver (int modifierKey) override;
    bool button1Pressed (int modifierKey) override;
    bool button1Released () override;
    bool button2Pressed (int modifierKey) override;
    bool button3Pressed (int modifierKey) override;
    bool button3Released () override;
    bool drag1 (int modifierKey) override;
    bool drag3 (int modifierKey) override;
    bool pick2 (bool picked) override;
    bool pick3 (bool picked) override;
    void switchOffEditMode () override;

    //TweakOperator interface
    void tweakParams(rtengine::procparams::ProcParams& pparams) override;

    rtengine::ProcEvent EvSpotEnabled;
    rtengine::ProcEvent EvSpotEnabledOPA; // used to toggle-on the Spot 'On Preview Adjustment' mode
    rtengine::ProcEvent EvSpotEntry;
    rtengine::ProcEvent EvSpotEntryOPA;
    rtengine::ProcEvent EvSpotMethod;
};

#endif
