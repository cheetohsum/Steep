/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
 *  Copyright (c) 2010 Oliver Duis <www.oliverduis.de>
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

#include "albumbrowser.h"
#include "browserfilter.h"
#include "phototagwidgets.h"
#include "extprog.h"
#include "histogrampanel.h"
#include "history.h"
#include "imageareapanel.h"
#include "motion.h"
#include "presetlistpanel.h"
#include "progressconnector.h"
#include "thumbnaillistener.h"
#include "windows/saveasdlg.h"
#include "windows/navigatordialog.h"
#include "windows/historydialog.h"

#include "rtengine/noncopyable.h"
#include "rtengine/rtengine.h"

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_set>

#include <gtkmm.h>

#include "steeppopup.h"

namespace rtengine
{
template<typename T>
class array2D;
}

using ExternalEditorChangedSignal = sigc::signal<void>;

class BatchQueueEntry;
class DirBrowser;
class EditorPanel;
class FilePanel;
class IndicateClippedPanel;
class MyProgressBar;
class Navigator;
class PlacesBrowser;
class PopUpButton;
class PreviewModePanel;
class RecentBrowser;
class RTAppChooserDialog;
class Thumbnail;
class ToolPanelCoordinator;

struct EditorPanelIdleHelper {
    EditorPanel* epanel;
    bool destroyed;
    int pending;
};

class RTWindow;

// Writes a thumbnail's params (sidecar, cache, XMP) on the background save
// worker that EditorPanel uses, after setProcParams(..., updateCacheNow=false).
// Batch actions in the browser (paste, Auto Edit, auto-level) wrote each file
// from the GUI thread, which froze the window while a sleeping disk woke up.
void queueThumbnailParamsFlush (Thumbnail* thm);
// Prioritise the affected photo before copying its sidecar or changing its path.
void waitForThumbnailSaves (Thumbnail* thm, bool changingName);
bool thumbnailSavesPending ();
// Background deletion brackets unlinking so queued retries cannot recreate a PP3.
void prepareThumbnailDeletion (const std::vector<Glib::ustring>& files);
void finishThumbnailDeletion (const Glib::ustring& file, bool removed);

class EditorPanel final :
    public Gtk::Box,
    public PParamsChangeListener,
    public rtengine::ProgressListener,
    public ThumbnailListener,
    public HistoryBeforeLineListener,
    public rtengine::HistogramListener,
    public HistogramPanelListener,
    public rtengine::NonCopyable
{
    friend class FilmstripFilterTests;
public:

    explicit EditorPanel (FilePanel* filePanel = nullptr);
    ~EditorPanel () override;

    void open (Thumbnail* tmb, rtengine::InitialImage* isrc);
    void openPhaseB (Thumbnail* tmb);
    void setQuickPreview (Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale, const Glib::ustring& sourceFile = Glib::ustring());
    // Replaces the placeholder with a sharper one for the same photo, only
    // while that placeholder is still what the canvas shows. Never cancels
    // or re-arms anything (unlike setQuickPreview).
    void upgradeQuickPreview (Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale, const Glib::ustring& sourceFile);
    bool setTransientEditPreview(
        const Glib::ustring& sourceFile,
        const rtengine::procparams::ProcParams* params,
        bool restore);
    void setAspect ();
    void on_realize () override;
    void leftPaneButtonReleased (GdkEventButton *event);
    void rightPaneButtonReleased (GdkEventButton *event);

    void setParent (RTWindow* p)
    {
        parent = p;
        if (!p) {
            // Managed editors can outlive the window's FilePanel during teardown.
            fPanel = nullptr;
        }
    }

    void setParentWindow (Gtk::Window* p)
    {
        parentWindow = p;

        if (p && navigator && !navigatorDialog_) {
            navigatorDialog_ = new NavigatorDialog(*p, navigator);
        }
        if (p && history && !historyDialog_) {
            historyDialog_ = new HistoryDialog(*p, history);
        }
    }

    void writeOptions();
    void writeToolExpandedStatus (std::vector<int> &tpOpen);
    void scheduleOptionsWrite();
    void scheduleEditorDirSync(const Glib::ustring& dirName, const char* source, unsigned int delayMs);
    void updateShowtooltipVisibility (bool showtooltip);

    void showTopPanel (bool show);
    bool isRealized()
    {
        return realized;
    }
    // ProgressListener interface
    void setProgress(double p) override;
    void setProgressStr(const Glib::ustring& str) override;
    void setProgressState(bool inProcessing) override;
    void error(const Glib::ustring& descr) override;

    void error(const Glib::ustring& title, const Glib::ustring& descr);
    void displayError(const Glib::ustring& title, const Glib::ustring& descr);  // this is called by error in the gtk thread
    void refreshProcessingState (bool inProcessing); // this is called by setProcessingState in the gtk thread
    void flushQueuedProgressUI();

    // PParamsChangeListener interface
    void procParamsChanged(
        const rtengine::procparams::ProcParams* params,
        const rtengine::ProcEvent& ev,
        const Glib::ustring& descr,
        const ParamsEdited* paramsEdited = nullptr
    ) override;
    void clearParamChanges() override;

    // thumbnaillistener interface
    void procParamsChanged (Thumbnail* thm, int whoChangedIt, bool upgradeHint) override;

    // HistoryBeforeLineListener
    bool wantsBeforeUpdates() const override { return beforeIpc != nullptr; }
    void historyBeforeLineChanged (const rtengine::procparams::ProcParams& params) override;

    // HistogramListener
    void histogramChanged(
        const LUTu& histRed,
        const LUTu& histGreen,
        const LUTu& histBlue,
        const LUTu& histLuma,
        const LUTu& histToneCurve,
        const LUTu& histLCurve,
        const LUTu& histCCurve,
        const LUTu& histLCAM,
        const LUTu& histCCAM,
        const LUTu& histRedRaw,
        const LUTu& histGreenRaw,
        const LUTu& histBlueRaw,
        const LUTu& histChroma,
        const LUTu& histLRETI,
        int vectorscopeScale,
        const array2D<int>& vectorscopeHC,
        const array2D<int>& vectorscopeHS,
        int waveformScale,
        const array2D<int>& waveformRed,
        const array2D<int>& waveformGreen,
        const array2D<int>& waveformBlue,
        const array2D<int>& waveformLuma
    ) override;
    void setObservable(rtengine::HistogramObservable* observable) override;
    bool updateHistogram(void) const override;
    bool updateHistogramRaw(void) const override;
    bool updateVectorscopeHC(void) const override;
    bool updateVectorscopeHS(void) const override;
    bool updateWaveform(void) const override;

    // HistogramPanelListener
    void scopeTypeChanged(Options::ScopeType new_type) override;

    // event handlers
    void info_toggled ();
    void hideHistoryActivated ();
    void tbRightPanel_1_toggled ();
    void tbTopPanel_1_toggled ();
    void beforeAfterToggled ();
    bool isBeforeLocked() const;
    void setBeforeLocked(bool locked);
    void saveAsPressed ();
    void queueImgPressed ();
    void sendToExternal();
    void sendToExternalChanged(int);
    void sendToExternalPressed();
    void openNextEditorImage ();
    void openPreviousEditorImage ();
    void syncFileBrowser ();

    // Signals.
    ExternalEditorChangedSignal * getExternalEditorChangedSignal();
    void setExternalEditorChangedSignal(ExternalEditorChangedSignal *signal);

    void tbTopPanel_1_visible (bool visible);
    bool CheckSidePanelsVisibility();
    void tbShowHideSidePanels_managestate();
    void toggleSidePanels();
    void toggleSidePanelsZoomFit();

    void saveProfile ();
    // saveProfile with the disk round trip moved off the GUI thread; for the
    // view-switch path, where a spun-down disk froze the whole switch.
    void saveProfileAsync ();
    // Wait for pending background sidecar/cache writes (call before exit).
    static void drainBackgroundSaves ();
    // Switch self-test only: leave a real exposure edit on the open image.
    void debugNudgeExposure ();
    void collapseFilterBar();  // Collapse filter bar to prevent filmstrip overlap
    void restoreEditorFilter();
    // Filter toggles shared with the browser's filter bar across view switches.
    FilterToggles getFilterToggles() const;
    void setFilterToggles(const FilterToggles& toggles);
    void closeAlbumView ();  // public: close album view + deselect sidebar
    Glib::ustring getShortName ();
    Glib::ustring getFileName () const;
    bool handleShortcutKey (GdkEventKey* event);

    bool getIsProcessing() const
    {
        return isProcessing;
    }
    void signalStopProcessing()
    {
        if (ipc) {
            ipc->signalStop();
        }
        if (beforeIpc) {
            beforeIpc->signalStop();
        }
    }
    PreviewModePanel* getPreviewModePanel();
    IndicateClippedPanel* getIndicateClippedPanel();
    Gtk::ToggleButton* getToggleHistogramProfile() { return toggleHistogramProfile; }

    // Color management accessors (delegated to ColorManagementToolbar)
    int getRenderingIntent () const;
    void setRenderingIntent (int i);
    bool getSoftProofing () const;
    void setSoftProofing (bool a);
    bool getGamutCheck () const;
    void setGamutCheck (bool a);
    int getMonitorProfileIndex () const;
    void setMonitorProfileIndex (int i);
    int getMonitorProfileCount () const;
    Glib::ustring getMonitorProfileName (int i) const;
    void updateExternalEditorWidget(int selectedIndex, const std::vector<ExternalEditor> &editors);
    void updateProfiles (const Glib::ustring &printerProfile, rtengine::RenderingIntent printerIntent, bool printerBPC);
    void updateTPVScrollbar (bool hide);
    void updateHistogramPosition (int oldPosition, int newPosition);
    void updateToolPanelToolLocations(
        const std::vector<Glib::ustring> &favorites, bool cloneFavoriteTools);

    // Returns sidebar/filmstrip insets for queue overlay positioning
    void getQueueOverlayInsets (int& left, int& top, int& right) const;

    // Browser → editor: put the editor's panels in their shown state (no
    // transition; the old fraction-driven slide was never wired up).
    void animateEditorIn(bool skipFilmstrip = false);

    // Left panel (history) visibility for sync with browser sidebar
    bool isLeftPanelVisible() const { return hidehp && hidehp->get_active(); }
    void setLeftPanelVisible(bool visible) { if (hidehp && hidehp->get_active() != visible) hidehp->set_active(visible); }
    void syncDirectoryHighlight(const Glib::ustring& directory);
    void showEditorDir(const Glib::ustring& directory);
    /// The folder the browser view is on, or that of the open photo.
    Glib::ustring browserDirectory() const;

    void defaultMonitorProfileChanged (const Glib::ustring &profile_name, bool auto_monitor_profile);

    bool saveImmediately (const Glib::ustring &filename, const SaveFormat &sf);

    void showNavigatorDialog();
    void showHistoryDialog();

    Gtk::Box* catalogPane;
    /// Width the floating left sidebar currently occupies, and the start
    /// margin every widget that must clear it is held at.
    int leftSidebarInset_ = -1;
    void applyLeftSidebarInset(int width);

    // MCP server access
    rtengine::StagedImageProcessor* getIpc() const { return ipc; }
    ToolPanelCoordinator* getTpc() const { return tpc; }

private:
    Gtk::Box* filmstripActionBar;
    Gtk::Button* filmstripRankBtns[5];
    // C++-owned swap icons (never Gtk::manage): set_image() drops the old
    // image and a managed one is destroyed on unparent — swapping then
    // renders a corrupted icon on Windows and crashes on Linux.
    Gtk::Image* iFilmstripStarGold_[5] = {};
    Gtk::Image* iFilmstripStarPlain_[5] = {};
    int filmstripCurrentRating;
    std::map<std::string, Gtk::CheckMenuItem*> editorCopyFilters_;
    /// One row that reads "All" or "None" depending on what is ticked below
    /// it, for the whole list and for each group.
    Gtk::MenuItem* copyFilterToggle_ = nullptr;
    std::vector<std::pair<Gtk::MenuItem*, std::vector<Gtk::CheckMenuItem*>>> copyFilterGroupToggles_;
    void refreshCopyFilterToggle();
    Gtk::Menu* editorCopyFilterMenu_;
    void updateFilmstripStars(int highlightUpTo);
    Gtk::Revealer* colorLabelRevealer_;
    sigc::connection ratingPaletteCloseConn_;
    sigc::connection ratingPaletteOpenConn_;
    bool ratingPalettePinned_ = false;
    // What the palette offers (right-click it to choose): the unrank +
    // star buttons, and the separator + colour label buttons.
    std::vector<Gtk::Widget*> ratingStarWidgets_;
    std::vector<Gtk::Widget*> ratingLabelWidgets_;
    Gtk::Box* ratingPaletteBox_ = nullptr;
    Gtk::Box* ratingPaletteReservation_ = nullptr;
    Gtk::Box* ratingPaletteAnchor_ = nullptr;
    int ratingCollapsedWidth_ = 0;
    std::unique_ptr<Gtk::Menu> ratingPaletteMenu_;
    void applyRatingPaletteParts();
    void showRatingPaletteMenu(GdkEventButton* event);
    // Thin hot strips along the panel borders; they replaced the
    // collapse/expand toggle buttons
    Gtk::EventBox* leftEdgeGrip_ = nullptr;
    Gtk::EventBox* rightEdgeGrip_ = nullptr;
    Gtk::EventBox* topEdgeGrip_ = nullptr;
    bool programmaticSidebarChange_ = false;  // suppress preference writes during auto-collapse

public:
    // Collapse the left sidebar when entering edit view (the left-edge
    // hot strip re-expands it)
    void collapseLeftSidebarForEdit ();

private:

    // Filmstrip flag/reject
    Gtk::Button* filmstripFlagBtn_;
    Gtk::Button* filmstripRejectBtn_;
    Gtk::Image* iFilmstripFlagPick_ = nullptr;    // C++-owned swap icons (never Gtk::manage)
    Gtk::Image* iFilmstripFlagUnflag_ = nullptr;
    int filmstripCurrentPick_;
    void updateFilmstripFlagBtn();
    void scheduleFilmstripLivePreview(const Glib::ustring& sourceFile, unsigned int sourceSession);
    void updateFilmstripLivePreview(const Glib::ustring& sourceFile, unsigned int sourceSession);
    sigc::connection filmstripPreviewUpdateConn_;

    // Hands the settled engine render to the thumbnail so the browser can
    // show exactly what the editor shows (see Thumbnail::setEditorRender).
    void scheduleEditorRenderCapture();
    void captureEditorRender();
    sigc::connection editorRenderCaptureConn_;

    // The open image's thumbnail is given the editor's params once edits go
    // quiet, not after every pass: mid-drag that copied the params twice,
    // took the thumbnail mutex and redrew (or re-rendered) the filmstrip
    // entry between every two ticks.
    void scheduleThumbnailParamsSync();
    void syncThumbnailParamsNow();
    sigc::connection refinementStatusConn_;
    sigc::connection thumbnailParamsSyncConn_;
    unsigned long long lastCapturedSettledSerial_ = 0;
    Glib::ustring pendingFilmstripPreviewFile_;
    unsigned int pendingFilmstripPreviewSession_ = 0;

    // Album view sort
    Gtk::MenuButton* albumSortBtn_;
    std::unique_ptr<steepui::PopupMenu> albumSortPopup_;
    Gtk::RadioMenuItem* albumSortMethod_[Options::SORT_METHOD_COUNT];
    Gtk::RadioMenuItem* albumSortOrder_[2];
    void albumSortChanged ();

    PhotoTagFilter* editorPhotoTagFilter_ = nullptr;
    PhotoTagFilter* albumPhotoTagFilter_ = nullptr;
    std::vector<Glib::ustring> albumAllFiles_;
    void applyAlbumTagFilter();

    // Filter bar
    Gtk::ToggleButton* tbFilterBar;
    Gtk::Label* filterCountBadge_ = nullptr; // how many filters are on, shown while the bar is closed
    Gtk::Revealer* filterBarRevealer;
    Gtk::ToggleButton* fbUnRanked;
    Gtk::ToggleButton* fbRank[5];
    Gtk::ToggleButton* fbUnCLabeled;
    Gtk::ToggleButton* fbCLabel[5];
    Gtk::ToggleButton* fbEdited[2];
    Gtk::ToggleButton* fbRecentlySaved[2];
    Gtk::ToggleButton* fbPicked;      // pick flag == 1
    Gtk::ToggleButton* fbUnflagged;   // pick flag == 0 ("unpicked")
    Gtk::ToggleButton* fbRejected;    // pick flag == -1
    Gtk::Button* fbClearAll;
    Gtk::Entry* fbSearchEntry;
    bool filterBarBlockSignals;
    Gtk::ToggleButton* fbGlobalScope_ = nullptr;
    sigc::connection fbGlobalScopeConn_;
    // Rating filter, as in the browser: a star shows that rating and up,
    // clicked again that rating only, a third click clears it.
    int fbRankAnchor_ = 0;
    bool fbRankExact_ = false;
    bool rankButtonPressed(GdkEventButton* event, int star); // 0 = unrated
    void setRankButtons();
    void onGlobalScopeChanged(bool on);

    // Filetype filter in editor filter bar
    Gtk::MenuButton* fbFiletypeButton_;
    Gtk::Popover* fbFiletypePopover_;
    Gtk::Box* fbFiletypeBox_;
    Gtk::CheckButton* fbFiletypeAllCheck_;
    Gtk::CheckButton* fbFiletypeDefaultCheck_;
    std::map<std::string, Gtk::CheckButton*> fbFiletypeChecks_;
    bool fbFiletypeBlockSignals_ = false;
    void rebuildEditorFiletypePopover();
    void onEditorFiletypeCheckToggled(const std::string& ft);
    void onEditorFiletypeAllToggled();
    void onEditorFiletypeDefaultToggled();
    void updateEditorFiletypeDefaultCheck();

    void filterBarToggled();
    int editorFilterCount() const;
    void filterBarChanged();
    void filterBarClearAll();
    void applyEditorFilter();
    BrowserFilter buildEditorFilter();

    void close ();

    BatchQueueEntry*    createBatchQueueEntry ();
    bool                idle_imageSaved (ProgressConnector<int> *pc, rtengine::IImagefloat* img, Glib::ustring fname, SaveFormat sf, rtengine::procparams::ProcParams &pparams);
    bool                idle_saveImage (ProgressConnector<rtengine::IImagefloat*> *pc, Glib::ustring fname, SaveFormat sf, rtengine::procparams::ProcParams &pparams, bool overwrite);
    bool                idle_sendToGimp ( ProgressConnector<rtengine::IImagefloat*> *pc, Glib::ustring fname);
    bool                idle_sentToGimp (ProgressConnector<int> *pc, rtengine::IImagefloat* img, Glib::ustring filename);
    void                histogramProfile_toggled ();
    RTAppChooserDialog *getAppChooserDialog();
    void onAppChooserDialogResponse(int resposneId);
    void updateExternalEditorSelection();


    Glib::ustring lastSaveAsFileName;
    bool realized;

    MyProgressBar  *progressLabel;
    Gtk::ToggleButton* hidehp;
    Gtk::ToggleButton* tbShowHideSidePanels;
    Gtk::ToggleButton* tbTopPanel_1;
    Gtk::ToggleButton* tbRightPanel_1;
    //bool bAllSidePanelsVisible;
    Gtk::ToggleButton* beforeAfter;
    Gtk::Overlay* hpanedr;
    Gtk::Widget* editorToolbarTop_;
    Gtk::Widget* editorToolbarBottom_;
    Gtk::Image *iHistoryShow, *iHistoryHide;
    Gtk::Image *iTopPanel_1_Show, *iTopPanel_1_Hide;
    Gtk::Image *iRightPanel_1_Show, *iRightPanel_1_Hide;
    Gtk::Image *iShowHideSidePanels;
    Gtk::Image *iShowHideSidePanels_exit;
    Gtk::Paned *leftbox;
    Gtk::Overlay* editOverlay_;
    NavigatorDialog* navigatorDialog_;
    HistoryDialog* historyDialog_;
    PlacesBrowser* editorPlacesBrowser_;
    RecentBrowser* editorRecentBrowser_;
    sigc::connection editorRecentHoverTimer_;    // hover-to-open delay for the recent-folders menu
    sigc::connection editorFavoritesRefreshConn_;

    // Browser title pinned above the filmstrip (option browserTitlePinToEditor)
    Gtk::Label* editorTitleLabel_ = nullptr;
    sigc::connection editorTitleConn_;
    void updateEditorTitleLabel (const Glib::ustring& text, const Glib::ustring& tooltip);

public:
    /// Re-apply the "folder name above the filmstrip" setting without needing
    /// the title text to change.
    void refreshEditorTitleVisibility ();
    /// Move the filmstrip (and the folder title with it) above or below the
    /// image, per Options::filmstripAtBottom.
    void applyFilmstripPlacement ();

private:
    Gtk::Box* editbox_ = nullptr;   // vertical stack holding filmstrip + canvas
public:

private:
    DirBrowser* editorDirBrowser_;
    AlbumBrowser* albumBrowser_;
    Gtk::Paned* editorPlacesPaned_;

    std::unordered_set<std::string> currentAlbumWhitelist_;
    void onAlbumSelected (const std::set<std::string>& whitelist);
    void onAlbumViewRequested (const Glib::ustring& albumName, const std::vector<Glib::ustring>& files);

    // Album grid view
    enum class AlbumViewMode { GRID, FIT, COLLAGE };

    Gtk::Stack* albumViewStack_;
    Gtk::Box* albumViewBox_;
    Gtk::Box* albumViewHeader_;
    Gtk::Label* albumNameLabel_;
    Gtk::Label* albumCountLabel_;
    Gtk::ScrolledWindow* albumViewScrolled_;
    Gtk::FlowBox* albumViewGrid_;
    Glib::ustring currentAlbumViewName_;
    std::vector<Glib::ustring> currentAlbumFiles_;
    int albumViewSession_;
    bool albumViewBuilt_;
    Gtk::ToggleButton* tbAlbumView_;
    sigc::connection albumViewToggleConn_;
    std::map<std::string, Glib::RefPtr<Gdk::Pixbuf>> albumThumbCache_;
    // Grid cell images by path, rebuilt with the grid (the only place its
    // children are removed), so a delivered thumbnail finds its cell
    // directly instead of walking every child of the FlowBox.
    std::map<std::string, Gtk::Image*> albumGridImages_;

    // Rank/pick/label captured when album thumbnails load, so album views
    // can badge items like the browser does.
    struct AlbumItemMeta {
        int rank = 0;
        int pick = 0;
        int colorLabel = 0;
    };
    std::map<std::string, AlbumItemMeta> albumMetaCache_;
    void drawAlbumBadges (const Cairo::RefPtr<Cairo::Context>& cr,
                          int x, int y, int w, int h,
                          const AlbumItemMeta& meta);

    // Album view mode, zoom, info
    AlbumViewMode albumViewMode_;
    int albumThumbHeight_;
    bool albumShowInfo_;
    Gtk::Scale* albumZoomSlider_;
    sigc::connection albumZoomConn_;
    Gtk::ToggleButton* albumInfoToggle_;
    Gtk::RadioButton* albumModeGrid_;
    Gtk::RadioButton* albumModeFit_;
    Gtk::RadioButton* albumModeCollage_;
    Gtk::RadioButton::Group albumModeGroup_;
    Gtk::Stack* albumGridStack_;
    Gtk::DrawingArea* albumCollageArea_;
    struct CollageItem { int x, y, w, h; std::string filepath; };
    std::vector<CollageItem> collageLayout_;
    int collageContentHeight_;
    bool collageRelayoutPending_ = false;
    int fitLastW_ = 0;
    int fitLastH_ = 0;
    std::map<std::string, double> albumAspectCache_;
    std::map<std::string, Glib::RefPtr<Gdk::Pixbuf>> collageScaledCache_;
    sigc::connection albumFitResizeConn_;

    void showAlbumView (const Glib::ustring& albumName, const std::vector<Glib::ustring>& files);
    void hideAlbumView ();
    void toggleAlbumView ();
    void loadAlbumThumbnails (int session, const std::vector<Glib::ustring>& files);
    void rebuildAlbumGrid ();
    void albumZoomChanged ();
    void albumInfoToggled ();
    void albumViewModeChanged ();
    void applyAlbumViewMode ();
    void recalculateFitSize ();
    void recalculateCollageLayout ();
    bool onCollageAreaDraw (const Cairo::RefPtr<Cairo::Context>& cr);
    bool onCollageAreaClick (GdkEventButton* ev);
    double getAspectRatio (const std::string& filepath);

    Gtk::Box *vboxright;
    Gtk::Box *vsubboxright;
    Gtk::Box *histogramRow_;
    Gtk::Box *histogramControlsRow_ = nullptr;
    Gtk::Label *exifInfo;
    // Hover-expanded metadata block: overlays the histogram (expanding
    // upward, no layout shift) while the EXIF strip is hovered. Replaces the
    // old on-image floating info overlay.
    Gtk::Revealer *exifDetailRevealer_ = nullptr;
    Gtk::Label *exifDetail_ = nullptr;
    sigc::connection exifDetailOpenTimer_;
    sigc::connection exifDetailCloseTimer_;
    sigc::connection exifInfoUnmapConn_;

    Gtk::Button* queueimg;
    Gtk::Button* saveimgas;
    Gtk::Button* retryProfile_ = nullptr;
    sigc::connection profileStatusTimer_;
    PopUpButton* send_to_external;
    Gtk::RadioButtonGroup send_to_external_radio_group;
    Gtk::Button* navSync;
    Gtk::Button* navNext;
    Gtk::Button* navPrev;
    EditorInfo external_editor_info;
    std::unique_ptr<RTAppChooserDialog> app_chooser_dialog;
    ExternalEditorChangedSignal *externalEditorChangedSignal;
    sigc::connection externalEditorChangedSignalConnection;

    rtengine::InitialImage *cached_exported_image;
    rtengine::procparams::ProcParams cached_exported_pparams;
    Glib::ustring cached_exported_filename;

    class ColorManagementToolbar;
    std::unique_ptr<ColorManagementToolbar> colorMgmtToolBar;

    ImageAreaPanel* iareapanel;
    PreviewHandler* previewHandler;
    PreviewHandler* beforePreviewHandler;   // for the before-after view
    Navigator* navigator;
    ImageAreaPanel* beforeIarea;    // for the before-after view
    Gtk::Box* beforeBox;
    Gtk::Box* afterBox;
    Gtk::Box* beforeAfterBox;
    Gtk::ToggleButton* toggleHistogramProfile;

    PresetListPanel* presetListPanel;
    History* history;
    HistogramPanel* histogramPanel;
    ToolPanelCoordinator* tpc;
    RTWindow* parent;
    Gtk::Window* parentWindow;
    //SaveAsDialog* saveAsDialog;
    FilePanel* fPanel;

    bool firstProcessingDone;

    Thumbnail* openThm;  // may get invalid on external delete event
    Glib::ustring fname;  // must be saved separately

    // EXIF markup is fixed for a photo except for renames and fallback
    // dimensions when the file does not specify its own size.
    unsigned int infoSession_ = 0;
    std::string infoFile_;
    int infoWidth_ = 0;
    int infoHeight_ = 0;
    steep::BeforeGeometry<rtengine::procparams::ProcParams> beforeGeometry_;

    rtengine::InitialImage* isrc;
    rtengine::StagedImageProcessor* ipc;
    rtengine::StagedImageProcessor* beforeIpc;    // for the before-after view
    bool transientEditPreviewActive_ = false;
    Glib::ustring transientEditPreviewFile_;
    rtengine::procparams::ProcParams transientEditPreviewRestore_;

    void scheduleFinalPreviewRefinement(bool imageOpen = false);
    void enableDeferredCropWindow(const char* reason);
    void scheduleBeforePaneRebuild();
    void startEditLatencyBench();

    EditorPanelIdleHelper* epih;

    int err;

    time_t processingStartedTime;

    sigc::connection ShowHideSidePanelsconn;

    bool isProcessing;

    IdleRegister idle_register;

    // Cancellation token for async before/after image loading.
    std::shared_ptr<std::atomic<bool>> beforeAfterCancel_;
    bool firstEnginePreviewReady_ = false;
    sigc::connection beforePaneRebuildConn_;

    // Deferred Phase B (tool panel + profile initialization after placeholder paints)
    sigc::connection deferredOpenConn_;
    sigc::connection deferredDirSyncConn_;
    sigc::connection deferredCropEnableConn_;
    sigc::connection deferredHighDetailConn_;
    // STEEP_EDIT_BENCH: synthetic exposure drag used to measure edit latency.
    sigc::connection editBenchConn_;
    int editBenchRemaining_ = 0;
    int editBenchStep_ = 0;
    double editBenchBaseEv_ = 0.0;
    bool editBenchRealDrag_ = false;
    int editBenchTarget_ = 0;
    unsigned int openSession_ = 0;
    unsigned int finalPreviewRefinementGeneration_ = 0;
    unsigned int editorDirSyncGeneration_ = 0;
    Glib::ustring quickPreviewFileName_;
    sigc::connection quickPreviewWatchdogConn_;
    int quickPreviewRecoverAttempts_ = 0;
    void armQuickPreviewWatchdog();
    bool deferredCropWindowEnable_ = false;
    bool optionsWritePending_ = false;
    std::mutex progressUiMutex_;
    bool progressUiIdlePending_ = false;
    bool queuedProgressHasValue_ = false;
    double queuedProgressValue_ = -1.0;
    Glib::ustring queuedProgressStr_;
    bool processingStateUiIdlePending_ = false;
    bool queuedProcessingState_ = false;
    unsigned int queuedProcessingSession_ = 0;
    Glib::ustring queuedProcessingFile_;

    rtengine::HistogramObservable* histogram_observable;
    std::atomic<Options::ScopeType> histogram_scope_type;
    std::atomic<bool> histogramAttached_{false};
    std::mutex histogramDeliveryMutex_;
    Glib::ustring lastSyncedEditorDir_;  // prevent redundant dir browser scroll resets
    Glib::ustring pendingEditorDirSyncDir_;
    std::chrono::steady_clock::time_point pendingEditorDirSyncDue_;

    // Sidebar/filmstrip toggle animation state. The fractions are already
    // eased (steep::motion hands out eased values).
    double leftAnimFraction_ = 1.0;    // 0=hidden, 1=fully shown
    steep::motion::Handle leftAnim_;
    double rightAnimFraction_ = 1.0;
    steep::motion::Handle rightAnim_;
    double topAnimFraction_ = 1.0;
    steep::motion::Handle topAnim_;
    // Panel slide animations re-allocate the re-parented file browser on every
    // frame; each allocation would otherwise trigger a full folder relayout.
    bool leftAnimLayoutPaused_ = false;
    bool topAnimLayoutPaused_ = false;
    void setAnimationLayoutPause (bool& flag, bool paused);
    int filmstripFullHeight_ = 0;      // cached filmstrip height for animation

    // Right-click filmstrip size slider (on the show/hide filmstrip button)
    Gtk::Popover* filmstripSizePopover_ = nullptr;
    Gtk::Scale* filmstripSizeScale_ = nullptr;
    sigc::connection filmstripSizeApplyConn_;
    bool onFilmstripButtonPress (GdkEventButton* event);
    void showFilmstripSizePopover ();
    void onFilmstripSizeChanged ();
    void applyFilmstripSize (int value);
};
