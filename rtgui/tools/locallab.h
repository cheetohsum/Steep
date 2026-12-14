/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>
 *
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
 *  2017 Jacques Desmis <jdesmis@gmail.com>
 *  2019 Pierre Cabrera <pierre.cab@gmail.com>
 */
#ifndef _LOCALLAB_H_
#define _LOCALLAB_H_

#pragma once

#include <memory>

#include "controlspotpanel.h"
#include "guiutils.h"
#include "tools/locallabtools.h"
#ifdef RT_AI_MASKING
#include "tools/locallabaimask.h"
#endif

/* ==== Locallab ==== */
class Locallab :
    public ToolParamBlock,
    public FoldableToolPanel,
    public rtengine::LocallabListener,
    public ControlPanelListener,
    public LocallabToolListener
{
private:
    // Spot control panel widget
    ControlSpotPanel* const expsettings;

    // Locallab tool widgets. All but the mask and AI-mask tools are built
    // on first need (ensureSubTools): they are never shown -- per-mask editing
    // goes through the global tools -- and only carry the selected spot's
    // params, yet they were ~480 sliders and ~70 curve groups built at launch.
    std::unique_ptr<LocallabColor> expcolor;
    std::unique_ptr<LocallabExposure> expexpose;
    std::unique_ptr<LocallabShadow> expshadhigh;
    std::unique_ptr<LocallabVibrance> expvibrance;
    std::unique_ptr<LocallabSoft> expsoft;
    std::unique_ptr<LocallabBlur> expblur;
    std::unique_ptr<LocallabTone> exptonemap;
    std::unique_ptr<LocallabRetinex> expreti;
    std::unique_ptr<LocallabSharp> expsharp;
    std::unique_ptr<LocallabContrast> expcontrast;
    std::unique_ptr<LocallabCBDL> expcbdl;
    std::unique_ptr<LocallabLog> explog;
    LocallabMask expmask;
#ifdef RT_AI_MASKING
    LocallabAIMask expaimask;

#endif
    std::unique_ptr<Locallabcie> expcie;

    // Internal ToolGroups for per-mask editing (hideable)
    ToolGroup* llLightGroup_;
    ToolGroup* llColorGroup_;
    ToolGroup* llDetailGroup_;
    ToolGroup* llAdvancedGroup_;

    OptionalRadioButtonGroup delta_e_preview_button_group;

    bool hoverMaskOverlay_ = false;
    bool skipToolWrites_ = false;

    std::vector<LocallabTool*> locallabTools;
    // Built while any spot exists (read/write call ensureSubTools first), so
    // a photo without masks never builds them and nothing saved can differ.
    bool subToolsBuilt_ = false;
    std::unique_ptr<rtengine::procparams::ProcParams> subToolDefaults_;
    std::unique_ptr<ParamsEdited> subToolDefaultsEdited_;
    void ensureSubTools();
    void rebuildToolList();

    // Locallab tools mask background management data
    std::vector<locallabRetiMinMax> retiMinMax;

    // Locallab tools mask background management data
    std::vector<locallabDenoiseLC> denoiselc;
    std::vector<locallabDenoiseMAD> madllc;

    std::vector<locallabDenoiseLC2> denoiselc2;
    std::vector<locallabcieBEF> cie_bef;

    std::vector<locallabsharBEF> shar_bef;
    std::vector<locallabsharAFT> shar_aft;

    std::vector<locallabcieLC> cie_lc;

    std::vector<locallabshGHSbw2> sh_ghsbw2;

    std::vector<locallabshGHSbw> sh_ghsbw;

    std::vector<locallabshMICHbw> sh_michbw;

    std::vector<locallabsetLC> set_lc;

    std::vector<locallabcieSIG> cie_sig;

    // Locallab tools mask background management data
    std::vector<locallabRef> maskBackRef;

    // Other widgets
    //Gtk::Button* const resetshowButton;

    Glib::ustring spotName;

public:
    // The mask editor paints over the photo itself, so the AI mask tool needs
    // to know which file that is.
    void setEditedFilePath(const Glib::ustring& path)
    {
#ifdef RT_AI_MASKING
        expaimask.setEditedFilePath(path);
#endif
        expsettings->setEditedFilePath(path);
    }

    bool isPlainSelection(const rtengine::procparams::ProcParams& params);

    void setThumbProvider(std::function<aimaskthumb::Tile(int, float)> provider)
    {
        expsettings->setThumbProvider(std::move(provider));
    }

    static const Glib::ustring TOOL_NAME;

    Locallab();

    // Hide the "Settings" sub-expander header (call AFTER show_all)
    void hideSettingsHeader();

    // Access exposure tool for preview strip routing
    LocallabExposure& getExposureTool() { ensureSubTools(); return *expexpose; }
    Gtk::Button* getAddMaskButton() const { return expsettings->getAddMaskButton(); }

    // One-click mask creation (Smart Masks chip strip)
    void createAIMaskSpot(int classIndex) { expsettings->requestAIMaskSpot(classIndex); }
    // A spot of classIndex whose mask is the object picked by the click
    // prompts in `paint` (an encoded rtengine::MaskPaint).
    void createAIMaskSpot(int classIndex, const Glib::ustring& paint) { expsettings->requestAIMaskSpotWithPaint(classIndex, paint); }
    void createShapeMaskSpot(int shape) { expsettings->requestShapeMaskSpot(shape); }
    /// Keep the selected mask's black & white flag in the panel's row model,
    /// which is what the next write() reads back.
    void setSelectedSpotBW(bool value) { expsettings->setSelectedSpotBW(value); }

    // When true, write() only updates control spot geometry, not tool settings
    void setSkipToolWrites(bool skip) { skipToolWrites_ = skip; }

    // Hide locallab's internal ToolGroups (so global ToolGroups can replace them)
    void hideToolGroups();

    // FoldableToolPanel management functions
    void read(const rtengine::procparams::ProcParams* pp, const ParamsEdited* pedited = nullptr) override;
    void write(rtengine::procparams::ProcParams* pp, ParamsEdited* pedited = nullptr) override;
    void setDefaults(const rtengine::procparams::ProcParams* defParams, const ParamsEdited* pedited = nullptr) override;
    void setListener(ToolPanelListener* tpl) override;

    // Locallab Retinex tool min/man management function
    void minmaxChanged(const std::vector<locallabRetiMinMax> &minmax, int selspot) override;
    
    // new functions for global - normal use
//    void mainChanged(int spottype, int selspot, bool iscolor, bool issh, bool isvib, bool isexpos, bool issoft, bool isblur, bool istom, bool isret, bool issharp, bool iscont, bool iscbdl, bool islog, bool ismas, bool isci)override;
    void scopeChangedcol(int scope, int selspot, bool enab)override;
    void scopeChangedsh(int scope, int selspot, bool enab)override;
    void scopeChangedvib(int scope, int selspot, bool enab)override;
    void scopeChangedset(int scope, int selspot, bool enab)override;
    
    void maiChanged(const std::vector<locallabsetLC> &setlc, int selspot) override;
    
    //Locallab denoise 
    // Locallab Retinex tool min/man management function
    void denChanged(const std::vector<locallabDenoiseLC> &denlc, int selspot) override;
    void madChanged(const std::vector<locallabDenoiseMAD> &madlc, int selspot) override;
    void den2Changed(const std::vector<locallabDenoiseLC2> &denlc2, int selspot) override;
   
    // Locallab CIE tool primaries function
    void cieChanged(const std::vector<locallabcieLC> &cielc, int selspot) override;

    // Locallab SH GHS tool Black point & White point GHS function && Michaelis White and Black point
    void ghsbwChanged(const std::vector<locallabshGHSbw> &shghsbw, int selspot) override;//GHS
    void ghsbw2Changed(const std::vector<locallabshGHSbw2> &shghsbw2, int selspot) override;//GHS
    void michbwChanged(const std::vector<locallabshMICHbw> &shmichbw, int selspot) override;//Michaelis

    // Locallab Log Encoding and Cam16 autocompute function
    void ciebefChanged(const std::vector<locallabcieBEF> &ciebef, int selspot) override;

    // Locallab Sharp
    void sharbefChanged(const std::vector<locallabsharBEF> &sharbef, int selspot) override;
    void sharaftChanged(const std::vector<locallabsharAFT> &sharaft, int selspot) override;


    void sigChanged(const std::vector<locallabcieSIG> &ciesig, int selspot) override;


    // Locallab tools mask background management function
//    void refChanged(const std::vector<locallabRef> &ref, int selspot) override;
    void refChanged2(float *huerefp, float *chromarefp, float *lumarefp, float *fabrefp, int selspot)override;

    // Mask visibility management functions
    struct llMaskVisibility {
        bool previewDeltaE;
        bool showMaskOverlay;
        int colorMask;
        int colorMaskinv;
        int expMask;
        int expMaskinv;
        int SHMask;
        int SHMaskinv;
        int vibMask;
        int softMask;
        int blMask;
        int tmMask;
        int retiMask;
        int sharMask;
        int lcMask;
        int cbMask;
        int logMask;
        int maskMask;
        int cieMask;
    };

    void resetMaskVisibility();
    llMaskVisibility getMaskVisibility() const;
    void setHoverMaskOverlay(bool hover);
    bool isPointerOverMaskList() const;
    void resetSidebarHover();
    int getSpotCount();

    // Other widgets event functions
    //void resetshowPressed();

    // EditProvider management function
    void setEditProvider(EditDataProvider* provider) override;
    void subscribe();
    void unsubscribe();

    // FoldableToolPanel event function
    void enabledChanged() override;

    // Curve management function
    void autoOpenCurve() override;

    // Locallab tools expanders management functions
    void foldAllButOne(LocallabTool* except);
    void openAllTools();

    // Locallab tools advice tooltips management function
    void updateShowtooltipVisibility(bool showtooltip);

private:
    // Locallab tools management functions
    void addTool(Gtk::Box* where, LocallabTool* tool);

    // Locallab GUI management function
    void setParamEditable(bool cond);

    // ControlSpotListener function
    void resetToolMaskView() override;
    void spotNameChanged(const Glib::ustring &newName) override;
    void spotHovered(bool hovered, bool forceRedraw = false, int spotIndex = -1) override;

    // LocallabToolListener function
    void resetOtherMaskView(LocallabTool* current) override;
    void toolRemoved(LocallabTool* current) override;
};

#endif
