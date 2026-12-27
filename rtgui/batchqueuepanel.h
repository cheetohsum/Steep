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

#include <gtkmm.h>

#include "batchqueue.h"
#include "guiutils.h"
#include "saveformatpanel.h"
#include "watermarkpanel.h"

class RTWindow;
class FileCatalog;
class Thumbnail;

class BatchQueuePanel : public Gtk::Box,
    public BatchQueueListener,
    public FormatChangeListener
{

    Gtk::Scale* zoomSlider;
    Gtk::Button* qStartStop;
    bool isQueueRunning_;
    bool startAfterPreparation_ = false;
    Gtk::CheckButton* qAutoStart;

    Gtk::Entry* outdirTemplate;
    Gtk::Label* destinationPreviewLabel;
    MyFileChooserButton* outdirFolder;
    Gtk::Button* outdirFolderButton;
    Gtk::RadioButton* useTemplate;
    Gtk::RadioButton* useFolder;
    SaveFormatPanel* saveFormatPanel;
    WatermarkPanel* watermarkPanel;
    Gtk::Frame *fdir, *fformat, *fwatermark;

    RTWindow* parent;
    BatchQueue* batchQueue;
    Gtk::TextView* templateHelpTextView;
    Gtk::ScrolledWindow* scrolledTemplateHelpWindow;
    Gtk::ToggleButton* templateHelpButton;
    Gtk::Box* bottomBox;
    Gtk::Box* topBox;
    std::function<void(int)> queueSizeCallback_;
    Gtk::Expander* fastExportExpander_ = nullptr;
    Gtk::Box* maxSizeSection_ = nullptr;  // export size cap widgets, embedded in SaveFormatPanel's Options expander
    Gtk::Paned* middleSplitPane;

    std::atomic<bool> queueShouldRun;

    IdleRegister idle_register;

public:
    explicit BatchQueuePanel (FileCatalog* aFileCatalog);
    ~BatchQueuePanel() override;

    void init (RTWindow* parent);

    // Embed the former Fast Export tab's settings under an expander in the
    // export drawer's settings area
    void embedFastExportSettings (Gtk::Widget* widget);

    void addBatchQueueJobs(const std::vector<BatchQueueEntry*>& entries , bool head = false);
    void saveOptions ();

    bool handleShortcutKey (GdkEventKey* event);

    BatchQueue* getBatchQueue () { return batchQueue; }
    void setOverlayMode (bool overlay);

    /// Told when the queue length changes, so an overlay host can resize a
    /// content-sized drawer around it.
    void setQueueSizeCallback (std::function<void(int)> cb) { queueSizeCallback_ = std::move(cb); }

    // batchqueuelistener interface
    void queueSizeChanged(int qsize, bool queueRunning, bool queueError, const Glib::ustring& queueErrorMessage) override;
    bool canStartNext() override;
    void setDestinationPreviewText(const Glib::ustring& destinationPath) override;

private:
    void startBatchProc ();
    void stopBatchProc ();
    void startOrStopBatchProc();
    void setGuiFromBatchState(bool queueRunning, int qsize);
    void templateHelpButtonToggled();
    void populateTemplateHelpBuffer(Glib::RefPtr<Gtk::TextBuffer> buffer);

    /// Resolve a template against a representative photo path, so both the
    /// preset buttons and the entry's tooltip can show what it produces.
    Glib::ustring resolveTemplateExample (const Glib::ustring& templateText) const;
    /// Refresh the output-template entry's hover text with its resolved form.
    void updateTemplatePreviewTooltip ();
    Gtk::Box* buildTemplatePresets ();

    void pathFolderChanged ();
    void pathFolderButtonPressed ();
    void formatChanged(const Glib::ustring& format) override;
    void updateTab (int qsize, int forceOrientation = 0); // forceOrientation=0: base on options / 1: horizontal / 2: vertical
};
