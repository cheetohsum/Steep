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

#include "steeppopup.h"
#include "presetsearch.h"

#include "guiutils.h"
#include "rtsigc.h"
#include "pparamschangelistener.h"
#include "profilechangelistener.h"
#include "windows/partialpastedlg.h"

#include "rtengine/noncopyable.h"
#include "rtengine/profilestore.h"
#include "rtengine/procparams.h"

#include <gtkmm.h>

#include <atomic>
#include <map>
#include <memory>
#include <thread>
#include <vector>

class Thumbnail;

namespace rtengine
{

class ProcEvent;
class StagedImageProcessor;

namespace procparams
{
class ProcParams;
class PartialProfile;
}

}

class RTImage;

class PresetListPanel final :
    public PParamsChangeListener,
    public ProfileStoreListener,
    public rtengine::NonCopyable
{
public:
    explicit PresetListPanel();
    ~PresetListPanel();

    Gtk::ScrolledWindow* getWidget() const { return scrolledWin_; }

    void setProfileChangeListener(ProfileChangeListener* ppl) { tpc_ = ppl; }
    void setImageProcessor(rtengine::StagedImageProcessor* ipc)
    {
        if (ipc_ != ipc) {
            hoverTimeout_.disconnect();
            hasSavedParams_ = false;
            lastHoveredEntry_ = nullptr;
            searchIndex_ = -1;
        }
        ipc_ = ipc;
    }
    void setThumbnail(::Thumbnail* thm);

    static void init(Gtk::Window* parentWindow);
    static void cleanup();

    // ProfileStoreListener (no longer a widget — these are plain virtual overrides)
    void storeCurrentValue() override;
    void updateProfileList() override;
    void restoreValue() override;

    void initProfile(const Glib::ustring& profileFullPath, rtengine::procparams::ProcParams* lastSaved);
    void setInitialFileName(const Glib::ustring& filename);

    // PParamsChangeListener
    void procParamsChanged(
        const rtengine::procparams::ProcParams* params,
        const rtengine::ProcEvent& ev,
        const Glib::ustring& descr,
        const ParamsEdited* paramsEdited = nullptr
    ) override;
    void clearParamChanges() override;

    void writeOptions();

private:
    static constexpr int THUMB_HEIGHT = 56;
    static constexpr int CARD_MIN_WIDTH = 48;
    static constexpr unsigned int THUMB_START_DELAY_MS = 1200;

    // Toolbar callbacks
    void profileFillModeToggled();
    void save_clicked(GdkEventButton* event);
    void load_clicked(GdkEventButton* event);
    void copy_clicked(GdkEventButton* event);
    void paste_clicked(GdkEventButton* event);

    // Grid content
    void buildContent();
    void buildCategoryContent(Gtk::Box* parent, int parentFolderId,
                              const std::vector<const ProfileStoreEntry*>* entryList);
    Gtk::Button* createCard(const ProfileStoreEntry* entry, bool favouriteCopy = false);
    // A collapsible group that is not a folder on disk (Favourites, Technical).
    Gtk::Box* addVirtualCategory(Gtk::Box* parent, const Glib::ustring& label, const Glib::ustring& icon,
                                 int key, bool expandedByDefault);
    // Every collapsible group is built here: header with a turning arrow,
    // sliding and fading contents. Returns the box to fill.
    Gtk::Box* addCategory(Gtk::Box* parent, const Glib::ustring& label, const Glib::ustring& icon,
                          int key, bool expandedByDefault, bool isFolder, int spacing);
    Glib::ustring favouriteKey(const ProfileStoreEntry* entry) const;
    bool isFavourite(const ProfileStoreEntry* entry) const;
    void toggleFavourite(const Glib::ustring& key);
    void syncFavourites();

    // Selection
    void selectEntry(const ProfileStoreEntry* entry, bool fireChange = true);
    void highlightSelection();
    void changeTo(const rtengine::procparams::PartialProfile* newpp, Glib::ustring profname);

    // Special entries
    bool isCustomSelected() const;
    bool isLastSavedSelected() const;
    const ProfileStoreEntry* getSelectedEntry() const;
    Glib::ustring getCurrentLabel() const;
    Glib::ustring getFullPathFromActiveRow() const;
    void addCustomEntry();
    void addLastSavedEntry();

    // Hover preview
    void applyHoverPreview(const ProfileStoreEntry* entry);
    void revertHoverPreview();
    void startHoverTimer(const ProfileStoreEntry* entry);
    void cancelHover();

    // Thumbnail generation
    void queueThumbnailGeneration(unsigned int delayMs = 0);
    void viewportChanged();
    void startThumbnailGeneration();
    void cancelThumbnailGeneration(bool wait);
    void reapThumbnailThreads(bool wait);
    struct PreviewJob {
        const ProfileStoreEntry* entry;
        Glib::ustring key;
    };
    void generateThumbnail(const PreviewJob& job, ::Thumbnail* thumbnail, unsigned int generation,
                           unsigned int serial, const rtengine::procparams::ProcParams& baseline, bool filled);
    // Presets whose preview is missing or was rendered from other inputs,
    // the ones the user can see first.
    void collectPresetEntries(std::vector<PreviewJob>& jobs, unsigned int serial);
    // The current edit changed: re-render once the edit settles, and only
    // while the list is on screen.
    void refreshPreviewsSoon();
    void reapplyPreviews();

    // Layout widgets
    Gtk::Box* quickLooks_ = nullptr;
    Gtk::SearchEntry* search_ = nullptr;
    void showQuickLooks();
    sigc::connection scrollReorder_;
    steep::PresetSearch<ProfileStoreEntry> presetSearch_;
    std::vector<Glib::ustring> recent_;
    std::vector<const ProfileStoreEntry*> matches_;
    int searchIndex_ = -1;
    void filterLooks();
    bool searchKey(GdkEventKey* key);
    Gtk::ScrolledWindow* scrolledWin_;
    Gtk::Box* contentBox_;
    Gtk::FlowBox* specialFlowBox_;
    Gtk::Box* gridBox_;
    Gtk::Button* customButton_;
    Gtk::Button* lastSavedButton_;

    // Toolbar
    const Glib::ustring modeOn_, modeOff_;
    RTImage* profileFillImage_;
    Gtk::ToggleButton* fillMode_;
    Gtk::Button* save_;
    Gtk::Button* load_;
    Gtk::Button* copy_;
    Gtk::Button* paste_;

    // Card tracking
    std::map<const ProfileStoreEntry*, Gtk::Button*> cardMap_;
    // The second card a favourite gets in the Favourites group.
    Gtk::Box* favouritesSection_ = nullptr;
    Gtk::FlowBox* favouritesFlow_ = nullptr;
    std::vector<const ProfileStoreEntry*> favouriteOrder_;
    std::map<const ProfileStoreEntry*, Gtk::Button*> favCardMap_;
    // Every image showing a preset's preview, by preset key (folder/label).
    struct CardImage {
        RTImage* image;
        Glib::ustring icon;   // shown until the preview is ready
        const ProfileStoreEntry* entry;
        bool favourite;
    };
    std::map<Glib::ustring, std::vector<CardImage>> previewImages_;
    bool builtWithWrappers_ = false;
    const ProfileStoreEntry* selectedEntry_;
    Gtk::Widget* selectedWidget_;

    // Profile state
    rtengine::procparams::PartialProfile* custom_;
    rtengine::procparams::PartialProfile* lastsaved_;
    ProfileStoreEntry* lastSavedPSE_;
    ProfileStoreEntry* customPSE_;
    ProfileChangeListener* tpc_;
    bool dontupdate_;
    rtengine::procparams::PartialProfile* storedPProfile_;
    Glib::ustring storedValue_;
    Glib::ustring lastFilename_;
    Glib::ustring imagePath_;

    // Hover state
    rtengine::StagedImageProcessor* ipc_;
    rtengine::procparams::ProcParams savedParams_;
    bool hasSavedParams_;
    const ProfileStoreEntry* lastHoveredEntry_;
    sigc::connection hoverTimeout_;

    // Thumbnail state
    ::Thumbnail* openThm_;
    // Rendered previews by preset key. They outlive list rebuilds (favourites,
    // a re-read of the preset folders) and stay on screen until a preview
    // made from new inputs replaces them. `serial` names the inputs.
    struct CachedPreview {
        Glib::RefPtr<Gdk::Pixbuf> pixbuf;
        unsigned int serial = 0;
    };
    std::map<Glib::ustring, CachedPreview> thumbCache_;
    rtengine::procparams::ProcParams previewBaseline_;
    bool previewBaselineValid_ = false;
    bool previewFilled_ = false;
    unsigned int previewSerial_ = 0;
    sigc::connection thumbStart_;
    RtScopedConnection scaleConn_;
    std::thread thumbThread_;
    std::shared_ptr<std::atomic<bool>> thumbThreadDone_;
    struct RetiredThumbThread {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<RetiredThumbThread> retiredThumbThreads_;
    std::atomic<bool> thumbCancelled_;
    std::atomic<unsigned int> thumbGeneration_;
    std::shared_ptr<std::atomic<bool>> thumbAlive_;

    // Phase 3: Animated categories
    std::map<int, bool> categoryExpanded_;

    // Phase 4: Context menu
    void showCardContextMenu(GdkEventButton* event, const ProfileStoreEntry* entry);
    /// Owns the card context menu; it outlives each popup and is rebuilt for
    /// every one, since which rows apply depends on the card and clipboard.
    std::unique_ptr<steepui::PopupMenu> cardMenu_;
    void renamePreset(const ProfileStoreEntry* entry);
    void overwritePreset(const ProfileStoreEntry* entry);
    void deletePreset(const ProfileStoreEntry* entry);
    void showGroupContextMenu(GdkEventButton* event, int folderId);
    void renameGroup(int folderId);
    bool isUserPreset(const ProfileStoreEntry* entry) const;
    Glib::ustring resolveVirtualPath(const Glib::ustring& virtualPath) const;

    // Phase 5: DnD
    const ProfileStoreEntry* dragEntry_ = nullptr;
    double dragStartX_ = 0, dragStartY_ = 0;
    bool dragActive_ = false;
    Gtk::Widget* dropTargetWidget_ = nullptr;
    int dropTargetFolderId_ = -1;
    std::map<int, Gtk::Widget*> categoryHeaders_;
    void highlightDropTarget(double x, double y);
    void completeDrop(double x, double y);
    void clearDropHighlight();
    void resetDrag();

    static PartialPasteDlg* partialProfileDlg_;
    static Gtk::Window* parent_;
};
