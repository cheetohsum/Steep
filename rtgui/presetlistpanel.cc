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
#include "presetlistpanel.h"
#include "presetviewport.h"
#include "../rtengine/opentrace.h"
#include "motion.h"

#include "clipboard.h"
#include "multilangmgr.h"
#include "options.h"
#include "paramsedited.h"
#include "pathutils.h"
#include "rtimage.h"
#include "rtscalable.h"
#include "thumbnail.h"

#include "rtengine/procparams.h"
#include "rtengine/procevents.h"
#include "rtengine/rtengine.h"

#include <glib/gstdio.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#ifdef _OPENMP
#include <omp.h>
#endif

using namespace rtengine;
using namespace rtengine::procparams;

namespace
{

void mergePresetPreview(const PartialProfile& profile, ProcParams& params, bool filled)
{
    if (filled && profile.pedited && !profile.pedited->filmLook) {
        ParamsEdited mask(true);
        mask.locallab.spots.resize(profile.pparams->locallab.spots.size(),
            LocallabParamsEdited::LocallabSpotEdited(true));
        PartialProfile full(profile.pparams, &mask, false);
        full.applyTo(&params);
    } else {
        profile.applyTo(&params);
    }
}

bool presetPanelLogEnabled()
{
    static const bool enabled = std::getenv("STEEP_FILESEL_LOG") != nullptr;
    return enabled;
}

long long presetPanelDurationMs(
    const std::chrono::steady_clock::time_point& from,
    const std::chrono::steady_clock::time_point& to)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

void presetPanelLog(const char* fmt, ...)
{
    if (!presetPanelLogEnabled()) {
        return;
    }

    static std::mutex logMu;
    std::lock_guard<std::mutex> lock(logMu);
    static FILE* f = nullptr;
    if (!f) {
        f = rtengine::openSelectionTrace();
    }
    if (!f) {
        return;
    }

    using clk = std::chrono::steady_clock;
    static const auto base = clk::now();
    const long long tms = presetPanelDurationMs(base, clk::now());
    std::fprintf(f, "[t=%lldms] ", tms);

    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fflush(f);
}

Glib::ustring profileCategoryIcon(const ProfileStoreEntry* entry)
{
    if (!entry) {
        return "folder-closed-small";
    }

    const auto path = ProfileStore::getInstance()->getPathFromId(entry->folderId);
    if (path == "${U}") {
        return "profile-user";
    }
    if (path == "${G}") {
        return "profile-bundled";
    }

    return "folder-closed-small";
}

Glib::ustring profileCardIcon(const ProfileStoreEntry* entry)
{
    if (!entry) {
        return "profile-filled";
    }

    const auto path = ProfileStore::getInstance()->getPathFromId(entry->parentFolderId);
    if (path.compare(0, 4, "${U}") == 0) {
        return "profile-user";
    }
    if (path.compare(0, 4, "${G}") == 0) {
        return "profile-bundled";
    }

    return "profile-filled";
}

int rootProfilePriority(const ProfileStoreEntry* entry)
{
    if (!entry || entry->type != PSET_FOLDER) {
        return 2;
    }

    const auto path = ProfileStore::getInstance()->getPathFromId(entry->folderId);
    if (path == "${U}") {
        return 0;
    }
    if (path == "${G}") {
        return 1;
    }

    return 2;
}

}

PartialPasteDlg* PresetListPanel::partialProfileDlg_ = nullptr;
Gtk::Window* PresetListPanel::parent_ = nullptr;

void PresetListPanel::init(Gtk::Window* parentWindow)
{
    parent_ = parentWindow;
}

void PresetListPanel::cleanup()
{
    delete partialProfileDlg_;
}

PresetListPanel::PresetListPanel() :
    modeOn_("preset-fill-on"),
    modeOff_("preset-fill-off"),
    profileFillImage_(Gtk::manage(new RTImage(App::get().options().filledProfile ? modeOn_ : modeOff_, Gtk::ICON_SIZE_LARGE_TOOLBAR))),
    selectedEntry_(nullptr),
    selectedWidget_(nullptr),
    custom_(nullptr),
    lastsaved_(nullptr),
    lastSavedPSE_(nullptr),
    customPSE_(nullptr),
    tpc_(nullptr),
    dontupdate_(false),
    storedPProfile_(nullptr),
    ipc_(nullptr),
    hasSavedParams_(false),
    lastHoveredEntry_(nullptr),
    openThm_(nullptr),
    thumbCancelled_(false),
    thumbGeneration_(0),
    thumbAlive_(std::make_shared<std::atomic<bool>>(true))
{
    // --- Toolbar (compact) ---
    auto* toolbar = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 1));
    toolbar->set_margin_top(0);
    toolbar->set_margin_bottom(1);

    fillMode_ = Gtk::manage(new Gtk::ToggleButton());
    fillMode_->set_active(App::get().options().filledProfile);
    fillMode_->add(*profileFillImage_);
    fillMode_->signal_toggled().connect(sigc::mem_fun(*this, &PresetListPanel::profileFillModeToggled));
    fillMode_->set_tooltip_text(M("PROFILEPANEL_MODE_TOOLTIP"));
    setExpandAlignProperties(fillMode_, false, true, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    load_ = Gtk::manage(new Gtk::Button());
    load_->add(*Gtk::manage(new RTImage("preset-load", Gtk::ICON_SIZE_LARGE_TOOLBAR)));
    load_->get_style_context()->add_class("Left");
    setExpandAlignProperties(load_, false, true, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    save_ = Gtk::manage(new Gtk::Button());
    save_->add(*Gtk::manage(new RTImage("preset-save", Gtk::ICON_SIZE_LARGE_TOOLBAR)));
    save_->get_style_context()->add_class("MiddleH");
    setExpandAlignProperties(save_, false, true, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    copy_ = Gtk::manage(new Gtk::Button());
    copy_->add(*Gtk::manage(new RTImage("preset-copy", Gtk::ICON_SIZE_LARGE_TOOLBAR)));
    copy_->get_style_context()->add_class("MiddleH");
    setExpandAlignProperties(copy_, false, true, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    paste_ = Gtk::manage(new Gtk::Button());
    paste_->add(*Gtk::manage(new RTImage("preset-paste", Gtk::ICON_SIZE_LARGE_TOOLBAR)));
    paste_->get_style_context()->add_class("Right");
    setExpandAlignProperties(paste_, false, true, Gtk::ALIGN_CENTER, Gtk::ALIGN_FILL);

    toolbar->pack_start(*fillMode_, Gtk::PACK_SHRINK);
    toolbar->pack_start(*load_, Gtk::PACK_SHRINK);
    toolbar->pack_start(*save_, Gtk::PACK_SHRINK);
    toolbar->pack_start(*copy_, Gtk::PACK_SHRINK);
    toolbar->pack_start(*paste_, Gtk::PACK_SHRINK);

    // --- Scrolled content (toolbar included so everything scrolls together) ---
    contentBox_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    contentBox_->set_valign(Gtk::ALIGN_START);
    contentBox_->set_margin_start(2);
    contentBox_->set_margin_end(3);
    contentBox_->pack_start(*toolbar, Gtk::PACK_SHRINK, 0);
    search_ = Gtk::manage(new Gtk::SearchEntry());
    search_->set_placeholder_text(M("PRESET_SEARCH"));
    search_->set_tooltip_text(M("PRESET_SEARCH_HELP"));
    contentBox_->pack_start(*search_, Gtk::PACK_SHRINK);
    quickLooks_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 1));
    contentBox_->pack_start(*quickLooks_, Gtk::PACK_SHRINK);
    search_->signal_changed().connect(sigc::mem_fun(*this, &PresetListPanel::filterLooks));
    search_->signal_key_press_event().connect(sigc::mem_fun(*this, &PresetListPanel::searchKey), false);
    search_->signal_focus_out_event().connect([this](GdkEventFocus*) {
        if (searchIndex_ >= 0) {
            searchIndex_ = -1;
            cancelHover();
        }
        return false;
    }, false);

    // Special entries FlowBox (Custom / Last Saved) — card-style
    specialFlowBox_ = Gtk::manage(new Gtk::FlowBox());
    specialFlowBox_->set_selection_mode(Gtk::SELECTION_NONE);
    specialFlowBox_->set_homogeneous(true);
    specialFlowBox_->set_min_children_per_line(3);
    specialFlowBox_->set_max_children_per_line(20);
    specialFlowBox_->set_column_spacing(1);
    specialFlowBox_->set_row_spacing(1);
    specialFlowBox_->set_no_show_all(true);

    customButton_ = Gtk::manage(new Gtk::Button());
    customButton_->set_relief(Gtk::RELIEF_NONE);
    customButton_->get_style_context()->add_class("preset-card");
    customButton_->get_style_context()->add_class("preset-special");
    customButton_->set_size_request(CARD_MIN_WIDTH, -1);
    {
        auto* vbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 1));
        vbox->set_halign(Gtk::ALIGN_CENTER);
        auto* img = Gtk::manage(new RTImage("profile-partial", Gtk::ICON_SIZE_LARGE_TOOLBAR));
        img->set_size_request(-1, THUMB_HEIGHT);
        img->set_halign(Gtk::ALIGN_CENTER);
        vbox->pack_start(*img, Gtk::PACK_SHRINK);
        auto* label = Gtk::manage(new Gtk::Label());
        label->set_line_wrap(true);
        label->set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
        label->set_max_width_chars(14);
        label->set_xalign(0.5);
        label->set_justify(Gtk::JUSTIFY_CENTER);
        label->get_style_context()->add_class("preset-card-label");
        vbox->pack_start(*label, Gtk::PACK_SHRINK);
        customButton_->add(*vbox);
    }
    customButton_->signal_clicked().connect([this]() {
        if (customPSE_) selectEntry(customPSE_);
    });
    specialFlowBox_->add(*customButton_);
    customButton_->get_parent()->set_no_show_all(true);

    lastSavedButton_ = Gtk::manage(new Gtk::Button());
    lastSavedButton_->set_relief(Gtk::RELIEF_NONE);
    lastSavedButton_->get_style_context()->add_class("preset-card");
    lastSavedButton_->get_style_context()->add_class("preset-special");
    lastSavedButton_->set_size_request(CARD_MIN_WIDTH, -1);
    {
        auto* vbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 1));
        vbox->set_halign(Gtk::ALIGN_CENTER);
        auto* img = Gtk::manage(new RTImage("preset-save", Gtk::ICON_SIZE_LARGE_TOOLBAR));
        img->set_size_request(-1, THUMB_HEIGHT);
        img->set_halign(Gtk::ALIGN_CENTER);
        vbox->pack_start(*img, Gtk::PACK_SHRINK);
        auto* label = Gtk::manage(new Gtk::Label());
        label->set_line_wrap(true);
        label->set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
        label->set_max_width_chars(14);
        label->set_xalign(0.5);
        label->set_justify(Gtk::JUSTIFY_CENTER);
        label->get_style_context()->add_class("preset-card-label");
        vbox->pack_start(*label, Gtk::PACK_SHRINK);
        lastSavedButton_->add(*vbox);
    }
    lastSavedButton_->signal_clicked().connect([this]() {
        if (lastSavedPSE_) selectEntry(lastSavedPSE_);
    });
    specialFlowBox_->add(*lastSavedButton_);
    lastSavedButton_->get_parent()->set_no_show_all(true);

    contentBox_->pack_start(*specialFlowBox_, Gtk::PACK_SHRINK);

    // Grid area for preset cards
    gridBox_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    contentBox_->pack_start(*gridBox_, Gtk::PACK_SHRINK);

    scrolledWin_ = Gtk::manage(new Gtk::ScrolledWindow());
    scrolledWin_->set_name("PresetListPanel");
    scrolledWin_->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    scrolledWin_->add(*contentBox_);
    scrolledWin_->set_vexpand(true);
    // The stack can retain this scroller after the panel is destroyed.
    const auto alive = thumbAlive_;
    scrolledWin_->signal_unmap().connect([this, alive]() {
        if (!alive->load()) {
            return;
        }
        cancelThumbnailGeneration(false);
        searchIndex_ = -1;
        cancelHover();
    });
    scrolledWin_->signal_map().connect([this, alive]() {
        if (alive->load()) {
            // Other editor tabs share the saved star order.
            syncFavourites();
            queueThumbnailGeneration();
        }
    });
    scrolledWin_->get_vadjustment()->signal_value_changed().connect([this, alive]() {
        if (alive->load()) {
            viewportChanged();
        }
    });
    scrolledWin_->signal_size_allocate().connect(
        [this, alive, width = 0, height = 0](Gtk::Allocation& allocation) mutable {
            if (alive->load() && (width != allocation.get_width() || height != allocation.get_height())) {
                width = allocation.get_width();
                height = allocation.get_height();
                viewportChanged();
            }
        });

    // Connect button signals
    load_->signal_button_release_event().connect_notify(sigc::mem_fun(*this, &PresetListPanel::load_clicked));
    save_->signal_button_release_event().connect_notify(sigc::mem_fun(*this, &PresetListPanel::save_clicked));
    copy_->signal_button_release_event().connect_notify(sigc::mem_fun(*this, &PresetListPanel::copy_clicked));
    paste_->signal_button_release_event().connect_notify(sigc::mem_fun(*this, &PresetListPanel::paste_clicked));

    load_->set_tooltip_markup(M("PROFILEPANEL_TOOLTIPLOAD"));
    save_->set_tooltip_markup(M("PROFILEPANEL_TOOLTIPSAVE"));
    copy_->set_tooltip_markup(M("PROFILEPANEL_TOOLTIPCOPY"));
    paste_->set_tooltip_markup(M("PROFILEPANEL_TOOLTIPPASTE"));

    ProfileStore::getInstance()->addListener(this);

    // A theme or DPI change makes every RTImage put its icon back, over the
    // preview: lay the previews on again once that has happened.
    {
        std::weak_ptr<std::atomic<bool>> alive = thumbAlive_;
        scaleConn_ = RTScalable::connectToChanged([this, alive](double, int) {
            Glib::signal_idle().connect_once([this, alive]() {
                const auto live = alive.lock();
                if (live && live->load(std::memory_order_acquire)) {
                    reapplyPreviews();
                    viewportChanged();
                }
            });
        });
    }

    scrolledWin_->show_all();
}

PresetListPanel::~PresetListPanel()
{
    scrollReorder_.disconnect();
    hoverTimeout_.disconnect();
    thumbAlive_->store(false, std::memory_order_release);
    cancelThumbnailGeneration(true);
    ProfileStore::getInstance()->removeListener(this);

    if (custom_) { custom_->deleteInstance(); delete custom_; }
    if (lastsaved_) { lastsaved_->deleteInstance(); delete lastsaved_; }
    delete lastSavedPSE_;
    delete customPSE_;
    if (storedPProfile_) { storedPProfile_->deleteInstance(); delete storedPProfile_; }
}

// ============================================================
// Grid content building
// ============================================================

void PresetListPanel::buildContent()
{
    // Profile reloads replace both the entries and their widgets.
    resetDrag();
    if (selectedWidget_) {
        selectedWidget_->get_style_context()->remove_class("selected");
        selectedWidget_ = nullptr;
    }
    builtWithWrappers_ = App::get().options().useBundledProfiles;
    presetSearch_.clear();
    cardMap_.clear();
    favCardMap_.clear();
    favouriteOrder_.clear();
    favouritesSection_ = nullptr;
    favouritesFlow_ = nullptr;
    previewImages_.clear();
    categoryHeaders_.clear();

    // Clear grid content
    for (auto* child : gridBox_->get_children()) {
        gridBox_->remove(*child);
    }

    const std::vector<const ProfileStoreEntry*>* entryList = ProfileStore::getInstance()->getFileList();
    int rootFolderId = entryList->at(0)->parentFolderId;

    // Collect root-level files, including Internal default
    std::vector<const ProfileStoreEntry*> rootFiles;
    // Internal default (Neutral) omitted — available via Custom card
    for (auto* entry : *entryList) {
        if (entry->parentFolderId == rootFolderId && entry->type != PSET_FOLDER) {
            rootFiles.push_back(entry);
        }
    }

    if (!rootFiles.empty()) {
        auto* flowBox = Gtk::manage(new Gtk::FlowBox());
        flowBox->set_selection_mode(Gtk::SELECTION_NONE);
        flowBox->set_homogeneous(true);
        flowBox->set_min_children_per_line(3);
        flowBox->set_max_children_per_line(20);
        flowBox->set_column_spacing(1);
        flowBox->set_row_spacing(1);
        for (auto* entry : rootFiles) {
            flowBox->add(*createCard(entry));
        }
        gridBox_->pack_start(*flowBox, Gtk::PACK_SHRINK);
    }

    // Reserve the slot above the regular groups. Only build the category
    // when a favourite exists, and keep its fold state across changes.
    favouritesSection_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    favouritesSection_->set_no_show_all(true);
    gridBox_->pack_start(*favouritesSection_, Gtk::PACK_SHRINK);

    std::vector<const ProfileStoreEntry*> rootFolders;
    for (auto* entry : *entryList) {
        if (entry->parentFolderId == rootFolderId && entry->type == PSET_FOLDER) {
            rootFolders.push_back(entry);
            presetPanelLog(
                "profile-root collected id=%u parent=%u label=\"%s\" path=\"%s\" priority=%d\n",
                entry->folderId,
                entry->parentFolderId,
                entry->label.c_str(),
                ProfileStore::getInstance()->getPathFromId(entry->folderId).c_str(),
                rootProfilePriority(entry)
            );
        }
    }
    std::stable_sort(rootFolders.begin(), rootFolders.end(), [] (const ProfileStoreEntry* a, const ProfileStoreEntry* b) {
        const int aPriority = rootProfilePriority(a);
        const int bPriority = rootProfilePriority(b);
        return aPriority == bPriority ? a->label < b->label : aPriority < bPriority;
    });
    for (std::size_t i = 0; i < rootFolders.size(); ++i) {
        presetPanelLog(
            "profile-root sorted index=%zu label=\"%s\" path=\"%s\" priority=%d\n",
            i,
            rootFolders[i]->label.c_str(),
            ProfileStore::getInstance()->getPathFromId(rootFolders[i]->folderId).c_str(),
            rootProfilePriority(rootFolders[i])
        );
    }

    // Root-level folders as animated categories. Sort here as well as in the
    // store so a panel refresh cannot reintroduce locale/alphabetical order.
    for (auto* entry : rootFolders) {
        Glib::ustring folderPath(ProfileStore::getInstance()->getPathFromId(entry->folderId));
        if (App::get().options().useBundledProfiles ||
            ((folderPath != "${G}") && (folderPath != "${U}"))) {
            // The two wrappers (built-in, the user's own) start open; every
            // group inside them starts shut.
            const bool wrapper = folderPath == "${G}" || folderPath == "${U}";
            auto* box = addCategory(gridBox_, entry->label, profileCategoryIcon(entry),
                                    entry->folderId, wrapper, true, 0);
            buildCategoryContent(box, entry->folderId, entryList);
        } else {
            // Skip ${G}/${U} wrapper, promote children to parent level
            buildCategoryContent(gridBox_, entry->folderId, entryList);
        }
    }

    ProfileStore::getInstance()->releaseFileList();
    syncFavourites();
    gridBox_->show_all();
    filterLooks();
    highlightSelection();
}

void PresetListPanel::buildCategoryContent(
    Gtk::Box* parent, int parentFolderId,
    const std::vector<const ProfileStoreEntry*>* entryList)
{
    // Collect files and folders at this level
    std::vector<const ProfileStoreEntry*> files;
    std::vector<const ProfileStoreEntry*> folders;
    // The built-in folder's loose files and its two raw-handling folders are
    // processing profiles, not looks: they go in one group, shut, at the end.
    std::vector<const ProfileStoreEntry*> technicalFiles;
    std::vector<const ProfileStoreEntry*> technicalFolders;
    const bool builtIn = Glib::ustring(ProfileStore::getInstance()->getPathFromId(parentFolderId)) == "${G}";

    for (auto* entry : *entryList) {
        if (entry->parentFolderId == parentFolderId) {
            if (entry->type == PSET_FOLDER) {
                if (builtIn && (entry->label == "Pixel Shift" || entry->label == "Non-raw")) {
                    technicalFolders.push_back(entry);
                } else {
                    folders.push_back(entry);
                }
            } else if (builtIn) {
                technicalFiles.push_back(entry);
            } else {
                files.push_back(entry);
            }
        }
    }
    folders.insert(folders.end(), technicalFolders.begin(), technicalFolders.end());
    Gtk::Box* const outerParent = parent;
    Gtk::Box* technicalBox = nullptr;

    // Add files to a FlowBox grid
    if (!files.empty()) {
        auto* flowBox = Gtk::manage(new Gtk::FlowBox());
        flowBox->set_selection_mode(Gtk::SELECTION_NONE);
        flowBox->set_homogeneous(true);
        flowBox->set_min_children_per_line(3);
        flowBox->set_max_children_per_line(20);
        flowBox->set_column_spacing(1);
        flowBox->set_row_spacing(1);

        for (auto* entry : files) {
            auto* card = createCard(entry);
            flowBox->add(*card);
        }

        parent->pack_start(*flowBox, Gtk::PACK_SHRINK);
    }

    // Add sub-folders as animated categories
    for (auto* folder : folders) {
        Glib::ustring folderPath(ProfileStore::getInstance()->getPathFromId(folder->folderId));
        const bool technical = std::find(technicalFolders.begin(), technicalFolders.end(), folder) != technicalFolders.end();
        if (technical && !technicalBox) {
            technicalBox = addVirtualCategory(outerParent, M("PRESET_TECHNICAL"), "folder-closed-small", -11, false);
        }
        parent = technical ? technicalBox : outerParent;

        if (App::get().options().useBundledProfiles ||
            ((folderPath != "${G}") && (folderPath != "${U}"))) {
            auto* box = addCategory(parent, folder->label, profileCategoryIcon(folder),
                                    folder->folderId, false, true, 2);
            buildCategoryContent(box, folder->folderId, entryList);
        } else {
            // Skip ${G}/${U} wrapper, promote children to parent level
            buildCategoryContent(parent, folder->folderId, entryList);
        }
    }

    if (!technicalFiles.empty()) {
        if (!technicalBox) {
            technicalBox = addVirtualCategory(outerParent, M("PRESET_TECHNICAL"), "folder-closed-small", -11, false);
        }
        auto* flowBox = Gtk::manage(new Gtk::FlowBox());
        flowBox->set_selection_mode(Gtk::SELECTION_NONE);
        flowBox->set_homogeneous(true);
        flowBox->set_min_children_per_line(3);
        flowBox->set_max_children_per_line(20);
        flowBox->set_column_spacing(1);
        flowBox->set_row_spacing(1);
        for (auto* entry : technicalFiles) {
            flowBox->add(*createCard(entry));
        }
        technicalBox->pack_start(*flowBox, Gtk::PACK_SHRINK);
        technicalBox->reorder_child(*flowBox, 0);
    }
}

Gtk::Box* PresetListPanel::addVirtualCategory(Gtk::Box* parent, const Glib::ustring& label, const Glib::ustring& icon,
                                              int key, bool expandedByDefault)
{
    return addCategory(parent, label, icon, key, expandedByDefault, false, 2);
}

namespace
{

// The fold arrow of a group: points right when shut, turns down as it opens.
class FoldChevron final : public Gtk::DrawingArea
{
public:
    FoldChevron()
    {
        set_size_request(12, 12);
        set_valign(Gtk::ALIGN_CENTER);
    }

    void setFraction(double fraction)
    {
        fraction_ = fraction;
        queue_draw();
    }

protected:
    bool on_draw(const Cairo::RefPtr<Cairo::Context>& cr) override
    {
        const auto style = get_style_context();
        const Gdk::RGBA fg = style->get_color(style->get_state());
        cr->translate(get_allocated_width() / 2.0, get_allocated_height() / 2.0);
        cr->rotate(fraction_ * 1.5707963267948966);
        cr->set_source_rgba(fg.get_red(), fg.get_green(), fg.get_blue(), fg.get_alpha() * 0.75);
        cr->set_line_width(1.5);
        cr->set_line_cap(Cairo::LINE_CAP_ROUND);
        cr->set_line_join(Cairo::LINE_JOIN_ROUND);
        cr->move_to(-1.75, -3.5);
        cr->line_to(1.75, 0.0);
        cr->line_to(-1.75, 3.5);
        cr->stroke();
        return true;
    }

private:
    double fraction_ = 0.0;
};

struct FoldState {
    double fraction = 0.0;
    steep::motion::Handle handle;
};

}

Gtk::Box* PresetListPanel::addCategory(Gtk::Box* parent, const Glib::ustring& label, const Glib::ustring& icon,
                                       int key, bool expandedByDefault, bool isFolder, int spacing)
{
    auto* catBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    catBox->get_style_context()->add_class("preset-category");

    auto* headerEvBox = Gtk::manage(new Gtk::EventBox());
    headerEvBox->get_style_context()->add_class("preset-category-header");
    auto* headerRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    auto* chevron = Gtk::manage(new FoldChevron());
    auto* categoryImage = Gtk::manage(new RTImage(icon, Gtk::ICON_SIZE_MENU));
    auto* nameLabel = Gtk::manage(new Gtk::Label(label));
    nameLabel->get_style_context()->add_class("preset-category-label");
    nameLabel->set_xalign(0.0);
    headerRow->pack_start(*chevron, Gtk::PACK_SHRINK);
    headerRow->pack_start(*categoryImage, Gtk::PACK_SHRINK);
    headerRow->pack_start(*nameLabel, Gtk::PACK_EXPAND_WIDGET);
    headerEvBox->add(*headerRow);

    auto* revealer = Gtk::manage(new Gtk::Revealer());
    revealer->set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    steep::motion::configureRevealer(*revealer, steep::motion::Duration::Large);

    auto* box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, spacing));
    revealer->add(*box);

    // Groups start shut unless the caller says otherwise; what the user
    // opens stays open across rebuilds of the list.
    bool expanded = expandedByDefault;
    const auto expIt = categoryExpanded_.find(key);
    if (expIt != categoryExpanded_.end()) {
        expanded = expIt->second;
    }
    categoryExpanded_[key] = expanded;
    revealer->set_reveal_child(expanded);
    revealer->property_child_revealed().signal_changed().connect([this, alive = thumbAlive_]() {
        if (alive->load()) {
            viewportChanged();
        }
    });

    const auto fold = std::make_shared<FoldState>();
    fold->fraction = expanded ? 1.0 : 0.0;
    chevron->setFraction(fold->fraction);
    box->set_opacity(fold->fraction);

    headerEvBox->signal_button_press_event().connect(
        [this, revealer, chevron, box, fold, key, isFolder](GdkEventButton* event) -> bool {
            if (event->button == 1) {
                const bool nowExpanded = !revealer->get_reveal_child();
                categoryExpanded_[key] = nowExpanded;

                // The sheet slides while its contents fade and the arrow
                // turns; closing is quicker than opening.
                const auto token = steep::motion::Duration::Large;
                revealer->set_transition_duration(
                    nowExpanded ? steep::motion::ms(token) : steep::motion::exitMs(token));
                revealer->set_reveal_child(nowExpanded);

                FoldState* const state = fold.get();
                state->handle = steep::motion::toggle(
                    *chevron, state->fraction, nowExpanded, token,
                    [state, chevron, box](double fraction) {
                        state->fraction = fraction;
                        chevron->setFraction(fraction);
                        box->set_opacity(fraction);
                    });
                return true;
            }
            if (event->button == 3 && isFolder) {
                showGroupContextMenu(event, key);
                return true;
            }
            return false;
        }, false);

    catBox->pack_start(*headerEvBox, Gtk::PACK_SHRINK);
    catBox->pack_start(*revealer, Gtk::PACK_SHRINK);
    parent->pack_start(*catBox, Gtk::PACK_SHRINK);
    if (isFolder) {
        categoryHeaders_[key] = headerEvBox;
    }
    return box;
}

Glib::ustring PresetListPanel::favouriteKey(const ProfileStoreEntry* entry) const
{
    if (!entry || entry->type == PSET_FOLDER) {
        return {};
    }
    return Glib::ustring(ProfileStore::getInstance()->getPathFromId(entry->parentFolderId)) + "/" + entry->label;
}

bool PresetListPanel::isFavourite(const ProfileStoreEntry* entry) const
{
    const auto& favourites = App::get().options().presetFavorites;
    return std::find(favourites.begin(), favourites.end(), favouriteKey(entry)) != favourites.end();
}

void PresetListPanel::syncFavourites()
{
    if (!favouritesSection_) {
        return;
    }
    // Canonical cards are registered first and live until buildContent().
    // The worker posts results by key, so remove the duplicate image from
    // the delivery list before GTK destroys its FlowBoxChild.
    steep::syncPresetFavourites(favouriteOrder_, App::get().options().presetFavorites,
        [this](const Glib::ustring& key) -> const ProfileStoreEntry* {
            const auto it = previewImages_.find(key);
            return it != previewImages_.end() ? it->second.front().entry : nullptr;
        },
        [this](const ProfileStoreEntry* entry) {
            if (dragEntry_ == entry) {
                resetDrag();
            }
            auto& images = previewImages_.at(favouriteKey(entry));
            images.erase(std::remove_if(images.begin(), images.end(),
                [](const CardImage& item) { return item.favourite; }), images.end());
            auto* child = favCardMap_.at(entry)->get_parent();
            favCardMap_.erase(entry);
            favouritesFlow_->remove(*child);
        },
        [this](const ProfileStoreEntry* entry) {
            if (!favouritesFlow_) {
                auto* box = addVirtualCategory(favouritesSection_, M("PRESET_FAVOURITES"), "star-gold-small", -10, true);
                favouritesFlow_ = Gtk::manage(new Gtk::FlowBox());
                favouritesFlow_->set_selection_mode(Gtk::SELECTION_NONE);
                favouritesFlow_->set_homogeneous(true);
                favouritesFlow_->set_min_children_per_line(3);
                favouritesFlow_->set_max_children_per_line(20);
                favouritesFlow_->set_column_spacing(1);
                favouritesFlow_->set_row_spacing(1);
                box->pack_start(*favouritesFlow_, Gtk::PACK_SHRINK);
                favouritesSection_->show_all_children();
            }
            auto* card = createCard(entry, true);
            if (entry == selectedEntry_) {
                card->get_style_context()->add_class("selected");
            }
            favouritesFlow_->add(*card);
            card->get_parent()->show_all();
        });
    favouritesSection_->set_visible(!favouriteOrder_.empty());
}

void PresetListPanel::toggleFavourite(const Glib::ustring& key)
{
    if (!previewImages_.count(key)) {
        return; // A profile reload removed the preset while the menu was open.
    }
    auto& favourites = App::get().mut_options().presetFavorites;
    const auto end = std::remove(favourites.begin(), favourites.end(), key);
    if (end != favourites.end()) {
        favourites.erase(end, favourites.end());
    } else {
        favourites.push_back(key);
    }
    // Persist the change even if the application is closed unexpectedly.
    Options::save();
    cancelHover();
    syncFavourites();
    viewportChanged();
}

Gtk::Button* PresetListPanel::createCard(const ProfileStoreEntry* entry, bool favouriteCopy)
{
    auto* card = Gtk::manage(new Gtk::Button());
    card->set_relief(Gtk::RELIEF_NONE);
    card->get_style_context()->add_class("preset-card");
    card->set_size_request(CARD_MIN_WIDTH, -1);

    auto* vbox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));
    vbox->set_halign(Gtk::ALIGN_CENTER);

    auto* img = Gtk::manage(new RTImage(profileCardIcon(entry), Gtk::ICON_SIZE_LARGE_TOOLBAR));
    img->set_size_request(-1, THUMB_HEIGHT);
    img->set_halign(Gtk::ALIGN_CENTER);
    vbox->pack_start(*img, Gtk::PACK_SHRINK);

    auto* label = Gtk::manage(new Gtk::Label(entry->label));
    label->set_line_wrap(true);
    label->set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
    label->set_max_width_chars(14);
    label->set_xalign(0.5);
    label->set_justify(Gtk::JUSTIFY_CENTER);
    label->get_style_context()->add_class("preset-card-label");
    vbox->pack_start(*label, Gtk::PACK_SHRINK);

    card->add(*vbox);

    // Button press: right-click context menu + DnD start tracking
    card->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK |
                     Gdk::BUTTON_PRESS_MASK | Gdk::BUTTON_RELEASE_MASK |
                     Gdk::POINTER_MOTION_MASK);

    card->signal_button_press_event().connect(
        [this, entry](GdkEventButton* event) -> bool {
            if (event->button == 3) {
                showCardContextMenu(event, entry);
                return true;
            }
            if (event->button == 1) {
                dragEntry_ = entry;
                dragStartX_ = event->x_root;
                dragStartY_ = event->y_root;
                dragActive_ = false;
            }
            return false;
        }, false);

    card->signal_motion_notify_event().connect(
        [this](GdkEventMotion* event) -> bool {
            if (dragEntry_ && !dragActive_) {
                double dx = event->x_root - dragStartX_;
                double dy = event->y_root - dragStartY_;
                if (dx * dx + dy * dy > 25) {
                    dragActive_ = true;
                    if (auto win = scrolledWin_->get_window()) {
                        auto display = Gdk::Display::get_default();
                        auto cursor = Gdk::Cursor::create(display, Gdk::HAND1);
                        win->set_cursor(cursor);
                    }
                }
            }
            if (dragActive_) {
                highlightDropTarget(event->x_root, event->y_root);
            }
            return false;
        }, false);

    card->signal_button_release_event().connect(
        [this, entry](GdkEventButton* event) -> bool {
            if (dragActive_ && event->button == 1) {
                completeDrop(event->x_root, event->y_root);
                resetDrag();
                return true;  // prevent "clicked" from firing
            }
            dragEntry_ = nullptr;
            dragActive_ = false;
            return false;
        }, false);

    // Click to select (only fires when release is inside button and not dragging)
    card->signal_clicked().connect([this, entry]() {
        if (!dragActive_) {
            selectEntry(entry);
        }
    });

    // Hover events for preview
    card->signal_enter_notify_event().connect([this, entry](GdkEventCrossing*) -> bool {
        if (!dragActive_) {
            startHoverTimer(entry);
        }
        return false;
    }, false);
    card->signal_leave_notify_event().connect([this](GdkEventCrossing*) -> bool {
        if (!dragActive_) {
            cancelHover();
        }
        return false;
    }, false);

    if (favouriteCopy) {
        favCardMap_[entry] = card;
    } else {
        cardMap_[entry] = card;
    }

    // A rebuilt card shows the preview it had, not the placeholder icon.
    const Glib::ustring key = favouriteKey(entry);
    if (!key.empty()) {
        const auto cached = thumbCache_.find(key);
        if (cached != thumbCache_.end() && cached->second.pixbuf) {
            img->set(cached->second.pixbuf);
        }
        previewImages_[key].push_back({img, profileCardIcon(entry), entry, favouriteCopy});
    }

    return card;
}

// ============================================================
// Selection
// ============================================================

void PresetListPanel::selectEntry(const ProfileStoreEntry* entry, bool fireChange)
{
    cancelHover();
    selectedEntry_ = entry;
    highlightSelection();

    if (!fireChange) {
        return;
    }

    if (entry == customPSE_) {
        if (!dontupdate_) {
            changeTo(custom_, Glib::ustring("(" + M("PROFILEPANEL_PCUSTOM") + ")"));
        }
    } else if (entry == lastSavedPSE_) {
        changeTo(lastsaved_, Glib::ustring("(" + M("PROFILEPANEL_PLASTSAVED") + ")"));
    } else if (entry) {
        const PartialProfile* s = ProfileStore::getInstance()->getProfile(entry);
        if (s) {
            if (fillMode_->get_active() && s->pedited && !s->pedited->filmLook) {
                ParamsEdited pe(true);
                pe.locallab.spots.resize(s->pparams->locallab.spots.size(),
                    LocallabParamsEdited::LocallabSpotEdited(true));
                PartialProfile s2(s->pparams, &pe, false);
                changeTo(&s2, entry->label + "+");
            } else {
                changeTo(s, entry->label);
            }
        }
    }

    if (entry && cardMap_.count(entry)) {
        const auto key = favouriteKey(entry);
        recent_.erase(std::remove(recent_.begin(), recent_.end(), key), recent_.end());
        recent_.insert(recent_.begin(), key);
        if (recent_.size() > 5) {
            recent_.pop_back();
        }
        // Rebuild after a quick-look button's click has unwound.
        std::weak_ptr<std::atomic<bool>> alive = thumbAlive_;
        Glib::signal_idle().connect_once([this, alive]() {
            const auto live = alive.lock();
            if (live && live->load(std::memory_order_acquire)) {
                filterLooks();
            }
        });
    }
    dontupdate_ = false;
}

void PresetListPanel::filterLooks()
{
    cancelHover();
    searchIndex_ = -1;
    const auto query = search_->get_text();
    presetSearch_.filter(cardMap_, [this](const auto* entry) { return favouriteKey(entry); },
                         App::get().options().language, query, recent_, matches_);
    gridBox_->set_visible(query.empty());
    specialFlowBox_->set_visible(query.empty());
    showQuickLooks();
    if (!query.empty()) {
        cancelThumbnailGeneration(false);
    } else if (openThm_ && scrolledWin_->get_mapped()) {
        queueThumbnailGeneration();
    }
}

void PresetListPanel::showQuickLooks()
{
    for (auto* child : quickLooks_->get_children()) {
        quickLooks_->remove(*child);
    }
    if (search_->get_text().empty() && !matches_.empty()) {
        quickLooks_->pack_start(*Gtk::manage(new Gtk::Label(M("PRESET_RECENT"))), Gtk::PACK_SHRINK);
    } else if (!search_->get_text().empty() && matches_.empty()) {
        quickLooks_->pack_start(*Gtk::manage(new Gtk::Label(M("PRESET_NO_MATCH"))), Gtk::PACK_SHRINK);
    }
    // Keep the entry visible while navigating even very large libraries.
    const int count = int(matches_.size());
    const int first = std::max(0, std::min(searchIndex_ - 3, count - 8));
    for (int i = first; i < std::min(first + 8, count); ++i) {
        const auto* entry = matches_[i];
        auto* button = Gtk::manage(new Gtk::Button(entry->label));
        button->set_tooltip_text(favouriteKey(entry));
        button->set_relief(Gtk::RELIEF_NONE);
        button->set_focus_on_click(false);
        if (auto* label = dynamic_cast<Gtk::Label*>(button->get_child())) {
            label->set_ellipsize(Pango::ELLIPSIZE_END);
            label->set_max_width_chars(24);
        }
        if (i == searchIndex_) {
            button->get_style_context()->add_class("suggested-action");
        }
        button->signal_clicked().connect([this, entry]() {
            searchIndex_ = -1;
            selectEntry(entry, true);
        });
        quickLooks_->pack_start(*button, Gtk::PACK_SHRINK);
    }
    quickLooks_->show_all();
}

bool PresetListPanel::searchKey(GdkEventKey* key)
{
    if (key->keyval == GDK_KEY_Escape) {
        cancelHover();
        searchIndex_ = -1;
        search_->set_text("");
        showQuickLooks();
        return true;
    }
    if (matches_.empty()) {
        return false;
    }
    if (key->keyval == GDK_KEY_Return || key->keyval == GDK_KEY_KP_Enter) {
        const auto* entry = matches_[std::max(0, searchIndex_)];
        searchIndex_ = -1;
        selectEntry(entry, true);
        return true;
    }
    if (key->keyval != GDK_KEY_Up && key->keyval != GDK_KEY_Down) {
        return false;
    }
    const int n = int(matches_.size());
    const int delta = key->keyval == GDK_KEY_Up ? -1 : 1;
    searchIndex_ = searchIndex_ < 0 ? (delta < 0 ? n - 1 : 0) : (searchIndex_ + delta + n) % n;
    hoverTimeout_.disconnect();
    lastHoveredEntry_ = nullptr;
    showQuickLooks();
    applyHoverPreview(matches_[searchIndex_]);
    return true;
}

void PresetListPanel::highlightSelection()
{
    // Remove highlight from previous widget
    if (selectedWidget_) {
        selectedWidget_->get_style_context()->remove_class("selected");
        selectedWidget_ = nullptr;
    }
    for (const auto& pair : favCardMap_) {
        if (pair.first == selectedEntry_) {
            pair.second->get_style_context()->add_class("selected");
        } else {
            pair.second->get_style_context()->remove_class("selected");
        }
    }

    if (!selectedEntry_) {
        return;
    }

    // Find the widget for the selected entry
    Gtk::Widget* newWidget = nullptr;
    if (selectedEntry_ == customPSE_) {
        newWidget = customButton_;
    } else if (selectedEntry_ == lastSavedPSE_) {
        newWidget = lastSavedButton_;
    } else {
        auto it = cardMap_.find(selectedEntry_);
        if (it != cardMap_.end()) {
            newWidget = it->second;
        }
    }

    if (newWidget) {
        newWidget->get_style_context()->add_class("selected");
        selectedWidget_ = newWidget;
    }
}

void PresetListPanel::changeTo(const PartialProfile* newpp, Glib::ustring profname)
{
    if (!newpp) {
        return;
    }
    if (tpc_) {
        tpc_->profileChange(newpp, EvProfileChanged, profname);
    }
}

// ============================================================
// Special entries
// ============================================================

bool PresetListPanel::isCustomSelected() const
{
    return selectedEntry_ == customPSE_ && customPSE_ != nullptr;
}

bool PresetListPanel::isLastSavedSelected() const
{
    return selectedEntry_ == lastSavedPSE_ && lastSavedPSE_ != nullptr;
}

const ProfileStoreEntry* PresetListPanel::getSelectedEntry() const
{
    return selectedEntry_;
}

Glib::ustring PresetListPanel::getCurrentLabel() const
{
    return selectedEntry_ ? selectedEntry_->label : Glib::ustring();
}

Glib::ustring PresetListPanel::getFullPathFromActiveRow() const
{
    if (!selectedEntry_) {
        return {};
    }

    const ProfileStore* profileStore = ProfileStore::getInstance();
    if (selectedEntry_ == profileStore->getInternalDefaultPSE()) {
        return DEFPROFILE_INTERNAL;
    }
    if (selectedEntry_ == profileStore->getInternalDynamicPSE()) {
        return DEFPROFILE_DYNAMIC;
    }

    // Special entries don't have real paths
    if (selectedEntry_ == customPSE_ || selectedEntry_ == lastSavedPSE_) {
        return {};
    }

    return Glib::build_filename(
        profileStore->getPathFromId(selectedEntry_->parentFolderId),
        selectedEntry_->label);
}

void PresetListPanel::addCustomEntry()
{
    if (customPSE_) {
        delete customPSE_;
    }
    customPSE_ = new ProfileStoreEntry(
        Glib::ustring("(" + M("PROFILEPANEL_PCUSTOM") + ")"), PSET_FILE, 0, 0);

    // Update label in the card
    if (auto* vbox = dynamic_cast<Gtk::Box*>(customButton_->get_child())) {
        auto children = vbox->get_children();
        if (children.size() >= 2) {
            if (auto* lbl = dynamic_cast<Gtk::Label*>(children[1])) {
                lbl->set_text(customPSE_->label);
            }
        }
    }

    customButton_->get_parent()->show_all();
    specialFlowBox_->show();
}

void PresetListPanel::addLastSavedEntry()
{
    if (lastSavedPSE_) {
        delete lastSavedPSE_;
    }
    lastSavedPSE_ = new ProfileStoreEntry(
        Glib::ustring("(" + M("PROFILEPANEL_PLASTSAVED") + ")"), PSET_FILE, 0, 0);

    // Update label in the card
    if (auto* vbox = dynamic_cast<Gtk::Box*>(lastSavedButton_->get_child())) {
        auto children = vbox->get_children();
        if (children.size() >= 2) {
            if (auto* lbl = dynamic_cast<Gtk::Label*>(children[1])) {
                lbl->set_text(lastSavedPSE_->label);
            }
        }
    }

    lastSavedButton_->get_parent()->show_all();
    specialFlowBox_->show();
}

// ============================================================
// PParamsChangeListener
// ============================================================

void PresetListPanel::procParamsChanged(
    const rtengine::procparams::ProcParams* p,
    const rtengine::ProcEvent& ev,
    const Glib::ustring& descr,
    const ParamsEdited* paramsEdited)
{
    if (ev == EvPhotoLoaded || ev == EvProfileChanged) {
        // The panel can map before the first engine render. The coordinator
        // passes the committed parameters here, whereas the worker may still
        // be updating its own copy. A transient hover never changes these.
        previewBaseline_ = *p;
        previewBaselineValid_ = true;
        previewFilled_ = fillMode_->get_active();
        ++previewSerial_;
        if (ev == EvProfileChanged) {
            refreshPreviewsSoon();
        }
        return;
    }

    // Previews show each preset over the current edit, so they follow it.
    refreshPreviewsSoon();

    if (hasSavedParams_) {
        revertHoverPreview();
    }

    if (!isCustomSelected()) {
        dontupdate_ = true;

        if (!custom_) {
            custom_ = new PartialProfile(true);
            custom_->set(true);
            addCustomEntry();
        }
        selectEntry(customPSE_, false);
    }

    *custom_->pparams = *p;
    // Reuse this snapshot when the edit settles, without another copy per tick.
    previewBaselineValid_ = false;
    custom_->pedited->locallab.spots.clear();
    custom_->pedited->locallab.spots.resize(p->locallab.spots.size(),
        LocallabParamsEdited::LocallabSpotEdited(true));
}

void PresetListPanel::clearParamChanges()
{
}

// ============================================================
// Profile initialization
// ============================================================

void PresetListPanel::initProfile(const Glib::ustring& profileFullPath, ProcParams* lastSaved)
{
    const bool logPreset = presetPanelLogEnabled();
    const auto initStart = logPreset ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    auto logStep = [&](const char* step) {
        if (logPreset) {
            presetPanelLog(
                "[presetPanel] initProfile step=%s elapsed=%lldms profile=%s\n",
                step,
                presetPanelDurationMs(initStart, std::chrono::steady_clock::now()),
                profileFullPath.c_str());
        }
    };

    const ProfileStoreEntry* pse = nullptr;
    const PartialProfile* defprofile = nullptr;

    if (custom_) {
        custom_->deleteInstance();
        delete custom_;
        custom_ = nullptr;
    }
    if (lastsaved_) {
        lastsaved_->deleteInstance();
        delete lastsaved_;
        lastsaved_ = nullptr;
    }

    // Hide special cards
    customButton_->get_parent()->hide();
    lastSavedButton_->get_parent()->hide();
    specialFlowBox_->hide();
    if (customPSE_) { delete customPSE_; customPSE_ = nullptr; }
    if (lastSavedPSE_) { delete lastSavedPSE_; lastSavedPSE_ = nullptr; }
    logStep("clear-special");

    if (lastSaved) {
        ParamsEdited* pe = new ParamsEdited(true);
        pe->locallab.spots.resize(lastSaved->locallab.spots.size(),
            LocallabParamsEdited::LocallabSpotEdited(true));
        lastsaved_ = new PartialProfile(lastSaved, pe);
    }
    logStep("last-saved");

    // The cards follow the preset folders, not the photo. The store reports
    // changes to those, so only the first photo has to build them.
    if (cardMap_.empty() || builtWithWrappers_ != App::get().options().useBundledProfiles) {
        updateProfileList();
    }
    logStep("update-list");

    if (lastsaved_) {
        addLastSavedEntry();
    }
    logStep("add-last-saved");

    if (!(pse = ProfileStore::getInstance()->findEntryFromFullPath(profileFullPath))) {
        pse = ProfileStore::getInstance()->getInternalDefaultPSE();
    }

    defprofile = ProfileStore::getInstance()->getProfile(pse);
    logStep("resolve-profile");

    if (lastsaved_) {
        selectEntry(lastSavedPSE_, false);

        if (tpc_) {
            tpc_->setDefaults(lastsaved_->pparams);
            logStep("tpc-defaults-last-saved");
            tpc_->profileChange(lastsaved_, EvPhotoLoaded,
                getCurrentLabel(), nullptr, true);
            logStep("tpc-profile-last-saved");
        }
    } else {
        selectEntry(pse, false);

        if (tpc_) {
            tpc_->setDefaults(defprofile->pparams);
            logStep("tpc-defaults");
            tpc_->profileChange(defprofile, EvPhotoLoaded, getCurrentLabel());
            logStep("tpc-profile");
        }
    }

    queueThumbnailGeneration();
    logStep("queue-thumbs");
}

void PresetListPanel::setInitialFileName(const Glib::ustring& filename)
{
    lastFilename_ = Glib::path_get_basename(filename) + App::PARAM_FILE_EXTENSION;
    imagePath_ = Glib::path_get_dirname(filename);
}

// ============================================================
// Store / Restore
// ============================================================

void PresetListPanel::storeCurrentValue()
{
    cancelHover();
    presetSearch_.clear();
    matches_.clear();
    searchIndex_ = -1;
    // The store is about to replace its entries; the worker holds pointers.
    cancelThumbnailGeneration(true);
    // A user preset may have been saved over; render those again (their old
    // previews stay up meanwhile). Built-in files do not change at run time.
    for (auto& pair : thumbCache_) {
        if (pair.first.compare(0, 4, "${U}") == 0) {
            pair.second.serial = 0;
        }
    }
    storedValue_ = getFullPathFromActiveRow();

    if (!isCustomSelected() && !isLastSavedSelected()) {
        const PartialProfile* currProfile = nullptr;
        if (selectedEntry_) {
            currProfile = ProfileStore::getInstance()->getProfile(selectedEntry_);
        }
        if (currProfile) {
            storedPProfile_ = new PartialProfile(currProfile->pparams, currProfile->pedited, true);
        } else {
            storedPProfile_ = new PartialProfile(true);
        }
    }
}

void PresetListPanel::restoreValue()
{
    bool found = false;

    if (!storedValue_.empty()) {
        const ProfileStoreEntry* pse = ProfileStore::getInstance()->findEntryFromFullPath(storedValue_);
        if (pse && cardMap_.count(pse)) {
            selectEntry(pse, false);
            found = true;
        }
    }

    if (!found && storedPProfile_) {
        if (custom_) {
            delete custom_;
        }
        custom_ = new PartialProfile(storedPProfile_->pparams, storedPProfile_->pedited, true);
        addCustomEntry();
        selectEntry(customPSE_, false);
    }

    storedValue_ = "";
    if (storedPProfile_) {
        storedPProfile_->deleteInstance();
        delete storedPProfile_;
        storedPProfile_ = nullptr;
    }
}

void PresetListPanel::updateProfileList()
{
    buildContent();

    if (custom_) {
        addCustomEntry();
    }
    if (lastsaved_) {
        addLastSavedEntry();
    }
    // Renders only what is missing (a new or renamed preset).
    queueThumbnailGeneration();
}

// ============================================================
// Toolbar callbacks
// ============================================================

void PresetListPanel::profileFillModeToggled()
{
    if (fillMode_->get_active()) {
        profileFillImage_->set_from_icon_name(modeOn_);
    } else {
        profileFillImage_->set_from_icon_name(modeOff_);
    }
    queueThumbnailGeneration();
}

void PresetListPanel::writeOptions()
{
    App::get().mut_options().filledProfile = fillMode_->get_active();
}

void PresetListPanel::save_clicked(GdkEventButton* event)
{
    if (event->button != 1) return;

    const PartialProfile* toSave;

    if (isCustomSelected()) {
        toSave = custom_;
    } else if (isLastSavedSelected()) {
        toSave = lastsaved_;
    } else {
        const auto entry = getSelectedEntry();
        toSave = entry ? ProfileStore::getInstance()->getProfile(entry) : nullptr;
    }

    if (toSave == nullptr) return;

    const auto isPartial = event->state & Gdk::CONTROL_MASK;
    if (isPartial) {
        if (!partialProfileDlg_) {
            partialProfileDlg_ = new PartialPasteDlg(Glib::ustring(), parent_);
        }
        partialProfileDlg_->set_title(M("PROFILEPANEL_SAVEPPASTE"));
        partialProfileDlg_->updateSpotWidget(toSave->pparams);
        if (partialProfileDlg_->run() != Gtk::RESPONSE_OK) {
            partialProfileDlg_->hide();
            return;
        }
        partialProfileDlg_->hide();
    }

    auto& options = App::get().mut_options();
    Gtk::FileChooserDialog dialog(getToplevelWindow(scrolledWin_), M("PROFILEPANEL_SAVEDLGLABEL"), Gtk::FILE_CHOOSER_ACTION_SAVE);
    bindCurrentFolder(dialog, options.loadSaveProfilePath);
    dialog.set_current_name(lastFilename_);

    try { dialog.add_shortcut_folder(options.getPreferredProfilePath()); } catch (Glib::Error&) {}
    try { dialog.add_shortcut_folder(imagePath_); } catch (Glib::Error&) {}

    dialog.add_button(M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
    dialog.add_button(M("GENERAL_SAVE"), Gtk::RESPONSE_OK);

    auto filter_pp = Gtk::FileFilter::create();
    filter_pp->set_name(M("FILECHOOSER_FILTER_PP"));
    filter_pp->add_pattern("*" + App::PARAM_FILE_EXTENSION);
    dialog.add_filter(filter_pp);
    auto filter_any = Gtk::FileFilter::create();
    filter_any->set_name(M("FILECHOOSER_FILTER_ANY"));
    filter_any->add_pattern("*");
    dialog.add_filter(filter_any);

    while (true) {
        if (dialog.run() != Gtk::RESPONSE_OK) break;

        auto fname = dialog.get_filename();
        if (("." + getExtension(fname)) != App::PARAM_FILE_EXTENSION)
            fname += App::PARAM_FILE_EXTENSION;
        if (!confirmOverwrite(dialog, fname)) continue;

        lastFilename_ = Glib::path_get_basename(fname);
        int retCode = -1;

        if (isPartial) {
            PartialProfile ppTemp(true);
            partialProfileDlg_->applyPaste(ppTemp.pparams, ppTemp.pedited, toSave->pparams, nullptr);
            retCode = ppTemp.pparams->save(fname, "", true, ppTemp.pedited);
            ppTemp.deleteInstance();
        } else {
            retCode = toSave->pparams->save(fname);
        }

        if (retCode == 0) {
            ProfileStore::getInstance()->parseProfiles();
            break;
        } else {
            writeFailed(dialog, fname);
        }
    }
}

void PresetListPanel::load_clicked(GdkEventButton* event)
{
    if (event->button != 1) return;

    Gtk::FileChooserDialog dialog(getToplevelWindow(scrolledWin_), M("PROFILEPANEL_LOADDLGLABEL"), Gtk::FILE_CHOOSER_ACTION_OPEN);
    auto& options = App::get().mut_options();
    bindCurrentFolder(dialog, options.loadSaveProfilePath);

    try { dialog.add_shortcut_folder(options.getPreferredProfilePath()); } catch (Glib::Error&) {}
    try { dialog.add_shortcut_folder(imagePath_); } catch (Glib::Error&) {}

    dialog.add_button(M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
    dialog.add_button(M("GENERAL_OPEN"), Gtk::RESPONSE_OK);

    auto filter_pp = Gtk::FileFilter::create();
    filter_pp->set_name(M("FILECHOOSER_FILTER_PP"));
    filter_pp->add_pattern("*" + App::PARAM_FILE_EXTENSION);
    dialog.add_filter(filter_pp);
    auto filter_any = Gtk::FileFilter::create();
    filter_any->set_name(M("FILECHOOSER_FILTER_ANY"));
    filter_any->add_pattern("*");
    dialog.add_filter(filter_any);

    int result = dialog.run();
    dialog.hide();

    if (result != Gtk::RESPONSE_OK) return;

    Glib::ustring fname = dialog.get_filename();
    bool customCreated = false;

    if (!custom_) {
        custom_ = new PartialProfile(true);
        customCreated = true;
    }

    ProcParams pp;
    ParamsEdited pe;
    int err = pp.load(fname, &pe);

    if (!err) {
        if (!customCreated && fillMode_->get_active()) {
            custom_->pparams->setDefaults();
            custom_->pedited->locallab.spots.clear();
        }

        for (int i = 0; i < (int)pe.locallab.spots.size(); i++) {
            pe.locallab.spots.at(i).set(true);
        }

        custom_->set(true);
        addCustomEntry();
        selectEntry(customPSE_, false);

        if (event->state & Gdk::CONTROL_MASK) {
            if (!partialProfileDlg_)
                partialProfileDlg_ = new PartialPasteDlg(Glib::ustring(), parent_);
            partialProfileDlg_->set_title(M("PROFILEPANEL_LOADPPASTE"));
            partialProfileDlg_->updateSpotWidget(&pp);
            int i = partialProfileDlg_->run();
            partialProfileDlg_->hide();
            if (i != Gtk::RESPONSE_OK) return;
            partialProfileDlg_->applyPaste(custom_->pparams,
                !fillMode_->get_active() ? custom_->pedited : nullptr, &pp, &pe);
        } else {
            pe.combine(*custom_->pparams, pp, true);
            if (!fillMode_->get_active()) {
                *custom_->pedited = pe;
            } else {
                custom_->pedited->locallab.spots.resize(pe.locallab.spots.size(),
                    LocallabParamsEdited::LocallabSpotEdited(true));
            }
        }

        changeTo(custom_, M("PROFILEPANEL_PFILE"));
    } else if (customCreated) {
        custom_->deleteInstance();
        delete custom_;
        custom_ = nullptr;
    }
}

void PresetListPanel::copy_clicked(GdkEventButton* event)
{
    if (event->button != 1) return;

    const PartialProfile* toSave;

    if (isCustomSelected()) {
        toSave = custom_;
    } else if (isLastSavedSelected()) {
        toSave = lastsaved_;
    } else {
        const ProfileStoreEntry* entry = getSelectedEntry();
        toSave = entry ? ProfileStore::getInstance()->getProfile(entry) : nullptr;
    }

    if (!toSave) return;

    if (event->state & Gdk::CONTROL_MASK) {
        if (!partialProfileDlg_)
            partialProfileDlg_ = new PartialPasteDlg(Glib::ustring(), parent_);
        partialProfileDlg_->set_title(M("PROFILEPANEL_COPYPPASTE"));
        partialProfileDlg_->updateSpotWidget(toSave->pparams);
        int i = partialProfileDlg_->run();
        partialProfileDlg_->hide();
        if (i != Gtk::RESPONSE_OK) return;

        PartialProfile ppTemp(true);
        partialProfileDlg_->applyPaste(ppTemp.pparams, ppTemp.pedited, toSave->pparams, toSave->pedited);
        clipboard.setPartialProfile(ppTemp);
        ppTemp.deleteInstance();
    } else {
        clipboard.setProcParams(*toSave->pparams);
    }
}

void PresetListPanel::paste_clicked(GdkEventButton* event)
{
    if (event->button != 1) return;
    if (!clipboard.hasProcParams()) return;

    if (!custom_) {
        custom_ = new PartialProfile(true);

        if (isLastSavedSelected()) {
            *custom_->pparams = *lastsaved_->pparams;
            custom_->pedited->locallab.spots.clear();
            custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                LocallabParamsEdited::LocallabSpotEdited(false));
        } else {
            const ProfileStoreEntry* entry = getSelectedEntry();
            if (entry && entry != customPSE_ && entry != lastSavedPSE_) {
                const PartialProfile* partProfile = ProfileStore::getInstance()->getProfile(entry);
                if (partProfile) {
                    *custom_->pparams = *partProfile->pparams;
                    custom_->pedited->locallab.spots.clear();
                    custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                        LocallabParamsEdited::LocallabSpotEdited(false));
                }
            }
        }

        addCustomEntry();
        selectEntry(customPSE_, false);
    } else {
        if (fillMode_->get_active()) {
            custom_->pparams->setDefaults();
            custom_->pedited->locallab.spots.clear();
        } else if (!isCustomSelected()) {
            if (isLastSavedSelected()) {
                *custom_->pparams = *lastsaved_->pparams;
                custom_->pedited->locallab.spots.clear();
                custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                    LocallabParamsEdited::LocallabSpotEdited(true));
            } else {
                const ProfileStoreEntry* entry = getSelectedEntry();
                if (entry && entry != customPSE_ && entry != lastSavedPSE_) {
                    const PartialProfile* partProfile = ProfileStore::getInstance()->getProfile(entry);
                    if (partProfile) {
                        *custom_->pparams = *partProfile->pparams;
                        custom_->pedited->locallab.spots.clear();
                        custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                            LocallabParamsEdited::LocallabSpotEdited(true));
                    }
                }
            }
        }

        selectEntry(customPSE_, false);
    }

    custom_->pedited->set(true);

    ProcParams pp = clipboard.getProcParams();

    if (clipboard.hasPEdited()) {
        ParamsEdited pe = clipboard.getParamsEdited();

        if (event->state & Gdk::CONTROL_MASK) {
            if (!partialProfileDlg_)
                partialProfileDlg_ = new PartialPasteDlg(Glib::ustring(), parent_);
            partialProfileDlg_->set_title(M("PROFILEPANEL_PASTEPPASTE"));
            partialProfileDlg_->updateSpotWidget(&pp);
            int i = partialProfileDlg_->run();
            partialProfileDlg_->hide();
            if (i != Gtk::RESPONSE_OK) return;
            partialProfileDlg_->applyPaste(custom_->pparams,
                !fillMode_->get_active() ? custom_->pedited : nullptr, &pp, &pe);
        } else {
            pe.combine(*custom_->pparams, pp, true);
            if (!fillMode_->get_active()) {
                *custom_->pedited = pe;
            } else {
                custom_->pedited->locallab.spots.clear();
                custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                    LocallabParamsEdited::LocallabSpotEdited(true));
            }
        }
    } else {
        if (event->state & Gdk::CONTROL_MASK) {
            if (!partialProfileDlg_)
                partialProfileDlg_ = new PartialPasteDlg(Glib::ustring(), parent_);
            partialProfileDlg_->set_title(M("PROFILEPANEL_PASTEPPASTE"));
            partialProfileDlg_->updateSpotWidget(&pp);
            int i = partialProfileDlg_->run();
            partialProfileDlg_->hide();
            if (i != Gtk::RESPONSE_OK) return;
            partialProfileDlg_->applyPaste(custom_->pparams, nullptr, &pp, nullptr);
            custom_->pedited->locallab.spots.clear();
            custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                LocallabParamsEdited::LocallabSpotEdited(true));
        } else {
            *custom_->pparams = pp;
            custom_->pedited->locallab.spots.clear();
            custom_->pedited->locallab.spots.resize(custom_->pparams->locallab.spots.size(),
                LocallabParamsEdited::LocallabSpotEdited(true));
        }
    }

    changeTo(custom_, M("HISTORY_FROMCLIPBOARD"));
}

// ============================================================
// Hover preview
// ============================================================

void PresetListPanel::startHoverTimer(const ProfileStoreEntry* entry)
{
    if (entry == lastHoveredEntry_) {
        return;
    }

    hoverTimeout_.disconnect();
    lastHoveredEntry_ = entry;

    hoverTimeout_ = Glib::signal_timeout().connect([this, entry]() {
        applyHoverPreview(entry);
        return false;
    }, 140);
}

void PresetListPanel::cancelHover()
{
    hoverTimeout_.disconnect();
    lastHoveredEntry_ = nullptr;
    if (hasSavedParams_) {
        revertHoverPreview();
    }
}

void PresetListPanel::applyHoverPreview(const ProfileStoreEntry* entry)
{
    if (!ipc_ || !tpc_) return;

    // Don't preview special entries
    if (entry == customPSE_ || entry == lastSavedPSE_) return;

    if (!hasSavedParams_) {
        if (!tpc_->quickPreviewSource(savedParams_)) return;
        hasSavedParams_ = true;
    }

    const PartialProfile* profile = ProfileStore::getInstance()->getProfile(entry);
    if (!profile) return;

    ProcParams merged = savedParams_;
    mergePresetPreview(*profile, merged, fillMode_->get_active());

    tpc_->beginQuickPreview(merged, entry->label);
}

void PresetListPanel::revertHoverPreview()
{
    if (!hasSavedParams_) return;

    hasSavedParams_ = false;
    if (tpc_) tpc_->cancelQuickPreview();
}

// ============================================================
// Thumbnail generation
// ============================================================

void PresetListPanel::setThumbnail(::Thumbnail* thm)
{
    cancelThumbnailGeneration(false);
    if (thm != openThm_ || !thm) {
        // Another picture: the old previews show the wrong photo.
        thumbCache_.clear();
        previewBaselineValid_ = false;
        for (const auto& pair : previewImages_) {
            for (const auto& card : pair.second) {
                if (card.image->get_storage_type() == Gtk::IMAGE_PIXBUF) {
                    card.image->set_from_icon_name(card.icon, Gtk::ICON_SIZE_LARGE_TOOLBAR);
                }
            }
        }
    }
    openThm_ = thm;
}

void PresetListPanel::queueThumbnailGeneration(unsigned int delayMs)
{
    cancelThumbnailGeneration(false);
    if (!openThm_ || !scrolledWin_->get_mapped() || !search_->get_text().empty()) {
        return;
    }

    // A map schedules work after GTK has allocated the cards. Only edits
    // need a long settle period, never opening or scrolling the panel.
    const auto start = [this]() {
        startThumbnailGeneration();
        return false;
    };
    thumbStart_ = delayMs
        ? Glib::signal_timeout().connect(start, delayMs, G_PRIORITY_LOW)
        : Glib::signal_idle().connect(start);
}

void PresetListPanel::viewportChanged()
{
    scrollReorder_.disconnect();
    if (!openThm_ || thumbStart_.connected() || !scrolledWin_->get_mapped()
            || !search_->get_text().empty()) {
        return;
    }
    scrollReorder_ = Glib::signal_timeout().connect([this]() {
        queueThumbnailGeneration();
        return false;
    }, 90);
}

void PresetListPanel::refreshPreviewsSoon()
{
    queueThumbnailGeneration(THUMB_START_DELAY_MS);
}

void PresetListPanel::reapplyPreviews()
{
    for (const auto& pair : previewImages_) {
        const auto cached = thumbCache_.find(pair.first);
        if (cached == thumbCache_.end() || !cached->second.pixbuf) {
            continue;
        }
        for (const auto& card : pair.second) {
            card.image->set(cached->second.pixbuf);
        }
    }
}

void PresetListPanel::startThumbnailGeneration()
{
    if (!openThm_ || !scrolledWin_->get_mapped() || !search_->get_text().empty()) {
        return;
    }

    ::Thumbnail* thumbnail = openThm_;
    const bool filled = fillMode_->get_active();
    if (!previewBaselineValid_) {
        if (custom_) {
            previewBaseline_ = *custom_->pparams;
        } else {
            previewBaseline_ = thumbnail->getProcParamsCopy();
        }
        previewBaselineValid_ = true;
        previewFilled_ = filled;
        ++previewSerial_;
    } else if (filled != previewFilled_) {
        previewFilled_ = filled;
        ++previewSerial_;
    }
    const unsigned int serial = previewSerial_;

    std::vector<PreviewJob> jobs;
    collectPresetEntries(jobs, serial);
    if (jobs.empty()) {
        return;
    }

    const unsigned int generation = thumbGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    thumbCancelled_ = false;
    thumbThreadDone_ = std::make_shared<std::atomic<bool>>(false);
    auto done = thumbThreadDone_;
    thumbnail->increaseRef();

    thumbThread_ = std::thread([this, jobs = std::move(jobs), thumbnail, generation, serial, done,
                                baseline = previewBaseline_, filled]() {
#ifdef _OPENMP
        // Preset thumbnails are generated serially on this background thread.
        // A nested full OpenMP team competes with the editor and remains
        // allocated after every image switch on Windows.
        omp_set_num_threads(1);
#endif
        {
            // Reuse only the decoded source. Each preset still uses its own
            // merged parameters, rendering path and persisted-preview check.
            ::Thumbnail::BaseHold keepBase(thumbnail);
            for (const auto& job : jobs) {
                if (thumbCancelled_.load(std::memory_order_acquire)
                    || generation != thumbGeneration_.load(std::memory_order_acquire)) {
                    break;
                }
                generateThumbnail(job, thumbnail, generation, serial, baseline, filled);
            }
        }
        thumbnail->decreaseRef();
        done->store(true, std::memory_order_release);
    });
}

void PresetListPanel::cancelThumbnailGeneration(bool wait)
{
    scrollReorder_.disconnect();
    thumbStart_.disconnect();
    thumbCancelled_ = true;
    thumbGeneration_.fetch_add(1, std::memory_order_acq_rel);
    if (thumbThread_.joinable()) {
        if (wait) {
            thumbThread_.join();
            thumbThreadDone_.reset();
        } else {
            retiredThumbThreads_.push_back(
                {std::move(thumbThread_), thumbThreadDone_}
            );
            thumbThreadDone_.reset();
        }
    }
    reapThumbnailThreads(wait);
}

void PresetListPanel::reapThumbnailThreads(bool wait)
{
    for (auto it = retiredThumbThreads_.begin(); it != retiredThumbThreads_.end();) {
        const bool done = it->done && it->done->load(std::memory_order_acquire);
        if (wait || done) {
            if (it->thread.joinable()) {
                it->thread.join();
            }
            it = retiredThumbThreads_.erase(it);
        } else {
            ++it;
        }
    }
}

void PresetListPanel::generateThumbnail(const PreviewJob& job, ::Thumbnail* thumbnail, unsigned int generation,
                                        unsigned int serial, const ProcParams& baseline, bool filled)
{
    if (!thumbnail
        || thumbCancelled_.load(std::memory_order_acquire)
        || generation != thumbGeneration_.load(std::memory_order_acquire)) {
        return;
    }

    const PartialProfile* profile = ProfileStore::getInstance()->getProfile(job.entry);
    if (!profile) return;

    ProcParams merged = baseline;
    mergePresetPreview(*profile, merged, filled);

    double scale;
    rtengine::IImage8* img = thumbnail->processThumbImage(merged, THUMB_HEIGHT, scale);
    if (!img) return;

    if (thumbCancelled_.load(std::memory_order_acquire)
        || generation != thumbGeneration_.load(std::memory_order_acquire)) {
        delete img;
        return;
    }

    int w = img->getWidth();
    int h = img->getHeight();

    auto pixbuf = Gdk::Pixbuf::create_from_data(
        img->getData(), Gdk::COLORSPACE_RGB, false, 8,
        w, h, w * 3);
    auto pixbufCopy = pixbuf->copy();
    delete img;

    const Glib::ustring key = job.key;
    std::weak_ptr<std::atomic<bool>> alive = thumbAlive_;
    Glib::signal_idle().connect_once([this, alive, key, pixbufCopy, generation, serial]() {
        const auto live = alive.lock();
        if (live
            && live->load(std::memory_order_acquire)
            && !thumbCancelled_.load(std::memory_order_acquire)
            && generation == thumbGeneration_.load(std::memory_order_acquire)) {
            auto& cached = thumbCache_[key];
            cached.pixbuf = pixbufCopy;
            cached.serial = serial;
            const auto images = previewImages_.find(key);
            if (images != previewImages_.end()) {
                for (const auto& card : images->second) {
                    card.image->set(pixbufCopy);
                }
            }
        }
    });
}

void PresetListPanel::collectPresetEntries(std::vector<PreviewJob>& jobs, unsigned int serial)
{
    steep::PresetViewport<const ProfileStoreEntry*> viewport(scrolledWin_->get_allocated_height());
    for (const auto* cards : {&favCardMap_, &cardMap_}) {
        for (const auto& pair : *cards) {
            auto* card = pair.second;
            int x = 0, y = 0;
            if (card && card->get_mapped() && card->translate_coordinates(*scrolledWin_, 0, 0, x, y)) {
                viewport.add(pair.first, y, card->get_allocated_height());
            }
        }
    }
    for (const auto* entry : viewport.ordered()) {
        PreviewJob job{entry, favouriteKey(entry)};
        if (job.key.empty()) {
            continue;
        }
        const auto cached = thumbCache_.find(job.key);
        if (cached == thumbCache_.end() || !cached->second.pixbuf || cached->second.serial != serial) {
            jobs.push_back(std::move(job));
        }
    }
}

// ============================================================
// Path resolution helpers
// ============================================================

Glib::ustring PresetListPanel::resolveVirtualPath(const Glib::ustring& virtualPath) const
{
    auto& options = App::get().options();
    Glib::ustring result = virtualPath;
    if (result.length() >= 4 && result.substr(0, 4) == "${U}") {
        result = options.getUserProfilePath() + result.substr(4);
    } else if (result.length() >= 4 && result.substr(0, 4) == "${G}") {
        result = options.getGlobalProfilePath() + result.substr(4);
    }
    return result;
}

bool PresetListPanel::isUserPreset(const ProfileStoreEntry* entry) const
{
    if (!entry) return false;
    Glib::ustring path = ProfileStore::getInstance()->getPathFromId(entry->parentFolderId);
    return path.length() >= 4 && path.substr(0, 4) == "${U}";
}

// ============================================================
// Context menus (Phase 4)
// ============================================================

// Built through the shared popup builder rather than a bare Gtk::Menu: it is
// the one place menus are made, which is where the icon rows, the left-aligned
// labels and the Windows unfreeze-on-close fix all live. This menu had none of
// them and read as a plainer thing than the rest of the application.
void PresetListPanel::showCardContextMenu(GdkEventButton* event, const ProfileStoreEntry* entry)
{
    if (!cardMenu_) {
        cardMenu_ = std::unique_ptr<steepui::PopupMenu>(new steepui::PopupMenu());
    }

    cardMenu_->clear();

    // "Copy Edit Settings" — always available when an image is open
    if (ipc_) {
        cardMenu_->addItem("preset-copy", M("PRESET_COPY_SETTINGS"), [this]() {
            if (!ipc_) {
                return;
            }

            ProcParams currentParams;
            ipc_->getParams(&currentParams, false);
            clipboard.setProcParams(currentParams);
        });
    }

    // "Paste Clipboard Settings" — visible when clipboard has data
    if (clipboard.hasProcParams()) {
        cardMenu_->addItem("preset-paste", M("PRESET_PASTE_CLIPBOARD"), [this]() {
            if (!clipboard.hasProcParams()) {
                return;
            }

            if (!custom_) {
                custom_ = new PartialProfile(true);
            }

            ProcParams pp = clipboard.getProcParams();
            *custom_->pparams = pp;
            custom_->pedited->set(true);
            custom_->pedited->locallab.spots.clear();
            custom_->pedited->locallab.spots.resize(pp.locallab.spots.size(),
                    LocallabParamsEdited::LocallabSpotEdited(true));

            addCustomEntry();
            selectEntry(customPSE_, false);
            changeTo(custom_, M("HISTORY_FROMCLIPBOARD"));
        });
        cardMenu_->addSeparator();
    }

    // "Apply" — always available
    cardMenu_->addItem("menu-profile-apply", M("PRESET_APPLY"), [this, entry]() {
        selectEntry(entry);
    });

    const auto key = favouriteKey(entry);
    if (!key.empty() && entry != customPSE_ && entry != lastSavedPSE_) {
        const bool starred = isFavourite(entry);
        cardMenu_->addItem(starred ? "star-gold-hollow-small" : "star-gold-small",
                           M(starred ? "PRESET_FAVOURITE_REMOVE" : "PRESET_FAVOURITE_ADD"),
                           [this, key, alive = thumbAlive_]() {
            // Wait until the menu has popped down before removing its card.
            Glib::signal_idle().connect_once([this, key, alive]() {
                if (alive->load()) {
                    toggleFavourite(key);
                }
            });
        });
    }

    if (isUserPreset(entry)) {
        cardMenu_->addItem("menu-rename", M("PRESET_RENAME"), [this, entry]() {
            renamePreset(entry);
        });

        cardMenu_->addItem("preset-save", M("PRESET_SAVE_CURRENT"), [this, entry]() {
            overwritePreset(entry);
        });

        cardMenu_->addSeparator();

        cardMenu_->addItem("menu-delete", M("PRESET_DELETE"), [this, entry]() {
            deletePreset(entry);
        });
    }

    cardMenu_->menu().show_all();
    cardMenu_->popupAtPointer(reinterpret_cast<const GdkEvent*>(event));
}

void PresetListPanel::renamePreset(const ProfileStoreEntry* entry)
{
    if (!entry || !isUserPreset(entry)) return;

    Glib::ustring virtualDir = ProfileStore::getInstance()->getPathFromId(entry->parentFolderId);
    Glib::ustring realDir = resolveVirtualPath(virtualDir);
    Glib::ustring oldPath = Glib::build_filename(realDir, entry->label + ".pp3");

    Gtk::Dialog dialog(M("PRESET_RENAME"), getToplevelWindow(scrolledWin_), true);
    dialog.add_button(M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
    dialog.add_button(M("GENERAL_OK"), Gtk::RESPONSE_OK);

    auto* nameEntry = Gtk::manage(new Gtk::Entry());
    nameEntry->set_text(entry->label);
    nameEntry->set_activates_default(true);
    dialog.get_content_area()->pack_start(*nameEntry, Gtk::PACK_SHRINK, 8);
    dialog.set_default_response(Gtk::RESPONSE_OK);
    dialog.show_all();

    if (dialog.run() == Gtk::RESPONSE_OK) {
        Glib::ustring newName = nameEntry->get_text();
        if (!newName.empty() && newName != entry->label) {
            Glib::ustring newPath = Glib::build_filename(realDir, newName + ".pp3");
            if (g_rename(oldPath.c_str(), newPath.c_str()) == 0) {
                ProfileStore::getInstance()->parseProfiles();
            }
        }
    }
}

void PresetListPanel::overwritePreset(const ProfileStoreEntry* entry)
{
    if (!entry || !isUserPreset(entry) || !ipc_) return;

    Glib::ustring virtualDir = ProfileStore::getInstance()->getPathFromId(entry->parentFolderId);
    Glib::ustring realDir = resolveVirtualPath(virtualDir);
    Glib::ustring filePath = Glib::build_filename(realDir, entry->label + ".pp3");

    ProcParams currentParams;
    ipc_->getParams(&currentParams, false);

    if (currentParams.save(filePath) == 0) {
        ProfileStore::getInstance()->parseProfiles();
    }
}

void PresetListPanel::deletePreset(const ProfileStoreEntry* entry)
{
    if (!entry || !isUserPreset(entry)) return;

    // Confirmation dialog
    Glib::ustring msg = M("PRESET_CONFIRM_DELETE");
    auto pos = msg.find("%1");
    if (pos != Glib::ustring::npos) {
        msg.replace(pos, 2, entry->label);
    }

    Gtk::MessageDialog dialog(getToplevelWindow(scrolledWin_), msg,
                              false, Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_YES_NO, true);
    if (dialog.run() != Gtk::RESPONSE_YES) return;

    Glib::ustring virtualDir = ProfileStore::getInstance()->getPathFromId(entry->parentFolderId);
    Glib::ustring realDir = resolveVirtualPath(virtualDir);
    Glib::ustring filePath = Glib::build_filename(realDir, entry->label + ".pp3");

    if (g_unlink(filePath.c_str()) == 0) {
        if (selectedEntry_ == entry) {
            selectedEntry_ = nullptr;
            selectedWidget_ = nullptr;
        }
        ProfileStore::getInstance()->parseProfiles();
    }
}

void PresetListPanel::showGroupContextMenu(GdkEventButton* event, int folderId)
{
    Glib::ustring folderPath = ProfileStore::getInstance()->getPathFromId(folderId);
    if (folderPath.length() < 4 || folderPath.substr(0, 4) != "${U}") return;

    auto* menu = Gtk::manage(new Gtk::Menu());

    auto* renameItem = Gtk::manage(new Gtk::MenuItem(M("PRESET_RENAME_GROUP")));
    renameItem->signal_activate().connect([this, folderId]() {
        renameGroup(folderId);
    });
    menu->append(*renameItem);

    menu->show_all();
    menu->popup(event->button, event->time);
}

void PresetListPanel::renameGroup(int folderId)
{
    Glib::ustring virtualPath = ProfileStore::getInstance()->getPathFromId(folderId);
    if (virtualPath.length() < 4 || virtualPath.substr(0, 4) != "${U}") return;

    Glib::ustring realPath = resolveVirtualPath(virtualPath);
    Glib::ustring oldName = Glib::path_get_basename(realPath);

    Gtk::Dialog dialog(M("PRESET_RENAME_GROUP"), getToplevelWindow(scrolledWin_), true);
    dialog.add_button(M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
    dialog.add_button(M("GENERAL_OK"), Gtk::RESPONSE_OK);

    auto* nameEntry = Gtk::manage(new Gtk::Entry());
    nameEntry->set_text(oldName);
    nameEntry->set_activates_default(true);
    dialog.get_content_area()->pack_start(*nameEntry, Gtk::PACK_SHRINK, 8);
    dialog.set_default_response(Gtk::RESPONSE_OK);
    dialog.show_all();

    if (dialog.run() == Gtk::RESPONSE_OK) {
        Glib::ustring newName = nameEntry->get_text();
        if (!newName.empty() && newName != oldName) {
            Glib::ustring parentDir = Glib::path_get_dirname(realPath);
            Glib::ustring newPath = Glib::build_filename(parentDir, newName);
            if (g_rename(realPath.c_str(), newPath.c_str()) == 0) {
                ProfileStore::getInstance()->parseProfiles();
            }
        }
    }
}

// ============================================================
// Drag-and-Drop (Phase 5)
// ============================================================

void PresetListPanel::highlightDropTarget(double x_root, double y_root)
{
    clearDropHighlight();

    for (auto& pair : categoryHeaders_) {
        Gtk::Widget* header = pair.second;
        if (!header->get_realized() || !header->get_window()) continue;

        int screen_x, screen_y;
        header->get_window()->get_root_coords(0, 0, screen_x, screen_y);
        int hw = header->get_allocated_width();
        int hh = header->get_allocated_height();

        if (x_root >= screen_x && x_root <= screen_x + hw &&
            y_root >= screen_y && y_root <= screen_y + hh) {
            header->get_style_context()->add_class("preset-drop-target");
            dropTargetWidget_ = header;
            dropTargetFolderId_ = pair.first;
            return;
        }
    }

    dropTargetFolderId_ = -1;
}

void PresetListPanel::completeDrop(double x_root, double y_root)
{
    highlightDropTarget(x_root, y_root);

    if (dropTargetFolderId_ < 0 || !dragEntry_) return;
    if (!isUserPreset(dragEntry_)) return;

    // Check target is also a user folder
    Glib::ustring targetVirtualPath = ProfileStore::getInstance()->getPathFromId(dropTargetFolderId_);
    if (targetVirtualPath.length() < 4 || targetVirtualPath.substr(0, 4) != "${U}") return;

    // Don't drop onto same folder
    if (dropTargetFolderId_ == dragEntry_->parentFolderId) return;

    Glib::ustring srcVirtualDir = ProfileStore::getInstance()->getPathFromId(dragEntry_->parentFolderId);
    Glib::ustring srcRealDir = resolveVirtualPath(srcVirtualDir);
    Glib::ustring srcPath = Glib::build_filename(srcRealDir, dragEntry_->label + ".pp3");

    Glib::ustring dstRealDir = resolveVirtualPath(targetVirtualPath);
    Glib::ustring dstPath = Glib::build_filename(dstRealDir, dragEntry_->label + ".pp3");

    if (g_rename(srcPath.c_str(), dstPath.c_str()) == 0) {
        ProfileStore::getInstance()->parseProfiles();
    }
}

void PresetListPanel::resetDrag()
{
    dragEntry_ = nullptr;
    if (dragActive_) {
        dragActive_ = false;
        if (auto win = scrolledWin_->get_window()) {
            win->set_cursor();
        }
    }
    clearDropHighlight();
}

void PresetListPanel::clearDropHighlight()
{
    if (dropTargetWidget_) {
        dropTargetWidget_->get_style_context()->remove_class("preset-drop-target");
        dropTargetWidget_ = nullptr;
    }
    dropTargetFolderId_ = -1;
}
