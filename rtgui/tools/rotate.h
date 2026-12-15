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

#include <functional>

#include <gtkmm.h>

#include "toolpanel.h"
#include "widgets/basic/adjuster.h"

class LensGeomListener;
class Rotate final :
    public ToolParamBlock,
    public AdjusterListener,
    public FoldableToolPanel
{

protected:
    Adjuster*           degree;
    Gtk::Button*        autoLevel;
    Gtk::Button*        selectStraight = nullptr;
    Gtk::Box*           levelActions = nullptr;
    Gtk::Label*         autoLevelStatus;
    sigc::connection    autoLevelStatusConn;
    LensGeomListener*   rlistener;

    void autoLevelPressed ();
    void showAutoLevelStatus (const Glib::ustring& message);
    bool autoLevelPending_ = false;

public:
    static const Glib::ustring TOOL_NAME;

    Rotate ();
    ~Rotate () override;

    void read           (const rtengine::procparams::ProcParams* pp, const ParamsEdited* pedited = nullptr) override;
    void write          (rtengine::procparams::ProcParams* pp, ParamsEdited* pedited = nullptr) override;
    void setDefaults    (const rtengine::procparams::ProcParams* defParams, const ParamsEdited* pedited = nullptr) override;
    void setBatchMode   (bool batchMode) override;

    void straighten (double deg);
    // Public trigger for the editor toolbar's auto-level button
    void requestAutoLevel () { autoLevelPressed(); }
    // The detector's answer; ignored once the request was cancelled.
    void finishAutoLevel (bool detected, double correction);
    // The rotation or the photo changed under a running detection.
    void cancelAutoLevel ();

    void adjusterChanged        (Adjuster* a, double newval) override;
    void setAdjusterBehavior    (bool rotadd);
    void trimValues             (rtengine::procparams::ProcParams* pp) override;
    void setLensGeomListener    (LensGeomListener* l)
    {
        rlistener = l;
    }
    void setLevelingGridCallback (std::function<void(bool)> cb);
    // Auto level's one-line result, for the section heading to show.
    Gtk::Widget* getStatusWidget () { return autoLevelStatus; }
    // The Auto level / Straighten icon pair, for the section heading.
    Gtk::Widget* getActionsWidget () { return levelActions; }
};
