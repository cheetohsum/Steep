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
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once

#include <atomic>
#include <functional>
#include <initializer_list>
#include <memory>
#include <unordered_set>
#include <vector>

#include <gtkmm.h>

#include "delayed.h"

#include "modebuttonbar.h"
#include "gradingpresetmenu.h"
#include "tools/bayerpreprocess.h"
#include "tools/bayerprocess.h"
#include "tools/bayerrawexposure.h"
#include "tools/blackwhite.h"
#include "tools/cacorrection.h"
#include "tools/chmixer.h"
#include "coarsepanel.h"
#include "tools/colorappearance.h"
#include "tools/colorgrading.h"
#include "tools/colortoning.h"
#include "tools/compressgamut.h"
#include "tools/crop.h"
#include "tools/darkframe.h"
#include "tools/defringe.h"
#include "tools/dehaze.h"
#include "tools/doubleexposure.h"
#include "tools/dirpyrdenoise.h"
#include "tools/dirpyrequalizer.h"
#include "tools/distortion.h"
#include "tools/epd.h"
#include "tools/fattaltonemap.h"
#include "tools/filmnegative.h"
#include "tools/filmpresets.h"
#include "tools/filmsimulation.h"
#include "tools/flatfield.h"
#include "tools/framing.h"
#include "tools/gradient.h"
#include "guiutils.h"
#include "tools/hsvequalizer.h"
#include "tools/icmpanel.h"
#include "imageareatoollistener.h"
#include "tools/aidenoise.h"
#include "tools/impulsedenoise.h"
#include "tools/labcurve.h"
#include "tools/lensgeom.h"
#include "lensgeomlistener.h"
#include "tools/lensprofile.h"
#include "tools/localcontrast.h"
#include "tools/locallab.h"
#include "tools/texture.h"
#include "tools/clarity.h"
#include "tools/grain.h"
#include "tools/lighteffects.h"
#include "tools/lensblur.h"
#include "tools/pcvignette.h"
#include "tools/pointcolor.h"
#include "tools/pdsharpening.h"
#include "tools/perspective.h"
#include "pparamschangelistener.h"
#include "tools/preprocess.h"
#include "tools/preprocesswb.h"
#include "profilechangelistener.h"
#include "tools/prsharpening.h"
#include "tools/rawcacorrection.h"
#include "tools/rawexposure.h"
#include "tools/resize.h"
#include "tools/retinex.h"
#include "tools/rgbcurves.h"
#include "tools/rotate.h"
#include "tools/sensorbayer.h"
#include "tools/sensorxtrans.h"
#include "tools/shadowshighlights.h"
#include "tools/sharpenedge.h"
#include "tools/sharpening.h"
#include "tools/sharpenmicro.h"
#include "tools/softlight.h"
#include "tools/spot.h"
#include "tools/tonecurve.h"
#include "tools/toneequalizer.h"
#include "toolbar.h"
#include "aimaskthumb.h"
#include "toolpanel.h"
#include "tools/vibrance.h"
#include "tools/vignetting.h"
#include "tools/wavelet.h"
#include "tools/whitebalance.h"
#include "tools/xtransprocess.h"
#include "tools/xtransrawexposure.h"

#include "exposurepreviewstrip.h"

#include "rtengine/noncopyable.h"
#include "rtengine/rtengine.h"

class ImageEditorCoordinator;
class MetaDataPanel;
class SmartMaskBar;

struct SteepAutoPreview;
struct SteepAutoLook;

class ToolPanelCoordinator :
    public ToolPanelListener,
    public ToolBarListener,
    public ProfileChangeListener,
    public WBProvider,
    public DFProvider,
    public FFProvider,
    public LensGeomListener,
    public SpotWBListener,
    public CropPanelListener,
    public PerspCorrectionPanelListener,
    public ICMPanelListener,
    public ImageAreaToolListener,
    public rtengine::ImageTypeListener,
    public FilmNegProvider,
    public PointColorPickListener,
    public rtengine::NonCopyable
{
protected:
    WhiteBalance* whitebalance;
    Vignetting* vignetting;
    Gradient* gradient;
    Locallab* locallab;
    Retinex*  retinex;
    PCVignette* pcvignette;
    LensGeometry* lensgeom;
    LensProfilePanel* lensProf;
    Rotate* rotate;
    Distortion* distortion;
    PerspCorrection* perspective;
    CACorrection* cacorrection;
    ColorAppearance* colorappearance;
    Vibrance* vibrance;
    ChMixer* chmixer;
    BlackWhite* blackwhite;
    Resize* resize;
    Framing* framing;
    PrSharpening* prsharpening;
    ICMPanel* icm;
    Crop* crop;
    ToneCurve* toneCurve;
    ShadowsHighlights* shadowshighlights;
    ToneEqualizer* toneEqualizer;
    LocalContrast *localContrast;
    Texture *texture;
    Clarity *clarity;
    Grain *grain;
    LightEffects *lighteffects;
    LensBlur *lensblur;
    Spot* spot;
    Defringe* defringe;
    Compressgamut* compressgamut;
    ImpulseDenoise* impulsedenoise;
    AIDenoise* aidenoise;
    DirPyrDenoise* dirpyrdenoise;
    EdgePreservingDecompositionUI *epd;
    Sharpening* sharpening;
    SharpenEdge* sharpenEdge;
    SharpenMicro* sharpenMicro;
    LCurve* lcurve;
    RGBCurves* rgbcurves;
    ColorToning* colortoning;
    ColorGrading* colorgrading;
    Wavelet * wavelet;
    DirPyrEqualizer* dirpyrequalizer;
    HSVEqualizer* hsvequalizer;
    PointColor* pointcolor;
    SoftLight *softlight;
    Dehaze *dehaze;
    DoubleExposure *doubleExposure;
    FilmSimulation *filmSimulation;
    FilmPresets *filmPresets;
    SensorBayer * sensorbayer;
    SensorXTrans * sensorxtrans;
    BayerProcess* bayerprocess;
    XTransProcess* xtransprocess;
    BayerPreProcess* bayerpreprocess;
    PreProcess* preprocess;
    DarkFrame* darkframe;
    FlatField* flatfield;
    RAWCACorr* rawcacorrection;
    RAWExposure* rawexposure;
    PreprocessWB* preprocessWB;
    BayerRAWExposure* bayerrawexposure;
    XTransRAWExposure* xtransrawexposure;
    FattalToneMapping *fattal;
    MetaDataPanel* metadata;
    FilmNegative* filmNegative;
    PdSharpening* pdSharpening;
    std::vector<PParamsChangeListener*> paramcListeners;
    std::unordered_map<Gtk::Widget *, FoldableToolPanel *>
        expanderToToolPanelMap;

    rtengine::StagedImageProcessor* ipc;

    std::vector<ToolPanel*> toolPanels;
    std::vector<FoldableToolPanel*> favoritesToolPanels;
    ToolVBox* favoritePanel;
    ToolVBox* exposurePanel;
    ToolVBox* detailsPanel;
    ToolVBox* colorPanel;
    ToolVBox* transformPanel;
    ToolVBox* rawPanel;
    ToolVBox* advancedPanel;
    ToolVBox* locallabPanel;

    // Edit mode grouped panels
    ToolVBox* editPanel;
    ToolGroup* lightGroup;
    ToolGroup* colorGroup;
    ToolGroup* detailGroup;
    ToolGroup* effectsGroup;
    ToolGroup* bwGroup;
    ToolGroup* advancedGroup;
    ToolGroup* calibrationGroup;

    // Mask mode grouped panels
    ToolGroup* spotGroup;
    ToolGroup* maskingGroup;
    Gtk::Label* activeMaskLabel_ = nullptr;
    void updateActiveMaskLabel(const rtengine::procparams::ProcParams* params);
    SmartMaskBar* smartMaskBar = nullptr;

    PreviewStrip* exposureStrip_ = nullptr;
    PreviewStrip* colorStrip_ = nullptr;
    PreviewStrip* detailStrip_ = nullptr;
    PreviewStrip* effectsStrip_ = nullptr;
    PreviewStrip* bwStrip_ = nullptr;
    // The strips' own history events, each refreshing what its strip changes
    // (white balance, denoise, vignette): under EvExpComp they only re-ran
    // the tone stages, so those edits did not show until something else did.
    rtengine::ProcEvent EvPreviewStripColor;
    rtengine::ProcEvent EvColorGradingStrength;
    rtengine::ProcEvent EvPreviewStripDetail;
    rtengine::ProcEvent EvPreviewStripEffects;
    // Right-click on a group header: which groups show their preview strip
    // (Options::hiddenPreviewStrips).
    std::unique_ptr<Gtk::Menu> previewStripMenu_;
    void applyPreviewStripVisibility();
    void showPreviewStripMenu(GdkEventButton* event);
    Gtk::Box* quickEditBar_ = nullptr;

    ToolBar* toolBar;
    Gtk::Box* colorPickerRow_;

    Gtk::Image* imgPanelEnd[6];
    Gtk::Box* vbPanelEnd[6];

    // Mode-based UI (replaces notebook)
    Gtk::ScrolledWindow* editPanelSW;
    Gtk::ScrolledWindow* transformPanelSW;
    Gtk::ScrolledWindow* locallabPanelSW;
    Gtk::Box* locallabPanelContainer_;  // outer container for mask panel (for reparenting ToolGroups)

    // Legacy scrolled windows kept for internal compatibility
    std::unique_ptr<Gtk::ScrolledWindow> favoritePanelSW;
    Gtk::ScrolledWindow* exposurePanelSW;
    Gtk::ScrolledWindow* detailsPanelSW;
    Gtk::ScrolledWindow* colorPanelSW;
    Gtk::ScrolledWindow* rawPanelSW;
    Gtk::ScrolledWindow* advancedPanelSW;

    // Open/closed state is saved by position in this list, so a tool that has
    // not been built keeps its place as a null entry.
    std::vector<MyExpander*> expList;

    // Grade strength scales whatever grade is in place, from the grade it was
    // first moved on, so going down and back up loses nothing.
    void applyGradeStyle();
    void previewGradeStyle(int style);
    void watchGradeStyles();
    void scaleGrade(double value);
    Gtk::ComboBoxText* gradeStyle_ = nullptr;
    Gtk::Widget* gradeRow_ = nullptr;
    Adjuster* gradeAmount_ = nullptr;
    double gradeStrength_ = 100.0;
    double gradeBaseStrength_ = 100.0;
    rtengine::procparams::ColorGradingParams gradeBase_;
    rtengine::procparams::ColorGradingParams gradeScaled_;
    sigc::connection gradeApplyConn_;
    sigc::connection gradeHoverConn_;
    int gradeHover_ = -1;

    struct GradeAmountListener final : public AdjusterListener {
        std::function<void(double)> changed;
        void adjusterChanged(Adjuster*, double value) override { if (changed) changed(value); }
    } gradeAmountListener_;

    bool hasChanged;
    bool batch;

    void addPanel(Gtk::Box* where, FoldableToolPanel* panel, int level = 1);
    void foldThemAll(GdkEventButton* event);
    void updateVScrollbars(bool hide);
    void addfavoritePanel (Gtk::Box* where, FoldableToolPanel* panel, int level = 1);
    void notebookPageChanged(Gtk::Widget* page, guint page_num);
    void updatePanelTools(
        Gtk::Widget *page,
        const std::vector<Glib::ustring> &favorites,
        bool cloneFavoriteTools);
    void modeChanged(EditorMode mode);
    void populateEditPanel();

private:
    // The Edit pane's resting state: Exposure & Tone open, every other group
    // closed. Applied at startup and re-enforced after mask-mode round trips.
    void resetEditGroupsToDefault();

    EditDataProvider *editDataProvider;
    class ImageArea *imageArea_;
    sigc::connection modeconn;
    bool photoLoadedOnce; // Used to indicated that a photo has been loaded yet
    std::shared_ptr<RTSurface> ornamentSurface;
    EditorMode prevMode;

    // Color tool pagination (orb dots + stack)
    Gtk::Stack* colorToolStack_ = nullptr;
    Gtk::ToggleButton* colorDots_[3] = {};
    bool colorDotBlock_ = false;
    int colorDotActive_ = 0;
    std::unique_ptr<GradingPresetMenu> gradingPresets_;
    bool gradingPreviewActive_ = false;

    bool maskModeActive_ = false;
    unsigned editGroupRestoreGeneration_ = 0;
    sigc::connection editGroupCollapseConn_;
    sigc::connection stripVisibilityConn_;
    bool quickPreviewActive_ = false;
    int quickPreviewVariant_ = -1;
    sigc::connection quickPreviewFinalizeConn_;
    sigc::connection quickPreviewRestoreConn_;
    // The last Auto result, so a click applies what the hover worked out.
    struct QuickAutoResult;
    std::unique_ptr<QuickAutoResult> quickAutoResult_;
    struct QuickWheels;
    std::shared_ptr<QuickWheels> quickWheels_;
    // Pointer-position polls that close the hover dropdowns. They capture
    // `this`, so the destructor must be able to stop them.
    std::vector<std::shared_ptr<sigc::connection>> hoverMenuPollConns_;
    std::unique_ptr<Glib::ThreadPool> quickAutoEditPool_;
    std::shared_ptr<SteepAutoPreview> quickAutoPreview_;
    std::shared_ptr<std::atomic<unsigned>> quickAutoEditGeneration_;
    unsigned autoLevelGeneration_ = 0;   // GUI thread only
    Thumbnail* quickAutoEditThumbnail_ = nullptr;
    bool quickAutoEditCommitPending_ = false;
    rtengine::procparams::ProcParams quickPreviewRestore_;
    rtengine::procparams::ToneCurveParams savedToneCurve_;
    rtengine::procparams::VibranceParams savedVibrance_;
    rtengine::procparams::SharpeningParams savedSharpening_;
    rtengine::procparams::SHParams savedSH_;
    rtengine::procparams::BlackWhiteParams savedBlackWhite_;
    rtengine::procparams::LCurveParams savedLabCurve_;
    // The colour tools on the Mask pane. White balance and Colour Grading are
    // bridged into the selected spot (warm + colour-correction grid); the
    // mixer, Point Color and RGB curves have no per-spot form and are greyed
    // out there. All of them are put back after every write, like the above,
    // so nothing done on the Mask pane recolours the whole photo.
    rtengine::procparams::WBParams savedWB_;
    rtengine::procparams::ColorGradingParams savedColorGrading_;
    rtengine::procparams::HSVEqualizerParams savedHSV_;
    rtengine::procparams::PointColorParams savedPointColor_;
    rtengine::procparams::RGBCurvesParams savedRGBCurves_;
    // Detail and effects tools put back the same way; Texture, Clarity,
    // Grain and Dehaze are bridged in bridgeDetailToSpot.
    rtengine::procparams::TextureParams savedTexture_;
    rtengine::procparams::ClarityParams savedClarity_;
    rtengine::procparams::GrainParams savedGrain_;
    rtengine::procparams::DehazeParams savedDehaze_;
    rtengine::procparams::DirPyrDenoiseParams savedDenoise_;
    bool bridgeDetailToSpot(rtengine::procparams::ProcParams* params, int id,
                            rtengine::procparams::LocallabParams::LocallabSpot& spot) const;
    bool isDetailBridgeEvent(int id) const;
    bool isBWBridgeEvent(int id) const;
    void saveColourMaskGlobals(const rtengine::procparams::ProcParams& params);
    void restoreColourMaskGlobals(rtengine::procparams::ProcParams& params) const;
    bool bridgeColourToSpot(rtengine::procparams::ProcParams* params, int id,
                            rtengine::procparams::LocallabParams::LocallabSpot& spot) const;
    void setGlobalOnlyToolsSensitive(bool sensitive);
    // A group reset X pressed on the Mask pane: the bridge resets these
    // panels' fields on the selected spot (see resetGroupToNeutral).
    std::vector<ToolPanel*> pendingMaskGroupReset_;

    bool bridgeGlobalToSpot(rtengine::procparams::ProcParams* params, const rtengine::ProcEvent& event);
    void loadSpotIntoGlobalTools();
    void updateResetButtons(const rtengine::procparams::ProcParams* written = nullptr);
    void captureBaseline();
    void captureNeutralReference();
    /// The panels the tool groups' reset buttons judge and restore.
    std::vector<ToolPanel*> groupToolPanels() const;
    /// Put a tool group back to the unedited photograph and let the X settle.
    void resetGroupToNeutral(std::initializer_list<ToolPanel*> panels,
                             PreviewStrip* strip);
    /// The photo with no edits on it: the default processing profile for this
    /// image type. Group reset restores it, and a group shows its X whenever
    /// it differs from it.
    const rtengine::procparams::ProcParams& neutralReference() const
    {
        return neutralParams_;
    }
    void buildQuickEditBar();
    void applyQuickEditParams(rtengine::procparams::ProcParams params, const Glib::ustring& descr, bool commit);
    void requestQuickAutoParams(int mode, const Glib::ustring& descr, bool commit,
                                const SteepAutoLook* wheels = nullptr);
    void commitGradeWheels(const rtengine::procparams::ColorGradingParams& grade, const Glib::ustring& descr);
    rtengine::procparams::ProcParams makeQuickBWParams(int mode) const;
    void endQuickPreview();
    /// Put the unpreviewed parameters back, for a caller about to edit them.
    void dropQuickPreview(rtengine::procparams::ProcParams* params);
    // What the panels wrote when the photo was opened. Geometry (crop, rotate,
    // perspective) is judged against this, because "uncropped" is a property of
    // the file rather than of the profile.
    rtengine::procparams::ProcParams baselineParams_;
    // What the photo looks like with nothing applied. Every tool group is
    // judged against this, so an edit made by Auto Edit, by a preset, or in an
    // earlier session all read as an edit and can all be cleared.
    rtengine::procparams::ProcParams neutralParams_;
    // The default profile neutralParams_ was built from, kept by value so the
    // round trip through the tool panels is paid once per session rather than
    // once per photo, without trusting a pointer the profile store may free
    // and reallocate at the same address.
    rtengine::procparams::ProcParams neutralSource_;
    bool neutralIsRaw_ = true;
    bool neutralValid_ = false;
    bool isRawImage_ = true;
    bool suppressResetUpdate_ = false;

    // Collapsible transform sections (content box + label for programmatic expand)
    Gtk::Box* cropSectionContent_ = nullptr;
    SectionHeader* cropSectionHeader_ = nullptr;
    Gtk::Button* cropResetBtn_ = nullptr;
    Gtk::Box* perspSectionContent_ = nullptr;
    SectionHeader* perspSectionHeader_ = nullptr;
    Gtk::Button* perspResetBtn_ = nullptr;
    Gtk::Box* advSectionContent_ = nullptr;
    SectionHeader* advSectionHeader_ = nullptr;
    void expandTransformSection(Gtk::Box* content, SectionHeader* header);

    // Debounced mask overlay toggling
    sigc::connection maskPoll_;
    bool canvasMaskActive_ = false;
    void stopCanvasMask();
    void refreshCanvasMask(int index);
    sigc::connection hoverMaskDebounce_;
    sigc::connection hoverMaskWatchdog_;

    // The mask-mode global snapshot belongs to ONE image. Opening another
    // photo invalidates it; the next write in mask mode takes a fresh one
    // before the tool panels overwrite the globals with spot values.
    bool maskGlobalsValid_ = false;
    void refreshMaskModeGlobals(const rtengine::procparams::ProcParams* params);

    // Smart Mask pick waiting for the image to be segmented (aiMaskPickSelected)
    sigc::connection aiMaskPickPoll_;
    int aiMaskPickX_ = -1;
    int aiMaskPickY_ = -1;
    int aiMaskPickAttempts_ = 0;
    bool completeAIMaskPick();
    void cancelPendingAIMaskPick();
    bool pendingHoverState_ = false;
    bool hoverMaskApplied_ = false;  // tracks what state was last sent to engine
    int hoverPreviewSpot_ = -1;
    int hoverRestoreSpot_ = -1;
    int hoverMissCount_ = 0;  // consecutive watchdog misses before turning off
    void applyHoverMask();
    /// @param force clear the engine's mask preview even when this panel
    ///        believes it never turned one on -- true after an image change,
    ///        when that belief describes the previous photograph.
    void turnOffMaskOverlay(bool force = false);
    aimaskthumb::Tile editedImageMaskThumb(int classIndex, float threshold,
                                           int maxW, int maxH);

public:
    enum class Panel {
        FAVORITE,
        EXPOSURE,
        DETAILS,
        COLOR,
        ADVANCED,
        LOCALLAB,
        TRANSFORM_PANEL,
        RAW,
    };

    enum class Tool {
        TONE_CURVE,
        SHADOWS_HIGHLIGHTS,
        TONE_EQUALIZER,
        IMPULSE_DENOISE,
        AI_DENOISE,
        DEFRINGE_TOOL,
        COMPRESSGAMUT_TOOL,
        SPOT,
        DIR_PYR_DENOISE,
        EPD,
        SHARPENING_TOOL,
        LOCAL_CONTRAST,
        SHARPEN_EDGE,
        SHARPEN_MICRO,
        L_CURVE,
        RGB_CURVES,
        COLOR_TONING,
        COLOR_GRADING,
        LENS_GEOM,
        LENS_PROF,
        DISTORTION,
        ROTATE,
        VIBRANCE,
        COLOR_APPEARANCE,
        WHITE_BALANCE,
        VIGNETTING,
        RETINEX_TOOL,
        GRADIENT,
        LOCALLAB,
        PC_VIGNETTE,
        PERSPECTIVE,
        CA_CORRECTION,
        CH_MIXER,
        BLACK_WHITE,
        RESIZE_TOOL,
        PR_SHARPENING,
        FRAMING,
        CROP_TOOL,
        ICM,
        WAVELET,
        DIR_PYR_EQUALIZER,
        HSV_EQUALIZER,
        POINT_COLOR,
        TEXTURE,
        CLARITY,
        GRAIN,
        LIGHT_EFFECTS,
        LENS_BLUR,
        FILM_PRESETS,
        FILM_SIMULATION,
        SOFT_LIGHT,
        DEHAZE,
        DOUBLE_EXPOSURE,
        SENSOR_BAYER,
        SENSOR_XTRANS,
        BAYER_PROCESS,
        XTRANS_PROCESS,
        BAYER_PREPROCESS,
        PREPROCESS,
        DARKFRAME_TOOL,
        FLATFIELD_TOOL,
        RAW_CA_CORRECTION,
        RAW_EXPOSURE,
        PREPROCESS_WB,
        BAYER_RAW_EXPOSURE,
        XTRANS_RAW_EXPOSURE,
        FATTAL,
        FILM_NEGATIVE,
        PD_SHARPENING,
    };

    struct ToolTree {
        Tool id;
        std::vector<ToolTree> children;
    };

    using ToolLayout = std::unordered_map<Panel, const std::vector<ToolTree> &, ScopedEnumHash>;

    CoarsePanel* coarse;
    Gtk::Notebook* toolPanelNotebook;
    ModeButtonBar* modeButtonBar;
    Gtk::Stack* modeStack;

    ToolPanelCoordinator(bool batch = false);
    ~ToolPanelCoordinator () override;

    static const ToolLayout &getDefaultToolLayout();
    /**
     * Gets the tool with the provided tool name.
     *
     * @param name The tool name as a raw string.
     * @return The tool.
     * @throws std::out_of_range If the name is not recognized.
     */
    static Tool getToolFromName(const std::string &name);
    /**
     * Gets the tool name for the tool's ToolPanel as a string.
     *
     * @param tool The name as a raw string, or an empty string if the tool is
     * unknown.
     */
    static std::string getToolName(Tool tool);
    static bool isFavoritable(Tool tool);

    bool getChangedState()
    {
        return hasChanged;
    }
    void resetChangedState()
    {
        hasChanged = false;
    }
    void updateCurveBackgroundHistogram(
        const LUTu& histToneCurve,
        const LUTu& histLCurve,
        const LUTu& histCCurve,
        const LUTu& histLCAM,
        const LUTu& histCCAM,
        const LUTu& histRed,
        const LUTu& histGreen,
        const LUTu& histBlue,
        const LUTu& histLuma,
        const LUTu& histLRETI
    );
    void foldAllButOne(Gtk::Box* parent, FoldableToolPanel* openedSection);
    void applyUIComplexity(int complexityLevel);
    void updateToolLocations(
        const std::vector<Glib::ustring> &favorites, bool cloneFavoriteTools);

    // multiple listeners can be added that are notified on changes (typical: profile panel and the history)
    void addPParamsChangeListener(PParamsChangeListener* pp)
    {
        paramcListeners.push_back(pp);
    }

    /**
     * Drives the exposure slider from the STEEP_EDIT_BENCH harness.
     *
     * Sets the widget and raises EvExpComp directly, deliberately bypassing
     * the Adjuster debounce so the measurement isolates engine latency.
     *
     * @return false when the tone curve tool or the processor is unavailable.
     */
    bool benchDriveExposure(double ev, bool realDrag = false, int target = 0);

    // toolpanellistener interface
    void refreshPreview(const rtengine::ProcEvent& event) override;
    void panelChanged(const rtengine::ProcEvent& event, const Glib::ustring& descr) override;
    void panelChangedDuringDrag(const rtengine::ProcEvent& event, const Glib::ustring& descr) override;
    void setTweakOperator (rtengine::TweakOperator *tOperator) override;
    void unsetTweakOperator (rtengine::TweakOperator *tOperator) override;
    void hoverMaskChanged(bool hover, bool forceRedraw = false, int spotIndex = -1) override;

    // FilmNegProvider interface
    void imageTypeChanged (bool isRaw, bool isBayer, bool isXtrans, bool isMono = false, bool isGainMapSupported = false) override;

    // profilechangelistener interface
    void profileChange(
        const rtengine::procparams::PartialProfile* nparams,
        const rtengine::ProcEvent& event,
        const Glib::ustring& descr,
        const ParamsEdited* paramsEdited = nullptr,
        bool fromLastSave = false
    ) override;
    void setDefaults(const rtengine::procparams::ProcParams* defparams) override;

    // DirSelectionListener interface
    void dirSelected(const Glib::ustring& dirname, const Glib::ustring& openfile);

    // to support the GUI:
    CropGUIListener* getCropGUIListener();  // through the CropGUIListener the editor area can notify the "crop" ToolPanel when the crop selection changes

    // init the toolpanelcoordinator with an image & close it
    void initImage(rtengine::StagedImageProcessor* ipc_, bool israw);
    void closeImage();

    // Forward the browser tab's filter to the double-exposure picker.
    void setDoubleExposureBrowserFilterProvider(std::function<BrowserFilter()> provider);

    void setDoubleExposureBrowserDirProvider(std::function<Glib::ustring()> provider);
    void setDoubleExposureOpenPartnerHandler(std::function<void(const Glib::ustring&, const Glib::ustring&)> handler);

    // update the "expanded" state of the Tools
    void updateToolState();

    /// Builds one of the tools the next coordinator needs, ahead of time, and
    /// returns false once none is left. Lets the window prepare the editor in
    /// steps short enough not to be felt.
    static bool prepareNextTool();
    void openAllTools();
    void closeAllTools();
    // read/write the "expanded" state of the expanders & read/write the crop panel settings (ratio, guide type, etc.)
    void readOptions();
    void writeOptions();
    void writeToolExpandedStatus(std::vector<int> &tpOpen);
    void updateShowtooltipVisibility (bool showtooltip);

    // wbprovider interface
    void getAutoWB (double& temp, double& green, double equal, rtengine::StandardObserver observer, double tempBias) override
    {
        if (ipc) {
            ipc->getAutoWB(temp, green, equal, observer, tempBias);
        }
    }
    void getCamWB (double& temp, double& green, rtengine::StandardObserver observer) override
    {
        if (ipc) {
            ipc->getCamWB(temp, green, observer);
        }
    }

    //DFProvider interface
    const rtengine::RawImage* getDF() override;

    //FFProvider interface
    rtengine::RawImage* getFF() override;
    Glib::ustring GetCurrentImageFilePath() override;

    // FilmNegProvider interface
    bool getFilmNegativeSpot(rtengine::Coord spot, int spotSize, RGB &refInput, RGB &refOutput) override;

    // rotatelistener interface
    void straightenRequested () override;
    void requestAutoLevel () override;
    // The blocking twin, for a caller that needs the answer (MCP).
    bool autoLevelRequested (double& correction);
    void autoCropRequested () override;
    void autoPerspRequested (bool corr_pitch, bool corr_yaw, double& rot, double& pitch, double& yaw, const std::vector<rtengine::ControlLine> *lines = nullptr) override;
    double autoDistorRequested () override;

    // spotwblistener interface
    void spotWBRequested (int size) override;

    // pointcolorpicklistener interface
    void pointColorPickRequested() override;

    // croppanellistener interface
    void cropSelectRequested () override;

    // PerspCorrectionPanelListener interface
    void controlLineEditModeChanged(bool active) override;

    // icmpanellistener interface
    void saveInputICCReference(const Glib::ustring& fname, bool apply_wb) override;

    // imageareatoollistener interface
    void spotWBselected(int x, int y, Thumbnail* thm = nullptr) override;
    void aiMaskPickSelected(int x, int y) override;
    void pointColorSelected(int x, int y, Thumbnail* thm = nullptr) override;
    void sharpMaskSelected(bool sharpMask) override final;
    int getSpotWBRectSize() const override;
    void cropSelectionReady() override;
    void rotateSelectionReady(double rotate_deg, Thumbnail* thm = nullptr) override;
    ToolBar* getToolBar() const final;
    CropGUIListener* startCropEditing(Thumbnail* thm = nullptr) override;

    void updateTPVScrollbar(bool hide);
    bool handleShortcutKey(GdkEventKey* event);

    // ToolBarListener interface
    void toolDeselected(ToolMode tool) override;
    void toolSelected (ToolMode tool) override;
    void editModeSwitchedOff () final;

    void setEditProvider(EditDataProvider *provider);

    /// Forwarded from EditorPanel's processing-state changes (GTK thread).
    void setProcessingActivity(bool inProcessing);
    void setLevelingGridCallback(std::function<void(bool)> cb);

    void setThumbnail(Thumbnail* thm);

    // Hover previews (see ProfileChangeListener).
    bool quickPreviewSource(rtengine::procparams::ProcParams& params) const override;
    void beginQuickPreview(const rtengine::procparams::ProcParams& params, const Glib::ustring& descr) override;
    void cancelQuickPreview() override;

    void setProgressListener(rtengine::ProgressListener *pl);

protected:
    static std::unordered_map<std::string, Tool> toolNamesReverseMap;

    std::unordered_map<Tool, const ToolTree *, ScopedEnumHash>
        toolToDefaultToolTreeMap;

    FoldableToolPanel *getFoldableToolPanel(Tool tool) const;
    FoldableToolPanel *getFoldableToolPanel(const ToolTree &tool) const;

    // Tools the current editor no longer offers. The engine still applies them
    // from older photos and pasted profiles, so each is listed under Advanced,
    // with its off switch, while a photo uses it. The costly ones are not even
    // built before that: until then a photo's settings for them pass through
    // the editor untouched.
    struct AdvancedTool {
        Tool id;
        std::function<bool(const rtengine::procparams::ProcParams&)> inUse;
        std::function<FoldableToolPanel*()> build;
        FoldableToolPanel* panel;   // null until built
        std::size_t slot;           // position in expList
    };
    std::vector<AdvancedTool> advancedTools_;
    std::unique_ptr<rtengine::procparams::ProcParams> toolDefaults_;

    void setUpAdvancedTools();
    AdvancedTool* findAdvancedTool(Tool id);
    void buildAdvancedTool(AdvancedTool& tool);
    void updateAdvancedTools(const rtengine::procparams::ProcParams& params, bool photoOpened);
    void connectAdvancedListeners();

    void updateFavoritesPanel(
        const std::vector<Glib::ustring> &favorites, bool cloneFavoriteTools);
    template <typename T>
    typename std::enable_if<std::is_convertible<T, const ToolTree>::value, void>::type
    updateToolPanel(
        Gtk::Box *panelBox,
        const std::vector<T> &children,
        int level,
        const std::unordered_set<Tool, ScopedEnumHash> &favorites,
        bool cloneFavoriteTools);

private:
    void panelChangedFromPreviewStrip(
        PreviewStrip* source,
        const rtengine::ProcEvent& event,
        const Glib::ustring& descr);
    void deferPanelChanged(const rtengine::ProcEvent& event, const Glib::ustring& descr);
    // Handle drags (gradient, tilt-shift, spots, mask spots) keep only the
    // latest position, paced like slider drags.
    std::unique_ptr<DelayedCall<rtengine::ProcEvent, Glib::ustring>> dragPanelChange_;
    bool retryDeferredPanelChanged();

    bool deferredPanelChangePending_ = false;
    bool deferredPanelChangeTimerActive_ = false;
    rtengine::ProcEvent deferredPanelChangeEvent_;
    Glib::ustring deferredPanelChangeDescr_;
    sigc::connection deferredPanelChangeConn_;
    PreviewStrip* previewStripChangeSource_ = nullptr;
    PreviewStrip* deferredPreviewStripChangeSource_ = nullptr;
    unsigned deferredMetadataReadGeneration_ = 0;

    IdleRegister idle_register;
};
