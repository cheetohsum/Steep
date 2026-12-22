/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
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
 *  2018 Pierre Cabrera <pierre.cab@gmail.com>
 */

#ifndef _CONTROLSPOTPANEL_H_
#define _CONTROLSPOTPANEL_H_

#include <map>
#include <memory>
#include <vector>

#include "rtengine/coord.h"
#include "editcallbacks.h"
#include "gradientgeometry.h"
#include "threadutils.h"
#include "aimaskthumb.h"
#include "toolpanel.h"
#include "widgets/basic/adjuster.h"
#include "widgets/basic/popupbutton.h"

class ControlPanelListener
{
public:
    ControlPanelListener() {};
    virtual ~ControlPanelListener() {};

    virtual void resetToolMaskView() = 0;
    virtual void spotNameChanged(const Glib::ustring &newName) = 0;
    virtual void spotHovered(bool hovered, bool forceRedraw = false, int spotIndex = -1) = 0;
};


namespace compositeui
{
class DepthRange;
}

class ControlSpotPanel:
    public ToolParamBlock,
    public AdjusterListener,
    public EditSubscriber,
    public FoldableToolPanel
{
public:
    /**
     * A SpotRow structure allows exchanges from and to ControlSpotClass
     */
    static constexpr int GEOM_PER_SPOT = 11;

    struct SpotRow {
        Glib::ustring name;
        bool isvisible;
        int prevMethod; // 0 = Normal, 1 = Excluding
        int shape; // 0 = Ellipse, 1 = Rectangle, 2 = Gradient, 3 = Polygon (Lasso)
        int spotMethod; // 0 = Normal, 1 = Excluding  2 = fullimage 3 = main
        int sensiexclu;
        int structexclu;
        int shapeMethod; // 0 = Independent (mouse), 1 = Symmetrical (mouse), 2 = Independent (mouse + sliders), 3 = Symmetrical (mouse + sliders)
        int avoidgamutMethod;
        int locX;
        int locXL;
        int locY;
        int locYT;
        int centerX;
        int centerY;
        int circrad;
        int qualityMethod; // 0 = Standard, 1 = Enhanced, 2 = Enhanced + chroma denoise
        double transit;
        double transitweak;
        double transitgrad;
        double gradangle;
        double feather;
        double struc;
        double thresh;
        double iter;
        double balan;
        double balanh;
        double colorde;
        double colorscope;
        double avoidrad;
        bool hishow;
        bool activ;
        bool avoidneg;
        bool blwh;
        bool recurs;
        bool laplac;
        bool deltae;
        int scopemask;
        double denoichmask;
        bool shortc;
        int lumask;
        //bool savrest;
        int complexMethod; // 0 = Simple, 1 = Moderate, 2 = all
        int wavMethod; // 0 = D2, 1 = D4, 2 = D6, 3 = D10, 4 = D14
        int maskType; // 0 = Normal, 1 = AI Mask
        int aiMaskClass; // 0-7 class index
        Glib::ustring aiMaskPaint; // hand-painted corrections, encoded
        Glib::ustring aiMaskDepthRange; // depth classes: "" automatic, else "a;b;c;d"
        double aiMaskThreshold; // Segmentation probability cutoff
        int maskBlendMode; // 0 = Normal, 1 = Darken, 2 = Lighten, 3 = Luminosity, 4 = Color
        int gradType; // 0 = Linear, 1 = Radial
        bool gradInvert;
        int gradProfile; // 0 = Linear, 1 = Soft, 2 = Smooth, 3 = Ease in, 4 = Ease out
        double dodgeBurn; // -100 (burn) .. +100 (dodge)
        int dodgeBurnTones; // bitfield: 0 = all tones, else 1 shadows | 2 mids | 4 highlights
        double dodgeBurnShadows;
        double dodgeBurnMids;
        double dodgeBurnHighlights;
        std::vector<int> polyMaskPoints; // Polygon vertices: flattened [x1,y1,x2,y2,...]
        double polyMaskFeather; // Polygon feather width
        double polyMaskSnapTolerance; // Magnetic snap search radius
        double polyMaskLegLength; // Min distance between freehand points
    };

    /**
     * An event type enumeration allows exchanges of spot panel event type from and to ControlSpotClass
     */
    enum eventType {
        None = 0,
        SpotCreation = 1,
        SpotDeletion = 2,
        SpotSelection = 3,
        SpotDuplication = 4,
        SpotAllVisibilityChanged = 5,
        SpotCreationAI = 6,
        SpotReorder = 7
    };
    IdleRegister idle_register;

    // Constructor and management functions
    /**
     * Default constructor of ControlSpotPanel class
     */
    ControlSpotPanel();
    /**
     * Destructor of ControlSpotPanel class
     */
    ~ControlSpotPanel();
    /**
     * Implementation of setEditProvider function of toolpanel.h
     *
     * @param provider The EditDataProvider to be linked to the panel to manage curves
     */
    void setEditProvider(EditDataProvider* provider) override;
    /**
     * Setter for controlPanelListener
     *
     * @param cpl The ControlPanelListener to be linked to the panel
     */
    void setControlPanelListener(ControlPanelListener* cpl)
    {
        controlPanelListener = cpl;
    }
    /**
     * Getter of the event type raised by this panel
     *
     * @return The raised event type (refer to eventType enumeration)
     */
    int getEventType();
    bool hasSelectionEvent() const { return eventType == SpotSelection; }
    /**
     * Getter of params of associated spot
     *
     * @param index The spot index to get params
     * @return A SpotRow structure containing params of associated spot
     */
    std::unique_ptr<SpotRow> getSpot(const int index);
    /**
     * Getter of spots number
     *
     * @return The number of spots in panel
     */
    int getSpotNumber();
    /**
     * Getter of selected spot index
     *
     * @return The index of selected spot in treeview (return -1 if no selected spot)
     */
    int getSelectedSpot();
    const std::vector<int>& getReorderMap() const { return reorderMap_; }
    /**
     * Setter of selected spot
     *
     * @param index The index of spot to be selected
     * @return True if a spot corresponding to the index has been selected
     */
    bool setSelectedSpot(const int index);
    /**
     * Setter for mask preview active indicator
     *
     * @param ind True is mask preview is active
     */
    void setMaskPrevActive(bool ind)
    {
        maskPrevActive = ind;
    }
    /**
     * Getter for deltaE preview active
     *
     * @return True if preview deltaE is active
     */
    bool isDeltaEPrevActive();
    /**
     * Reset deltaE preview active state
     */
    void resetDeltaEPreview();
    /**
     * Reset hover/eye pin state (called on image switch, spot change, etc.)
     */
    void resetHoverState();

    int getPendingAIClass() const { return pendingAIClass_; }
    // Encoded MaskPaint for the AI spot being created (click-to-select
    // prompts from the Pick chip); empty for the dropdown and the + menu.
    const Glib::ustring& getPendingAIPaint() const { return pendingAIPaint_; }
    int getPendingShape() const { return pendingShape_; }
    Gtk::Button* getAddMaskButton() const { return button_add_; }

    /**
     * Create a new AI mask spot for the given segmentation class, exactly as
     * if the class had been picked from the add-mask menu's AI submenu.
     *
     * @param classIndex rtengine::AISegClass index (0-7)
     */
    void requestAIMaskSpot(int classIndex) { on_ai_mask_selected(classIndex); }
    // The spot is built synchronously inside panelChanged, which reads
    // getPendingAIPaint() before it is cleared again.
    void requestAIMaskSpotWithPaint(int classIndex, const Glib::ustring& paint)
    {
        pendingAIPaint_ = paint;
        requestAIMaskSpotKeepingPaint(classIndex);
    }

    /**
     * Create a new shape mask spot, exactly as if the shape had been picked
     * from the add-mask menu.
     *
     * @param shape 0 = ellipse, 1 = rectangle, 2 = gradient
     */
    void requestShapeMaskSpot(int shape) { on_mask_shape_selected(shape); }

    // Control spot creation functions
    /**
     * Add a new spot (and its associated curve)
     *
     * @param newSpot A SpotRow structure containing new spot params
     * @param expandDetails true to open the per-mask settings for the new
     *        row once it is selected (a mask the user just created); false
     *        when restoring masks from a profile
     */
    void addControlSpot(const SpotRow &newSpot, bool expandDetails = false);

    // Control spot delete function
    /**
     * Delete a spot (and its associated curve)
     *
     * @param id The id of the spot to be deleted
     */
    void deleteControlSpot(const int index);

    // Panel widgets management functions
    /**
     * Implementation of setDefaults function of toolpanel.h
     *
     * @param defParams ProcParams containing default values to set to the adjusters
     * @param pedited ParamsEdited containing default state values to set to the adjusters (not used because batch mode is deactivated for Locallab)
     */
    void setDefaults(const rtengine::procparams::ProcParams* defParams, const ParamsEdited* pedited = nullptr) override;
    /**
     * Enable or disable the interactions with panel widgets
     *
     * @param cond Condition to enable interactions
     */
    void setParamEditable(bool cond);
    /**
     * Reset expander collapse state to default one
     */
    void setDefaultExpanderVisibility();

    // Batch mode management
    // Note: Batch mode is deactivated for Locallab
    
    /**
     * upadte function to work with Preferences and spotMethod
    */
    void updateguiset(int spottype, bool iscolor,  bool issh, bool isvib, bool isexpos, bool issoft, bool isblur, bool istom, bool isret, bool issharp, bool iscont, bool iscbdl, bool islog, bool ismas, bool isci);
    void updateguiscopeset(int scope);

private:
    // Cell renderer
    void render_details_toggle(Gtk::CellRenderer* cell, const Gtk::TreeModel::iterator& iter);
    void render_preview(Gtk::CellRenderer* cell, const Gtk::TreeModel::iterator& iter);
    void render_name(Gtk::CellRenderer* cell, const Gtk::TreeModel::iterator& iter);
    void render_isvisible(Gtk::CellRenderer* cell, const Gtk::TreeModel::iterator& iter);

    void on_button_add();
    void on_mask_shape_selected(int shape);
    void on_button_delete();
    void on_button_duplicate();
    void on_button_rename();
    bool on_button_visibility(GdkEventButton* event);
    void on_ai_mask_selected(int classIndex);

    bool blockTreeviewSearch(GdkEventKey* event);
    bool onSpotSelectionEvent(GdkEventButton* event);

    void load_ControlSpot_param();

    void controlspotChanged();

    void prevMethodChanged();
    void shapeChanged(int index);
    void polyDrawClicked();
    void polyFeatherChanged(Adjuster* a, double newval);
    void spotMethodChanged();
    void shapeMethodChanged();
    void qualityMethodChanged();
    void avoidgamutMethodChanged();
   //void complexMethodChanged();
    void wavMethodChanged();
    void maskTypeChanged(int index);
    void aiMaskClassChanged(int index);
    void openMaskEditor();
    void refreshClassThumbs();

public:
    // The mask editor paints over the photo itself; fed by the coordinator
    // when a picture is opened.
    void setEditedFilePath(const Glib::ustring& path)
    {
        editedFilePath_ = path;
    }

    // How much of the picture each AI class covers, 0..1, or negative when
    // the picture has not been segmented yet. Shown beside the class names so
    // it is obvious which ones are worth choosing.
    // Takes the class index and the threshold the mask is built at, and
    // renders a thumbnail of what that class selects in this picture.
    void setThumbProvider(std::function<aimaskthumb::Tile(int, float)> provider)
    {
        thumbProvider_ = std::move(provider);
    }

private:
    Glib::ustring editedFilePath_;
    std::function<aimaskthumb::Tile(int, float)> thumbProvider_;
    std::vector<Gtk::Image*> aiClassMenuThumbs_;
    std::vector<Gtk::MenuItem*> aiClassMenuItems_;
    std::vector<Glib::ustring> aiClassNames_;

    void maskBlendModeChanged(int index);
    void setMaskBlendMode(int mode);
    void onRowsReordered(const Gtk::TreeModel::Path& path,
                         const Gtk::TreeModel::iterator& iter,
                         int* newOrder);
    void updateAutomaticMaskName(Gtk::TreeModel::Row& row);
    bool isAutomaticMaskName(const Glib::ustring& name) const;

    void updateParamVisibility();

    void adjusterChanged(Adjuster* a, double newval) override;

    void hishowChanged();
    void activChanged();
    void avoidnegChanged();
    void blwhChanged();
public:
    /**
     * Set the selected mask's black & white flag from outside, keeping the
     * row model and the checkbox in step. The row is what Locallab::write
     * reads, so a value pushed only into procparams is undone by the next
     * write -- dragging a handle was enough to lose it.
     */
    void setSelectedSpotBW(bool value);
private:
    void recursChanged();
    void laplacChanged();
    void deltaeChanged();
    void shortcChanged();
    //void savrestChanged();

    void previewChanged();

    void disableParamlistener(bool cond);

    void addControlSpotCurve(Gtk::TreeModel::Row& row);
    void updateControlSpotCurve(const Gtk::TreeModel::Row& row);
    void deleteControlSpotCurve(Gtk::TreeModel::Row& row);
    void updateCurveOpacity(const Gtk::TreeModel::Row& selectedRow);
    CursorShape getCursor(int objectID, int xPos, int yPos) const override;
    bool mouseOver(int modifierKey) override;
    bool button1Pressed(int modifierKey) override;
    bool button1Released() override;
    bool drag1(int modifierKey) override;

    using ToolPanel::setDefaults;

    class ControlSpots:
        public Gtk::TreeModel::ColumnRecord
    {
    public:
        ControlSpots();

        Gtk::TreeModelColumn<bool> mouseover; // Used to manage spot enlightening when mouse over
        Gtk::TreeModelColumn<bool> detailsExpanded;
        Gtk::TreeModelColumn<Glib::ustring> name;
        Gtk::TreeModelColumn<bool> nameAutomatic;
        Gtk::TreeModelColumn<bool> isvisible;
        Gtk::TreeModelColumn<int> curveid; // Associated curve id
        Gtk::TreeModelColumn<int> prevMethod; // 0 = hide, 1 = show
        Gtk::TreeModelColumn<int> shape; // 0 = Ellipse, 1 = Rectangle
        Gtk::TreeModelColumn<int> spotMethod; // 0 = Normal, 1 = Excluding
        Gtk::TreeModelColumn<int> sensiexclu;
        Gtk::TreeModelColumn<int> structexclu;
        Gtk::TreeModelColumn<int> shapeMethod; // 0 = Independent (mouse), 1 = Symmetrical (mouse), 2 = Independent (mouse + sliders), 3 = Symmetrical (mouse + sliders)
        Gtk::TreeModelColumn<int> avoidgamutMethod;
        Gtk::TreeModelColumn<int> locX;
        Gtk::TreeModelColumn<int> locXL;
        Gtk::TreeModelColumn<int> locY;
        Gtk::TreeModelColumn<int> locYT;
        Gtk::TreeModelColumn<int> centerX;
        Gtk::TreeModelColumn<int> centerY;
        Gtk::TreeModelColumn<int> circrad;
        Gtk::TreeModelColumn<int> qualityMethod; // 0 = Standard, 1 = Enhanced, 2 = Enhanced + chroma denoise
        Gtk::TreeModelColumn<double> transit;
        Gtk::TreeModelColumn<double> transitweak;
        Gtk::TreeModelColumn<double> transitgrad;
        Gtk::TreeModelColumn<double> gradangle;
        Gtk::TreeModelColumn<double> feather;
        Gtk::TreeModelColumn<double> struc;
        Gtk::TreeModelColumn<double> thresh;
        Gtk::TreeModelColumn<double> iter;
        Gtk::TreeModelColumn<double> balan;
        Gtk::TreeModelColumn<double> balanh;
        Gtk::TreeModelColumn<double> colorde;
        Gtk::TreeModelColumn<double> colorscope;
        Gtk::TreeModelColumn<double> avoidrad;
        Gtk::TreeModelColumn<bool> hishow;
        Gtk::TreeModelColumn<bool> activ;
        Gtk::TreeModelColumn<bool> avoidneg;
        Gtk::TreeModelColumn<bool> blwh;
        Gtk::TreeModelColumn<bool> recurs;
        Gtk::TreeModelColumn<bool> laplac;
        Gtk::TreeModelColumn<bool> deltae;
        Gtk::TreeModelColumn<int> scopemask;
        Gtk::TreeModelColumn<int> denoichmask;
        Gtk::TreeModelColumn<bool> shortc;
        Gtk::TreeModelColumn<int> lumask;
        //Gtk::TreeModelColumn<bool> savrest;
        Gtk::TreeModelColumn<int> complexMethod; // 0 = Simple, 1 = mod, 2 = all
        Gtk::TreeModelColumn<int> wavMethod; // 0 = D2, 1 = D4, 2 = D6, 3 = D10, 4 = D14
        Gtk::TreeModelColumn<int> maskType; // 0 = Normal, 1 = AI Mask
        Gtk::TreeModelColumn<int> aiMaskClass; // 0-7 class index
        Gtk::TreeModelColumn<Glib::ustring> aiMaskPaint;
        Gtk::TreeModelColumn<Glib::ustring> aiMaskDepthRange;
        Gtk::TreeModelColumn<double> aiMaskThreshold;
        Gtk::TreeModelColumn<int> maskBlendMode;
        Gtk::TreeModelColumn<int> gradType;
        Gtk::TreeModelColumn<bool> gradInvert;
        Gtk::TreeModelColumn<int> gradProfile;
        Gtk::TreeModelColumn<double> dodgeBurn;
        Gtk::TreeModelColumn<int> dodgeBurnTones;
        Gtk::TreeModelColumn<double> dodgeBurnShadows;
        Gtk::TreeModelColumn<double> dodgeBurnMids;
        Gtk::TreeModelColumn<double> dodgeBurnHighlights;
        Gtk::TreeModelColumn<std::vector<int>> polyMaskPoints;
        Gtk::TreeModelColumn<double> polyMaskFeather;
        Gtk::TreeModelColumn<double> polyMaskSnapTolerance;
        Gtk::TreeModelColumn<double> polyMaskLegLength;
    };

    class RenameDialog:
        public Gtk::Dialog
    {
    public:
        enum DialogButton {
            OkButton = 1,
            CancelButton = 2
        };

        RenameDialog(const Glib::ustring &actualname, Gtk::Window &parent);
        Glib::ustring get_new_name();

    private:
        Gtk::Entry* const newname_;
    };

    ControlSpots spots_;
    rtengine::ProcEvent EvLocallabavoidgamutMethod;
    // Grading through a mask touches nothing before locallab, so it asks for
    // TONE rather than AUTOEXP: AUTOEXP drags M_SPOT (generative fill) and
    // M_HDR back through the pipeline on every tick of a slider.
    rtengine::ProcEvent EvLocallabMaskGrade;
    rtengine::ProcEvent EvLocallabavoidnegative;

    // Child widgets
    Gtk::ScrolledWindow* const scrolledwindow_;
    Gtk::TreeView* const treeview_;
    sigc::connection treeviewconn_;
    Glib::RefPtr<Gtk::ListStore> treemodel_;
    Gtk::Menu* contextMenu_;

    Gtk::Button* const button_add_;
    sigc::connection buttonaddconn_;
    Gtk::Button* const button_delete_;
    sigc::connection buttondeleteconn_;
    Gtk::Button* const button_duplicate_;
    sigc::connection buttonduplicateconn_;

    Gtk::Button* const button_rename_;
    sigc::connection buttonrenameconn_;
    Gtk::Button* const button_visibility_;
    sigc::connection buttonvisibilityconn_;


    MyComboBoxText* const prevMethod_;
    sigc::connection prevMethodconn_;
    PopUpButton* const shape_;
    sigc::connection shapeconn_;
    MyComboBoxText* const spotMethod_;
    sigc::connection spotMethodconn_;
    MyComboBoxText* const shapeMethod_;
    sigc::connection shapeMethodconn_;
    MyComboBoxText* const qualityMethod_;
    sigc::connection qualityMethodconn_;
    //MyComboBoxText* const complexMethod_;
    //sigc::connection complexMethodconn_;
    MyComboBoxText* const wavMethod_;
    sigc::connection wavMethodconn_;
    MyComboBoxText* const avoidgamutMethod_;
	sigc::connection avoidgamutconn_;
    PopUpButton* const maskType_;
    sigc::connection maskTypeConn_;
    PopUpButton* const aiMaskClass_;
    sigc::connection aiMaskClassConn_;
    Gtk::Button* const aiMaskEdit_;
    Adjuster* const aiMaskTolerance_;
    // Depth classes (near / far): which slab of the scene the mask takes,
    // over the photo's own depth histogram -- the control Double Exposure's
    // depth confinement uses.
    Gtk::Box* aiDepthBox_ = nullptr;
    compositeui::DepthRange* aiDepthRange_ = nullptr;
    Gtk::Button* aiDepthAuto_ = nullptr;
    sigc::connection aiDepthPoll_;
    // The band along the photo's depth scale, 0 (nearest) .. 100 (farthest).
    Adjuster* aiDepthNear_ = nullptr;
    Adjuster* aiDepthFar_ = nullptr;
    Adjuster* aiDepthFeather_ = nullptr;
    // While a depth slider is in use the mask is drawn over the photo, as
    // it is while the pointer rests on the mask's thumbnail, and for a
    // moment after the last change.
    bool depthPreviewActive_ = false;
    sigc::connection depthPreviewOff_;
    void showDepthPreview();
    void endDepthPreview(bool notify);
    void updateDepthRangeControl();
    void depthRangeChanged(Adjuster* moved);
    PopUpButton* const maskBlendMode_;
    sigc::connection maskBlendModeConn_;
    sigc::connection aiPreviewRefresh_; // delayed treeview redraw after AI mask computation

    Adjuster* const sensiexclu_;
    Adjuster* const structexclu_;
    Adjuster* const locX_;
    Adjuster* const locXL_;
    Adjuster* const locY_;
    Adjuster* const locYT_;
    Adjuster* const centerX_;
    Adjuster* const centerY_;
    Adjuster* const circrad_;
    Adjuster* const transit_;
    Adjuster* const transitweak_;
    Adjuster* const transitgrad_;
    Adjuster* const gradangle_;
    Adjuster* const feather_;
    Adjuster* const struc_;
    Adjuster* const thresh_;
    Adjuster* const iter_;
    Adjuster* const balan_;
    Adjuster* const balanh_;
    Adjuster* const colorde_;
    Adjuster* const colorscope_;
    Adjuster* const avoidrad_;
    Adjuster* const scopemask_;
    Adjuster* const denoichmask_;
    Adjuster* const lumask_;

    Gtk::CheckButton* const hishow_;
    sigc::connection hishowconn_;
    Gtk::CheckButton* const activ_;
    sigc::connection activConn_;
    Gtk::CheckButton* const avoidneg_;
    sigc::connection avoidnegConn_;
    Gtk::CheckButton* const blwh_;
    sigc::connection blwhConn_;
    Gtk::CheckButton* const recurs_;
    sigc::connection recursConn_;
    Gtk::CheckButton* const laplac_;
    sigc::connection laplacConn_;
    Gtk::CheckButton* const deltae_;
    sigc::connection deltaeConn_;
    Gtk::CheckButton* const shortc_;
    sigc::connection shortcConn_;
    //Gtk::CheckButton* const savrest_;
    //sigc::connection savrestConn_;

    MyExpander* const expTransGrad_;
    MyExpander* const expShapeDetect_;
    MyExpander* const expSpecCases_;
    MyExpander* const expMaskMerge_;
    MyExpander* const expAdvanced_;

    Gtk::ToggleButton* const preview_;
    sigc::connection previewConn_;

    Gtk::Box* const ctboxshape;
    Gtk::Box* const ctboxactivmethod;
    Gtk::Box* const ctboxspotmethod;
    
    Gtk::Box* const ctboxshapemethod;
    Gtk::Box* const ctboxgamut;
    Gtk::Box* const ctboxmasktype;
    Gtk::Box* const ctboxaiclass;
    ToolParamBlock* const artifBox2;

    // Internal variables
    ControlPanelListener* controlPanelListener;
    int lastObject_;
    rtengine::Coord lastCoord_;
    rtengine::Coord gradientDragStart_;
    // Where a grip drag started and the spot's box at that moment: drags are
    // computed from these, never by adding up rounded per-event deltas.
    rtengine::Coord spotDragStart_;
    gradientgeometry::SpotBox spotDragBox_;
    gradientgeometry::LinearBand gradientDragBand_;
    bool gradientDragActive_ = false;
    bool nbSpotChanged_;
    bool selSpotChanged_;
    bool nameChanged_;
    bool visibilityChanged_;
    int eventType; // 0 = No event, 1 = Spot creation event, 2 = Spot deletion event, 3 = Spot selection event, 4 = Spot duplication event
    Gtk::Frame* const excluFrame;
    bool maskPrevActive;

    // Backup of ellipse/rect dimensions before switching to gradient
    double savedLocX_ = 150., savedLocXL_ = 150.;
    double savedLocY_ = 150., savedLocYT_ = 150.;
    double savedTransit_ = 60.;
    bool hasSavedDims_ = false;

    // Polygon (Lasso) drawing state
    bool polyDrawing_ = false;   // draw mode enabled (button toggled)
    bool polyDragging_ = false;  // currently in a freehand drag gesture
    std::vector<rtengine::Coord> polyTempPoints_; // vertices being drawn
    Gtk::ToggleButton* polyDrawBtn_;
    sigc::connection polyDrawConn_;
    Adjuster* const polyFeather_;
    Adjuster* const polySnapTol_;
    Adjuster* const polyLegLen_;
    Gtk::Label* polyVertexLabel_;
    RTImage* polyVertexIcon_;
    Gtk::Box* polyBox_; // container for polygon-specific controls
    Gtk::Box* shapeTypeRow_; // row with shape/masktype buttons + poly controls
    rtengine::Coord magneticSnap(int imgX, int imgY); // snap to nearest edge
    static void simplifyPolygon(std::vector<rtengine::Coord>& pts, double epsilon);

    // Gradient shaping and dodge & burn, both inside the per-mask settings
    PopUpButton* const gradType_;
    sigc::connection gradTypeConn_;
    PopUpButton* const gradProfile_;
    sigc::connection gradProfileConn_;
    Gtk::CheckButton* const gradInvert_;
    sigc::connection gradInvertConn_;
    void gradInvertChanged();
    // While a gradient entry is hovered in its menu, the row swatch draws that
    // choice instead of the committed one. -1 means nothing is being previewed.
    int gradTypePreview_ = -1;
    int gradProfilePreview_ = -1;
    void previewGradType(int index);
    void previewGradProfile(int index);
    Adjuster* const dodgeBurn_;
    // One toggle per tonal range, each with its own amount. Nothing ticked
    // means the dodge or burn works the whole scale evenly.
    Gtk::ToggleButton* const dbShadowsBtn_;
    Gtk::ToggleButton* const dbMidsBtn_;
    Gtk::ToggleButton* const dbHighlightsBtn_;
    sigc::connection dbShadowsConn_;
    sigc::connection dbMidsConn_;
    sigc::connection dbHighlightsConn_;
    Adjuster* const dbShadowsAmt_;
    Adjuster* const dbMidsAmt_;
    Adjuster* const dbHighlightsAmt_;
    void dodgeBurnTonesChanged();
    void updateDodgeBurnToneVisibility();
    Gtk::Box* gradBox_;        // gradient-only controls (shape == GRAD)
    Gtk::Box* dodgeBurnBox_;   // dodge & burn, shown for every mask
    void gradTypeChanged(int index);
    void gradProfileChanged(int index);

    // Per-mask settings section, expanded from the chevron in each mask row
    Gtk::Box* maskDetailBox_;
    Gtk::Revealer* maskRevealer_;
    bool maskDetailExpanded_;
    void setMaskDetailExpanded(bool expanded);
    void setMaskControlsSensitive(bool sensitive);
    void queueMaskPreviewRefresh();
    void startAIPreviewRefresh();

    // Sidebar hover mask overlay
    bool sidebarHoverActive_ = false;
    struct Swatch {
        std::vector<double> values;
        std::vector<int> polygon;
        Glib::ustring range;
        Glib::RefPtr<Gdk::Pixbuf> image;
    };
    std::map<int, Swatch> swatches_;
    int hoveredSpotIndex_ = -1;
    bool eyePinned_ = false;  // true = eye clicked to pin overlay on, stays on even without hover
    void setSidebarHoverGeometry(int spotIndex);
    void clearSidebarHoverGeometry();
    void queueCanvasRedraw();
    bool onTreeviewMotion(GdkEventMotion* event);
    bool onTreeviewLeave(GdkEventCrossing* event);
public:
    bool isPointerOverTreeview() const;
    // The pointer rests on the selected spot's shape on the canvas (set by
    // mouseOver), which arms the same hover overlay as the list does.
    bool isCanvasSpotHovered() const { return canvasSpotHovered_; }
    bool canvasSpotHovered_ = false;
    // The row whose geometry setSidebarHoverGeometry lit, so clearing it
    // resets that one spot instead of rebuilding every spot's outline on
    // each hover change. -1: unknown, reset them all.
    unsigned sidebarHoverModifiers_ = 0;
    int sidebarHoverSpot_ = -1;
    void resetSidebarHover();
private:

    // Hover wash on every cell of the hovered row (reads the row model)
    void applyRowHover(Gtk::CellRenderer* cell, const Gtk::TreeModel::Row& row);

    // Add-mask menu
    Gtk::Menu* addMaskMenu_;
    Gtk::RadioMenuItem* blendModeMenuItems_[5] = {};
    bool updatingBlendModeMenu_ = false;
    int pendingShape_ = 0;
    int pendingAIClass_ = -1;
    Glib::ustring pendingAIPaint_;
    void requestAIMaskSpotKeepingPaint(int classIndex);
    std::vector<int> reorderMap_;
    sigc::connection rowsReorderedConn_;
    sigc::connection previewRefresh_;
    int aiPreviewAttempts_ = 0;

    // Treeview mutex
    MyMutex mTreeview;
};

#endif // _CONTROLSPOTPANEL_H_
