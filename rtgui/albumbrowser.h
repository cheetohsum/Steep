/*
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

#include <functional>
#include <atomic>
#include <memory>
#include <map>
#include <set>
#include <vector>

#include <gtkmm.h>

#include "motion.h"

enum class AlbumNodeType { FOLDER = 0, ALBUM = 1, SMART_ALBUM = 2 };

struct SmartAlbumRule {
    enum Field { RATING, COLOR_LABEL, FILE_TYPE, CAMERA, LENS, ISO, FOCAL_LEN, APERTURE, EDITED, TAG };
    enum Op { GTE, LTE, EQ, NEQ, CONTAINS };
    Field field;
    Op op;
    Glib::ustring value;
};

struct AlbumNode {
    int id;
    AlbumNodeType type;
    Glib::ustring name;
    int parentId;  // -1 = root
    std::vector<Glib::ustring> filePaths;   // ALBUM only
    std::vector<SmartAlbumRule> rules;       // SMART_ALBUM only
    bool matchAll;  // true = AND, false = OR for smart album rules
    Glib::ustring coverPath;  // empty = use first filePath
};

// For backward compatibility
struct AlbumEntry {
    Glib::ustring name;
    std::vector<Glib::ustring> filePaths;
};

class CacheImageData;
class Thumbnail;

class AlbumTreeView; // Forward declaration

class AlbumBrowser : public Gtk::Box
{
public:
    typedef sigc::signal<void, const std::set<std::string>&> AlbumSelectedSignal;
    typedef sigc::signal<void, const Glib::ustring&, const std::vector<Glib::ustring>&> AlbumViewSignal;

    AlbumBrowser ();
    ~AlbumBrowser () override;

    void loadAlbums ();
    void saveAlbums ();

    // Photos moved on disk: rewrite album members and covers in the albums
    // file, then tell every open album list to reload.
    static void renamePaths (const std::vector<std::pair<Glib::ustring, Glib::ustring>>& moves);

    void addFileToTargetAlbum (const Glib::ustring& filePath);
    void addFileToAlbum (const Glib::ustring& albumName, const Glib::ustring& filePath);
    void removeFileFromAlbum (const Glib::ustring& albumName, const Glib::ustring& filePath);

    void setCurrentFilePathGetter (std::function<Glib::ustring()> getter) { getCurrentFilePath_ = std::move(getter); }
    void setCurrentDirectory (const Glib::ustring& dir) { currentDirectory_ = dir; }
    Glib::ustring getTargetAlbumName () const { return targetAlbumName_; }
    Glib::ustring getSelectedAlbumName () const { return selectedAlbumName_; }
    AlbumSelectedSignal albumSelected () const { return albumSelectedSignal_; }
    AlbumViewSignal albumViewRequested () const { return albumViewSignal_; }

    std::vector<AlbumNode>& getNodes () { return nodes_; }

    // For backward compatibility
    std::vector<AlbumEntry> getAlbums () const;

private:
    class AlbumColumns : public Gtk::TreeModel::ColumnRecord {
    public:
        Gtk::TreeModelColumn<Glib::ustring> name;
        Gtk::TreeModelColumn<int> count;
        Gtk::TreeModelColumn<int> nodeType;  // 0=folder, 1=album, 2=smart
        Gtk::TreeModelColumn<bool> isTarget;
        Gtk::TreeModelColumn<int> nodeId;
        Gtk::TreeModelColumn<Glib::RefPtr<Gdk::Pixbuf>> searchIcon;
        Gtk::TreeModelColumn<Glib::RefPtr<Gdk::Pixbuf>> coverPixbuf;
        AlbumColumns () { add(name); add(count); add(nodeType); add(isTarget); add(nodeId); add(searchIcon); add(coverPixbuf); }
    };

    AlbumColumns columns_;
    Gtk::ScrolledWindow* scrollw_;
    AlbumTreeView* treeView_;
    Glib::RefPtr<Gtk::TreeStore> model_;
    Gtk::Menu* addMenu_;  // dropdown behind the album icon
    Gtk::Button* closeAlbumBtn_;
    bool selectionChanging_;

    // Header interactions: drag the header to resize the album list, click
    // it (on empty space) to collapse/expand. The chosen height and the
    // collapsed state persist in options.
    Gtk::EventBox* headerEvtBox_ = nullptr;
    bool headerPressed_ = false;
    bool headerDragging_ = false;
    double headerPressRootY_ = 0.0;
    int headerPressHeight_ = 0;
    int headerDragHeight_ = 0;
    sigc::connection headerDragApplyConn_;   // coalesces drag resizes to one per frame
    void applyPanelSizing();
    int effMinHeight() const;
    int effMaxHeight() const;

    // Hover thumbnail popup (mirrors DirBrowser's folder popup): hovering an
    // album row for a moment shows its photos; once the visible thumbnails
    // have loaded it slowly scrolls through the rest of the album.
    Gtk::Window* hoverPopup_ = nullptr;
    Gtk::Box* hoverBox_ = nullptr;
    Gtk::Image* hoverImages_[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    bool popupVisible_ = false;
    std::shared_ptr<std::atomic<bool>> hoverCancel_;
    sigc::connection hoverPopupTimer_;
    sigc::connection cycleConn_;
    std::vector<Glib::ustring> cycleFiles_;
    std::map<int, Glib::RefPtr<Gdk::Pixbuf>> cyclePixbufs_;
    std::set<int> cycleLoading_;
    int cycleStart_ = 0;
    std::function<std::set<std::string>()> filetypeFilterGetter_;
    void onHoverRowChanged(const Gtk::TreeModel::Path& path);
    void showAlbumHoverPopup(const Gtk::TreeModel::Path& path);
    void hideAlbumHoverPopup();
    void requestCycleThumbs(int start, int count, bool startCycleWhenDone);
    void applyCycleImages();
    void startCycleTimer();
    std::vector<Glib::ustring> filterByFiletype(const std::vector<Glib::ustring>& paths) const;

    // Hover highlighting via AlbumTreeView subclass + cell_data_func
    Gtk::TreeModel::Path hoveredPath_;
    // Custom DnD state (GTK DnD is incompatible with set_hover_selection)
    int dragSourceNodeId_;
    double dragStartX_, dragStartY_;
    bool dragActive_;
    Gtk::TreeModel::Path dropTargetPath_;  // highlighted during drag

    std::vector<AlbumNode> nodes_;
    int nextNodeId_;
    Glib::ustring targetAlbumName_;
    Glib::ustring selectedAlbumName_;
    int selectedNodeId_;
    int contextMenuNodeId_;
    Glib::ustring contextMenuAlbumName_;

    AlbumSelectedSignal albumSelectedSignal_;
    AlbumViewSignal albumViewSignal_;
    std::function<Glib::ustring()> getCurrentFilePath_;
    Glib::ustring currentDirectory_;

    // Global signal: emitted by any instance when albums change on disk.
    // All instances connect and reload when they hear it.
    static sigc::signal<void, AlbumBrowser*> albumsChangedOnDisk_;
    sigc::connection globalChangeConn_;
    void onGlobalAlbumsChanged (AlbumBrowser* sender);

    Glib::ustring getAlbumsFilePath () const;
    void refreshTree ();
    void addChildrenToTree (int parentId, const Gtk::TreeModel::Row* parentRow);

    // Create actions
    void createAlbum (int parentId = -1);
    void createSmartAlbum (int parentId = -1);
    void createFolder (int parentId = -1);

    // Album operations
    void renameNode ();
    void deleteNode ();
    void setTargetAlbum ();
    void addCurrentImage ();
    void editSmartAlbumRules ();

    // Smart album dialog
    bool showSmartAlbumDialog (Glib::ustring& name, std::vector<SmartAlbumRule>& rules, bool& matchAll, bool isEdit = false);

    void onSelectionChanged ();
    bool onButtonPress (GdkEventButton* event);
    void showContextMenu (GdkEventButton* event, int nodeId);

    AlbumNode* findNode (int id);
    AlbumNode* findNodeByName (const Glib::ustring& name);
    int getAlbumFileCount (const AlbumNode& node) const;

    // Smart album evaluation
    std::vector<Glib::ustring> evaluateSmartAlbum (const AlbumNode& node);
    void runSmartAlbumSearch (int nodeId, bool openAlbum = true);

    Glib::RefPtr<Gdk::Pixbuf> searchPixbuf_;
    Glib::RefPtr<Gdk::Pixbuf> folderClosedPixbuf_;
    Glib::RefPtr<Gdk::Pixbuf> folderOpenPixbuf_;
    Glib::RefPtr<Gdk::Pixbuf> chevronRightPixbuf_;
    Glib::RefPtr<Gdk::Pixbuf> chevronDownPixbuf_;
    Gtk::TreeViewColumn* searchCol_;

    // Chevron rotation animation
    std::vector<Glib::RefPtr<Gdk::Pixbuf>> chevronFrames_;
    std::map<std::string, int> chevronAnimFrame_;
    std::map<std::string, steep::motion::Handle> chevronAnims_;
    void animateChevron(const std::string& pathStr, bool expanding);

    // Child row reveal (clip-in on expand)
    std::string revealParentPath_;
    steep::motion::Handle revealAnim_;
    void animateReveal(const std::string& parentPathStr);
    void clearReveal();

    // Expand/collapse height animation
    steep::motion::Handle expandAnim_;
    void stopExpandAnim();

    // Cover thumbnails
    std::shared_ptr<std::atomic<bool>> coverCancel_;
    std::map<int, Glib::ustring> coverFiles_;
    std::map<int, Glib::RefPtr<Gdk::Pixbuf>> coverCache_;
    void loadCoverThumbnails();

    // Expansion state tracking
    std::set<int> expandedFolders_;
    bool firstTreeLoad_;
    void saveExpansionState();
    void restoreExpansionState();

    // Drag and drop
    void onDragDataGet(const Glib::RefPtr<Gdk::DragContext>& context,
                       Gtk::SelectionData& data, guint info, guint time);
    void onDragDataReceived(const Glib::RefPtr<Gdk::DragContext>& context,
                            int x, int y, const Gtk::SelectionData& data,
                            guint info, guint time);
    void moveNode(int sourceId, int newParentId, int siblingId, bool after);
    bool isDescendantOf(int nodeId, int potentialAncestorId) const;
    const AlbumNode* findNodeConst(int id) const;

    // Drop position: determines whether a drop goes INTO a folder,
    // BEFORE/AFTER a sibling (same parent), or to root level
    enum class DropAction { INTO_FOLDER, BEFORE, AFTER, TO_ROOT };
    DropAction computeDropAction(int x, int y, Gtk::TreeModel::Path& path, int& destNodeId) const;

    // Sorting
    void sortNodes(bool byName);  // true=by name, false=by date (creation order / id)

    // Serialization helpers
    static Glib::ustring serializeRules (const std::vector<SmartAlbumRule>& rules);
    static std::vector<SmartAlbumRule> deserializeRules (const Glib::ustring& str);

public:
    void setCoverForAlbum(int nodeId, const Glib::ustring& filePath);
    int getSelectedNodeId() const { return selectedNodeId_; }
    void deselectAlbum();

    // Supplies the active filetype filter (uppercase extensions, empty = all)
    // so hover previews match what the browse/edit tabs would show.
    void setFiletypeFilterGetter(std::function<std::set<std::string>()> getter) { filetypeFilterGetter_ = std::move(getter); }
};
