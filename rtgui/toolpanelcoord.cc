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
#include <iomanip>
#include <iostream>

#include "rtengine/editpacing.h"
#include "rtengine/edittrace.h"
#include "motion.h"
#include "rtengine/previewquality.h"
#include "rtengine/profilerefresh.h"
#include "delayed.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>

#include "rtengine/rt_math.h"
#include "rtengine/curves.h"
#include "rtengine/diagonalcurvetypes.h"

#include "autoedit.h"
#include <atkmm/object.h>
#include <gtkmm/comboboxtext.h>
#include "imagearea.h"
#include "maskdisplay.h"
#include "rtengine/imagedata.h"
#include "multilangmgr.h"
#include "smartmaskbar.h"
#ifdef RT_AI_MASKING
#include "rtengine/aimaskcache.h"
#include "rtengine/maskpaint.h"
#include "rtengine/samselector.h"
#include "rtengine/aisegmentation.h"
#endif
#include "rawloadactivity.h"
#include "toolpanelcoord.h"
#include "../rtengine/opentrace.h"
#include "editorvisibility.h"

#include "aimaskthumb.h"
#include "metadatapanel.h"
#include "options.h"
#include "eventmapper.h"
#include "rtimage.h"
#include "thumbnail.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "rtengine/imagesource.h"
#include "rtengine/profilestore.h"
#include "rtengine/dfmanager.h"
#include "rtengine/ffmanager.h"
#include "rtengine/improcfun.h"
#include "rtengine/perspectivecorrection.h"
#include "rtengine/procevents.h"
#include "rtengine/refreshmap.h"

using namespace rtengine::procparams;

using Tool = ToolPanelCoordinator::Tool;
using ToolTree = ToolPanelCoordinator::ToolTree;

namespace
{

constexpr unsigned int kQuickPreviewHighDetailDelayMs = 650;

bool toolPanelEditLogEnabled()
{
    static const bool enabled = std::getenv("STEEP_FILESEL_LOG") != nullptr;
    return enabled;
}

void toolPanelEditLog(const char* fmt, ...)
{
    if (!toolPanelEditLogEnabled()) {
        return;
    }

    static std::mutex logMutex;
    std::lock_guard<std::mutex> lock(logMutex);

    static FILE* f = nullptr;
    if (!f) {
        f = rtengine::openSelectionTrace();
    }
    if (!f) {
        return;
    }

    std::fprintf(f, "[edit] ");
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fflush(f);
}

long long toolPanelDurationMs(const std::chrono::steady_clock::time_point& start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start)
        .count();
}

int sidebarPageWidth()
{
    // Match the usable width of the fixed editor sidebar: the outer panel is
    // clamped in editorpanel.cc and this page leaves room for the scrollbar.
    constexpr int minPanelWidth = 300;
    constexpr int maxPanelWidth = 340;
    constexpr int scrollbarGutter = 18;

    const int panelWidth =
        std::min(std::max(App::get().options().toolPanelWidth, minPanelWidth), maxPanelWidth);

    return std::max(282, panelWidth - scrollbarGutter);
}

class SidebarPageBox final : public Gtk::Box
{
public:
    SidebarPageBox() :
        Gtk::Box(Gtk::ORIENTATION_VERTICAL)
    {
        set_size_request(sidebarPageWidth(), -1);
        set_hexpand(false);
        set_halign(Gtk::ALIGN_START);
    }

    void get_preferred_width_vfunc(int& minimum_width, int& natural_width) const override
    {
        Gtk::Box::get_preferred_width_vfunc(minimum_width, natural_width);
        const int width = sidebarPageWidth();
        minimum_width = std::min(minimum_width, width);
        natural_width = width;
    }
};

void configureSidebarPage(Gtk::Widget* widget)
{
    if (!widget) {
        return;
    }

    widget->set_size_request(sidebarPageWidth(), -1);
    widget->set_hexpand(false);
    widget->set_halign(Gtk::ALIGN_START);
}

}

const std::vector<ToolTree> EXPOSURE_PANEL_TOOLS = {
    {
        .id = Tool::TONE_CURVE,
        .children = {},
    },
    {
        .id = Tool::SHADOWS_HIGHLIGHTS,
        .children = {},
    },
    {
        .id = Tool::TONE_EQUALIZER,
        .children = {},
    },
    {
        .id = Tool::EPD,
        .children = {},
    },
    {
        .id = Tool::FATTAL,
        .children = {},
    },
    {
        .id = Tool::TEXTURE,
        .children = {},
    },
    {
        .id = Tool::CLARITY,
        .children = {},
    },
    {
        .id = Tool::GRAIN,
        .children = {},
    },
    {
        .id = Tool::LIGHT_EFFECTS,
        .children = {},
    },
    {
        .id = Tool::PC_VIGNETTE,
        .children = {},
    },
    {
        .id = Tool::GRADIENT,
        .children = {},
    },
    {
        .id = Tool::L_CURVE,
        .children = {},
    },
};

const std::vector<ToolTree> DETAILS_PANEL_TOOLS = {
    {
        .id = Tool::SPOT,
        .children = {},
    },
    {
        .id = Tool::SHARPENING_TOOL,
        .children = {},
    },
    {
        .id = Tool::LOCAL_CONTRAST,
        .children = {},
    },
    {
        .id = Tool::SHARPEN_EDGE,
        .children = {},
    },
    {
        .id = Tool::SHARPEN_MICRO,
        .children = {},
    },
    {
        .id = Tool::IMPULSE_DENOISE,
        .children = {},
    },
    {
        .id = Tool::DIR_PYR_DENOISE,
        .children = {},
    },
    {
        .id = Tool::AI_DENOISE,
        .children = {},
    },
    {
        .id = Tool::DEFRINGE_TOOL,
        .children = {},
    },
    {
        .id = Tool::DIR_PYR_EQUALIZER,
        .children = {},
    },
    {
        .id = Tool::DEHAZE,
        .children = {},
    },
};

const std::vector<ToolTree> COLOR_PANEL_TOOLS = {
    {
        .id = Tool::WHITE_BALANCE,
        .children = {},
    },
    {
        .id = Tool::COMPRESSGAMUT_TOOL,
    },
    {
        .id = Tool::VIBRANCE,
        .children = {},
    },
    {
        .id = Tool::CH_MIXER,
        .children = {},
    },
    {
        .id = Tool::BLACK_WHITE,
        .children = {},
    },
    {
        .id = Tool::HSV_EQUALIZER,
        .children = {},
    },
    {
        .id = Tool::POINT_COLOR,
        .children = {},
    },
    {
        .id = Tool::FILM_PRESETS,
        .children = {},
    },
    {
        .id = Tool::DOUBLE_EXPOSURE,
        .children = {},
    },
    {
        .id = Tool::FILM_SIMULATION,
        .children = {},
    },
    {
        .id = Tool::FILM_NEGATIVE,
        .children = {},
    },
    {
        .id = Tool::SOFT_LIGHT,
        .children = {},
    },
    {
        .id = Tool::RGB_CURVES,
        .children = {},
    },
    {
        .id = Tool::COLOR_TONING,
        .children = {},
    },
    {
        .id = Tool::COLOR_GRADING,
        .children = {},
    },
    {
        .id = Tool::ICM,
        .children = {},
    },
};

const std::vector<ToolTree> ADVANCED_PANEL_TOOLS = {
    {
        .id = Tool::RETINEX_TOOL,
        .children = {},
    },
    {
        .id = Tool::COLOR_APPEARANCE,
        .children = {},
    },
    {
        .id = Tool::WAVELET,
        .children = {},
    },
};

const std::vector<ToolTree> LOCALLAB_PANEL_TOOLS = {
    {
        .id = Tool::LOCALLAB,
        .children = {},
    },
};

const std::vector<ToolTree> TRANSFORM_PANEL_TOOLS = {
    {
        .id = Tool::CROP_TOOL,
        .children = {},
    },
    {
        .id = Tool::RESIZE_TOOL,
        .children = {
            {
                .id = Tool::PR_SHARPENING,
                .children = {},
            },
            {
                .id = Tool::FRAMING,
                .children = {},
            },
        },
    },
    {
        .id = Tool::LENS_GEOM,
        .children = {
            {
                .id = Tool::ROTATE,
                .children = {},
            },
            {
                .id = Tool::PERSPECTIVE,
                .children = {},
            },
            {
                .id = Tool::LENS_PROF,
                .children = {},
            },
            {
                .id = Tool::DISTORTION,
                .children = {},
            },
            {
                .id = Tool::CA_CORRECTION,
                .children = {},
            },
            {
                .id = Tool::VIGNETTING,
                .children = {},
            },
        },
    },
};

const std::vector<ToolTree> RAW_PANEL_TOOLS = {
    {
        .id = Tool::LENS_BLUR,
        .children = {},
    },
    {
        .id = Tool::PD_SHARPENING,
        .children = {},
    },

    {
        .id = Tool::SENSOR_BAYER,
        .children = {
            {
                {
                    .id = Tool::BAYER_PROCESS,
                    .children = {},
                },
                {
                    .id = Tool::BAYER_RAW_EXPOSURE,
                    .children = {},
                },
                {
                    .id = Tool::BAYER_PREPROCESS,
                    .children = {},
                },
                {
                    .id = Tool::RAW_CA_CORRECTION,
                    .children = {},
                },
            },
        },
    },
    {
        .id = Tool::SENSOR_XTRANS,
        .children = {
            {
                {
                    .id = Tool::XTRANS_PROCESS,
                    .children = {},
                },
                {
                    .id = Tool::XTRANS_RAW_EXPOSURE,
                    .children = {},
                },
            },
        },
    },
    {
        .id = Tool::RAW_EXPOSURE,
        .children = {},
    },
    {
        .id = Tool::PREPROCESS_WB,
        .children = {},
    },
    {
        .id = Tool::PREPROCESS,
        .children = {},
    },
    {
        .id = Tool::DARKFRAME_TOOL,
        .children = {},
    },
    {
        .id = Tool::FLATFIELD_TOOL,
        .children = {},
    },
};

const ToolPanelCoordinator::ToolLayout PANEL_TOOLS = {
    {
        ToolPanelCoordinator::Panel::EXPOSURE,
        EXPOSURE_PANEL_TOOLS
    },
    {
        ToolPanelCoordinator::Panel::DETAILS,
        DETAILS_PANEL_TOOLS
    },
    {
        ToolPanelCoordinator::Panel::COLOR,
        COLOR_PANEL_TOOLS
    },
    {
        ToolPanelCoordinator::Panel::ADVANCED,
        ADVANCED_PANEL_TOOLS
    },
    {
        ToolPanelCoordinator::Panel::LOCALLAB,
        LOCALLAB_PANEL_TOOLS
    },
    {
        ToolPanelCoordinator::Panel::TRANSFORM_PANEL,
        TRANSFORM_PANEL_TOOLS
    },
    {
        ToolPanelCoordinator::Panel::RAW,
        RAW_PANEL_TOOLS
    },
};

std::unordered_map<std::string, Tool> ToolPanelCoordinator::toolNamesReverseMap;

namespace
{

// One tool built ahead of the coordinator that will own it.
template <typename T>
struct PreparedTool {
    static T* widget;

    static void build()
    {
        if (!widget) {
            widget = Gtk::manage(new T());
        }
    }
};

template <typename T>
T* PreparedTool<T>::widget = nullptr;

template <typename T>
T* takeTool()
{
    PreparedTool<T>::build();
    T* const tool = PreparedTool<T>::widget;
    PreparedTool<T>::widget = nullptr;
    return tool;
}

}

bool ToolPanelCoordinator::prepareNextTool()
{
    static void (* const steps[])() = {
        &PreparedTool<ToneCurve>::build,
        &PreparedTool<ShadowsHighlights>::build,
        &PreparedTool<AIDenoise>::build,
        &PreparedTool<Defringe>::build,
        &PreparedTool<Spot>::build,
        &PreparedTool<DirPyrDenoise>::build,
        &PreparedTool<Sharpening>::build,
        &PreparedTool<LCurve>::build,
        &PreparedTool<RGBCurves>::build,
        &PreparedTool<ColorGrading>::build,
        &PreparedTool<LensGeometry>::build,
        &PreparedTool<LensProfilePanel>::build,
        &PreparedTool<Distortion>::build,
        &PreparedTool<Rotate>::build,
        &PreparedTool<Vibrance>::build,
        &PreparedTool<WhiteBalance>::build,
        &PreparedTool<Vignetting>::build,
        &PreparedTool<Gradient>::build,
        &PreparedTool<Locallab>::build,
        &PreparedTool<PCVignette>::build,
        &PreparedTool<PerspCorrection>::build,
        &PreparedTool<CACorrection>::build,
        &PreparedTool<BlackWhite>::build,
        &PreparedTool<Resize>::build,
        &PreparedTool<PrSharpening>::build,
        &PreparedTool<Framing>::build,
        &PreparedTool<Crop>::build,
        &PreparedTool<ICMPanel>::build,
        &PreparedTool<MetaDataPanel>::build,
        &PreparedTool<HSVEqualizer>::build,
        &PreparedTool<PointColor>::build,
        &PreparedTool<Texture>::build,
        &PreparedTool<Clarity>::build,
        &PreparedTool<Grain>::build,
        &PreparedTool<LightEffects>::build,
        &PreparedTool<LensBlur>::build,
        &PreparedTool<FilmPresets>::build,
        &PreparedTool<SoftLight>::build,
        &PreparedTool<Dehaze>::build,
        &PreparedTool<DoubleExposure>::build,
        &PreparedTool<SensorBayer>::build,
        &PreparedTool<SensorXTrans>::build,
        &PreparedTool<BayerProcess>::build,
        &PreparedTool<XTransProcess>::build,
        &PreparedTool<BayerPreProcess>::build,
        &PreparedTool<PreProcess>::build,
        &PreparedTool<DarkFrame>::build,
        &PreparedTool<FlatField>::build,
        &PreparedTool<RAWCACorr>::build,
        &PreparedTool<RAWExposure>::build,
        &PreparedTool<PreprocessWB>::build,
        &PreparedTool<BayerRAWExposure>::build,
        &PreparedTool<XTransRAWExposure>::build,
        &PreparedTool<FilmNegative>::build,
        &PreparedTool<PdSharpening>::build,
    };
    static std::size_t next = 0;

    if (next < sizeof(steps) / sizeof(steps[0])) {
        steps[next++]();
    }

    return next < sizeof(steps) / sizeof(steps[0]);
}

ToolPanelCoordinator::ToolPanelCoordinator (bool batch) : ipc (nullptr), favoritePanelSW(nullptr), hasChanged (false), batch(batch), editDataProvider (nullptr), imageArea_(nullptr), photoLoadedOnce(false), ornamentSurface(new RTSurface("ornament1.svg")), prevMode(EditorMode::EDIT)
{
    quickAutoEditPool_.reset(new Glib::ThreadPool(1, true));
    quickAutoEditGeneration_ = std::make_shared<std::atomic<unsigned>>(0);
    colorPickerRow_ = nullptr;

    whitebalance = nullptr;
    vignetting = nullptr;
    gradient = nullptr;
    locallab = nullptr;
    retinex = nullptr;
    pcvignette = nullptr;
    lensgeom = nullptr;
    lensProf = nullptr;
    rotate = nullptr;
    distortion = nullptr;
    perspective = nullptr;
    cacorrection = nullptr;
    colorappearance = nullptr;
    vibrance = nullptr;
    chmixer = nullptr;
    blackwhite = nullptr;
    resize = nullptr;
    framing = nullptr;
    prsharpening = nullptr;
    icm = nullptr;
    crop = nullptr;
    toneCurve = nullptr;
    shadowshighlights = nullptr;
    toneEqualizer = nullptr;
    localContrast = nullptr;
    texture = nullptr;
    clarity = nullptr;
    grain = nullptr;
    lighteffects = nullptr;
    lensblur = nullptr;
    spot = nullptr;
    defringe = nullptr;
    compressgamut = nullptr;
    impulsedenoise = nullptr;
    aidenoise = nullptr;
    dirpyrdenoise = nullptr;
    epd = nullptr;
    sharpening = nullptr;
    sharpenEdge = nullptr;
    sharpenMicro = nullptr;
    lcurve = nullptr;
    rgbcurves = nullptr;
    colortoning = nullptr;
    colorgrading = nullptr;
    wavelet = nullptr;
    dirpyrequalizer = nullptr;
    hsvequalizer = nullptr;
    pointcolor = nullptr;
    softlight = nullptr;
    dehaze = nullptr;
    doubleExposure = nullptr;
    filmSimulation = nullptr;
    filmPresets = nullptr;
    sensorbayer = nullptr;
    sensorxtrans = nullptr;
    bayerprocess = nullptr;
    xtransprocess = nullptr;
    bayerpreprocess = nullptr;
    preprocess = nullptr;
    darkframe = nullptr;
    flatfield = nullptr;
    rawcacorrection = nullptr;
    rawexposure = nullptr;
    preprocessWB = nullptr;
    bayerrawexposure = nullptr;
    xtransrawexposure = nullptr;
    fattal = nullptr;
    metadata = nullptr;
    filmNegative = nullptr;
    pdSharpening = nullptr;
    toolBar = nullptr;
    toolPanelNotebook = nullptr;
    modeButtonBar = nullptr;
    modeStack = nullptr;

    // Legacy panel pointers (no longer used as separate panels)
    favoritePanel   = nullptr;
    exposurePanel   = nullptr;
    detailsPanel    = nullptr;
    colorPanel      = nullptr;
    rawPanel        = nullptr;
    advancedPanel   = nullptr;

    // Active panels
    transformPanel  = Gtk::manage (new ToolVBox ());
    locallabPanel   = Gtk::manage(new ToolVBox());

    coarse              = Gtk::manage (new CoarsePanel ());
    if (batch) {
        toolPanels.push_back(coarse);

        toolBar = new ToolBar();
        toolBar->setToolBarListener(this);
        toolBar->hideCropTools();

        toolPanelNotebook = new Gtk::Notebook();
        toolPanelNotebook->set_name("ToolPanelNotebook");

        favoritePanelSW.reset(nullptr);
        exposurePanelSW    = nullptr;
        detailsPanelSW     = nullptr;
        colorPanelSW       = nullptr;
        rawPanelSW         = nullptr;
        advancedPanelSW    = nullptr;

        editPanelSW        = Gtk::manage(new MyScrolledWindow());
        transformPanelSW   = nullptr;
        locallabPanelSW    = nullptr;
        locallabPanelContainer_ = nullptr;
        editPanelSW->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        editPanelSW->set_propagate_natural_height(true);

        auto* batchPanel = Gtk::manage(new SidebarPageBox());
        batchPanel->set_margin_start(8);
        batchPanel->set_margin_end(8);
        batchPanel->set_margin_top(8);
        batchPanel->set_margin_bottom(8);
        editPanelSW->add(*batchPanel);

        modeButtonBar = Gtk::manage(new ModeButtonBar());
        modeButtonBar->setModeVisible(EditorMode::PRESETS, false);
        modeButtonBar->setModeVisible(EditorMode::CROPPING, false);
        modeButtonBar->setModeVisible(EditorMode::MASK, false);

        modeStack = Gtk::manage(new Gtk::Stack());
        modeStack->set_hhomogeneous(false);
        modeStack->set_vhomogeneous(false);
        modeStack->add(*editPanelSW, "edit");
        modeStack->show_all();
        modeStack->set_visible_child("edit");

        modeconn = modeButtonBar->signal_mode_changed().connect(
            sigc::mem_fun(*this, &ToolPanelCoordinator::modeChanged));
        modeButtonBar->setActiveMode(EditorMode::EDIT);

        for (auto* toolPanel : toolPanels) {
            toolPanel->setListener(this);
        }
        return;
    }
    toneCurve           = takeTool<ToneCurve>();
    shadowshighlights   = takeTool<ShadowsHighlights>();
    aidenoise           = takeTool<AIDenoise>();
    defringe            = takeTool<Defringe>();
    spot                = takeTool<Spot>();
    dirpyrdenoise       = takeTool<DirPyrDenoise>();
    sharpening          = takeTool<Sharpening>();
    lcurve              = takeTool<LCurve>();
    rgbcurves           = takeTool<RGBCurves>();
    colorgrading        = takeTool<ColorGrading>();
    lensgeom            = takeTool<LensGeometry>();
    lensProf            = takeTool<LensProfilePanel>();
    distortion          = takeTool<Distortion>();
    rotate              = takeTool<Rotate>();
    vibrance            = takeTool<Vibrance>();
    whitebalance        = takeTool<WhiteBalance>();
    vignetting          = takeTool<Vignetting>();
    gradient            = takeTool<Gradient>();
    locallab            = takeTool<Locallab>();
    pcvignette          = takeTool<PCVignette>();
    perspective         = takeTool<PerspCorrection>();
    cacorrection        = takeTool<CACorrection>();
    blackwhite          = takeTool<BlackWhite>();
    resize              = takeTool<Resize>();
    prsharpening        = takeTool<PrSharpening>();
    framing             = takeTool<Framing>();
    crop                = takeTool<Crop>();
    icm                 = takeTool<ICMPanel>();
    metadata            = takeTool<MetaDataPanel>();
    hsvequalizer        = takeTool<HSVEqualizer>();
    pointcolor          = takeTool<PointColor>();
    texture             = takeTool<Texture>();
    clarity             = takeTool<Clarity>();
    grain               = takeTool<Grain>();
    lighteffects        = takeTool<LightEffects>();
    lensblur            = takeTool<LensBlur>();
    filmPresets         = takeTool<FilmPresets>();
    softlight           = takeTool<SoftLight>();
    dehaze              = takeTool<Dehaze>();
    doubleExposure      = takeTool<DoubleExposure>();
    sensorbayer         = takeTool<SensorBayer>();
    sensorxtrans        = takeTool<SensorXTrans>();
    bayerprocess        = takeTool<BayerProcess>();
    xtransprocess       = takeTool<XTransProcess>();
    bayerpreprocess     = takeTool<BayerPreProcess>();
    preprocess          = takeTool<PreProcess>();
    darkframe           = takeTool<DarkFrame>();
    flatfield           = takeTool<FlatField>();
    rawcacorrection     = takeTool<RAWCACorr>();
    rawexposure         = takeTool<RAWExposure>();
    preprocessWB        = takeTool<PreprocessWB>();
    bayerrawexposure    = takeTool<BayerRAWExposure>();
    xtransrawexposure   = takeTool<XTransRAWExposure>();
    filmNegative        = takeTool<FilmNegative>();
    pdSharpening        = takeTool<PdSharpening>();
    setUpAdvancedTools();

    // So Demosaic, Line noise filter, Green Equilibration, Ca-Correction (garder le nom de section identique!) and Black-Level will be moved in a "Bayer sensor" tool,
    // and a separate Demosaic and Black Level tool will be created in an "X-Trans sensor" tool

    // X-Trans demozaic methods: "3-pass (best), 1-pass (medium), fast"
    // Mettre  jour les profils fournis pour inclure les nouvelles section Raw, notamment pour "Default High ISO"
    // Valeurs par dfaut:
    //     Best -> low ISO
    //     Medium -> High ISO

    for (const auto &panel_tool_layout : getDefaultToolLayout()) {
        const auto &panel_tools = panel_tool_layout.second;
        std::vector<const ToolTree *> unprocessed_tools(panel_tools.size());

        // Start with the root tools for every panel.
        std::transform(
            panel_tools.begin(),
            panel_tools.end(),
            unprocessed_tools.begin(),
            [](const ToolTree &tool_tree) { return &tool_tree; });

        // Process each tool.
        while (!unprocessed_tools.empty()) {
            // Pop from stack of unprocessed.
            const ToolTree *cur_tool = unprocessed_tools.back();
            unprocessed_tools.pop_back();
            // Add tool to list of expanders and tool panels.
            FoldableToolPanel *const tool_panel = getFoldableToolPanel(*cur_tool);
            if (!tool_panel) {
                if (AdvancedTool* const unbuilt = findAdvancedTool(cur_tool->id)) {
                    unbuilt->slot = expList.size();
                    expList.push_back(nullptr);
                    toolToDefaultToolTreeMap[cur_tool->id] = cur_tool;
                }
                continue;
            }
            expList.push_back(tool_panel->getExpander());
            toolPanels.push_back(tool_panel);
            expanderToToolPanelMap[tool_panel->getExpander()] = tool_panel;
            toolToDefaultToolTreeMap[cur_tool->id] = cur_tool;
            // Show all now, since they won't be attached to a parent.
            tool_panel->getExpander()->show_all();
            // Add children to unprocessed.
            for (const auto &child_tool : cur_tool->children) {
                unprocessed_tools.push_back(&child_tool);
            }
        }
    }

    toolPanels.push_back (coarse);
    toolPanels.push_back(metadata);

    // Create the hidden notebook (kept for legacy compatibility)
    toolPanelNotebook = new Gtk::Notebook();
    toolPanelNotebook->set_name("ToolPanelNotebook");

    // Legacy scrolled window pointers set to nullptr (no longer used)
    favoritePanelSW.reset(nullptr);
    exposurePanelSW    = nullptr;
    detailsPanelSW     = nullptr;
    colorPanelSW       = nullptr;
    rawPanelSW         = nullptr;
    advancedPanelSW    = nullptr;

    // Mode-based scrolled windows
    // propagate_natural_height so sidebar shrinks vertically when tools are collapsed
    editPanelSW        = Gtk::manage (new MyScrolledWindow ());
    transformPanelSW   = Gtk::manage (new MyScrolledWindow ());
    locallabPanelSW    = Gtk::manage (new MyScrolledWindow ());
    editPanelSW->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    transformPanelSW->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    locallabPanelSW->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    editPanelSW->set_propagate_natural_height(true);
    transformPanelSW->set_propagate_natural_height(true);
    locallabPanelSW->set_propagate_natural_height(true);

    // Create edit panel with ToolGroup sections
    editPanel    = Gtk::manage (new ToolVBox ());

    lightGroup       = Gtk::manage(new ToolGroup(M("TOOLGROUP_LIGHT")));
    colorGroup       = Gtk::manage(new ToolGroup(M("TOOLGROUP_COLOR")));
    detailGroup      = Gtk::manage(new ToolGroup(M("TOOLGROUP_DETAIL")));
    effectsGroup     = Gtk::manage(new ToolGroup(M("TOOLGROUP_EFFECTS")));
    bwGroup          = Gtk::manage(new ToolGroup(M("TOOLGROUP_BW")));
    advancedGroup    = Gtk::manage(new ToolGroup(M("TOOLGROUP_ADVANCED")));
    calibrationGroup = Gtk::manage(new ToolGroup(M("TOOLGROUP_CALIBRATION")));

    // load panel endings (hidden — ornament removed)
    for (int i = 0; i < 6; i++) {
        vbPanelEnd[i] = Gtk::manage (new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        imgPanelEnd[i] = Gtk::manage (new Gtk::Image (ornamentSurface->get()));
        vbPanelEnd[i]->get_style_context()->add_class("PanelEnding");
        vbPanelEnd[i]->pack_start(*imgPanelEnd[i], Gtk::PACK_SHRINK);
        vbPanelEnd[i]->set_no_show_all(true);
        vbPanelEnd[i]->hide();
    }
    const auto& options = App::get().options();
    updateVScrollbars(options.hideTPVScrollbar);

    // Build the Edit panel with grouped tool sections
    editPanel->pack_start(*lightGroup, Gtk::PACK_SHRINK);
    editPanel->pack_start(*bwGroup, Gtk::PACK_SHRINK);
    editPanel->pack_start(*colorGroup, Gtk::PACK_SHRINK);
    editPanel->pack_start(*detailGroup, Gtk::PACK_SHRINK);
    editPanel->pack_start(*effectsGroup, Gtk::PACK_SHRINK);
    editPanel->pack_start(*calibrationGroup, Gtk::PACK_SHRINK);
    editPanel->pack_start(*advancedGroup, Gtk::PACK_SHRINK);
    // Shown by updateAdvancedTools, never by a parent's show_all().
    advancedGroup->set_no_show_all(true);
    advancedGroup->hide();

    // Edit panel scrolled window
    Gtk::Box *editPanelContainer =
        Gtk::manage(new SidebarPageBox());
    configureSidebarPage(editPanel);
    editPanelSW->add(*editPanelContainer);
    editPanelContainer->pack_start(*editPanel, Gtk::PACK_SHRINK);
    editPanelContainer->pack_start(*vbPanelEnd[0], Gtk::PACK_SHRINK);

    // Transform/Crop panel scrolled window
    Gtk::Box *transformPanelContainer =
        Gtk::manage(new SidebarPageBox());
    configureSidebarPage(transformPanel);
    transformPanelSW->add(*transformPanelContainer);
    transformPanelContainer->pack_start(*transformPanel, Gtk::PACK_SHRINK);
    transformPanelContainer->pack_start(*vbPanelEnd[1], Gtk::PACK_SHRINK);

    // Locallab/Mask panel scrolled window
    locallabPanelContainer_ =
        Gtk::manage(new SidebarPageBox());
    configureSidebarPage(locallabPanel);
    locallabPanelSW->add(*locallabPanelContainer_);
    locallabPanelContainer_->pack_start(*locallabPanel, Gtk::PACK_SHRINK);
    locallabPanelContainer_->pack_start(*vbPanelEnd[2], Gtk::PACK_SHRINK);

    // Create ModeButtonBar
    modeButtonBar = Gtk::manage(new ModeButtonBar());

    // Create mode stack — homogeneous=false so sidebar sizes to current mode's content
    modeStack = Gtk::manage(new Gtk::Stack());
    modeStack->set_hhomogeneous(false);
    modeStack->set_vhomogeneous(false);
    // A quick crossfade, not a slide: the slide kept the incoming page's
    // controls travelling (and unclickable) for its whole duration.
    modeStack->set_transition_type(Gtk::STACK_TRANSITION_TYPE_CROSSFADE);
    steep::motion::configureStack(*modeStack, steep::motion::Duration::Micro);

    // Presets page is added by EditorPanel via presetListPanel->getWidget()
    modeStack->add(*editPanelSW, "edit");
    modeStack->add(*transformPanelSW, "crop");
    modeStack->add(*locallabPanelSW, "mask");

    // Create spot + masking groups (needed by populateEditPanel's reset callbacks)
    spotGroup = Gtk::manage(new ToolGroup(M("TOOLGROUP_SPOT_REMOVAL")));
    maskingGroup = Gtk::manage(new ToolGroup(M("TOOLGROUP_MASKING")));

    // Populate Edit panel with tools
    populateEditPanel();

    // Helper: make a flat icon button
    auto mkBtn = [](const char* icon, const char* tip) -> Gtk::Button* {
        Gtk::Button* b = Gtk::manage(new Gtk::Button());
        b->set_image(*Gtk::manage(new RTImage(icon, Gtk::ICON_SIZE_BUTTON)));
        b->set_relief(Gtk::RELIEF_NONE);
        b->set_tooltip_text(M(tip));
        return b;
    };

    // Helper: make a collapsible section with the shared section header at
    // group level (same chrome and type as the Edit pane's group headers).
    // Returns {headerRow, contentBox, header}
    struct CollapsibleSection { Gtk::Box* header; Gtk::Box* content; SectionHeader* toggle; };
    auto mkCollapsible = [](const Glib::ustring& name) -> CollapsibleSection {
        Gtk::Box* headerRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        // Flush with the panel: the toggle's own 4px of padding is what sets
        // where the title starts, and the rows below it are set to match.
        headerRow->set_margin_start(0);
        headerRow->set_margin_end(8);
        headerRow->set_margin_top(4);
        headerRow->set_margin_bottom(0);

        auto* toggle = Gtk::manage(new SectionHeader(name, true));
        toggle->set_name("ToolGroupHeader");
        headerRow->pack_start(*toggle, Gtk::PACK_SHRINK);

        Gtk::Box* content = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        content->set_name("TransformSection");
        content->set_no_show_all(true);

        toggle->setOnToggled([content](bool expand) {
            content->set_no_show_all(false);
            expand ? content->show_all() : content->hide();
            content->set_no_show_all(true);
        });

        return {headerRow, content, toggle};
    };

    // Labeled row at top: Rotate — RotL / RotR / FlipH / FlipV
    {
        Gtk::Box* btnRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        btnRow->set_margin_start(6);
        btnRow->set_margin_end(4);
        btnRow->set_margin_top(2);
        btnRow->set_margin_bottom(2);

        Gtk::Label* rotateLbl = Gtk::manage(new Gtk::Label(M("TP_COARSETRAF_LABEL_ROTATE")));
        rotateLbl->get_style_context()->add_class("tool-section-label");
        rotateLbl->set_margin_end(8);
        btnRow->pack_start(*rotateLbl, Gtk::PACK_SHRINK);

        // Turn and flip as one segmented group at the row's right edge, so
        // the four icons read as a set rather than loose glyphs.
        Gtk::Box* turnGroup = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        makeSegmented(*turnGroup);
        turnGroup->get_style_context()->add_class("rotate-actions");
        turnGroup->set_valign(Gtk::ALIGN_CENTER);

        Gtk::Button* rotL = mkBtn("rotate-left-90", "TP_COARSETRAF_TOOLTIP_ROTLEFT");
        Gtk::Button* rotR = mkBtn("rotate-right-90", "TP_COARSETRAF_TOOLTIP_ROTRIGHT");
        Gtk::Button* flipH = mkBtn("flip-horizontal", "TP_COARSETRAF_TOOLTIP_HFLIP");
        Gtk::Button* flipV = mkBtn("flip-vertical", "TP_COARSETRAF_TOOLTIP_VFLIP");

        rotL->signal_pressed().connect([this]() { coarse->rotateLeft(); });
        rotR->signal_pressed().connect([this]() { coarse->rotateRight(); });
        flipH->signal_pressed().connect([this]() { coarse->toggleHFlip(); });
        flipV->signal_pressed().connect([this]() { coarse->toggleVFlip(); });

        for (Gtk::Button* b : {rotL, rotR, flipH, flipV}) {
            b->set_relief(Gtk::RELIEF_NORMAL);
            turnGroup->pack_start(*b, Gtk::PACK_SHRINK);
        }

        btnRow->pack_end(*turnGroup, Gtk::PACK_SHRINK);

        transformPanel->pack_start(*btnRow, Gtk::PACK_SHRINK, 0);
    }

    // --- Level section (labeled, above Crop) ---
    {
        Gtk::Box* levelHeader = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
        levelHeader->set_margin_start(6);
        levelHeader->set_margin_end(8);
        levelHeader->set_margin_top(6);
        levelHeader->set_margin_bottom(2);

        Gtk::Label* levelLbl = Gtk::manage(new Gtk::Label(M("TP_ROTATE_LABEL_LEVEL")));
        levelLbl->get_style_context()->add_class("tool-section-label");
        levelHeader->pack_start(*levelLbl, Gtk::PACK_SHRINK);
        levelHeader->pack_end(*rotate->getActionsWidget(), Gtk::PACK_SHRINK);
        levelHeader->pack_end(*rotate->getStatusWidget(), Gtk::PACK_EXPAND_WIDGET);
        transformPanel->pack_start(*levelHeader, Gtk::PACK_SHRINK, 0);

        rotate->setParent(transformPanel);
        rotate->setLevel(1);
        // rotate already has setFlatMode(true) in its constructor
        transformPanel->pack_start(*rotate->getExpander(), false, false);
    }

    // --- Crop section (collapsible) ---
    {
        auto sec = mkCollapsible(M("TP_CROP_LABEL"));
        cropSectionContent_ = sec.content;
        cropSectionHeader_ = sec.toggle;

        // Crop-select and reset buttons in the header row (after label).
        // No straighten button here: the Level section directly above owns
        // that control (rotate.cc's selectStraight), and a second copy of
        // it one row down was pure duplication.
        sec.header->pack_start(*crop->getSelectCropButton(), Gtk::PACK_SHRINK);
        sec.header->pack_start(*crop->getResetCropButton(), Gtk::PACK_SHRINK);

        // Reset button for the crop section
        cropResetBtn_ = makeResetButton();
        cropResetBtn_->set_no_show_all(true);
        cropResetBtn_->set_name("ToolGroupReset");
        cropResetBtn_->signal_clicked().connect([this]() {
            rtengine::procparams::ProcParams dp;
            crop->disableListener();
            crop->read(&dp);
            crop->enableListener();
            rotate->disableListener();
            rotate->read(&dp);
            rotate->enableListener();
            suppressResetUpdate_ = true;
            panelChanged(rtengine::EvProfileChanged, M("GENERAL_CHANGED"));
            suppressResetUpdate_ = false;
            cropResetBtn_->set_visible(false);
        });
        sec.header->pack_end(*cropResetBtn_, Gtk::PACK_SHRINK, 0);

        // Pack crop's expander into the collapsible content
        crop->setParent(sec.content);
        crop->setLevel(1);
        crop->setFlatMode(true);

        // Aspect ratio + lock go INSIDE the collapsible content, so they
        // hide with the section by default instead of staying pinned under
        // the header while the rest of Crop is collapsed.
        Gtk::Widget* ratioRow = crop->getRatioRow();
        ratioRow->set_margin_start(10);
        ratioRow->set_margin_end(4);
        sec.content->pack_start(*ratioRow, Gtk::PACK_SHRINK);

        sec.content->pack_start(*crop->getExpander(), false, false);

        transformPanel->pack_start(*sec.header, Gtk::PACK_SHRINK);
        transformPanel->pack_start(*sec.content, Gtk::PACK_SHRINK);
    }

    // --- Perspective section (collapsible) ---
    {
        auto sec = mkCollapsible(M("TP_PERSPECTIVE_LABEL"));
        perspSectionContent_ = sec.content;
        perspSectionHeader_ = sec.toggle;

        Gtk::Button* perspSel = mkBtn("perspective-vertical-bottom", "TOOLBAR_TOOLTIP_PERSPECTIVE");
        perspSel->signal_pressed().connect([this]() {
            if (toolBar->getTool() == TMPerspective) {
                toolBar->setTool(TMHand);
                toolDeselected(TMPerspective);
            } else {
                toolBar->setTool(TMPerspective);
                toolSelected(TMPerspective);
            }
        });
        sec.header->pack_start(*perspSel, Gtk::PACK_SHRINK);

        Gtk::Button* perspGridSel = mkBtn("perspective-grid", "TP_PERSPECTIVE_GRID_TOOLTIP");
        perspGridSel->signal_pressed().connect([this]() {
            if (toolBar->getTool() == TMPerspectiveGrid) {
                toolBar->setTool(TMHand);
                toolDeselected(TMPerspectiveGrid);
            } else {
                toolBar->setTool(TMPerspectiveGrid);
                toolSelected(TMPerspectiveGrid);
            }
        });
        sec.header->pack_start(*perspGridSel, Gtk::PACK_SHRINK);

        // Reset button for the perspective section
        perspResetBtn_ = makeResetButton();
        perspResetBtn_->set_no_show_all(true);
        perspResetBtn_->set_name("ToolGroupReset");
        perspResetBtn_->signal_clicked().connect([this]() {
            rtengine::procparams::ProcParams dp;
            perspective->disableListener();
            perspective->read(&dp);
            perspective->enableListener();
            suppressResetUpdate_ = true;
            panelChanged(rtengine::EvProfileChanged, M("GENERAL_CHANGED"));
            suppressResetUpdate_ = false;
            perspResetBtn_->set_visible(false);
        });
        sec.header->pack_end(*perspResetBtn_, Gtk::PACK_SHRINK, 0);

        perspective->setParent(sec.content);
        perspective->setLevel(1);
        perspective->setFlatMode(true);
        perspective->exposeAutoButtons();
        perspective->hideAdvancedSection();
        sec.content->pack_start(*perspective->getExpander(), false, false);

        transformPanel->pack_start(*sec.header, Gtk::PACK_SHRINK);
        transformPanel->pack_start(*sec.content, Gtk::PACK_SHRINK);
    }

    // --- Advanced section (collapsible) ---
    {
        auto sec = mkCollapsible(M("TP_TRANSFORM_ADVANCED"));
        advSectionContent_ = sec.content;
        advSectionHeader_ = sec.toggle;

        lensgeom->setFlatMode(true);
        lensgeom->hideMethodCombo();
        lensgeom->setParent(sec.content);
        lensgeom->setLevel(1);
        sec.content->pack_start(*lensgeom->getExpander(), false, false);

        // Siblings of the lens tool, not children of it. Nested at level 2
        // they were stepped in by 10px against everything else in the panel
        // and drawn on their own background; and being flat, they showed no
        // name -- so the section offered two unexplained "Amount" sliders,
        // one of them the distortion, one of them the vignette. Their own
        // headers say which is which.
        distortion->setFlatMode(false);
        distortion->setParent(sec.content);
        distortion->setLevel(1);
        sec.content->pack_start(*distortion->getExpander(), false, false);

        vignetting->setFlatMode(false);
        vignetting->setParent(sec.content);
        vignetting->setLevel(1);
        sec.content->pack_start(*vignetting->getExpander(), false, false);

        transformPanel->pack_start(*sec.header, Gtk::PACK_SHRINK);
        transformPanel->pack_start(*sec.content, Gtk::PACK_SHRINK);
    }

    // Populate Selective panel (spot removal + locallab)
    // spotGroup and maskingGroup already created before populateEditPanel()
    // Spot Removal lives on the mask page, above the Masking group.
    locallabPanel->pack_start(*spotGroup, Gtk::PACK_SHRINK);
    addPanel(spotGroup->getContentBox(), spot, 1);
    spot->setFlatMode(true);

    if (locallab) {
        locallabPanel->pack_start(*maskingGroup, Gtk::PACK_SHRINK);
        maskingGroup->addHeaderWidget(*locallab->getAddMaskButton());
        activeMaskLabel_ = Gtk::manage(new Gtk::Label());
        activeMaskLabel_->set_ellipsize(Pango::ELLIPSIZE_END);
        activeMaskLabel_->set_max_width_chars(13);
        maskingGroup->addHeaderWidget(*activeMaskLabel_);
        activeMaskLabel_->set_no_show_all(true);
        activeMaskLabel_->hide();
        addPanel(maskingGroup->getContentBox(), locallab, 1);
        locallab->setFlatMode(true);
        locallab->hideSettingsHeader();
        locallab->hideToolGroups();

#ifdef RT_AI_MASKING
        // Smart Masks chip strip: one-click AI masks, usable while the
        // Masking group is still collapsed.
        if (rtengine::getAISegmentationEngine().isInitialized()) {
            smartMaskBar = Gtk::manage(new SmartMaskBar());
            maskingGroup->getPersistentBox()->pack_start(*smartMaskBar, Gtk::PACK_SHRINK);
            smartMaskBar->signalClassRequested().connect([this](int classIndex) {
                if (locallab) {
                    locallab->createAIMaskSpot(classIndex);
                }
            });
            smartMaskBar->signalShapeRequested().connect([this](int shape) {
                if (locallab) {
                    locallab->createShapeMaskSpot(shape);
                }
            });
            // The bar has no tolerance of its own -- it creates the spot -- so
            // its tiles are drawn at the threshold a new mask is built at.
            smartMaskBar->setThumbProvider([this](int classIndex) -> aimaskthumb::Tile {
                return editedImageMaskThumb(classIndex, 0.3f, 36, 26);
            });
            locallab->setThumbProvider([this](int classIndex, float threshold) -> aimaskthumb::Tile {
                return editedImageMaskThumb(classIndex, threshold, 32, 22);
            });
            smartMaskBar->signalPickRequested().connect([this]() {
                if (toolBar) {
                    toolBar->setTool(TMAIMaskPick);
                }
            });
        }
#endif
    } else {
        modeButtonBar->setModeVisible(EditorMode::MASK, false);
    }

    // Show all after populating panels
    modeStack->show_all();

    // Collapse groups AFTER show_all (show_all overrides hide)
    advancedGroup->setExpanded(false);
    calibrationGroup->setExpanded(false);
    effectsGroup->setExpanded(false);

    // Edit pane opens with Exposure & Tone ready to use.
    resetEditGroupsToDefault();

    // Mask pane: Spot Removal open; Masking closed until the first mask.
    spotGroup->setExpanded(true);
    maskingGroup->setExpanded(false);


    // Hide mask/selective button in batch mode
    if (batch || !locallab) {
        modeButtonBar->setModeVisible(EditorMode::MASK, false);
    }

    // Connect mode change signal
    modeconn = modeButtonBar->signal_mode_changed().connect(
        sigc::mem_fun(*this, &ToolPanelCoordinator::modeChanged));

    // Set Edit as the default visible panel (must be after show_all and signal connection)
    modeStack->set_visible_child("edit");
    modeButtonBar->setActiveMode(EditorMode::EDIT);

    for (auto toolPanel : toolPanels) {
        toolPanel->setListener(this);
    }

    whitebalance->setWBProvider(this);
    whitebalance->setSpotWBListener(this);
    pointcolor->setPointColorPickListener(this);
    darkframe->setDFProvider(this);
    flatfield->setFFProvider(this);
    lensgeom->setLensGeomListener(this);
    rotate->setLensGeomListener(this);
    perspective->setLensGeomListener(this);
    perspective->setPerspCorrectionPanelListener(this);
    distortion->setLensGeomListener(this);
    crop->setCropPanelListener(this);
    icm->setICMPanelListener(this);
    filmNegative->setFilmNegProvider(this);

    toolBar = new ToolBar();
    toolBar->setToolBarListener(this);
    toolBar->hideCropTools();

    // Pack spot WB and color picker into WB's picker row
    if (whitebalance->getPickerRow() && toolBar->getWbTool()) {
        whitebalance->getPickerRow()->pack_start(*toolBar->getWbTool(), Gtk::PACK_SHRINK);
    }
    if (whitebalance->getPickerRow() && toolBar->getColPickerTool()) {
        whitebalance->getPickerRow()->pack_start(*toolBar->getColPickerTool(), Gtk::PACK_SHRINK);
    }
}

const ToolPanelCoordinator::ToolLayout &ToolPanelCoordinator::getDefaultToolLayout()
{
    return PANEL_TOOLS;
}

Tool ToolPanelCoordinator::getToolFromName(const std::string &name)
{
    if (toolNamesReverseMap.empty()) {
        // Create the name to tool mapping.

        const auto panels = ToolPanelCoordinator::getDefaultToolLayout();
        std::vector<const ToolPanelCoordinator::ToolTree *> unprocessed_tool_trees;

        // Get the root tools from each panel.
        for (const auto &panel_tools : panels) {
            for (const auto &tool : panel_tools.second) {
                unprocessed_tool_trees.push_back(&tool);
            }
        }

        // Process all the tools, including their children.
        while (unprocessed_tool_trees.size() > 0) {
            const ToolPanelCoordinator::ToolTree *tool_tree =
                unprocessed_tool_trees.back();
            unprocessed_tool_trees.pop_back();
            toolNamesReverseMap[getToolName(tool_tree->id)] = tool_tree->id;
            for (const auto &child_tree : tool_tree->children) {
                unprocessed_tool_trees.push_back(&child_tree);
            }
        }
    }

    return toolNamesReverseMap.at(name);
}

std::string ToolPanelCoordinator::getToolName(Tool tool)
{
    switch (tool) {
        case Tool::TONE_CURVE:
            return ToneCurve::TOOL_NAME;
        case Tool::SHADOWS_HIGHLIGHTS:
            return ShadowsHighlights::TOOL_NAME;
        case Tool::TONE_EQUALIZER:
            return ToneEqualizer::TOOL_NAME;
        case Tool::IMPULSE_DENOISE:
            return ImpulseDenoise::TOOL_NAME;
        case Tool::AI_DENOISE:
            return AIDenoise::TOOL_NAME;
        case Tool::DEFRINGE_TOOL:
            return Defringe::TOOL_NAME;
        case Tool::COMPRESSGAMUT_TOOL:
            return Compressgamut::TOOL_NAME;
        case Tool::SPOT:
            return Spot::TOOL_NAME;
        case Tool::DIR_PYR_DENOISE:
            return DirPyrDenoise::TOOL_NAME;
        case Tool::EPD:
            return EdgePreservingDecompositionUI::TOOL_NAME;
        case Tool::SHARPENING_TOOL:
            return Sharpening::TOOL_NAME;
        case Tool::LOCAL_CONTRAST:
            return LocalContrast::TOOL_NAME;
        case Tool::SHARPEN_EDGE:
            return SharpenEdge::TOOL_NAME;
        case Tool::SHARPEN_MICRO:
            return SharpenMicro::TOOL_NAME;
        case Tool::L_CURVE:
            return LCurve::TOOL_NAME;
        case Tool::RGB_CURVES:
            return RGBCurves::TOOL_NAME;
        case Tool::COLOR_TONING:
            return ColorToning::TOOL_NAME;
        case Tool::COLOR_GRADING:
            return ColorGrading::TOOL_NAME;
        case Tool::LENS_GEOM:
            return LensGeometry::TOOL_NAME;
        case Tool::LENS_PROF:
            return LensProfilePanel::TOOL_NAME;
        case Tool::DISTORTION:
            return Distortion::TOOL_NAME;
        case Tool::ROTATE:
            return Rotate::TOOL_NAME;
        case Tool::VIBRANCE:
            return Vibrance::TOOL_NAME;
        case Tool::COLOR_APPEARANCE:
            return ColorAppearance::TOOL_NAME;
        case Tool::WHITE_BALANCE:
            return WhiteBalance::TOOL_NAME;
        case Tool::VIGNETTING:
            return Vignetting::TOOL_NAME;
        case Tool::RETINEX_TOOL:
            return Retinex::TOOL_NAME;
        case Tool::GRADIENT:
            return Gradient::TOOL_NAME;
        case Tool::LOCALLAB:
            return Locallab::TOOL_NAME;
        case Tool::PC_VIGNETTE:
            return PCVignette::TOOL_NAME;
        case Tool::PERSPECTIVE:
            return PerspCorrection::TOOL_NAME;
        case Tool::CA_CORRECTION:
            return CACorrection::TOOL_NAME;
        case Tool::CH_MIXER:
            return ChMixer::TOOL_NAME;
        case Tool::BLACK_WHITE:
            return BlackWhite::TOOL_NAME;
        case Tool::RESIZE_TOOL:
            return Resize::TOOL_NAME;
        case Tool::PR_SHARPENING:
            return PrSharpening::TOOL_NAME;
        case Tool::FRAMING:
            return Framing::TOOL_NAME;
        case Tool::CROP_TOOL:
            return Crop::TOOL_NAME;
        case Tool::ICM:
            return ICMPanel::TOOL_NAME;
        case Tool::WAVELET:
            return Wavelet::TOOL_NAME;
        case Tool::DIR_PYR_EQUALIZER:
            return DirPyrEqualizer::TOOL_NAME;
        case Tool::HSV_EQUALIZER:
            return HSVEqualizer::TOOL_NAME;
        case Tool::POINT_COLOR:
            return PointColor::TOOL_NAME;
        case Tool::TEXTURE:
            return Texture::TOOL_NAME;
        case Tool::CLARITY:
            return Clarity::TOOL_NAME;
        case Tool::GRAIN:
            return Grain::TOOL_NAME;
        case Tool::LIGHT_EFFECTS:
            return LightEffects::TOOL_NAME;
        case Tool::LENS_BLUR:
            return LensBlur::TOOL_NAME;
        case Tool::FILM_PRESETS:
            return FilmPresets::TOOL_NAME;
        case Tool::FILM_SIMULATION:
            return FilmSimulation::TOOL_NAME;
        case Tool::SOFT_LIGHT:
            return SoftLight::TOOL_NAME;
        case Tool::DEHAZE:
            return Dehaze::TOOL_NAME;
        case Tool::DOUBLE_EXPOSURE:
            return DoubleExposure::TOOL_NAME;
        case Tool::SENSOR_BAYER:
            return SensorBayer::TOOL_NAME;
        case Tool::SENSOR_XTRANS:
            return SensorXTrans::TOOL_NAME;
        case Tool::BAYER_PROCESS:
            return BayerProcess::TOOL_NAME;
        case Tool::XTRANS_PROCESS:
            return XTransProcess::TOOL_NAME;
        case Tool::BAYER_PREPROCESS:
            return BayerPreProcess::TOOL_NAME;
        case Tool::PREPROCESS:
            return PreProcess::TOOL_NAME;
        case Tool::DARKFRAME_TOOL:
            return DarkFrame::TOOL_NAME;
        case Tool::FLATFIELD_TOOL:
            return FlatField::TOOL_NAME;
        case Tool::RAW_CA_CORRECTION:
            return RAWCACorr::TOOL_NAME;
        case Tool::RAW_EXPOSURE:
            return RAWExposure::TOOL_NAME;
        case Tool::PREPROCESS_WB:
            return PreprocessWB::TOOL_NAME;
        case Tool::BAYER_RAW_EXPOSURE:
            return BayerRAWExposure::TOOL_NAME;
        case Tool::XTRANS_RAW_EXPOSURE:
            return XTransRAWExposure::TOOL_NAME;
        case Tool::FATTAL:
            return FattalToneMapping::TOOL_NAME;
        case Tool::FILM_NEGATIVE:
            return FilmNegative::TOOL_NAME;
        case Tool::PD_SHARPENING:
            return PdSharpening::TOOL_NAME;
    };
    assert(false);
    return "";
};

bool ToolPanelCoordinator::isFavoritable(Tool tool)
{
    switch (tool) {
        case Tool::PR_SHARPENING:
            return false;
        default:
            return true;
    }
}

// A tile of the edited picture with one AI class lit up in it, sized to the
// picture's own proportions so a portrait frame reads as one. Empty until the
// picture has been segmented, which is the caller's cue to show nothing.
aimaskthumb::Tile ToolPanelCoordinator::editedImageMaskThumb(int classIndex,
        float threshold, int maxW, int maxH)
{
    aimaskthumb::Tile tile;
#ifdef RT_AI_MASKING

    if (!ipc || !ipc->getInitialImage()) {
        return tile;
    }

    // Presence is decided on the full mask, not on the tile: a class covering
    // a handful of pixels is still in the picture, and would disappear from a
    // thumbnail long before it disappeared from the photograph.
    const float coverage = rtengine::AIMaskCache::getInstance().getClassCoverage(
                               ipc->getInitialImage()->getFileName().raw(), classIndex, threshold);

    if (coverage < 0.f) {
        return tile;
    }

    tile.measured = true;
    tile.present = coverage > 0.f;

    int imW = 0;
    int imH = 0;
    ipc->getInitialImage()->getImageSource()->getFullSize(imW, imH);

    if (imW > 0 && imH > 0) {
        tile.image = aimaskthumb::fromEditedImage(classIndex, threshold, imW, imH, maxW, maxH);
    }

#endif
    return tile;
}

void ToolPanelCoordinator::notebookPageChanged(Gtk::Widget* page, guint page_num)
{
    // Legacy function - no longer used (mode switching handled by modeChanged)
}

namespace
{
bool isLinearToneCurve(const std::vector<double>& curve)
{
    return curve.size() <= 1 || curve[0] == double(DCT_Linear);
}

// The second curve applied to the result of the first, as one curve.
std::vector<double> composeToneCurves(const std::vector<double>& first, const std::vector<double>& second)
{
    if (isLinearToneCurve(second)) {
        return first;
    }

    if (isLinearToneCurve(first)) {
        return second;
    }

    const rtengine::DiagonalCurve c1(first);
    const rtengine::DiagonalCurve c2(second);
    constexpr int steps = 32;
    std::vector<double> out{double(DCT_CatumullRom)};

    for (int i = 0; i <= steps; ++i) {
        const double x = double(i) / steps;
        const double y = c2.getVal(std::max(0.0, std::min(1.0, c1.getVal(x))));
        out.push_back(x);
        out.push_back(std::max(0.0, std::min(1.0, y)));
    }

    return out;
}
}

bool ToolPanelCoordinator::isBWBridgeEvent(int id) const
{
    using namespace rtengine;
    return id == EvBWChmixEnabled || id == EvBWmethod
           || id == EvBWred || id == EvBWoran || id == EvBWyell || id == EvBWgreen
           || id == EvBWcyan || id == EvBWblue || id == EvBWpur || id == EvBWmag
           || id == EvBWredgam || id == EvBWgreengam || id == EvBWbluegam
           || id == EvBWNeutrals || id == EvBWTone || id == EvBWStrength
           || id == EvBWfilter || id == EvBWsetting || id == EvNeutralBW;
}

bool ToolPanelCoordinator::bridgeGlobalToSpot(ProcParams* params, const rtengine::ProcEvent& event)
{
    if (params->locallab.spots.empty()) return false;

    // Never bridge for internal mask visibility events — these aren't user edits.
    using namespace rtengine;
    const int id = event;
    if (id == EvlocallabshowmaskMethod) return false;

    // A gradient spot still needs locallab switched on to render at all.
    bool hasGradient = false;

    for (const auto& everySpot : params->locallab.spots) {
        if (everySpot.shape == "GRAD") {
            hasGradient = true;
            break;
        }
    }

    // Black & white is decided for the whole photo, so it has to reach every
    // spot, and it has to do so whether or not the mask tab happens to be
    // open. A spot left with blwh false does not merely miss the effect: see
    // iplocallab.cc, where the spot writes the ORIGINAL a/b back inside its
    // region. That restores the pre-conversion colour there and undoes the
    // global conversion locally. With an AI mask over vegetation that region
    // is exactly the foliage, so "apply B&W" left the greens behind.
    bool bwBridged = false;

    // Keep every spot's black & white flag in step with the photo's, on any
    // event rather than only when the B&W tool itself is touched. A spot that
    // disagrees does not merely miss the conversion: it writes the ORIGINAL
    // a/b back inside its own region, so the picture goes colour again exactly
    // where the spot is. A spot created after B&W was switched on started out
    // disagreeing, and since gradients now cover the frame, growing one grew
    // the hole -- the conversion appeared to fall off as the mask got bigger.
    // Nothing to sync here. spot.blwh means "desaturate inside this mask", and
    // the engine already does `lp.blwh = lp.blwh || blackwhite.enabled`, so a
    // photo converted as a whole reaches every spot without help -- which is
    // what stops a spot restoring colour inside its own region. Forcing the
    // flag from the GUI as well only overwrote what a mask had been told to
    // do, which is why black & white on a mask did nothing.

    if (!maskModeActive_) {
        return bwBridged;
    }

    if (hasGradient && !params->locallab.enabled) {
        params->locallab.enabled = true;
    }

    // Bridge into the spot the user has selected.
    const int idx = params->locallab.selspot;
    if (idx < 0 || idx >= (int)params->locallab.spots.size()) return false;

    auto& spot = params->locallab.spots.at(idx);

    // NOTE: a gradient spot used to swallow the photo's whole grade. The
    // moment any spot had GRAD shape, every bridgeable global -- exposure,
    // black, highlight compression, brightness, contrast, saturation,
    // vibrance, sharpening, shadows/highlights -- was copied into that spot
    // and zeroed globally, so the grade that had applied to the whole picture
    // suddenly applied only through the gradient. Adding a gradient MASK
    // therefore ramped the exposure across the frame on its own, with nothing
    // touched. Gradient spots now bridge like every other mask: only the
    // control the user actually moved, only while the mask pane is open, with
    // the globals put back afterwards from the mask-mode snapshot.

    // Mask mode: event-specific bridging
    bool bridged = bwBridged;

    // Black & white belongs to the selected mask here: the widget carries that
    // spot's value, and the photo's own conversion is put back with the rest
    // of the globals afterwards. Setting it desaturates inside the mask.
    if (isBWBridgeEvent(id)) {
        const BlackWhiteParams& bw = params->blackwhite;
        spot.blwh = bw.enabled;

        // The mask converts with the same hue mixer, look, lens filter, tone
        // shaping, print tone and amount as the photo-wide tool.
        spot.bwMixer = {bw.mixerRed, bw.mixerOrange, bw.mixerYellow, bw.mixerGreen,
                        bw.mixerCyan, bw.mixerBlue, bw.mixerPurple, bw.mixerMagenta};
        spot.bwTone = {bw.neutrals, bw.gammaRed, bw.gammaGreen, bw.gammaBlue, bw.tone, bw.strength};
        spot.bwFilter = bw.filter;
        spot.bwSetting = bw.setting;

        // The panel's row model is what Locallab::write reads back, so a value
        // pushed only into procparams survives exactly until the next write --
        // which is why dragging a handle, or leaving the pane, dropped it.
        locallab->setSelectedSpotBW(spot.blwh);

        if (spot.blwh) {
            // Desaturation runs inside the colour block, so the engine only
            // reaches it when that block is enabled.
            spot.expcolor = true;
            spot.visicolor = true;
        }

        bridged = true;
    }

    if (id == EvExpComp || id == EvBlack || id == EvHLCompr || id == EvHLComprThreshold || id == EvSHCompr) {
        spot.expcomp = params->toneCurve.expcomp;
        spot.black = params->toneCurve.black;
        spot.hlcompr = params->toneCurve.hlcompr;
        spot.hlcomprthresh = params->toneCurve.hlcomprthresh;
        spot.shcompr = params->toneCurve.shcompr;
        if (spot.expcomp != 0.0 || spot.black != 0 ||
            spot.hlcompr != 0 || spot.hlcomprthresh != 0 || spot.shcompr != 50) {
            spot.expexpose = true;
            spot.visiexpose = true;
        }
        bridged = true;
    }

    // The tone curve and the L* curve have per-spot counterparts the engine
    // already turns into LUTs, so they can follow the mask like the sliders do.
    // A spot has one tone curve and one curve mode, so the two curves are
    // folded into one (second applied to the result of the first) and the
    // mode is the first curve's, or the second's when only that one is drawn.
    // The spot ignores its curves until its curve switch is set to "std" --
    // it defaults to "none", which is why a curve drawn on a mask did nothing.
    if (id == EvToneCurve1 || id == EvToneCurve2 || id == EvToneCurveMode1 || id == EvToneCurveMode2) {
        const ToneCurveParams& tc = params->toneCurve;
        const bool first = !isLinearToneCurve(tc.curve);
        spot.rgbcurve = composeToneCurves(tc.curve, tc.curve2);

        switch (first ? tc.curveMode : tc.curveMode2) {
            case ToneCurveMode::WEIGHTEDSTD:
                spot.toneMethod = "two";
                break;

            case ToneCurveMode::LUMINANCE:
                spot.toneMethod = "thr";
                break;

            case ToneCurveMode::FILMLIKE:
            case ToneCurveMode::PERCEPTUAL:
                spot.toneMethod = "fou";
                break;

            default:
                spot.toneMethod = "one";
                break;
        }

        // Drawn against display values, like the Exposure tool's own curve.
        spot.rgbcurveGamma = true;

        if (!isLinearToneCurve(spot.rgbcurve)) {
            spot.qualitycurveMethod = "std";
            spot.expcolor = true;
            spot.visicolor = true;
        }

        bridged = true;
    }

    if (id == EvLLCurve) {
        spot.llcurve = params->labCurve.lcurve;

        if (!isLinearToneCurve(spot.llcurve)) {
            spot.qualitycurveMethod = "std";
            spot.expcolor = true;
            spot.visicolor = true;
        }

        bridged = true;
    }

    if (id == EvBrightness || id == EvContrast || id == EvSaturation) {
        spot.lightness = params->toneCurve.brightness;
        spot.contrast = params->toneCurve.contrast;
        spot.chroma = params->toneCurve.saturation;
        if (spot.lightness != 0 || spot.contrast != 0 || spot.chroma != 0) {
            spot.expcolor = true;
            spot.visicolor = true;
        }
        bridged = true;
    }

    // The L* tab keeps its own brightness and contrast, in labCurve rather
    // than toneCurve. They land on the same two spot fields, so whichever
    // pair the user reaches for is the one the mask shows.
    if (id == EvLBrightness || id == EvLContrast) {
        spot.lightness = params->labCurve.brightness;
        spot.contrast = params->labCurve.contrast;

        if (spot.lightness != 0 || spot.contrast != 0) {
            spot.expcolor = true;
            spot.visicolor = true;
        }

        bridged = true;
    }

    if (id == EvVibrancePastels || id == EvVibranceSaturated || id == EvVibranceEnabled
            || id == EvVibranceProtectSkins || id == EvVibranceAvoidColorShift
            || id == EvVibrancePastSatTog || id == EvVibrancePastSatThreshold) {
        spot.saturated = params->vibrance.enabled ? params->vibrance.saturated : 0;
        spot.pastels = params->vibrance.enabled ? params->vibrance.pastels : 0;
        spot.psthreshold = params->vibrance.psthreshold;
        spot.protectskins = params->vibrance.protectskins;
        spot.avoidcolorshift = params->vibrance.avoidcolorshift;
        spot.pastsattog = params->vibrance.pastsattog;
        if (spot.pastels != 0 || spot.saturated != 0) {
            spot.expvibrance = true;
            spot.visivibrance = true;
        }
        bridged = true;
    }

    // Every sharpening control, not just amount and radius (and none of them
    // reached this bridge before -- see the gate in panelChanged), so the
    // whole tool looked dead on the Mask pane.
    if (id == EvShrAmount || id == EvShrRadius || id == EvShrEnabled || id == EvShrThresh
            || id == EvShrMethod || id == EvShrDRadius || id == EvShrDAmount
            || id == EvShrDDamping || id == EvShrDIterations) {
        spot.sharamount = params->sharpening.enabled ? params->sharpening.amount : 0;
        spot.sharradius = params->sharpening.radius;
        spot.sharcontrast = static_cast<int>(params->sharpening.contrast);
        if (spot.sharamount != 0) {
            spot.expsharp = true;
            spot.visisharp = true;
        }
        bridged = true;
    }

    if (id == EvSHHighlights || id == EvSHShadows || id == EvSHEnabled || id == EvSHRadius
            || id == EvSHHLTonalW || id == EvSHSHTonalW) {
        spot.highlights = params->sh.enabled ? params->sh.highlights : 0;
        spot.shadows = params->sh.enabled ? params->sh.shadows : 0;
        spot.sh_radius = params->sh.radius;
        spot.h_tonalwidth = params->sh.htonalwidth;
        spot.s_tonalwidth = params->sh.stonalwidth;
        if (spot.highlights != 0 || spot.shadows != 0) {
            spot.expshadhigh = true;
            spot.visishadhigh = true;
        }
        bridged = true;
    }

    if (id == EvProfileChanged && !pendingMaskGroupReset_.empty()) {
        const rtengine::procparams::LocallabParams::LocallabSpot def;
        for (ToolPanel* panel : pendingMaskGroupReset_) {
            if (panel == toneCurve) {
                spot.expcomp = def.expcomp;
                spot.black = def.black;
                spot.hlcompr = def.hlcompr;
                spot.hlcomprthresh = def.hlcomprthresh;
                spot.shcompr = def.shcompr;
                spot.lightness = def.lightness;
                spot.contrast = def.contrast;
                spot.chroma = def.chroma;
                spot.rgbcurve = def.rgbcurve;
            } else if (panel == shadowshighlights) {
                spot.highlights = def.highlights;
                spot.shadows = def.shadows;
                spot.h_tonalwidth = def.h_tonalwidth;
                spot.s_tonalwidth = def.s_tonalwidth;
                spot.sh_radius = def.sh_radius;
            } else if (panel == vibrance) {
                spot.saturated = def.saturated;
                spot.pastels = def.pastels;
                spot.psthreshold = def.psthreshold;
                spot.protectskins = def.protectskins;
                spot.avoidcolorshift = def.avoidcolorshift;
                spot.pastsattog = def.pastsattog;
            } else if (panel == sharpening) {
                spot.sharamount = def.sharamount;
                spot.sharradius = def.sharradius;
                spot.sharcontrast = def.sharcontrast;
            } else if (panel == blackwhite) {
                spot.blwh = def.blwh;
                spot.bwMixer = def.bwMixer;
                spot.bwTone = def.bwTone;
                spot.bwFilter = def.bwFilter;
                spot.bwSetting = def.bwSetting;
                locallab->setSelectedSpotBW(spot.blwh);
            } else if (panel == whitebalance) {
                spot.warm = def.warm;
            } else if (panel == colorgrading) {
                spot.labgridALow = def.labgridALow;
                spot.labgridBLow = def.labgridBLow;
                spot.labgridAHigh = def.labgridAHigh;
                spot.labgridBHigh = def.labgridBHigh;
            } else if (panel == lcurve) {
                spot.llcurve = def.llcurve;
            } else if (panel == texture || panel == clarity) {
                spot.lcamount = def.lcamount;
                spot.lcradius = def.lcradius;
            } else if (panel == grain) {
                spot.strengr = def.strengr;
                spot.isogr = def.isogr;
                spot.scalegr = def.scalegr;
                spot.colorgr = def.colorgr;
            } else if (panel == dehaze) {
                spot.dehaz = def.dehaz;
                spot.depth = def.depth;
                spot.dehazeSaturation = def.dehazeSaturation;
            }
        }
        pendingMaskGroupReset_.clear();
        bridged = true;
    }

    if (bridgeColourToSpot(params, id, spot)) {
        bridged = true;
    }

    if (bridgeDetailToSpot(params, id, spot)) {
        bridged = true;
    }

    if (maskModeActive_) {
        params->toneCurve = savedToneCurve_;
        params->vibrance = savedVibrance_;
        params->sharpening = savedSharpening_;
        params->sh = savedSH_;
        params->blackwhite = savedBlackWhite_;
        params->labCurve = savedLabCurve_;
        restoreColourMaskGlobals(*params);
    }

    if (bridged) {
        // An edit made here lands on the whole mask, not only on the colours
        // near its centre (older masks carry the scope they were saved with
        // until they are edited again).
        spot.scopeOpen = true;
    }

    return bridged;
}

namespace
{
// Calibrated headlessly (steep-cli, mid-grey ramp, 2026-11-23): a spot's warm
// moves the picture like the global temperature at ~1.4 units per mired
// (warmer = positive both ways); the colour-correction grid moves Lab a/b by
// one unit per ~365 grid units; global tint shifts a = -71 ln(green),
// b = +51 ln(green); a Colour Grading wheel at saturation 1 shifts ~19.7 Lab
// units toward its hue angle (0 = +a, 90 = +b).
constexpr double kWarmPerMired = 1.4;
constexpr double kGridPerLab = 365.0;
constexpr double kTintA = -71.0;
constexpr double kTintB = 51.0;
constexpr double kGradeLabPerSat = 19.7;

struct GridAB {
    double a = 0.0;
    double b = 0.0;
};

GridAB gradeWheel(double hueDeg, double sat)
{
    const double r = sat * kGradeLabPerSat * kGridPerLab;
    const double h = hueDeg * rtengine::RT_PI / 180.0;
    return {r * std::cos(h), r * std::sin(h)};
}

double clampGrid(double v)
{
    const double m = rtengine::procparams::LocallabParams::LABGRIDL_CORR_MAX;
    return std::max(-m, std::min(m, v));
}
}

bool ToolPanelCoordinator::bridgeColourToSpot(ProcParams* params, int id,
                                              rtengine::procparams::LocallabParams::LocallabSpot& spot) const
{
    using namespace rtengine;
    const bool wbEvent = id == EvWBTemp || id == EvWBGreen || id == EvWBMethod || id == EvPreviewStripColor;
    const bool gradeEvent = id == EvColorGradingShadows || id == EvColorGradingMidtones
                            || id == EvColorGradingHighlights || id == EvColorGradingGlobal
                            || id == EvColorGradingStrength
                            || id == EvColorGradingEnabled;
    if (!wbEvent && !gradeEvent) {
        return false;
    }

    // Temperature -> the spot's warm/cool, a chromatic adaptation the
    // vibrance block applies inside the mask. Measured from the photo's own
    // white balance, so the slider reads as "this much warmer here".
    if (wbEvent) {
        const double t0 = std::max(1500, savedWB_.temperature);
        const double t1 = std::max(1500, params->wb.temperature);
        const double deltaMired = 1.0e6 / t1 - 1.0e6 / t0;
        spot.warm = static_cast<int>(std::lround(std::max(-100.0, std::min(100.0, -kWarmPerMired * deltaMired))));
        if (spot.warm != 0) {
            spot.expvibrance = true;
            spot.visivibrance = true;
        }
    }

    // The colour strip also sets saturation and vibrance; on the Mask pane
    // those go to the spot like the sliders they stand for.
    if (id == EvPreviewStripColor) {
        spot.chroma = params->toneCurve.saturation;
        spot.pastels = params->vibrance.pastels;
        spot.saturated = params->vibrance.saturated;
        if (spot.chroma != 0) {
            spot.expcolor = true;
            spot.visicolor = true;
        }
        if (spot.pastels != 0 || spot.saturated != 0) {
            spot.expvibrance = true;
            spot.visivibrance = true;
        }
    }

    // Tint and Colour Grading share the colour-correction grid: shadows on
    // its low point, highlights on its high point, tint and the global and
    // midtone wheels on both.
    const double g0 = savedWB_.green > 0.0 ? savedWB_.green : 1.0;
    const double g1 = params->wb.green > 0.0 ? params->wb.green : 1.0;
    const double tintLog = std::log(g1 / g0);
    const GridAB both{kTintA * tintLog * kGridPerLab, kTintB * tintLog * kGridPerLab};
    GridAB low = both;
    GridAB high = both;

    const ColorGradingParams& cg = params->colorGrading;
    if (cg.enabled) {
        const GridAB g = gradeWheel(cg.globalHue, cg.globalSat);
        const GridAB m = gradeWheel(cg.midtonesHue, cg.midtonesSat);
        const GridAB sh = gradeWheel(cg.shadowsHue, cg.shadowsSat);
        const GridAB hi = gradeWheel(cg.highlightsHue, cg.highlightsSat);
        low.a += g.a + 0.5 * m.a + sh.a;
        low.b += g.b + 0.5 * m.b + sh.b;
        high.a += g.a + 0.5 * m.a + hi.a;
        high.b += g.b + 0.5 * m.b + hi.b;
    }

    spot.labgridALow = clampGrid(low.a);
    spot.labgridBLow = clampGrid(low.b);
    spot.labgridAHigh = clampGrid(high.a);
    spot.labgridBHigh = clampGrid(high.b);
    if (spot.labgridALow != 0.0 || spot.labgridBLow != 0.0
            || spot.labgridAHigh != 0.0 || spot.labgridBHigh != 0.0) {
        spot.expcolor = true;
        spot.visicolor = true;
    }
    return true;
}

void ToolPanelCoordinator::saveColourMaskGlobals(const ProcParams& params)
{
    savedWB_ = params.wb;
    savedColorGrading_ = params.colorGrading;
    savedHSV_ = params.hsvequalizer;
    savedPointColor_ = params.pointcolor;
    savedRGBCurves_ = params.rgbCurves;
    savedTexture_ = params.texture;
    savedClarity_ = params.clarity;
    savedGrain_ = params.grain;
    savedDehaze_ = params.dehaze;
    savedDenoise_ = params.dirpyrDenoise;
}

void ToolPanelCoordinator::restoreColourMaskGlobals(ProcParams& params) const
{
    params.wb = savedWB_;
    params.colorGrading = savedColorGrading_;
    params.hsvequalizer = savedHSV_;
    params.pointcolor = savedPointColor_;
    params.rgbCurves = savedRGBCurves_;
    params.texture = savedTexture_;
    params.clarity = savedClarity_;
    params.grain = savedGrain_;
    params.dehaze = savedDehaze_;
    params.dirpyrDenoise = savedDenoise_;
}

bool ToolPanelCoordinator::isDetailBridgeEvent(int id) const
{
    using namespace rtengine;
    return (texture && texture->ownsEvent(id)) || (clarity && clarity->ownsEvent(id))
           || (grain && grain->ownsEvent(id)) || (dehaze && dehaze->ownsEvent(id));
}

bool ToolPanelCoordinator::bridgeDetailToSpot(ProcParams* params, int id,
                                              rtengine::procparams::LocallabParams::LocallabSpot& spot) const
{
    using namespace rtengine;
    bool bridged = false;

    // Texture and Clarity -> the spot's local contrast (the same unsharp-mask
    // local contrast the global tools run, at the tool's own radius). A spot
    // has one such slot, so the two share it: amounts add, the radius is
    // their amount-weighted mean. The spot's amount runs 0..1 only, so the
    // softening half of either slider has no per-mask form and reads as 0.
    if ((texture && texture->ownsEvent(id)) || (clarity && clarity->ownsEvent(id))) {
        const double tA = params->texture.enabled ? std::max(0.0, params->texture.amount) : 0.0;
        const double cA = params->clarity.enabled ? std::max(0.0, params->clarity.amount) : 0.0;
        spot.lcamount = std::min(1.0, (tA + cA) / 100.0);
        if (tA + cA > 0.0) {
            spot.lcradius = static_cast<int>(std::lround(
                (tA * params->texture.radius + cA * params->clarity.radius) / (tA + cA)));
            spot.localcontMethod = "loc";
            spot.lcdarkness = 1.0;
            spot.lclightness = 1.0;
            spot.expcontrast = true;
            spot.visicontrast = true;
        }
        bridged = true;
    }

    // Grain -> the spot's film grain, run by the Grain tool's own engine
    // (colorgr >= 0 selects it over the spot's older grain), so strength, ISO,
    // size and dye colour mean on a mask what they mean on the photo.
    if (grain && grain->ownsEvent(id)) {
        spot.strengr = params->grain.enabled ? params->grain.strength : 0;
        spot.isogr = params->grain.iso;
        spot.scalegr = params->grain.scale;
        spot.colorgr = params->grain.color;
        if (spot.strengr > 0) {
            spot.blMethod = "blur";
            spot.expblur = true;
            spot.visiblur = true;
        }
        bridged = true;
    }

    // Dehaze -> the spot's dehaze, which runs the very same dehaze routine.
    if (dehaze && dehaze->ownsEvent(id)) {
        spot.dehaz = params->dehaze.enabled ? params->dehaze.strength : 0;
        spot.depth = params->dehaze.depth;
        spot.dehazeSaturation = params->dehaze.saturation;
        if (spot.dehaz != 0) {
            spot.expreti = true;
            spot.visireti = true;
        }
        bridged = true;
    }

    return bridged;
}

void ToolPanelCoordinator::setGlobalOnlyToolsSensitive(bool sensitive)
{
    // No per-spot form exists for these, so on the Mask pane they could only
    // ever recolour the whole photo. Greyed out there, with the reason.
    const Glib::ustring why = sensitive ? Glib::ustring() : M("MASK_GLOBAL_ONLY_TOOL_TOOLTIP");
    for (ToolPanel* panel : std::initializer_list<ToolPanel*>{
             hsvequalizer, pointcolor, rgbcurves, dirpyrdenoise, aidenoise, preprocess,
             lighteffects, pcvignette, lensblur, filmPresets, doubleExposure}) {
        auto* foldable = dynamic_cast<FoldableToolPanel*>(panel);
        if (foldable && foldable->getExpander()) {
            foldable->getExpander()->set_sensitive(sensitive);
            foldable->getExpander()->set_tooltip_text(why);
        }
    }
    // Calibration has nothing that follows a mask; nor do the Detail and
    // Effects strips (they also drive sharpening and the vignette). Texture,
    // Clarity, Grain and Dehaze stay live: they follow it. Noise reduction
    // does not: the spot denoiser measured inert even at full strength
    // (2026-11-23), so it stays global-only.
    for (Gtk::Widget* w : std::initializer_list<Gtk::Widget*>{calibrationGroup}) {
        if (w) {
            w->set_sensitive(sensitive);
            w->set_tooltip_text(why);
        }
    }
    for (PreviewStrip* strip : {detailStrip_, effectsStrip_}) {
        if (strip) {
            strip->set_sensitive(sensitive);
            strip->set_tooltip_text(why);
        }
    }
    // Inside tools that do follow a mask, the controls that cannot: auto
    // levels, highlight reconstruction and the matched curve work on the raw
    // photo; B&W's method, auto mixer and its own curves have no mask form.
    if (toneCurve) {
        toneCurve->setMaskMode(!sensitive, why);
    }
    if (blackwhite) {
        blackwhite->setMaskMode(!sensitive, why);
    }
}

void ToolPanelCoordinator::updateActiveMaskLabel(const ProcParams* params)
{
    if (!activeMaskLabel_) return;
    const int idx = params && maskModeActive_ ? params->locallab.selspot : -1;
    if (idx < 0 || idx >= static_cast<int>(params->locallab.spots.size())) {
        activeMaskLabel_->hide();
        return;
    }
    const auto& spot = params->locallab.spots[idx];
    const Glib::ustring text = (spot.spotMethod == "exc" ? "− " : "● ") + spot.name;
    if (activeMaskLabel_->get_text() != text) {
        activeMaskLabel_->set_text(text);
        activeMaskLabel_->set_tooltip_text(spot.name);
    }
    activeMaskLabel_->show();
}

void ToolPanelCoordinator::loadSpotIntoGlobalTools()
{
    if (!ipc || !locallab) return;

    ProcParams* params = ipc->beginUpdateParams();
    updateActiveMaskLabel(params);
    if (params->locallab.spots.empty()) {
        ipc->endUpdateParams(0);
        return;
    }

    const int idx = params->locallab.selspot;
    if (idx < 0 || idx >= (int)params->locallab.spots.size()) {
        ipc->endUpdateParams(0);
        return;
    }

    const auto& spot = params->locallab.spots.at(idx);

    // Map spot values to global fields in a temp copy
    // The inspector only reads these tools. Copying the complete photo
    // also used to copy every other spot and every brush point.
    ProcParams tempParams;
    tempParams.toneCurve = params->toneCurve;
    tempParams.vibrance = params->vibrance;
    tempParams.sharpening = params->sharpening;
    tempParams.sh = params->sh;
    tempParams.blackwhite = params->blackwhite;
    tempParams.wb = params->wb;
    tempParams.colorGrading = params->colorGrading;
    tempParams.labCurve = params->labCurve;
    tempParams.texture = params->texture;
    tempParams.clarity = params->clarity;
    tempParams.grain = params->grain;
    tempParams.dehaze = params->dehaze;
    // Remaining fields used by the group reset indicators.
    tempParams.crop = params->crop;
    tempParams.dirpyrDenoise = params->dirpyrDenoise;
    tempParams.doubleExposure = params->doubleExposure;
    tempParams.filmPresets = params->filmPresets;
    tempParams.hsvequalizer = params->hsvequalizer;
    tempParams.lensBlur = params->lensBlur;
    tempParams.lightEffects = params->lightEffects;
    tempParams.pcvignette = params->pcvignette;
    tempParams.perspective = params->perspective;
    tempParams.pointcolor = params->pointcolor;
    tempParams.rgbCurves = params->rgbCurves;
    tempParams.rotate = params->rotate;
    tempParams.softlight = params->softlight;
    tempParams.spot = params->spot;
    tempParams.toneCurve.expcomp = spot.expcomp;
    tempParams.toneCurve.black = spot.black;
    tempParams.toneCurve.hlcompr = spot.hlcompr;
    tempParams.toneCurve.hlcomprthresh = spot.hlcomprthresh;
    tempParams.toneCurve.shcompr = spot.shcompr;
    tempParams.toneCurve.brightness = spot.lightness;
    tempParams.toneCurve.contrast = spot.contrast;
    tempParams.toneCurve.saturation = spot.chroma;

    tempParams.vibrance.pastels = spot.pastels;
    tempParams.vibrance.saturated = spot.saturated;
    tempParams.vibrance.psthreshold = spot.psthreshold;
    tempParams.vibrance.protectskins = spot.protectskins;
    tempParams.vibrance.avoidcolorshift = spot.avoidcolorshift;
    tempParams.vibrance.pastsattog = spot.pastsattog;

    tempParams.sharpening.amount = spot.sharamount;
    tempParams.sharpening.radius = spot.sharradius;
    tempParams.sharpening.contrast = spot.sharcontrast;

    tempParams.sh.highlights = spot.highlights;
    tempParams.sh.shadows = spot.shadows;
    tempParams.sh.htonalwidth = spot.h_tonalwidth;
    tempParams.sh.stonalwidth = spot.s_tonalwidth;

    {
        const bool curvesOn = spot.qualitycurveMethod != "none";
        tempParams.toneCurve.curve = curvesOn ? spot.rgbcurve : std::vector<double>{double(DCT_Linear)};
        tempParams.toneCurve.curve2 = {double(DCT_Linear)};
        tempParams.toneCurve.curveMode = spot.toneMethod == "two" ? ToneCurveMode::WEIGHTEDSTD
                                         : spot.toneMethod == "thr" ? ToneCurveMode::LUMINANCE
                                         : spot.toneMethod == "fou" ? ToneCurveMode::FILMLIKE
                                         : ToneCurveMode::STD;
        tempParams.toneCurve.curveMode2 = ToneCurveMode::STD;
        tempParams.labCurve.lcurve = curvesOn ? spot.llcurve : std::vector<double>{double(DCT_Linear)};
        tempParams.labCurve.brightness = spot.lightness;
        tempParams.labCurve.contrast = spot.contrast;
    }

    tempParams.blackwhite.enabled = spot.blwh;
    tempParams.blackwhite.method = "Perceptual";
    if (spot.bwMixer.size() >= 8 && spot.bwTone.size() >= 6) {
        BlackWhiteParams& bw = tempParams.blackwhite;
        bw.mixerRed = spot.bwMixer[0];
        bw.mixerOrange = spot.bwMixer[1];
        bw.mixerYellow = spot.bwMixer[2];
        bw.mixerGreen = spot.bwMixer[3];
        bw.mixerCyan = spot.bwMixer[4];
        bw.mixerBlue = spot.bwMixer[5];
        bw.mixerPurple = spot.bwMixer[6];
        bw.mixerMagenta = spot.bwMixer[7];
        bw.neutrals = spot.bwTone[0];
        bw.gammaRed = spot.bwTone[1];
        bw.gammaGreen = spot.bwTone[2];
        bw.gammaBlue = spot.bwTone[3];
        bw.tone = spot.bwTone[4];
        bw.strength = spot.bwTone[5];
        bw.filter = spot.bwFilter;
        bw.setting = spot.bwSetting;
        bw.autoc = false;
    }

    // The spot's warm and colour grid, shown on the photo's own white
    // balance and as Colour Grading wheels (the inverse of bridgeColourToSpot;
    // a tint set earlier reads back as part of the global wheel).
    if (maskGlobalsValid_) {
        tempParams.wb = savedWB_;
        tempParams.colorGrading = savedColorGrading_;
    }
    {
        const double mired0 = 1.0e6 / std::max(1500, tempParams.wb.temperature);
        const double mired = mired0 - spot.warm / 1.4;
        tempParams.wb.temperature = static_cast<int>(std::lround(1.0e6 / std::max(20.0, mired)));

        const auto toWheel = [](double a, double b, double& hue, double& sat) {
            const double r = std::sqrt(a * a + b * b);
            sat = std::min(1.0, r / (19.7 * 365.0));
            hue = sat > 0.0 ? std::fmod(std::atan2(b, a) * 180.0 / rtengine::RT_PI + 360.0, 360.0) : 0.0;
        };
        const double ga = 0.5 * (spot.labgridALow + spot.labgridAHigh);
        const double gb = 0.5 * (spot.labgridBLow + spot.labgridBHigh);
        ColorGradingParams& cg = tempParams.colorGrading;
        cg = ColorGradingParams();
        toWheel(ga, gb, cg.globalHue, cg.globalSat);
        toWheel(spot.labgridALow - ga, spot.labgridBLow - gb, cg.shadowsHue, cg.shadowsSat);
        toWheel(spot.labgridAHigh - ga, spot.labgridBHigh - gb, cg.highlightsHue, cg.highlightsSat);
        cg.enabled = cg.globalSat > 0.0 || cg.shadowsSat > 0.0 || cg.highlightsSat > 0.0;
    }

    // The detail and effects tools that follow a mask, shown with the spot's
    // values (the inverse of bridgeDetailToSpot; local contrast reads back as
    // Texture below a 50 px radius, Clarity above).
    {
        const bool lc = spot.expcontrast && spot.localcontMethod == "loc" && spot.lcamount > 0.0;
        const bool fine = spot.lcradius <= 50;
        tempParams.texture.enabled = lc && fine;
        tempParams.texture.amount = lc && fine ? spot.lcamount * 100.0 : 0.0;
        if (lc && fine) {
            tempParams.texture.radius = spot.lcradius;
        }
        tempParams.clarity.enabled = lc && !fine;
        tempParams.clarity.amount = lc && !fine ? spot.lcamount * 100.0 : 0.0;
        if (lc && !fine) {
            tempParams.clarity.radius = spot.lcradius;
        }

        tempParams.grain.enabled = spot.expblur && spot.strengr > 0;
        // A spot still on the older grain (colorgr < 0) reads twice as strong.
        tempParams.grain.strength = spot.colorgr >= 0 ? spot.strengr : std::min(100, spot.strengr * 2);
        tempParams.grain.color = std::max(0, spot.colorgr);
        tempParams.grain.iso = spot.isogr;
        tempParams.grain.scale = spot.scalegr;

        tempParams.dehaze.enabled = spot.expreti && spot.dehaz != 0;
        tempParams.dehaze.strength = spot.dehaz;
        tempParams.dehaze.depth = spot.depth;
        tempParams.dehaze.saturation = static_cast<int>(std::lround(spot.dehazeSaturation));

    }

    ipc->endUpdateParams(0);  // release lock, no reprocess

    // Update widget display (listener disabled to prevent recursive panelChanged)
    toneCurve->disableListener();
    toneCurve->read(&tempParams);
    toneCurve->enableListener();

    vibrance->disableListener();
    vibrance->read(&tempParams);
    vibrance->enableListener();

    sharpening->disableListener();
    sharpening->read(&tempParams);
    sharpening->enableListener();

    shadowshighlights->disableListener();
    shadowshighlights->read(&tempParams);
    shadowshighlights->enableListener();

    blackwhite->disableListener();
    blackwhite->read(&tempParams);
    blackwhite->enableListener();

    whitebalance->disableListener();
    whitebalance->read(&tempParams);
    whitebalance->enableListener();

    colorgrading->disableListener();
    colorgrading->read(&tempParams);
    colorgrading->enableListener();

    for (ToolPanel* panel : std::initializer_list<ToolPanel*>{lcurve, texture, clarity, grain, dehaze}) {
        if (panel) {
            panel->disableListener();
            panel->read(&tempParams);
            panel->enableListener();
        }
    }
    updateResetButtons(&tempParams);
}

void ToolPanelCoordinator::resetEditGroupsToDefault()
{
    ToolGroup* collapsed[] = {
        bwGroup, colorGroup, detailGroup, effectsGroup, calibrationGroup
    };
    for (auto* group : collapsed) {
        group->setExpanded(false);
    }
    lightGroup->setExpanded(true);
}

void ToolPanelCoordinator::modeChanged(EditorMode mode)
{
    if (gradingPresets_) gradingPresets_->dismiss();

    // Switch the visible stack child
    switch (mode) {
        case EditorMode::PRESETS:
            modeStack->set_visible_child("presets");
            break;
        case EditorMode::EDIT:
            modeStack->set_visible_child("edit");
            break;
        case EditorMode::CROPPING:
            modeStack->set_visible_child("crop");
            break;
        case EditorMode::MASK:
            modeStack->set_visible_child("mask");
            // Masking opens only once it has content; a fresh pane leads
            // with Spot Removal and the Add-mask header button instead.
            maskingGroup->setExpanded(locallab && locallab->getSpotCount() > 0);
            break;
    }

    // Background Smart Mask analysis runs only while the masking pane shows.
    if (ipc) {
        ipc->setSmartMaskAnalysisWanted(mode == EditorMode::MASK);
    }

    // The AI pick tool only makes sense on the masking pane.
    if (mode != EditorMode::MASK) {
        cancelPendingAIMaskPick();
        if (toolBar && toolBar->getTool() == TMAIMaskPick) {
            toolBar->setTool(TMHand);
        }
    }

    // Deselect active perspective/crop tools when switching away from CROPPING tab
    if (mode != EditorMode::CROPPING && toolBar) {
        ToolMode cur = toolBar->getTool();
        if (cur == TMPerspective || cur == TMPerspectiveGrid ||
            cur == TMCropSelect || cur == TMStraighten) {
            toolDeselected(cur);
            toolBar->setTool(TMHand);
        }
    }

    // Entering the CROPPING tab from hand mode: activate the crop tool so the
    // crop overlay and its handles show immediately (mirror of the deselection
    // above; crop-box dragging is gated on this tool being active).
    if (mode == EditorMode::CROPPING && prevMode != EditorMode::CROPPING
            && toolBar && toolBar->getTool() == TMHand) {
        toolBar->blockEditDeactivation(false);
        toolBar->setTool(TMCropSelect);
        crop->setExpanded(true);
        // The Crop section itself starts collapsed — the crop overlay is
        // active on the image; panel details open on the header click.
    }

    // Crop preview mode: show full image when on crop tab, cropped view otherwise
    if (imageArea_) {
        imageArea_->setCropPreviewMode(mode == EditorMode::CROPPING);
    }

    // A managed widget can lose its last reference on remove(). Hold it
    // across the transfer, in the same display order on both panels.
    const auto transferGroups = [this](Gtk::Box* from, Gtk::Box* to, bool collapse) {
        for (auto* group : {lightGroup, bwGroup, colorGroup, detailGroup, effectsGroup, calibrationGroup}) {
            group->reference();
            from->remove(*group);
            to->pack_start(*group, Gtk::PACK_SHRINK);
            group->unreference();
            if (collapse) {
                group->setExpanded(false);
            }
        }
    };
    if (mode == EditorMode::MASK && prevMode != EditorMode::MASK) {
        ++editGroupRestoreGeneration_;
        editGroupCollapseConn_.disconnect();
        transferGroups(editPanel, locallabPanel, true);
    }
    if (prevMode == EditorMode::MASK && mode != EditorMode::MASK) {
        transferGroups(locallabPanel, editPanel, false);
        editPanel->reorder_child(*advancedGroup, -1);   // stays last
        if (quickEditBar_) {
            editPanel->reorder_child(*quickEditBar_, 0);
        }
    }

    // Handle Locallab subscription/unsubscription
    if (photoLoadedOnce && locallab) {
        if (mode == EditorMode::MASK) {
            toolBar->blockEditDeactivation();
            locallab->subscribe();

            // Auto-enable locallab when entering mask mode (required for overlay rendering)
            if (!locallab->getEnabled()) {
                locallab->setEnabled(true);
                locallab->enabledChanged();
            }

            // Save global params BEFORE any panelChanged call, which could
            // zero them via bridgeGlobalToSpot when a gradient spot exists.
            if (ipc) {
                ProcParams* p = ipc->beginUpdateParams();
                savedToneCurve_ = p->toneCurve;
                savedVibrance_ = p->vibrance;
                savedSharpening_ = p->sharpening;
                savedSH_ = p->sh;
                savedBlackWhite_ = p->blackwhite;
                savedLabCurve_ = p->labCurve;
                saveColourMaskGlobals(*p);
                maskGlobalsValid_ = true;
                ipc->endUpdateParams(0);
            }
            maskModeActive_ = true;
            if (gradeRow_) gradeRow_->set_sensitive(false);   // it reads the whole photo
            setGlobalOnlyToolsSensitive(false);

            // Fire mask visibility so the engine shows the overlay
            if (ipc) {
                const Locallab::llMaskVisibility mv = locallab->getMaskVisibility();
                ipc->setLocallabMaskVisibility(mv.previewDeltaE, mv.showMaskOverlay,
                    mv.colorMask, mv.colorMaskinv, mv.expMask, mv.expMaskinv,
                    mv.SHMask, mv.SHMaskinv, mv.vibMask, mv.softMask,
                    mv.blMask, mv.tmMask, mv.retiMask, mv.sharMask,
                    mv.lcMask, mv.cbMask, mv.logMask, mv.maskMask, mv.cieMask);
                // Trigger reprocess so the mask overlay renders immediately
                panelChanged(rtengine::EvlocallabshowmaskMethod, "");
            }

            loadSpotIntoGlobalTools();
        }

        if (prevMode == EditorMode::MASK && mode != EditorMode::MASK) {
            // Restore original global params and re-read tools
            maskModeActive_ = false;
            if (gradeRow_) gradeRow_->set_sensitive(true);
            updateActiveMaskLabel(nullptr);
            setGlobalOnlyToolsSensitive(true);
            if (ipc) {
                ProcParams* p = ipc->beginUpdateParams();

                // Only put globals back if they belong to the photo that is
                // open now; a snapshot taken before an image switch describes
                // a different picture and must not be stamped onto this one.
                if (maskGlobalsValid_) {
                    p->toneCurve = savedToneCurve_;
                    p->vibrance = savedVibrance_;
                    p->sharpening = savedSharpening_;
                    p->sh = savedSH_;
                    p->blackwhite = savedBlackWhite_;
                    p->labCurve = savedLabCurve_;
                    restoreColourMaskGlobals(*p);
                }

                ipc->endUpdateParams(rtengine::RefreshMapper::getInstance()->getAction(
                    rtengine::EvlocallabshowmaskMethod));

                ProcParams restored;
                ProcParams* current = ipc->beginUpdateParams();
                restored = *current;
                ipc->endUpdateParams(0);

                toneCurve->disableListener();
                toneCurve->read(&restored);
                toneCurve->enableListener();
                vibrance->disableListener();
                vibrance->read(&restored);
                vibrance->enableListener();
                sharpening->disableListener();
                sharpening->read(&restored);
                sharpening->enableListener();
                shadowshighlights->disableListener();
                shadowshighlights->read(&restored);
                shadowshighlights->enableListener();
                blackwhite->disableListener();
                blackwhite->read(&restored);
                blackwhite->enableListener();
                for (ToolPanel* panel : std::initializer_list<ToolPanel*>{
                         whitebalance, colorgrading, hsvequalizer, pointcolor, rgbcurves,
                         lcurve, texture, clarity, grain, dehaze}) {
                    if (panel) {
                        panel->disableListener();
                        panel->read(&restored);
                        panel->enableListener();
                    }
                }
            }

            toolBar->blockEditDeactivation(false);
            locallab->unsubscribe();
            // Clear mask overlay when leaving mask mode (all zeros = no mask shown).
            // Skip locallab tool writes so the stale locallab tool widgets don't
            // overwrite bridged spot values (expcomp, lightness, etc.).
            if (ipc) {
                ipc->setLocallabMaskVisibility(false, false,
                    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
                locallab->setSkipToolWrites(true);
                panelChanged(rtengine::EvlocallabshowmaskMethod, "");
                locallab->setSkipToolWrites(false);
            }
        }
    }

    // Reparenting and the mask-overlay refresh both schedule GTK layout work.
    // Always return to the Edit pane's resting state (Exposure & Tone open,
    // the rest closed), then enforce it on idle so a stack/map transition
    // cannot reveal every group behind us.
    if (prevMode == EditorMode::MASK && mode != EditorMode::MASK) {
        const unsigned generation = ++editGroupRestoreGeneration_;
        resetEditGroupsToDefault();
        idle_register.add([this, generation]() -> bool {
            if (generation == editGroupRestoreGeneration_ && prevMode != EditorMode::MASK) {
                resetEditGroupsToDefault();
            }
            return false;
        });
        editGroupCollapseConn_.disconnect();
        editGroupCollapseConn_ = Glib::signal_timeout().connect([this, generation]() -> bool {
            if (generation == editGroupRestoreGeneration_ && prevMode != EditorMode::MASK) {
                resetEditGroupsToDefault();
            }
            return false;
        }, 400);
    }

    prevMode = mode;
}

void ToolPanelCoordinator::populateEditPanel()
{
    buildQuickEditBar();

    // --- Exposure preview strip ---
    exposureStrip_ = Gtk::manage(new PreviewStrip());
    exposureStrip_->setParamModifier([](rtengine::procparams::ProcParams& pp, double t) {
        if (std::abs(t) < 0.001) return;
        double absT = std::min(std::abs(t), 1.0);
        double f = (1.0 - std::cos(absT * M_PI)) / 2.0;

        // Always modify global params — the bridge handles routing to gradient spots.
        pp.sh.enabled = true;
        if (t < 0) {
            pp.toneCurve.expcomp -= 1.35 * f;
            pp.toneCurve.brightness -= static_cast<int>(std::lround(18 * f));
            pp.toneCurve.contrast += static_cast<int>(std::lround(12 * f));
            pp.toneCurve.black += static_cast<int>(std::lround(260 * f));
            pp.toneCurve.hlcompr += static_cast<int>(std::lround(100 * f));
            pp.sh.shadows = std::min(pp.sh.shadows + static_cast<int>(std::lround(24 * f)), 100);
            pp.sh.highlights = std::min(pp.sh.highlights + static_cast<int>(std::lround(35 * f)), 100);
        } else {
            pp.toneCurve.expcomp += 1.0 * f;
            pp.toneCurve.brightness += static_cast<int>(std::lround(12 * f));
            pp.toneCurve.contrast += static_cast<int>(std::lround(8 * f));
            pp.toneCurve.black -= static_cast<int>(std::lround(220 * f));
            pp.toneCurve.hlcompr += static_cast<int>(std::lround(140 * f));
            pp.sh.shadows = std::min(pp.sh.shadows + static_cast<int>(std::lround(18 * f)), 100);
            pp.sh.highlights = std::min(pp.sh.highlights + static_cast<int>(std::lround(45 * f)), 100);
        }
        pp.toneCurve.brightness = std::max(-100, std::min(100, pp.toneCurve.brightness));
        pp.toneCurve.contrast = std::max(-100, std::min(100, pp.toneCurve.contrast));
        pp.toneCurve.black = std::max(-16384, std::min(16384, pp.toneCurve.black));
        pp.toneCurve.hlcompr = std::max(0, std::min(500, pp.toneCurve.hlcompr));
    });
    exposureStrip_->setDragCallback([this](const rtengine::procparams::ProcParams& pp, double scrubber) {
        // Always set global sliders — the bridge handles routing to gradient spots.
        toneCurve->disableListener();
        toneCurve->getExpcompSlider()->setValue(pp.toneCurve.expcomp);
        toneCurve->getBrightnessSlider()->setValue(pp.toneCurve.brightness);
        toneCurve->getContrastSlider()->setValue(pp.toneCurve.contrast);
        toneCurve->getBlackSlider()->setValue(pp.toneCurve.black * 100.0 / 16384.0);
        toneCurve->getHlcomprSlider()->setValue(-pp.toneCurve.hlcompr / 5.0);
        toneCurve->enableListener();
        shadowshighlights->disableListener();
        shadowshighlights->setEnabled(pp.sh.enabled);
        shadowshighlights->getHighlightsSlider()->setValue(pp.sh.highlights);
        shadowshighlights->getShadowsSlider()->setValue(pp.sh.shadows);
        shadowshighlights->enableListener();
        // The real comparison writes every panel, and this fires on each motion
        // event, so assert the X while the handle is off centre and pay for the
        // honest answer only when it lands back on it.
        suppressResetUpdate_ = true;
        panelChangedFromPreviewStrip(exposureStrip_, rtengine::EvExpComp, M("GENERAL_CHANGED"));
        suppressResetUpdate_ = false;
        if (std::abs(scrubber) < 0.001) {
            updateResetButtons();
        } else {
            lightGroup->setResetVisible(true);
        }
    });
    lightGroup->getPersistentBox()->pack_start(*exposureStrip_, Gtk::PACK_SHRINK);

    addPanel(lightGroup->getContentBox(), toneCurve, 1);
    toneCurve->setFlatMode(true);
    toneCurve->collapseDetail();
    addPanel(lightGroup->getContentBox(), shadowshighlights, 1);
    shadowshighlights->setFlatMode(true);
    shadowshighlights->collapseDetail();
    addPanel(lightGroup->getContentBox(), rgbcurves, 1);
    rgbcurves->setFlatMode(true);
    // Scale curves down ~30% by adding horizontal margins
    rgbcurves->getExpander()->set_margin_start(8);
    rgbcurves->getExpander()->set_margin_end(8);

    // --- Color preview strip ---
    {
        auto m = ProcEventMapper::getInstance();
        EvPreviewStripColor = m->newEvent(WB, "HISTORY_MSG_PREVIEWSTRIP_COLOR");
        EvColorGradingStrength = m->newEvent(LUMINANCECURVE, "HISTORY_MSG_COLORGRADING_STRENGTH");
        EvPreviewStripDetail = m->newEvent(ALLNORAW, "HISTORY_MSG_PREVIEWSTRIP_DETAIL");
        EvPreviewStripEffects = m->newEvent(HDR, "HISTORY_MSG_PREVIEWSTRIP_EFFECTS");
    }
    colorStrip_ = Gtk::manage(new PreviewStrip());
    colorStrip_->setParamModifier([](rtengine::procparams::ProcParams& pp, double t) {

        if (std::abs(t) < 0.001) return;
        double absT = std::min(std::abs(t), 1.0);
        double f = (1.0 - std::cos(absT * M_PI)) / 2.0;
        pp.vibrance.enabled = true;
        if (t < 0) {
            // Cool/desaturated: lower temperature, reduce vibrance + saturation, shift tint
            pp.wb.temperature = std::max(1500, static_cast<int>(std::lround(pp.wb.temperature * (1.0 - 0.20 * f))));
            pp.wb.green += 0.015 * f;
            pp.vibrance.pastels = std::max(-100, pp.vibrance.pastels - static_cast<int>(std::lround(30 * f)));
            pp.vibrance.saturated = std::max(-100, pp.vibrance.saturated - static_cast<int>(std::lround(18 * f)));
            pp.toneCurve.saturation = std::max(-100, pp.toneCurve.saturation - static_cast<int>(std::lround(14 * f)));
        } else {
            // Warm/vibrant: higher temperature, boost vibrance + saturation, warm tint
            pp.wb.temperature = std::min(25000, static_cast<int>(std::lround(pp.wb.temperature * (1.0 + 0.22 * f))));
            pp.wb.green -= 0.012 * f;
            pp.vibrance.pastels = std::min(100, pp.vibrance.pastels + static_cast<int>(std::lround(35 * f)));
            pp.vibrance.saturated = std::min(100, pp.vibrance.saturated + static_cast<int>(std::lround(20 * f)));
            pp.toneCurve.saturation = std::min(100, pp.toneCurve.saturation + static_cast<int>(std::lround(16 * f)));
        }
    });
    colorStrip_->setDragCallback([this](const rtengine::procparams::ProcParams& pp, double scrubber) {
        whitebalance->disableListener();
        whitebalance->getTempSlider()->setValue(pp.wb.temperature);
        whitebalance->getGreenSlider()->setValue(pp.wb.green);
        whitebalance->enableListener();
        vibrance->disableListener();
        vibrance->setEnabled(pp.vibrance.enabled);
        vibrance->getVibranceSlider()->setValue(pp.vibrance.pastels);
        vibrance->getSaturationSlider()->setValue(pp.vibrance.saturated);
        vibrance->enableListener();
        toneCurve->disableListener();
        toneCurve->getSaturationSlider()->setValue(pp.toneCurve.saturation);
        toneCurve->enableListener();
        // The real comparison writes every panel, and this fires on each motion
        // event, so assert the X while the handle is off centre and pay for the
        // honest answer only when it lands back on it.
        suppressResetUpdate_ = true;
        panelChangedFromPreviewStrip(colorStrip_, EvPreviewStripColor, M("GENERAL_CHANGED"));
        suppressResetUpdate_ = false;
        if (std::abs(scrubber) < 0.001) {
            updateResetButtons();
        } else {
            colorGroup->setResetVisible(true);
        }
    });
    colorGroup->getPersistentBox()->pack_start(*colorStrip_, Gtk::PACK_SHRINK);

    // Color group: WB (with Vibrance+Saturation under Tint), HSV Eq, Color Grading, Point Color
    addPanel(colorGroup->getContentBox(), whitebalance, 1);
    whitebalance->setFlatMode(true);
    whitebalance->collapseDetail();

    // Move Vibrance and Saturation sliders from Vibrance tool into WB summary (after Tint)
    {
        Adjuster* vibSlider = vibrance->getVibranceSlider();
        Adjuster* satSlider = vibrance->getSaturationSlider();
        vibrance->getSummaryBox()->remove(*vibSlider);
        vibrance->getSummaryBox()->remove(*satSlider);
        whitebalance->getSummaryBox()->pack_start(*vibSlider, Gtk::PACK_SHRINK, 0);
        whitebalance->getSummaryBox()->pack_start(*satSlider, Gtk::PACK_SHRINK, 0);
    }

    addPanel(colorGroup->getContentBox(), vibrance, 1);
    vibrance->setFlatMode(true);
    vibrance->collapseDetail();
    // --- Color tool pagination (orb dots + stack) ---
    colorDotBlock_ = false;
    colorDotActive_ = 0;

    // Dot navigation bar (centered horizontal box)
    auto* dotBar = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
    dotBar->set_halign(Gtk::ALIGN_CENTER);
    dotBar->set_margin_top(0);
    dotBar->set_margin_bottom(2);
    dotBar->set_name("PaginationBar");

    auto* presetSpacer = Gtk::manage(new Gtk::Box());
    presetSpacer->set_size_request(42, -1);
    dotBar->pack_start(*presetSpacer, Gtk::PACK_SHRINK);

    const char* tooltips[] = {"TP_HSVEQUALIZER_SECTION", "TP_COLORGRADING_SECTION_GRADING", "TP_POINTCOLOR_SECTION"};
    const char* icons[] = {"page-colormixer", "page-grading", "page-pointcolor"};
    for (int i = 0; i < 3; i++) {
        colorDots_[i] = Gtk::manage(new Gtk::ToggleButton());
        colorDots_[i]->set_image(*Gtk::manage(new RTImage(icons[i], Gtk::ICON_SIZE_MENU)));
        colorDots_[i]->set_always_show_image(true);
        colorDots_[i]->get_style_context()->add_class("PaginationDot");
        colorDots_[i]->set_tooltip_text(M(tooltips[i]));
        colorDots_[i]->signal_toggled().connect([this, i]() {
            if (colorDotBlock_) return;
            if (colorDots_[i]->get_active()) {
                colorDotBlock_ = true;
                for (int j = 0; j < 3; j++) {
                    if (j != i) colorDots_[j]->set_active(false);
                }
                colorDotActive_ = i;
                const char* names[] = {"mixer", "grading", "pointcolor"};
                colorToolStack_->set_visible_child(names[i]);
                if (gradingPresets_) {
                    gradingPresets_->dismiss();
                    gradingPresets_->set_visible(i == 1);
                    if (i == 1) gradingPresets_->warm();
                }
                colorDotBlock_ = false;
            } else {
                // Don't allow deactivating active dot
                colorDotBlock_ = true;
                colorDots_[i]->set_active(true);
                colorDotBlock_ = false;
            }
        });
        dotBar->pack_start(*colorDots_[i], Gtk::PACK_SHRINK, 3);
    }

    gradingPresets_.reset(new GradingPresetMenu(
        [this](ProcParams& params, Thumbnail*& thumbnail) {
            if (!ipc || maskModeActive_ || quickAutoEditCommitPending_) return false;
            if (quickPreviewActive_) params = quickPreviewRestore_;
            else ipc->getParams(&params);
            thumbnail = quickAutoEditThumbnail_;
            return true;
        },
        [this](const ColorGradingParams& grade, const Glib::ustring& name, bool commit) {
            if (!ipc || maskModeActive_ || quickAutoEditCommitPending_) return;
            if (quickAutoEditGeneration_) ++*quickAutoEditGeneration_;
            if (commit) {
                gradeAmount_->setValue(100);
                gradeStrength_ = 100;
                commitGradeWheels(grade, M("TP_GRADING_PRESETS") + ": " + name);
            } else {
                ProcParams params;
                if (quickPreviewActive_) params = quickPreviewRestore_;
                else ipc->getParams(&params);
                params.colorGrading = grade;
                gradingPreviewActive_ = true;
                beginQuickPreview(params, name);
            }
        },
        [this]() {
            if (gradingPreviewActive_) {
                gradingPreviewActive_ = false;
                endQuickPreview();
            }
        }));
    gradingPresets_->set_no_show_all(true);
    auto* presetSlot = Gtk::manage(new Gtk::Box());
    presetSlot->set_size_request(42, -1);
    presetSlot->pack_start(*gradingPresets_, Gtk::PACK_SHRINK);
    dotBar->pack_start(*presetSlot, Gtk::PACK_SHRINK);

    // Colour grading is the page the group opens on.
    colorDotBlock_ = true;
    colorDots_[1]->set_active(true);
    colorDotActive_ = 1;
    colorDotBlock_ = false;

    colorGroup->getContentBox()->pack_start(*dotBar, Gtk::PACK_SHRINK);

    // Stack for the three tool pages
    colorToolStack_ = Gtk::manage(new Gtk::Stack());
    colorToolStack_->set_name("ColorToolStack");
    colorToolStack_->set_transition_type(Gtk::STACK_TRANSITION_TYPE_CROSSFADE);
    steep::motion::configureStack(*colorToolStack_, steep::motion::Duration::Micro);
    colorToolStack_->set_hhomogeneous(false);
    colorToolStack_->set_vhomogeneous(false);

    // Add each tool as a stack page
    hsvequalizer->setFlatMode(true);
    hsvequalizer->collapseDetail();
    colorToolStack_->add(*hsvequalizer->getExpander(), "mixer");

    colorgrading->setFlatMode(true);
    colorgrading->collapseDetail();
    colorToolStack_->add(*colorgrading->getExpander(), "grading");

    pointcolor->setFlatMode(true);
    colorToolStack_->add(*pointcolor->getExpander(), "pointcolor");

    colorGroup->getContentBox()->pack_start(*colorToolStack_, Gtk::PACK_SHRINK);

    // Hide section labels and force content visible
    // (the pagination dots replace the clickable "▸ Label" headers)
    auto prepareToolPage = [](FoldableToolPanel* tool) {
        auto* box = tool->getSummaryBox();
        if (!box) return;
        auto children = box->get_children();
        // First child is the EventBox wrapping the section label — permanently hide it
        if (!children.empty()) {
            children[0]->set_no_show_all(true);
            children[0]->hide();
        }
        // Show all remaining children (toolContent_, advancedSection, etc.)
        for (size_t i = 1; i < children.size(); i++) {
            children[i]->set_no_show_all(false);
            children[i]->show_all();
        }
    };
    prepareToolPage(hsvequalizer);
    // Keep Auto Grade on the grading page, directly above the manual wheels.
    auto* autoGradeBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 2));
    auto* gradeRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    auto* gradeStyle = Gtk::manage(new MyComboBoxText());
    auto* gradeAmount = Gtk::manage(new Adjuster(M("QUICKEDIT_GRADE_AMOUNT"), 0, 100, 1, 100));
    auto* applyGrade = Gtk::manage(new Gtk::Button(M("QUICKEDIT_AUTOGRADE")));
    gradeStyle_ = gradeStyle;
    gradeAmount_ = gradeAmount;
    gradeRow_ = gradeRow;
    bindSteepGradeDefaults(*gradeStyle, *gradeAmount, [this]() { applyGradeStyle(); });
    watchGradeStyles();
    gradeStrength_ = gradeAmount->getValue();
    gradeStyle->set_tooltip_text(M("QUICKEDIT_WHEELS_STYLE"));
    gradeStyle->get_accessible()->set_name(M("QUICKEDIT_WHEELS_STYLE"));
    gradeAmount->set_tooltip_text(M("QUICKEDIT_WHEELS_AMOUNT"));
    gradeAmount->get_accessible()->set_name(M("QUICKEDIT_WHEELS_AMOUNT"));
    applyGrade->set_tooltip_text(M("QUICKEDIT_WHEELS_HINT"));
    gradeAmountListener_.changed = [this](double value) { scaleGrade(value); };
    gradeAmount->setAdjusterListener(&gradeAmountListener_);
    applyGrade->signal_clicked().connect([this]() { applyGradeStyle(); });
    gradeRow->pack_start(*gradeStyle, Gtk::PACK_EXPAND_WIDGET);
    gradeRow->pack_start(*applyGrade, Gtk::PACK_SHRINK);
    autoGradeBox->pack_start(*gradeRow, Gtk::PACK_SHRINK);
    autoGradeBox->pack_start(*gradeAmount, Gtk::PACK_SHRINK);
    auto* gradeSummary = colorgrading->getSummaryBox();
    gradeSummary->pack_start(*autoGradeBox, Gtk::PACK_SHRINK);
    gradeSummary->reorder_child(*autoGradeBox, 1);
    prepareToolPage(colorgrading);
    prepareToolPage(pointcolor);

    // Open on colour grading (its page must be shown before it can be the
    // visible child).
    colorgrading->getExpander()->show();
    colorToolStack_->set_visible_child("grading");

    if (gradingPresets_) {
        gradingPresets_->set_visible(true);
        gradingPresets_->warm();
    }

    // --- Detail preview strip ---
    // Modifies sharpening, noise reduction (luma/chroma), and dehaze
    detailStrip_ = Gtk::manage(new PreviewStrip());
    detailStrip_->setParamModifier([](rtengine::procparams::ProcParams& pp, double t) {

        if (std::abs(t) < 0.001) return;
        double absT = std::min(std::abs(t), 1.0);
        double f = (1.0 - std::cos(absT * M_PI)) / 2.0;
        if (t < 0) {
            // Soft/smooth: reduce sharpening, boost denoise, reduce dehaze
            pp.sharpening.amount = std::max(0, pp.sharpening.amount - static_cast<int>(std::lround(120 * f)));
            pp.dirpyrDenoise.luma = std::min(100.0, pp.dirpyrDenoise.luma + 30.0 * f);
            pp.dirpyrDenoise.chroma = std::min(100.0, pp.dirpyrDenoise.chroma + 25.0 * f);
            pp.dirpyrDenoise.enabled = true;
            pp.dehaze.strength = std::max(0, pp.dehaze.strength - static_cast<int>(std::lround(15 * f)));
        } else {
            // Crisp/detailed: boost sharpening and dehaze
            pp.sharpening.amount = std::min(1000, pp.sharpening.amount + static_cast<int>(std::lround(180 * f)));
            pp.sharpening.enabled = true;
            pp.dehaze.strength = std::min(100, pp.dehaze.strength + static_cast<int>(std::lround(20 * f)));
            pp.dehaze.enabled = true;
        }
    });
    detailStrip_->setDragCallback([this](const rtengine::procparams::ProcParams& pp, double scrubber) {
        sharpening->disableListener();
        sharpening->setEnabled(pp.sharpening.enabled);
        sharpening->getAmountSlider()->setValue(pp.sharpening.amount);
        sharpening->enableListener();
        dirpyrdenoise->disableListener();
        dirpyrdenoise->setEnabled(pp.dirpyrDenoise.enabled);
        dirpyrdenoise->getLumaSlider()->setValue(pp.dirpyrDenoise.luma);
        dirpyrdenoise->getChromaSlider()->setValue(pp.dirpyrDenoise.chroma);
        dirpyrdenoise->enableListener();
        dehaze->disableListener();
        dehaze->setEnabled(pp.dehaze.enabled);
        dehaze->getStrengthSlider()->setValue(pp.dehaze.strength);
        dehaze->enableListener();
        // The real comparison writes every panel, and this fires on each motion
        // event, so assert the X while the handle is off centre and pay for the
        // honest answer only when it lands back on it.
        suppressResetUpdate_ = true;
        panelChangedFromPreviewStrip(detailStrip_, EvPreviewStripDetail, M("GENERAL_CHANGED"));
        suppressResetUpdate_ = false;
        if (std::abs(scrubber) < 0.001) {
            updateResetButtons();
        } else {
            detailGroup->setResetVisible(true);
        }
    });
    detailGroup->getPersistentBox()->pack_start(*detailStrip_, Gtk::PACK_SHRINK);

    // Detail group: Sharpening, Local Contrast, Noise Reduction, AI Denoise, Dehaze
    addPanel(detailGroup->getContentBox(), sharpening, 1);
    sharpening->setFlatMode(true);
    sharpening->collapseDetail();
    addPanel(detailGroup->getContentBox(), dirpyrdenoise, 1);
    dirpyrdenoise->setFlatMode(true);
    dirpyrdenoise->collapseDetail();
    addPanel(detailGroup->getContentBox(), dehaze, 1);
    dehaze->setFlatMode(true);
    dehaze->collapseDetail();
    addPanel(detailGroup->getContentBox(), aidenoise, 1);
    aidenoise->setFlatMode(true);
    aidenoise->collapseDetail();
    // Stuck pixels (raw files only: imageTypeChanged hides it otherwise). The
    // summary row is the stuck-pixel fix; the classic Bayer hot/dead filter
    // stays folded away in the body.
    addPanel(detailGroup->getContentBox(), preprocess, 1);
    preprocess->setFlatMode(true);
    preprocess->collapseDetail();

    // --- Effects preview strip ---
    effectsStrip_ = Gtk::manage(new PreviewStrip());
    effectsStrip_->setParamModifier([](rtengine::procparams::ProcParams& pp, double t) {

        if (std::abs(t) < 0.001) return;
        double absT = std::min(std::abs(t), 1.0);
        double f = (1.0 - std::cos(absT * M_PI)) / 2.0;
        pp.texture.enabled = true;
        pp.clarity.enabled = true;
        if (t < 0) {
            // Gentle/clean: soften fine texture and midtone bite while reducing existing artifacts.
            pp.texture.amount = std::max(-100.0, pp.texture.amount - 28.0 * f);
            pp.clarity.amount = std::max(-100.0, pp.clarity.amount - 24.0 * f);
            pp.grain.strength = std::max(0, pp.grain.strength - static_cast<int>(std::lround(30 * f)));
            pp.pcvignette.strength *= 1.0 - 0.70 * f;
        } else {
            // Textured/cinematic: restrained texture, grain, clarity, and edge falloff.
            pp.texture.amount = std::min(100.0, pp.texture.amount + 22.0 * f);
            pp.clarity.amount = std::min(100.0, pp.clarity.amount + 26.0 * f);
            pp.grain.strength = std::min(100, pp.grain.strength + static_cast<int>(std::lround(35 * f)));
            pp.grain.enabled = true;
            pp.pcvignette.strength = std::min(6.0, pp.pcvignette.strength + 1.8 * f);
            pp.pcvignette.enabled = true;
        }
    });
    effectsStrip_->setDragCallback([this](const rtengine::procparams::ProcParams& pp, double scrubber) {
        texture->disableListener();
        texture->setEnabled(pp.texture.enabled);
        texture->getAmountSlider()->setValue(pp.texture.amount);
        texture->enableListener();
        grain->disableListener();
        grain->setEnabled(pp.grain.enabled);
        grain->getStrengthSlider()->setValue(pp.grain.strength);
        grain->enableListener();
        pcvignette->disableListener();
        pcvignette->setEnabled(pp.pcvignette.enabled);
        pcvignette->getStrengthSlider()->setValue(pp.pcvignette.strength);
        pcvignette->enableListener();
        clarity->disableListener();
        clarity->setEnabled(pp.clarity.enabled);
        clarity->getAmountSlider()->setValue(pp.clarity.amount);
        clarity->enableListener();
        // The real comparison writes every panel, and this fires on each motion
        // event, so assert the X while the handle is off centre and pay for the
        // honest answer only when it lands back on it.
        suppressResetUpdate_ = true;
        panelChangedFromPreviewStrip(effectsStrip_, EvPreviewStripEffects, M("GENERAL_CHANGED"));
        suppressResetUpdate_ = false;
        if (std::abs(scrubber) < 0.001) {
            updateResetButtons();
        } else {
            effectsGroup->setResetVisible(true);
        }
    });
    effectsGroup->getPersistentBox()->pack_start(*effectsStrip_, Gtk::PACK_SHRINK);

    // Effects group. Flat mode hides each tool's own header, so without this
    // the group reads as one long run of sliders separated only by hairlines.
    // Name each tool instead and drop the hairline.
    {
        // labelKey null: the tool's own sliders already name it.
        auto addLabelledEffect = [this](const char* labelKey, FoldableToolPanel* panel, bool collapse) {
            if (labelKey) {
                Gtk::Label* heading = Gtk::manage(new Gtk::Label(M(labelKey)));
                heading->set_halign(Gtk::ALIGN_START);
                heading->set_xalign(0.f);
                heading->get_style_context()->add_class("tool-heading-label");

                if (Gtk::Widget* extra = panel->getHeadingWidget()) {
                    Gtk::Box* row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
                    row->pack_start(*heading, Gtk::PACK_SHRINK);
                    extra->set_valign(Gtk::ALIGN_CENTER);
                    extra->set_margin_top(3);   // level with the heading, which has its own
                    extra->set_margin_end(4);   // in line with the sliders below
                    row->pack_end(*extra, Gtk::PACK_SHRINK);
                    effectsGroup->getContentBox()->pack_start(*row, Gtk::PACK_SHRINK);
                } else {
                    effectsGroup->getContentBox()->pack_start(*heading, Gtk::PACK_SHRINK);
                }
            }

            addPanel(effectsGroup->getContentBox(), panel, 1);
            panel->setFlatMode(true);
            panel->getExpander()->get_style_context()->add_class("labelled-tool");

            if (collapse) {
                panel->collapseDetail();
            }
        };

        addLabelledEffect(nullptr, texture, true);
        addLabelledEffect(nullptr, clarity, true);
        addLabelledEffect(nullptr, grain, true);
        addLabelledEffect(nullptr, lighteffects, true);
        addLabelledEffect(nullptr, pcvignette, true);
        addLabelledEffect("TP_LENSBLUR_LABEL", lensblur, true);
        addLabelledEffect("TP_FILMPRESETS_LABEL", filmPresets, true);
        addLabelledEffect("TP_DOUBLEEXPOSURE_LABEL", doubleExposure, true);
    }

    // --- B&W preview strip (in advanced group, before blackwhite tool) ---
    bwStrip_ = Gtk::manage(new PreviewStrip());
    bwStrip_->setParamModifier([](rtengine::procparams::ProcParams& pp, double t) {
        if (std::abs(t) < 0.001) return;
        double absT = std::min(std::abs(t), 1.0);
        double f = (1.0 - std::cos(absT * M_PI)) / 2.0;
        pp.blackwhite.enabled = true;
        if (pp.blackwhite.method.empty() || pp.blackwhite.method == "Disabled") {
            pp.blackwhite.method = "Desaturation";
        }
        if (t < 0) {
            // Subtle: increased neutrals, reduced strength
            pp.blackwhite.method = "Desaturation";
            pp.blackwhite.filter = "None";
            pp.blackwhite.neutrals = std::min(100, pp.blackwhite.neutrals + static_cast<int>(20 * f));
            pp.blackwhite.strength = std::max(0, pp.blackwhite.strength - static_cast<int>(30 * f));
        } else {
            // Dramatic: channel mixer with orange filter, warm tone
            if (f > 0.3) {
                pp.blackwhite.method = "ChannelMixer";
                pp.blackwhite.filter = "Orange";
            }
            pp.blackwhite.neutrals = std::max(-100, pp.blackwhite.neutrals - static_cast<int>(15 * f));
            pp.blackwhite.tone = std::min(100, pp.blackwhite.tone + static_cast<int>(30 * f));
        }
    });
    bwStrip_->setDragCallback([this](const rtengine::procparams::ProcParams& pp, double scrubber) {
        blackwhite->disableListener();
        blackwhite->read(&pp);
        blackwhite->enableListener();
        // The real comparison writes every panel, and this fires on each motion
        // event, so assert the X while the handle is off centre and pay for the
        // honest answer only when it lands back on it.
        suppressResetUpdate_ = true;
        panelChangedFromPreviewStrip(bwStrip_, rtengine::EvBWmethod, M("GENERAL_CHANGED"));
        suppressResetUpdate_ = false;
        if (std::abs(scrubber) < 0.001) {
            updateResetButtons();
        } else {
            bwGroup->setResetVisible(true);
        }
    });

    // B&W group: dedicated Black & White section
    bwGroup->getPersistentBox()->pack_start(*bwStrip_, Gtk::PACK_SHRINK);

    for (ToolGroup* group : {lightGroup, colorGroup, detailGroup, effectsGroup, bwGroup}) {
        group->setHeaderMenuCallback([this](GdkEventButton* event) { showPreviewStripMenu(event); });
    }
    stripVisibilityConn_ = steep::editorvisibility::stripsChanged().connect(
        sigc::mem_fun(*this, &ToolPanelCoordinator::applyPreviewStripVisibility));
    applyPreviewStripVisibility();
    addPanel(bwGroup->getContentBox(), blackwhite, 1);
    blackwhite->setFlatMode(true);

    // Advanced group: the legacy tools built at start-up. The rest join them
    // when a photo needs them (updateAdvancedTools). None is in flat mode,
    // which would hide its off switch.
    for (const AdvancedTool& tool : advancedTools_) {
        if (tool.panel) {
            addPanel(advancedGroup->getContentBox(), tool.panel, 1);
            tool.panel->getExpander()->hide();
        }
    }

    // Camera group: Lens tools only
    addPanel(calibrationGroup->getContentBox(), defringe, 1);
    defringe->setFlatMode(true);
    addPanel(calibrationGroup->getContentBox(), lensProf, 1);
    lensProf->setFlatMode(true);

    // --- Reset callbacks for each group ---
    lightGroup->setResetCallback([this]() {
        resetGroupToNeutral({toneCurve, shadowshighlights, rgbcurves}, exposureStrip_);
    });

    bwGroup->setResetCallback([this]() {
        resetGroupToNeutral({blackwhite}, bwStrip_);
    });

    colorGroup->setResetCallback([this]() {
        resetGroupToNeutral({whitebalance, vibrance, hsvequalizer, colorgrading, pointcolor}, colorStrip_);
    });

    detailGroup->setResetCallback([this]() {
        resetGroupToNeutral({sharpening, dirpyrdenoise, dehaze}, detailStrip_);
    });

    effectsGroup->setResetCallback([this]() {
        resetGroupToNeutral({texture, clarity, grain, lighteffects, lensblur, pcvignette,
                             filmPresets, doubleExposure, softlight}, effectsStrip_);
    });

    // A group's scrubber is one of its controls, so resetting from it means
    // the same thing as pressing the group's own reset.
    const struct {
        PreviewStrip* strip;
        ToolGroup* group;
    } strips[] = {
        {exposureStrip_, lightGroup}, {bwStrip_, bwGroup}, {colorStrip_, colorGroup},
        {detailStrip_, detailGroup}, {effectsStrip_, effectsGroup}
    };

    for (const auto& entry : strips) {
        if (entry.strip) {
            ToolGroup* group = entry.group;
            entry.strip->setResetCallback([group]() {
                group->triggerReset();
            });

            // A closed group's strip is still on screen (it sits in the
            // group's persistent box), so it stays current; a strip the user
            // hid renders nothing (PreviewStrip checks visibility).
            entry.strip->setActive(true);
        }
    }

    spotGroup->setResetCallback([this]() {
        resetGroupToNeutral({spot}, nullptr);
    });

    maskingGroup->setResetCallback([this]() {
        if (!ipc || !locallab) return;

        // Unsubscribe geometry editing before modifying spots
        locallab->unsubscribe();

        // Write default locallab params directly into the processing params,
        // bypassing locallab->write() which crashes when the control panel
        // has been cleared but old params still contain spots.
        ProcParams* params = ipc->beginUpdateParams();
        ProcParams dp;
        params->locallab = dp.locallab;
        ipc->endUpdateParams(rtengine::RefreshMapper::getInstance()->getAction(
            rtengine::EvProfileChanged));

        // Now safely re-read locallab UI from the cleared params
        locallab->disableListener();
        locallab->read(&dp);
        locallab->enableListener();

        // Re-subscribe if in mask mode
        if (maskModeActive_) {
            locallab->subscribe();
        }

        maskingGroup->setResetVisible(false);
    });

}

void ToolPanelCoordinator::updateFavoritesPanel(
    const std::vector<Glib::ustring> &favoritesNames,
    bool cloneFavoriteTools)
{
    // Legacy function for notebook-based favorites (no longer used)
    return;
    std::unordered_set<Tool, ScopedEnumHash> favorites_set;
    std::vector<std::reference_wrapper<const ToolTree>> favorites_tool_tree;

    for (const auto &tool_name : favoritesNames) {
        Tool tool;
        try {
            tool = getToolFromName(tool_name.raw());
        } catch (const std::out_of_range &e) {
            if (rtengine::settings->verbose) {
                std::cerr
                    << "Unrecognized favorite tool \"" << tool_name << "\""
                    << std::endl;
            }
            continue;
        }
        if (isFavoritable(tool)) {
        favorites_set.insert(tool);
        favorites_tool_tree.push_back(
            std::ref(*(toolToDefaultToolTreeMap.at(tool))));
        }
    }

    updateToolPanel(
        favoritePanel, favorites_tool_tree, 1, favorites_set, cloneFavoriteTools);
}

void ToolPanelCoordinator::updatePanelTools(
    Gtk::Widget *page,
    const std::vector<Glib::ustring> &favorites,
    bool cloneFavoriteTools)
{
    // Legacy function for notebook-based panel management (no longer used)
    return;

    if (page == favoritePanelSW.get()) {
        updateFavoritesPanel(favorites, cloneFavoriteTools);
        return;
    }

    ToolVBox *panel = nullptr;
    const std::vector<ToolTree> *default_panel_tools = nullptr;
    if (page == exposurePanelSW) {
        panel = exposurePanel;
        default_panel_tools = &EXPOSURE_PANEL_TOOLS;
    } else if (page == detailsPanelSW) {
        panel = detailsPanel;
        default_panel_tools = &DETAILS_PANEL_TOOLS;
    } else if (page == colorPanelSW) {
        panel = colorPanel;
        default_panel_tools = &COLOR_PANEL_TOOLS;
    } else if (page == transformPanelSW) {
        panel = transformPanel;
        default_panel_tools = &TRANSFORM_PANEL_TOOLS;
    } else if (page == rawPanelSW) {
        panel = rawPanel;
        default_panel_tools = &RAW_PANEL_TOOLS;
    } else if (page == advancedPanelSW) {
        panel = advancedPanel;
        default_panel_tools = &ADVANCED_PANEL_TOOLS;
    } else if (page == locallabPanelSW) {
        panel = locallabPanel;
        default_panel_tools = &LOCALLAB_PANEL_TOOLS;
    } else {
        return;
    }
    assert(panel && default_panel_tools);

    std::unordered_set<Tool, ScopedEnumHash> favoriteTools;
    for (const auto &tool_name : favorites) {
        Tool tool;
        try {
            tool = getToolFromName(tool_name.raw());
        } catch (const std::out_of_range &e) {
            if (rtengine::settings->verbose) {
                std::cerr
                    << "Unrecognized favorite tool \"" << tool_name << "\""
                    << std::endl;
            }
            continue;
        }
        if (isFavoritable(tool)) {
            favoriteTools.insert(tool);
        }
    }

    updateToolPanel(panel, *default_panel_tools, 1, favoriteTools, cloneFavoriteTools);
}

template <typename T>
typename std::enable_if<std::is_convertible<T, const ToolTree>::value, void>::type
ToolPanelCoordinator::updateToolPanel(
    Gtk::Box *panelBox,
    const std::vector<T> &children,
    int level,
    const std::unordered_set<Tool, ScopedEnumHash> &favorites,
    bool cloneFavoriteTools)
{
    const bool is_favorite_panel = panelBox == favoritePanel;
    const bool skip_favorites = !cloneFavoriteTools && !is_favorite_panel;
    const std::vector<Gtk::Widget *> old_tool_panels = panelBox->get_children();
    auto old_widgets_iter = old_tool_panels.begin();
    auto new_tool_trees_iter = children.begin();

    // Indicates if this tool should not be added. Favorite tools are skipped
    // if they are sub-tools within the favorites panel, or if tool cloning is
    // off and they are not within the favorites panel.
    const auto should_skip_tool =
        [this, skip_favorites, &favorites](const ToolTree &tool_tree) {
            return (skip_favorites && favorites.count(tool_tree.id)) ||
                   (batch && tool_tree.id == Tool::LOCALLAB);
        };

    // Keep tools that are already correct.
    while (
        old_widgets_iter != old_tool_panels.end() &&
        new_tool_trees_iter != children.end()) {
        if (should_skip_tool(*new_tool_trees_iter)) {
            ++new_tool_trees_iter;
            continue;
        }
        if (*old_widgets_iter !=
            getFoldableToolPanel(*new_tool_trees_iter)->getExpander()) {
            break;
        }
        ++new_tool_trees_iter;
        ++old_widgets_iter;
    }

    // Remove incorrect tools.
    for (auto iter = old_tool_panels.end(); iter != old_widgets_iter;) {
        --iter;
        FoldableToolPanel *old_tool_panel = expanderToToolPanelMap.at(*iter);
        assert(*iter == old_tool_panel->getExpander());
        panelBox->remove(**iter);
        old_tool_panel->setParent(nullptr);
    }

    // Add correct tools.
    for (; new_tool_trees_iter != children.end(); new_tool_trees_iter++) {
        if (should_skip_tool(*new_tool_trees_iter)) {
            continue;
        }
        FoldableToolPanel *tool_panel =
            getFoldableToolPanel(*new_tool_trees_iter);
        const bool reparent = tool_panel->getParent();
        if (reparent) {
            tool_panel->getParent()->remove(*tool_panel->getExpander());
        }
        addPanel(panelBox, tool_panel, level);
        if (!reparent) {
            // If attaching for the first time, update the widget sizes.
            tool_panel->getExpander()->check_resize();
        }
    }

    // Update the child tools.
    for (const ToolTree &tool_tree : children) {
        const FoldableToolPanel *tool_panel = getFoldableToolPanel(tool_tree);
        updateToolPanel(
            tool_panel->getSubToolsContainer(),
            tool_tree.children,
            level + 1,
            favorites,
            cloneFavoriteTools && !is_favorite_panel);
    }
}

void ToolPanelCoordinator::addPanel(Gtk::Box* where, FoldableToolPanel* panel, int level)
{

    panel->setParent(where);
    panel->setLevel(level);
    where->pack_start(*panel->getExpander(), false, false);
}

void ToolPanelCoordinator::setUpAdvancedTools()
{
    // In the order they are listed. A tool without a builder already exists:
    // Soft light and L*a*b* take part in the Effects reset and the mask
    // bridge, CA correction has no switch of its own.
    advancedTools_ = {
        {Tool::TONE_EQUALIZER, [](const ProcParams& p) { return p.toneEqualizer.enabled; },
            [this]() -> FoldableToolPanel* { return toneEqualizer = Gtk::manage(new ToneEqualizer()); }, nullptr, 0},
        {Tool::EPD, [](const ProcParams& p) { return p.epd.enabled; },
            [this]() -> FoldableToolPanel* { return epd = Gtk::manage(new EdgePreservingDecompositionUI()); }, nullptr, 0},
        {Tool::DIR_PYR_EQUALIZER, [](const ProcParams& p) { return p.dirpyrequalizer.enabled; },
            [this]() -> FoldableToolPanel* { return dirpyrequalizer = Gtk::manage(new DirPyrEqualizer()); }, nullptr, 0},
        {Tool::CH_MIXER, [](const ProcParams& p) { return p.chmixer.enabled; },
            [this]() -> FoldableToolPanel* { return chmixer = Gtk::manage(new ChMixer()); }, nullptr, 0},
        {Tool::COLOR_TONING, [](const ProcParams& p) { return p.colorToning.enabled; },
            [this]() -> FoldableToolPanel* { return colortoning = Gtk::manage(new ColorToning()); }, nullptr, 0},
        {Tool::SOFT_LIGHT, [](const ProcParams& p) { return p.softlight.enabled; }, nullptr, softlight, 0},
        {Tool::FATTAL, [](const ProcParams& p) { return p.fattal.enabled; },
            [this]() -> FoldableToolPanel* { return fattal = Gtk::manage(new FattalToneMapping()); }, nullptr, 0},
        {Tool::COMPRESSGAMUT_TOOL, [](const ProcParams& p) { return p.cg.enabled; },
            [this]() -> FoldableToolPanel* { return compressgamut = Gtk::manage(new Compressgamut()); }, nullptr, 0},
        {Tool::SHARPEN_MICRO, [](const ProcParams& p) { return p.sharpenMicro.enabled; },
            [this]() -> FoldableToolPanel* { return sharpenMicro = Gtk::manage(new SharpenMicro()); }, nullptr, 0},
        {Tool::IMPULSE_DENOISE, [](const ProcParams& p) { return p.impulseDenoise.enabled; },
            [this]() -> FoldableToolPanel* { return impulsedenoise = Gtk::manage(new ImpulseDenoise()); }, nullptr, 0},
        {Tool::SHARPEN_EDGE, [](const ProcParams& p) { return p.sharpenEdge.enabled; },
            [this]() -> FoldableToolPanel* { return sharpenEdge = Gtk::manage(new SharpenEdge()); }, nullptr, 0},
        {Tool::RETINEX_TOOL, [](const ProcParams& p) { return p.retinex.enabled; },
            [this]() -> FoldableToolPanel* { return retinex = Gtk::manage(new Retinex()); }, nullptr, 0},
        {Tool::COLOR_APPEARANCE, [](const ProcParams& p) { return p.colorappearance.enabled; },
            [this]() -> FoldableToolPanel* { return colorappearance = Gtk::manage(new ColorAppearance()); }, nullptr, 0},
        {Tool::WAVELET, [](const ProcParams& p) { return p.wavelet.enabled; },
            [this]() -> FoldableToolPanel* { return wavelet = Gtk::manage(new Wavelet()); }, nullptr, 0},
        {Tool::LOCAL_CONTRAST, [](const ProcParams& p) { return p.localContrast.enabled; },
            [this]() -> FoldableToolPanel* { return localContrast = Gtk::manage(new LocalContrast()); }, nullptr, 0},
        {Tool::L_CURVE, [](const ProcParams& p) { return p.labCurve.enabled; }, nullptr, lcurve, 0},
        {Tool::CA_CORRECTION, [](const ProcParams& p) { return p.cacorrection.red != 0.0 || p.cacorrection.blue != 0.0; }, nullptr, cacorrection, 0},
        {Tool::FILM_SIMULATION, [](const ProcParams& p) { return p.filmSimulation.enabled; },
            [this]() -> FoldableToolPanel* { return filmSimulation = Gtk::manage(new FilmSimulation()); }, nullptr, 0},
    };
}

ToolPanelCoordinator::AdvancedTool* ToolPanelCoordinator::findAdvancedTool(Tool id)
{
    for (AdvancedTool& tool : advancedTools_) {
        if (tool.id == id) {
            return &tool;
        }
    }

    return nullptr;
}

void ToolPanelCoordinator::buildAdvancedTool(AdvancedTool& tool)
{
    tool.panel = tool.build();

    MyExpander* const expander = tool.panel->getExpander();
    expander->show_all();
    expList[tool.slot] = expander;
    toolPanels.push_back(tool.panel);
    expanderToToolPanelMap[expander] = tool.panel;

    // Keep the listed order whichever tool is needed first.
    int position = 0;
    for (const AdvancedTool& other : advancedTools_) {
        if (&other == &tool) {
            break;
        }
        position += other.panel != nullptr;
    }
    Gtk::Box* const content = advancedGroup->getContentBox();
    addPanel(content, tool.panel, 1);
    content->reorder_child(*expander, position);

    expander->updateVScrollbars(App::get().options().hideTPVScrollbar);
    tool.panel->setListener(this);

    if (toolDefaults_) {
        tool.panel->setDefaults(toolDefaults_.get());
    }

    if (editDataProvider) {
        tool.panel->setEditProvider(editDataProvider);
    }

    if (tool.panel == retinex) {
        retinex->FoldableToolPanel::setGrayedOut(!isRawImage_);
    }
}

void ToolPanelCoordinator::updateAdvancedTools(const ProcParams& params, bool photoOpened)
{
    bool built = false;
    bool any = false;

    for (AdvancedTool& tool : advancedTools_) {
        const bool inUse = tool.inUse(params);

        if (!tool.panel) {
            if (!inUse) {
                continue;
            }
            buildAdvancedTool(tool);
            built = true;
        }

        // One that has just been switched off stays listed until another photo
        // is opened, so it can be switched back on.
        MyExpander* const expander = tool.panel->getExpander();
        const bool listed = inUse || (!photoOpened && expander->get_visible());
        expander->set_visible(listed);
        any = any || listed;
    }

    if (built) {
        connectAdvancedListeners();
    }

    if (any && !advancedGroup->get_visible()) {
        advancedGroup->setExpanded(true);
    }
    advancedGroup->set_visible(any);
}

void ToolPanelCoordinator::connectAdvancedListeners()
{
    if (!ipc) {
        return;
    }

    ipc->setAutoCamListener(colorappearance);
    ipc->setAutoColorTonListener(colortoning);
    ipc->setWaveletListener(wavelet);
    ipc->setRetinexListener(retinex);
    ipc->setCompgamutListener(compressgamut);
}

ToolPanelCoordinator::~ToolPanelCoordinator ()
{
    stripVisibilityConn_.disconnect();
    maskPoll_.disconnect();
    hoverMaskDebounce_.disconnect();
    hoverMaskWatchdog_.disconnect();
    if (dragPanelChange_) {
        dragPanelChange_->cancel();
    }
    if (gradingPresets_) gradingPresets_->shutdown();
    aiMaskPickPoll_.disconnect();
    quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel);
    quickAutoEditPool_.reset();
    quickPreviewFinalizeConn_.disconnect();
    quickPreviewRestoreConn_.disconnect();
    gradeApplyConn_.disconnect();
    gradeHoverConn_.disconnect();
    for (auto& conn : hoverMenuPollConns_) {
        if (conn) {
            conn->disconnect();
        }
    }
    hoverMenuPollConns_.clear();
    deferredPanelChangePending_ = false;
    deferredPanelChangeTimerActive_ = false;
    deferredPanelChangeConn_.disconnect();
    previewStripChangeSource_ = nullptr;
    deferredPreviewStripChangeSource_ = nullptr;
    idle_register.destroy();

    // Gtk-managed tools can already be gone when their parent destroys us.
    // The editor disconnects them while the widget tree is still intact.
    ipc = nullptr;

    // Block mode change signal to prevent callbacks during destruction
    modeconn.block(true);

    // Foldable tool panels manage (Gtk::manage) their expanders. Each expander
    // will only be automatically deleted if attached to a parent and the parent
    // is deleted.  This is a hack in lieu of a potentially tedious refactoring
    // of FoldableToolPanel.
    std::unique_ptr<Gtk::Box> hidden_tool_panel_parent(new Gtk::Box());
    for (const auto expander : expList) {
        if (expander && !expander->get_parent()) {
            hidden_tool_panel_parent->add(*expander);
        }
    }

    delete toolPanelNotebook;
    delete toolBar;
}

void ToolPanelCoordinator::imageTypeChanged(bool isRaw, bool isBayer, bool isXtrans, bool isMono, bool isGainMapSupported)
{
    if (isRaw) {
        if (isBayer) {
            idle_register.add(
                [this, isGainMapSupported]() -> bool
                {
                    calibrationGroup->set_sensitive(true);
                    sensorxtrans->FoldableToolPanel::hide();
                    xtransprocess->FoldableToolPanel::hide();
                    bayerrawexposure->FoldableToolPanel::show();
                    xtransrawexposure->FoldableToolPanel::hide();
                    sensorbayer->FoldableToolPanel::show();
                    bayerprocess->FoldableToolPanel::show();
                    bayerpreprocess->FoldableToolPanel::show();
                    rawcacorrection->FoldableToolPanel::show();
                    preprocessWB->FoldableToolPanel::show();
                    preprocess->FoldableToolPanel::show();
                    flatfield->FoldableToolPanel::show();
                    flatfield->setGainMap(isGainMapSupported);
                    pdSharpening->FoldableToolPanel::show();
                    if (retinex) {
                        retinex->FoldableToolPanel::setGrayedOut(false);
                    }
                    return false;
                }
            );
        } else if (isXtrans) {
            idle_register.add(
                [this, isGainMapSupported]() -> bool
                {
                    calibrationGroup->set_sensitive(true);
                    sensorxtrans->FoldableToolPanel::show();
                    xtransprocess->FoldableToolPanel::show();
                    xtransrawexposure->FoldableToolPanel::show();
                    bayerrawexposure->FoldableToolPanel::hide();
                    sensorbayer->FoldableToolPanel::hide();
                    bayerprocess->FoldableToolPanel::hide();
                    bayerpreprocess->FoldableToolPanel::hide();
                    rawcacorrection->FoldableToolPanel::hide();
                    preprocessWB->FoldableToolPanel::show();
                    preprocess->FoldableToolPanel::show();
                    flatfield->FoldableToolPanel::show();
                    flatfield->setGainMap(isGainMapSupported);
                    pdSharpening->FoldableToolPanel::show();
                    if (retinex) {
                        retinex->FoldableToolPanel::setGrayedOut(false);
                    }
                    return false;
                }
            );
        } else if (isMono) {
            idle_register.add(
                [this, isGainMapSupported]() -> bool
                {
                    calibrationGroup->set_sensitive(true);
                    sensorbayer->FoldableToolPanel::hide();
                    bayerprocess->FoldableToolPanel::hide();
                    bayerpreprocess->FoldableToolPanel::hide();
                    rawcacorrection->FoldableToolPanel::hide();
                    sensorxtrans->FoldableToolPanel::hide();
                    xtransprocess->FoldableToolPanel::hide();
                    xtransrawexposure->FoldableToolPanel::hide();
                    preprocessWB->FoldableToolPanel::hide();
                    preprocess->FoldableToolPanel::hide();
                    flatfield->FoldableToolPanel::show();
                    flatfield->setGainMap(isGainMapSupported);
                    pdSharpening->FoldableToolPanel::show();
                    if (retinex) {
                        retinex->FoldableToolPanel::setGrayedOut(false);
                    }
                    return false;
                }
            );
        } else {
            idle_register.add(
                [this]() -> bool
                {
                    calibrationGroup->set_sensitive(true);
                    sensorbayer->FoldableToolPanel::hide();
                    bayerprocess->FoldableToolPanel::hide();
                    bayerpreprocess->FoldableToolPanel::hide();
                    rawcacorrection->FoldableToolPanel::hide();
                    sensorxtrans->FoldableToolPanel::hide();
                    xtransprocess->FoldableToolPanel::hide();
                    xtransrawexposure->FoldableToolPanel::hide();
                    preprocessWB->FoldableToolPanel::hide();
                    preprocess->FoldableToolPanel::hide();
                    flatfield->FoldableToolPanel::hide();
                    pdSharpening->FoldableToolPanel::hide();
                    if (retinex) {
                        retinex->FoldableToolPanel::setGrayedOut(false);
                    }
                    return false;
                }
            );
        }
    } else {
        idle_register.add(
            [this]() -> bool
            {
                calibrationGroup->set_sensitive(false);
                sensorbayer->FoldableToolPanel::hide();
                bayerprocess->FoldableToolPanel::hide();
                bayerpreprocess->FoldableToolPanel::hide();
                rawcacorrection->FoldableToolPanel::hide();
                sensorxtrans->FoldableToolPanel::hide();
                xtransprocess->FoldableToolPanel::hide();
                xtransrawexposure->FoldableToolPanel::hide();
                preprocessWB->FoldableToolPanel::hide();
                preprocess->FoldableToolPanel::hide();
                flatfield->FoldableToolPanel::hide();
                pdSharpening->FoldableToolPanel::hide();
                if (retinex) {
                    retinex->FoldableToolPanel::setGrayedOut(true);
                }
                return false;
            }
        );
    }

}

void ToolPanelCoordinator::setTweakOperator (rtengine::TweakOperator *tOperator)
{
    if (ipc && tOperator) {
        ipc->setTweakOperator(tOperator);
    }
}

void ToolPanelCoordinator::unsetTweakOperator (rtengine::TweakOperator *tOperator)
{
    if (ipc && tOperator) {
        ipc->unsetTweakOperator(tOperator);
    }
}

void ToolPanelCoordinator::refreshPreview (const rtengine::ProcEvent& event)
{
    if (!ipc) {
        return;
    }

    ProcParams* params = ipc->tryBeginUpdateParams();
    if (!params) {
        deferPanelChanged(event, "");
        return;
    }

    for (auto toolPanel : toolPanels) {
        toolPanel->write (params);
    }

    ipc->endUpdateParams (event);   // starts the IPC processing
}

void ToolPanelCoordinator::refreshMaskModeGlobals(const ProcParams* params)
{
    // Call with params as the engine holds them, BEFORE the tool panels write
    // spot values over the global fields â€” that is the only moment the real
    // globals of the current photo are readable.
    if (!maskModeActive_ || maskGlobalsValid_ || !params) {
        return;
    }

    savedToneCurve_ = params->toneCurve;
    savedVibrance_ = params->vibrance;
    savedSharpening_ = params->sharpening;
    savedSH_ = params->sh;
    savedBlackWhite_ = params->blackwhite;
    savedLabCurve_ = params->labCurve;
    saveColourMaskGlobals(*params);
    maskGlobalsValid_ = true;
}

void ToolPanelCoordinator::stopCanvasMask()
{
    maskPoll_.disconnect();
    if (canvasMaskActive_ && imageArea_ && imageArea_->maskDisplay) {
        imageArea_->maskDisplay->hide();
        imageArea_->queue_draw();
    }
    canvasMaskActive_ = false;
}

void ToolPanelCoordinator::refreshCanvasMask(int index)
{
    GdkModifierType mods = GdkModifierType(0);
    gtk_get_current_event_state(&mods);
    const int style = (mods & GDK_SHIFT_MASK) ? 2 : (mods & GDK_MOD1_MASK) ? 1 :
                      (mods & GDK_CONTROL_MASK) ? 3 : 0;
    const bool switching = canvasMaskActive_;
    stopCanvasMask();
    canvasMaskActive_ = true;
    if (!imageArea_->maskDisplay) imageArea_->maskDisplay = std::make_shared<MaskDisplay>();
    auto run = [this, index, style, last = std::shared_ptr<rtengine::MaskFrame>{}, refineAt = gint64(0)](int limit) mutable {
        if (!imageArea_ || !ipc || !canvasMaskActive_) return;
        auto frame = rtengine::MaskFrame::capture(ipc, index, limit);
        if (!frame) return;
        const auto now = g_get_monotonic_time();
        if (last && !last->same(*frame)) refineAt = now + 150000;
        last = frame;
        // Reuse the last overlay until the worker finishes the new one.
        // The deadline also triggers refinement if no release event arrives.
        if (now < refineAt) {
            frame = std::make_shared<rtengine::MaskFrame>(*last);
            frame->skip = std::max(1, (std::max(frame->fw, frame->fh) + 849) / 850);
        }
        if (imageArea_->maskDisplay->request(frame, style)) imageArea_->queue_draw();
    };
    auto start = [this, run]() mutable {
        if (!canvasMaskActive_ || !imageArea_ || !ipc) return false;
        run(1600);
        maskPoll_ = Glib::signal_timeout().connect([this, run, ticks = 0]() mutable {
            if (!imageArea_ || !ipc || !canvasMaskActive_ || !imageArea_->maskDisplay) return false;
            ++ticks;
            if (ticks % 5 == 0 || (ticks < 4 && !imageArea_->maskDisplay->ready())) run(1600);
            if (imageArea_->maskDisplay->poll()) imageArea_->queue_draw();
            if (ticks % 30 == 0 && locallab && !locallab->isPointerOverMaskList()) {
                if (++hoverMissCount_ >= 3) {
                    stopCanvasMask();
                    locallab->resetSidebarHover();
                    return false;
                }
            } else if (ticks % 30 == 0) hoverMissCount_ = 0;
            return true;
        }, 12);
        return false;
    };
    hoverMissCount_ = 0;
    if (switching || style) start();
    else hoverMaskDebounce_ = Glib::signal_timeout().connect(start, 85);
}

void ToolPanelCoordinator::turnOffMaskOverlay(bool force)
{
    stopCanvasMask();
    if (!ipc || !locallab) return;

    const bool wasApplied = hoverMaskApplied_;

    hoverMaskApplied_ = false;
    pendingHoverState_ = false;
    hoverMaskDebounce_.disconnect();
    hoverMaskWatchdog_.disconnect();

    locallab->setHoverMaskOverlay(false);

    if (!wasApplied && !force) {
        // The overlay never went on: the pointer only crossed the list on its
        // way somewhere else. Reprocessing here spent a full pipeline pass to
        // remove something that was never drawn, once per trip, which is a
        // large part of why the mask pane felt slow to answer every edit.
        //
        // The caller can insist anyway. This bookkeeping tracks what the GUI
        // believes it last sent, and after an image change that belief is
        // about a different photograph, so trusting it would leave the engine
        // showing a mask preview nobody can turn off.
        return;
    }

    ipc->setLocallabMaskVisibility(false, false,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);

    // Write current GUI state to params before triggering reprocess,
    // otherwise uncommitted slider/adjuster values can be lost.
    ProcParams* params = ipc->tryBeginUpdateParams();
    if (!params) {
        deferPanelChanged(rtengine::EvlocallabshowmaskMethod, "");
        return;
    }

    if (hoverRestoreSpot_ >= 0
            && hoverRestoreSpot_ < static_cast<int>(params->locallab.spots.size())) {
        params->locallab.selspot = hoverRestoreSpot_;
    }

    refreshMaskModeGlobals(params);

    if (maskModeActive_) {
        locallab->setSkipToolWrites(true);
    }
    for (auto toolPanel : toolPanels) {
        toolPanel->write(params);
    }
    if (maskModeActive_) {
        locallab->setSkipToolWrites(false);
        // In mask mode, global tool widgets show spot values.
        // Restore the real globals so the engine processes correctly.
        params->toneCurve = savedToneCurve_;
        params->vibrance = savedVibrance_;
        params->sharpening = savedSharpening_;
        params->sh = savedSH_;
        params->blackwhite = savedBlackWhite_;
        params->labCurve = savedLabCurve_;
        restoreColourMaskGlobals(*params);
    }
    // TONE reaches the local-adjustment stage that draws the overlay. AUTOEXP
    // also redid spot removal and the HDR stage on every hover on and off.
    ipc->endUpdateParams(TONE);
    hoverPreviewSpot_ = -1;
    hoverRestoreSpot_ = -1;
}

void ToolPanelCoordinator::hoverMaskChanged(bool hover, bool forceRedraw, int spotIndex)
{
    if (!ipc || !locallab) return;

    // Cancel any pending debounce
    hoverMaskDebounce_.disconnect();
    pendingHoverState_ = hover;

    if (!hover) {
        // Turn off immediately — never debounce "off"
        turnOffMaskOverlay(forceRedraw);
        return;
    }

    if (imageArea_ && !hoverMaskApplied_ && !std::getenv("STEEP_LEGACY_MASK_HOVER")) {
        if (forceRedraw) canvasMaskActive_ = true;
        refreshCanvasMask(spotIndex);
        return;
    }

    if (hoverMaskApplied_ && hoverPreviewSpot_ == spotIndex) return;

    // A row-to-row hover keeps the overlay active, but the previous row's
    // pointer watchdog must not survive after its connection is replaced.
    hoverMaskWatchdog_.disconnect();

    // Debounce "on" to avoid expensive reprocessing on rapid mouse movement
    hoverMaskDebounce_ = Glib::signal_timeout().connect([this, spotIndex]() {
        if (!ipc || !pendingHoverState_) return false;

        locallab->setHoverMaskOverlay(true);
        const Locallab::llMaskVisibility mv = locallab->getMaskVisibility();
        ipc->setLocallabMaskVisibility(mv.previewDeltaE, mv.showMaskOverlay,
            mv.colorMask, mv.colorMaskinv, mv.expMask, mv.expMaskinv,
            mv.SHMask, mv.SHMaskinv, mv.vibMask, mv.softMask,
            mv.blMask, mv.tmMask, mv.retiMask, mv.sharMask,
            mv.lcMask, mv.cbMask, mv.logMask, mv.maskMask, mv.cieMask);
        // Write current GUI state to params before triggering reprocess,
        // otherwise uncommitted slider/adjuster values can be lost.
        ProcParams* params = ipc->tryBeginUpdateParams();
        if (!params) {
            hoverMaskApplied_ = false;
            deferPanelChanged(rtengine::EvlocallabshowmaskMethod, "");
            return false;
        }

        if (hoverRestoreSpot_ < 0) {
            hoverRestoreSpot_ = params->locallab.selspot;
        } else if (hoverRestoreSpot_ < static_cast<int>(params->locallab.spots.size())) {
            params->locallab.selspot = hoverRestoreSpot_;
        }

        refreshMaskModeGlobals(params);

        if (maskModeActive_) {
            locallab->setSkipToolWrites(true);
        }
        for (auto toolPanel : toolPanels) {
            toolPanel->write(params);
        }
        if (maskModeActive_) {
            locallab->setSkipToolWrites(false);
            // Restore saved globals — write() put spot values into them
            params->toneCurve = savedToneCurve_;
            params->vibrance = savedVibrance_;
            params->sharpening = savedSharpening_;
            params->sh = savedSH_;
            params->blackwhite = savedBlackWhite_;
            params->labCurve = savedLabCurve_;
            restoreColourMaskGlobals(*params);
        }
        if (spotIndex >= 0 && spotIndex < static_cast<int>(params->locallab.spots.size())) {
            params->locallab.selspot = spotIndex;
            hoverPreviewSpot_ = spotIndex;
        }
        hoverMaskApplied_ = true;
        ipc->endUpdateParams(TONE); // see turnOffMaskOverlay

        // Start watchdog: periodically check actual pointer position
        // This catches cases where leave events are missed (common on WSLg/X11)
        hoverMissCount_ = 0;
        hoverMaskWatchdog_ = Glib::signal_timeout().connect([this]() {
            if (!hoverMaskApplied_) {
                return false;  // already off
            }
            if (!locallab->isPointerOverMaskList()) {
                hoverMissCount_++;
                // Require 3 consecutive misses to avoid false positives
                // (Windows GDK can return stale coords during redraws)
                if (hoverMissCount_ >= 3) {
                    turnOffMaskOverlay();
                    // Reset ControlSpotPanel's hover state so it can re-trigger
                    locallab->resetSidebarHover();
                    return false;  // stop watchdog
                }
            } else {
                hoverMissCount_ = 0;
            }
            return true;  // keep checking
        }, 500);

        return false;  // one-shot debounce
        // Long enough that the pointer has to rest on a row to mean it. A
        // shorter wait armed a full reprocess for a pointer merely travelling
        // across the list to reach the controls below it. A caller that
        // forces the redraw is not a passing pointer (a depth slider being
        // dragged), and gets the overlay at once.
    }, forceRedraw ? 20 : 500);
}

void ToolPanelCoordinator::applyHoverMask()
{
    // Unused — logic inlined into hoverMaskChanged
}

bool ToolPanelCoordinator::benchDriveExposure(double ev, bool realDrag, int target)
{
    if (!ipc) {
        return false;
    }

    // target: 0 exposure (TONE), 1 temperature (WB -- rebuilds the working
    // image), 2 shadows (LUMINANCECURVE). Chosen to cover the three refresh
    // actions an ordinary edit can raise.
    Adjuster* slider = nullptr;
    double value = ev;

    switch (target) {
        case 1:
            if (whitebalance) {
                slider = whitebalance->getTempSlider();
                value = 5000.0 + ev * 2000.0;   // ev is a small 0..0.2 ramp
            }
            break;

        case 2:
            if (shadowshighlights) {
                slider = shadowshighlights->getShadowsSlider();
                value = ev * 200.0;
            }
            break;

        default:
            if (toneCurve) {
                slider = toneCurve->getExpcompSlider();
            }
            break;
    }

    if (!slider) {
        return false;
    }

    if (target != 0) {
        // Non-exposure targets only make sense in real-drag mode; the direct
        // path below raises EvExpComp specifically.
        slider->benchDragTo(value);
        return true;
    }

    if (realDrag) {
        // Full path: widget -> debounce -> adjusterChanged -> panelChanged,
        // i.e. what a mouse drag actually produces.
        slider->benchDragTo(ev);
        return true;
    }

    // setValue() blocks the delayed change signals, so the edit reaches the
    // engine exactly once, on our schedule rather than the debounce timer's.
    slider->setValue(ev);
    panelChanged(rtengine::EvExpComp,
                 Glib::ustring::format(std::setw(3), std::fixed, std::setprecision(2), ev));

    return true;
}

void ToolPanelCoordinator::panelChangedFromPreviewStrip(
    PreviewStrip* source,
    const rtengine::ProcEvent& event,
    const Glib::ustring& descr)
{
    previewStripChangeSource_ = source;
    panelChanged(event, descr);
    previewStripChangeSource_ = nullptr;
}

void ToolPanelCoordinator::panelChangedDuringDrag(const rtengine::ProcEvent& event, const Glib::ustring& descr)
{
    const auto& options = App::get().options();

    if (options.adjusterMinDelay == 0) {
        panelChanged(event, descr);
        return;
    }

    if (!dragPanelChange_) {
        dragPanelChange_.reset(new DelayedCall<rtengine::ProcEvent, Glib::ustring>(
            [this](rtengine::ProcEvent ev, Glib::ustring d) { panelChanged(ev, d); },
            options.adjusterMinDelay, options.adjusterMaxDelay));
        dragPanelChange_->setEnginePaced(true);
    }

    (*dragPanelChange_)(event, descr);
}

void ToolPanelCoordinator::deferPanelChanged(const rtengine::ProcEvent& event, const Glib::ustring& descr)
{
    toolPanelEditLog("defer event=%d timerActive=%d descr=%s\n",
        int(event), deferredPanelChangeTimerActive_ ? 1 : 0, descr.c_str());

    deferredPanelChangeEvent_ = event;
    deferredPanelChangeDescr_ = descr;
    deferredPreviewStripChangeSource_ = previewStripChangeSource_;
    deferredPanelChangePending_ = true;

    if (!deferredPanelChangeTimerActive_) {
        deferredPanelChangeTimerActive_ = true;
        deferredPanelChangeConn_ = Glib::signal_timeout().connect(
            sigc::mem_fun(*this, &ToolPanelCoordinator::retryDeferredPanelChanged),
            25);
    }
}

bool ToolPanelCoordinator::retryDeferredPanelChanged()
{
    if (!deferredPanelChangePending_) {
        toolPanelEditLog("retry-stop no-pending\n");
        deferredPanelChangeTimerActive_ = false;
        return false;
    }

    const rtengine::ProcEvent event = deferredPanelChangeEvent_;
    const Glib::ustring descr = deferredPanelChangeDescr_;
    PreviewStrip* source = deferredPreviewStripChangeSource_;
    deferredPanelChangePending_ = false;
    toolPanelEditLog("retry event=%d descr=%s\n", int(event), descr.c_str());
    previewStripChangeSource_ = source;
    panelChanged(event, descr);
    previewStripChangeSource_ = nullptr;

    if (!deferredPanelChangePending_) {
        deferredPreviewStripChangeSource_ = nullptr;
        deferredPanelChangeTimerActive_ = false;
        return false;
    }

    return true;
}

void ToolPanelCoordinator::buildQuickEditBar()
{
    quickEditBar_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 3));
    quickEditBar_->set_name("QuickEditBar");
    quickEditBar_->set_margin_start(4);
    quickEditBar_->set_margin_end(4);
    quickEditBar_->set_margin_top(2);
    quickEditBar_->set_margin_bottom(4);

    // A crossing event caused by the user actually moving the pointer, as
    // opposed to one GTK synthesizes when a grab is taken or dropped.
    //
    // This distinction is what kept the hover menus stuck open. Closing the
    // popup drops its pointer grab, and GTK then delivers enter-notify with
    // mode GDK_CROSSING_UNGRAB / GDK_CROSSING_GTK_UNGRAB to the widgets
    // underneath — including the dropdown arrow that owns the menu. The arrow
    // treated that as a genuine hover and re-opened the menu on the same
    // frame it had just been closed, so the pointer-poll below WAS firing and
    // its work was being undone instantly. Only a click looked like it
    // worked, because clicking routes through a different path.
    const auto isRealCrossing = [](GdkEventCrossing* event) -> bool {
        if (!event) {
            return true;   // synthetic call from our own code
        }
        return event->detail != GDK_NOTIFY_INFERIOR
            && event->mode == GDK_CROSSING_NORMAL;
    };

    // Root-space rect of a widget — the only coordinate space that is
    // consistent between menu windows, their items, and normal widgets.
    const auto widgetRootRect = [](Gtk::Widget* w, int& x, int& y, int& width, int& height) -> bool {
        Gtk::Widget* top = w->get_toplevel();
        if (!top || !top->get_window()) {
            return false;
        }
        int ix = 0, iy = 0;
        if (!w->translate_coordinates(*top, 0, 0, ix, iy)) {
            return false;
        }
        int ox = 0, oy = 0;
        top->get_window()->get_origin(ox, oy);
        x = ox + ix;
        y = oy + iy;
        width = w->get_allocated_width();
        height = w->get_allocated_height();
        return true;
    };

    // Highlight one row, skipping the work when it is already highlighted.
    //
    // The dedup MUST read get_selected_item(). get_active() is the ComboBox-era
    // "last selected" row, and gtk_menu_popdown() latches it to whatever was
    // highlighted when the menu closed -- so gating on it silently refused to
    // ever re-highlight the row the user last used. That is the row they use
    // most (Auto Grade + Film Lab), and with the highlight suppressed the
    // "select" signal never fired either, so the hover preview went with it.
    const auto ensureRowSelected = [](Gtk::Menu* menu, Gtk::MenuItem* mi) {
        if (!mi || !menu) {
            return;
        }
        if (menu->get_selected_item() == static_cast<Gtk::Widget*>(mi)) {
            return;
        }
        menu->select_item(*mi);
    };

    // GtkMenu's own pointer tracking can miss items when the menu opened
    // from a hover rather than a click. Item selection is driven from raw
    // motion matched in ROOT coordinates (event-window coordinates are
    // offset by the menu's internal borders and selected the wrong item),
    // and closing is driven by polling the pointer position — crossing
    // events at a grabbed popup's edge are unreliable, which left menus
    // stuck open.
    const auto wireHoverMenuBehavior =
        [this, widgetRootRect, ensureRowSelected](Gtk::Menu* menu, Gtk::MenuButton* drop) {
        menu->add_events(Gdk::POINTER_MOTION_MASK);

        // Highlight whichever row the pointer is over, given a position in
        // root coordinates. Selecting the already-selected item is skipped, so
        // this is safe to call repeatedly.
        const auto selectRowAt =
            [menu, widgetRootRect, ensureRowSelected](double xRoot, double yRoot) {
            for (auto* child : menu->get_children()) {
                auto* mi = dynamic_cast<Gtk::MenuItem*>(child);
                if (!mi || !mi->get_visible() || !mi->get_sensitive()) {
                    continue;
                }
                int rx = 0, ry = 0, rw = 0, rh = 0;
                if (!widgetRootRect(mi, rx, ry, rw, rh)) {
                    continue;
                }
                if (yRoot >= ry && yRoot < ry + rh
                        && xRoot >= rx && xRoot < rx + rw) {
                    ensureRowSelected(menu, mi);
                    return;
                }
            }
        };

        menu->signal_motion_notify_event().connect([selectRowAt](GdkEventMotion* ev) -> bool {
            if (ev) {
                selectRowAt(ev->x_root, ev->y_root);
            }
            return false;
        });

        auto pollConn = std::make_shared<sigc::connection>();
        auto outsideTicks = std::make_shared<int>(0);
        hoverMenuPollConns_.push_back(pollConn);

        // Poll interval and the grace period before an off-menu pointer
        // closes the popup. 200ms is long enough to cross the gap between
        // the arrow and the menu without the menu vanishing under the
        // pointer, and short enough that leaving feels immediate.
        constexpr int kPollMs = 50;
        constexpr int kCloseAfterMs = 200;
        constexpr int kCloseTicks = kCloseAfterMs / kPollMs;

        // The poll is driven from the BUTTON's toggle, not the menu's map
        // signal. A Gtk::Menu is show_all()n at build time and its map state
        // does not reliably transition on popup, so a map-driven poll can
        // simply never start — which looks identical to a poll that runs and
        // fails to close anything. The toggle is the one event guaranteed to
        // fire whenever this menu opens or closes.
        const auto startPoll =
            [this, menu, drop, pollConn, outsideTicks, widgetRootRect, selectRowAt]() {
                *outsideTicks = 0;
                pollConn->disconnect();
                *pollConn = Glib::signal_timeout().connect(
                    [this, menu, drop, outsideTicks, widgetRootRect, selectRowAt]() -> bool {
                        if (!drop->get_active()) {
                            toolPanelEditLog("[hoverMenu] poll stop (button inactive)\n");
                            return false;
                        }
                        auto display = Gdk::Display::get_default();
                        auto seat = display ? display->get_default_seat() : Glib::RefPtr<Gdk::Seat>();
                        auto pointer = seat ? seat->get_pointer() : Glib::RefPtr<Gdk::Device>();
                        if (!pointer) {
                            return true;
                        }
                        Glib::RefPtr<Gdk::Screen> screen;
                        int px = 0, py = 0;
                        pointer->get_position(screen, px, py);

                        const int pad = 8;
                        bool inside = false;
                        int mx = 0, my = 0, mw = 0, mh = 0;
                        const bool haveMenu = widgetRootRect(menu, mx, my, mw, mh);
                        if (haveMenu) {
                            inside = px >= mx - pad && py >= my - pad
                                  && px < mx + mw + pad && py < my + mh + pad;
                        }
                        int dx = 0, dy = 0, dw = 0, dh = 0;
                        const bool haveDrop = widgetRootRect(drop, dx, dy, dw, dh);
                        if (!inside && haveDrop) {
                            inside = px >= dx && py >= dy && px < dx + dw && py < dy + dh;
                        }

                        toolPanelEditLog(
                            "[hoverMenu] ptr=%d,%d menu=%d(%d,%d %dx%d) drop=%d(%d,%d %dx%d)"
                            " inside=%d ticks=%d\n",
                            px, py, haveMenu ? 1 : 0, mx, my, mw, mh,
                            haveDrop ? 1 : 0, dx, dy, dw, dh,
                            inside ? 1 : 0, *outsideTicks);

                        if (inside) {
                            *outsideTicks = 0;
                            // Highlight from the polled position, not only
                            // from motion events. The menu pops up UNDER a
                            // pointer that is already sitting still, so when
                            // it lands with the pointer over the first row
                            // there is no motion to react to and that row
                            // never lit up — but any later open, where the
                            // pointer had drifted, worked. That is exactly
                            // the "first item won't highlight the first time"
                            // behaviour. Polling covers the stationary case.
                            if (haveMenu) {
                                selectRowAt(px, py);
                            }
                            return true;
                        }
                        if (++*outsideTicks >= kCloseTicks) {
                            toolPanelEditLog("[hoverMenu] closing after %d outside ticks\n",
                                             *outsideTicks);
                            menu->popdown();          // close the popup itself
                            drop->set_active(false);  // and desync the button
                            endQuickPreview();
                            return false;
                        }
                        return true;
                    },
                    kPollMs);
            };

        drop->signal_toggled().connect([this, drop, pollConn, startPoll]() {
            if (drop->get_active()) {
                toolPanelEditLog("[hoverMenu] opened, poll starting\n");
                startPoll();
            } else {
                pollConn->disconnect();
                // Closed by any route — leave, click, Escape, focus loss —
                // the preview must not outlive the menu that started it.
                endQuickPreview();
            }
        });
        menu->signal_unmap().connect([this, pollConn]() {
            pollConn->disconnect();
            endQuickPreview();
        });
    };

    // Applied-flash: a brief accent pulse confirms the click landed (the
    // flat buttons otherwise give no press feedback at all).
    const auto flashQuickEditButton = [](Gtk::Button* btn) {
        btn->get_style_context()->add_class("quick-applied");
        Glib::signal_timeout().connect_once([btn]() {
            btn->get_style_context()->remove_class("quick-applied");
        }, 900);
    };

    auto* autoButton = Gtk::manage(new Gtk::Button(M("QUICKEDIT_AUTO")));
    autoButton->set_name("QuickEditButton");
    autoButton->set_relief(Gtk::RELIEF_NONE);
    autoButton->set_tooltip_text(M("QUICKEDIT_AUTOEDIT"));
    autoButton->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
    autoButton->signal_enter_notify_event().connect([this, isRealCrossing](GdkEventCrossing* event) -> bool {
        if (isRealCrossing(event)) {
            quickPreviewVariant_ = 0;
            requestQuickAutoParams(0, M("QUICKEDIT_AUTOEDIT"), false);
        }
        return false;
    });
    autoButton->signal_leave_notify_event().connect([this, isRealCrossing](GdkEventCrossing* event) -> bool {
        if (isRealCrossing(event)) {
            endQuickPreview();
        }
        return false;
    });
    autoButton->signal_clicked().connect([this, autoButton, flashQuickEditButton]() {
        flashQuickEditButton(autoButton);
        requestQuickAutoParams(0, M("QUICKEDIT_AUTOEDIT"), true);
    });

    auto* autoMenu = Gtk::manage(new Gtk::Menu());
    const std::vector<std::pair<Glib::ustring, int>> autoItems = {
        {M("QUICKEDIT_AUTOEDIT"), 0},
        {M("QUICKEDIT_AUTOGRADE"), 1},
        {M("QUICKEDIT_FILMLAB"), 2},
        {M("QUICKEDIT_AUTOGRADE_FILMLAB"), 3}
    };
    for (const auto& item : autoItems) {
        auto* mi = Gtk::manage(new Gtk::MenuItem(item.first));
        mi->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::POINTER_MOTION_MASK);
        const auto previewItem = [this, item]() {
            if (quickPreviewVariant_ == item.second && quickPreviewActive_) {
                return;
            }
            quickPreviewVariant_ = item.second;
            requestQuickAutoParams(item.second, item.first, false);
            if (!quickPreviewActive_ || quickAutoEditCommitPending_) {
                // The request was refused - no processor yet, or a commit is
                // still landing. Latching the variant anyway would make the
                // next hover over this same row a silent no-op.
                quickPreviewVariant_ = -1;
            }
        };
        // Crossing into a row must move the highlight as well as the preview.
        // Leaving the highlight to GtkMenu alone let the two disagree: a
        // hover-opened menu previews a row it never lit up, and when GtkMenu
        // misses the crossing outright neither happens and the row is dead
        // until the pointer leaves and comes back.
        const auto hoverItem = [mi, previewItem, ensureRowSelected]() {
            ensureRowSelected(dynamic_cast<Gtk::Menu*>(mi->get_parent()), mi);
            previewItem();
        };
        mi->signal_select().connect(previewItem);
        mi->signal_enter_notify_event().connect([hoverItem](GdkEventCrossing*) -> bool {
            hoverItem();
            return false;
        });
        mi->signal_motion_notify_event().connect([hoverItem](GdkEventMotion*) -> bool {
            hoverItem();
            return false;
        });
        mi->signal_activate().connect([this, item]() {
            requestQuickAutoParams(item.second, item.first, true);
        });
        autoMenu->append(*mi);
    }
    autoMenu->show_all();

    auto* autoDrop = Gtk::manage(new Gtk::MenuButton());
    autoDrop->set_name("QuickEditDrop");
    autoDrop->set_image(*Gtk::manage(new RTImage("expander-open-small", Gtk::ICON_SIZE_MENU)));
    autoDrop->set_relief(Gtk::RELIEF_NONE);
    autoDrop->set_tooltip_text(M("QUICKEDIT_AUTO_OPTIONS"));
    autoDrop->set_halign(Gtk::ALIGN_END);
    autoDrop->set_valign(Gtk::ALIGN_END);
    autoDrop->set_size_request(24, 22);
    autoDrop->set_popup(*autoMenu);
    // Hover-open: entering the arrow pops the menu without a click.
    // Enter-notify only (motion re-triggering was the stranded-grab bug).
    autoDrop->add_events(Gdk::ENTER_NOTIFY_MASK);
    autoDrop->signal_enter_notify_event().connect(
        [autoDrop, isRealCrossing, widgetRootRect](GdkEventCrossing* event) -> bool {
            if (!isRealCrossing(event) || autoDrop->get_active()) {
                return false;
            }
            // Belt and braces alongside the mode check: only open when the
            // pointer really is over the arrow right now.
            int rx = 0, ry = 0, rw = 0, rh = 0;
            if (event && widgetRootRect(autoDrop, rx, ry, rw, rh)) {
                if (event->x_root < rx || event->y_root < ry
                        || event->x_root >= rx + rw || event->y_root >= ry + rh) {
                    return false;
                }
            }
            autoDrop->set_active(true);
            return false;
        });
    wireHoverMenuBehavior(autoMenu, autoDrop);

    auto* bwButton = Gtk::manage(new Gtk::Button(M("QUICKEDIT_BW")));
    bwButton->set_name("QuickEditButton");
    bwButton->set_relief(Gtk::RELIEF_NONE);
    bwButton->set_tooltip_text(M("QUICKEDIT_BW_TOOLTIP"));
    bwButton->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::LEAVE_NOTIFY_MASK);
    bwButton->signal_enter_notify_event().connect([this, isRealCrossing](GdkEventCrossing* event) -> bool {
        if (isRealCrossing(event)) {
            quickPreviewVariant_ = 100;
            beginQuickPreview(makeQuickBWParams(0), M("QUICKEDIT_BW_TOOLTIP"));
        }
        return false;
    });
    bwButton->signal_leave_notify_event().connect([this, isRealCrossing](GdkEventCrossing* event) -> bool {
        if (isRealCrossing(event)) {
            endQuickPreview();
        }
        return false;
    });
    bwButton->signal_clicked().connect([this, bwButton, flashQuickEditButton]() {
        flashQuickEditButton(bwButton);
        applyQuickEditParams(makeQuickBWParams(0), M("QUICKEDIT_BW_TOOLTIP"), true);
    });

    auto* bwMenu = Gtk::manage(new Gtk::Menu());
    const std::vector<std::pair<Glib::ustring, int>> bwItems = {
        {M("QUICKEDIT_BW_NEUTRAL"), 0},
        {M("QUICKEDIT_BW_PORTRAIT"), 1},
        {M("QUICKEDIT_BW_HIGHCONTRAST"), 2},
        {M("QUICKEDIT_BW_RED"), 3},
        {M("QUICKEDIT_BW_GREEN"), 4},
        {M("QUICKEDIT_BW_INFRARED"), 5}
    };
    for (const auto& item : bwItems) {
        auto* mi = Gtk::manage(new Gtk::MenuItem(item.first));
        mi->add_events(Gdk::ENTER_NOTIFY_MASK | Gdk::POINTER_MOTION_MASK);
        const auto previewItem = [this, item]() {
            const int variant = 100 + item.second;
            if (quickPreviewVariant_ == variant && quickPreviewActive_) {
                return;
            }
            quickPreviewVariant_ = variant;
            beginQuickPreview(makeQuickBWParams(item.second), item.first);
            if (!quickPreviewActive_) {
                quickPreviewVariant_ = -1;
            }
        };
        // Crossing into a row must move the highlight as well as the preview.
        // Leaving the highlight to GtkMenu alone let the two disagree: a
        // hover-opened menu previews a row it never lit up, and when GtkMenu
        // misses the crossing outright neither happens and the row is dead
        // until the pointer leaves and comes back.
        const auto hoverItem = [mi, previewItem, ensureRowSelected]() {
            ensureRowSelected(dynamic_cast<Gtk::Menu*>(mi->get_parent()), mi);
            previewItem();
        };
        mi->signal_select().connect(previewItem);
        mi->signal_enter_notify_event().connect([hoverItem](GdkEventCrossing*) -> bool {
            hoverItem();
            return false;
        });
        mi->signal_motion_notify_event().connect([hoverItem](GdkEventMotion*) -> bool {
            hoverItem();
            return false;
        });
        mi->signal_activate().connect([this, item]() {
            applyQuickEditParams(makeQuickBWParams(item.second), item.first, true);
        });
        bwMenu->append(*mi);
    }
    bwMenu->show_all();

    auto* bwDrop = Gtk::manage(new Gtk::MenuButton());
    bwDrop->set_name("QuickEditDrop");
    bwDrop->set_image(*Gtk::manage(new RTImage("expander-open-small", Gtk::ICON_SIZE_MENU)));
    bwDrop->set_relief(Gtk::RELIEF_NONE);
    bwDrop->set_tooltip_text(M("QUICKEDIT_BW_OPTIONS"));
    bwDrop->set_halign(Gtk::ALIGN_END);
    bwDrop->set_valign(Gtk::ALIGN_END);
    bwDrop->set_size_request(24, 22);
    bwDrop->set_popup(*bwMenu);
    // Hover-open, enter-notify only (see autoDrop)
    bwDrop->add_events(Gdk::ENTER_NOTIFY_MASK);
    bwDrop->signal_enter_notify_event().connect(
        [bwDrop, isRealCrossing, widgetRootRect](GdkEventCrossing* event) -> bool {
            if (!isRealCrossing(event) || bwDrop->get_active()) {
                return false;
            }
            // Belt and braces alongside the mode check: only open when the
            // pointer really is over the arrow right now.
            int rx = 0, ry = 0, rw = 0, rh = 0;
            if (event && widgetRootRect(bwDrop, rx, ry, rw, rh)) {
                if (event->x_root < rx || event->y_root < ry
                        || event->x_root >= rx + rw || event->y_root >= ry + rh) {
                    return false;
                }
            }
            bwDrop->set_active(true);
            return false;
        });
    wireHoverMenuBehavior(bwMenu, bwDrop);

    // One split-button pattern (action | chevron), shared with the AI mask
    // chip and styled once in widgets.css (.split-button).
    const auto makeSplit = [](Gtk::Button* action, Gtk::MenuButton* drop) {
        auto* split = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
        split->set_name("QuickEditSplit");
        split->get_style_context()->add_class(GTK_STYLE_CLASS_LINKED);
        split->get_style_context()->add_class("split-button");
        split->set_hexpand(true);
        action->set_hexpand(true);
        drop->set_halign(Gtk::ALIGN_FILL);
        drop->set_valign(Gtk::ALIGN_FILL);
        drop->set_size_request(24, -1);
        split->pack_start(*action, Gtk::PACK_EXPAND_WIDGET, 0);
        split->pack_start(*drop, Gtk::PACK_SHRINK, 0);
        return split;
    };

    auto* autoSplit = makeSplit(autoButton, autoDrop);
    auto* settings = Gtk::manage(new Gtk::Button());
    settings->set_name("QuickEditDrop");
    settings->set_relief(Gtk::RELIEF_NONE);
    settings->set_size_request(24, -1);
    settings->add(*Gtk::manage(new RTImage("curve-settings", Gtk::ICON_SIZE_MENU)));
    settings->set_tooltip_text(M("QUICKEDIT_SETTINGS"));
    settings->get_accessible()->set_name(M("QUICKEDIT_SETTINGS"));
    settings->signal_clicked().connect([this]() {
        endQuickPreview();
        configureSteepAutoLook(*quickEditBar_);
    });
    autoSplit->pack_start(*settings, Gtk::PACK_SHRINK);
    autoSplit->reorder_child(*settings, 1);
    auto* bwSplit = makeSplit(bwButton, bwDrop);

    quickEditBar_->pack_start(*autoSplit, Gtk::PACK_EXPAND_WIDGET, 0);
    quickEditBar_->pack_start(*bwSplit, Gtk::PACK_EXPAND_WIDGET, 0);
    editPanel->pack_start(*quickEditBar_, Gtk::PACK_SHRINK, 0);
    editPanel->reorder_child(*quickEditBar_, 0);
}

void ToolPanelCoordinator::applyQuickEditParams(ProcParams params, const Glib::ustring& descr, bool commit)
{
    if (!ipc) {
        return;
    }

    quickPreviewFinalizeConn_.disconnect();
    quickPreviewRestoreConn_.disconnect();

    if (!commit) {
        // Hover previews must not masquerade as profile changes. Updating the
        // processor directly keeps the tool widgets and history anchored to
        // the committed state, so closing a menu cannot race a later click
        // and restore over it.
        ProcParams* target = ipc->beginUpdateParams();
        const int flags = rtengine::refreshBetween(*target, params);
        *target = std::move(params);
        ipc->endUpdateParams(flags);
        return;
    }

    toolPanelEditLog("[quickEdit] commit descr=%s film=%d expcomp=%.4f\n",
        descr.c_str(), params.filmPresets.enabled, params.toneCurve.expcomp);

    PartialProfile profile(true);
    profile.set(true);
    *(profile.pparams) = params;
    profile.pedited->locallab.spots.resize(params.locallab.spots.size(), LocallabParamsEdited::LocallabSpotEdited(true));
    profileChange(&profile, rtengine::EvProfileChanged, descr);
    profile.deleteInstance();

}

void ToolPanelCoordinator::commitGradeWheels(const ColorGradingParams& grade, const Glib::ustring& descr)
{
    gradingPreviewActive_ = false;
    PartialProfile profile(true);
    profile.set(false);
    profile.pparams->colorGrading = grade;
    ParamsEdited all(true);
    profile.pedited->colorGrading = all.colorGrading;
    // Preserve tone-curve provenance as well as its numeric values.
    profileChange(&profile, rtengine::EvProfileChanged, descr, nullptr, true);
    profile.deleteInstance();
}

struct ToolPanelCoordinator::QuickAutoResult {
    int mode;
    SteepAutoLook look;
    ProcParams source;
    ProcParams params;
};

// Every style's wheels for one photo as edited. Shared with the worker.
struct ToolPanelCoordinator::QuickWheels {
    std::mutex mutex;
    SteepAutoLook look;
    ProcParams source;
    std::vector<ColorGradingParams> grades;

    bool find(const SteepAutoLook& wanted, const ProcParams& edit, ColorGradingParams& grade)
    {
        const std::lock_guard<std::mutex> lock(mutex);
        SteepAutoLook key = wanted;
        key.style = look.style;
        const size_t style = static_cast<size_t>(wanted.style);
        if (style >= grades.size() || !(key == look) || !(edit == source)) {
            return false;
        }
        grade = grades[style];
        return true;
    }
};

void ToolPanelCoordinator::watchGradeStyles()
{
    // A combo box says nothing about the row under the pointer, so ask its
    // menu while it is open.
    GList* const attached = gtk_menu_get_for_attach_widget(GTK_WIDGET(gradeStyle_->gobj()));
    if (!attached) {
        return;
    }
    Gtk::Menu* const menu = Glib::wrap(GTK_MENU(attached->data));

    // Picking the style already shown changes nothing in the combo box, but it
    // is still a pick.
    for (auto* row : menu->get_children()) {
        if (auto* item = dynamic_cast<Gtk::MenuItem*>(row)) {
            item->signal_activate().connect([this]() { applyGradeStyle(); });
        }
    }

    menu->signal_map().connect([this, menu]() {
        gradeHover_ = -1;
        gradeHoverConn_.disconnect();
        gradeHoverConn_ = Glib::signal_timeout().connect([this, menu]() {
            const auto rows = menu->get_children();
            const auto row = std::find(rows.begin(), rows.end(), menu->get_selected_item());
            const int hovered = row == rows.end() ? -1 : int(row - rows.begin());
            if (hovered != gradeHover_) {
                gradeHover_ = hovered;
                if (hovered >= 0) {
                    previewGradeStyle(hovered);
                } else {
                    endQuickPreview();
                }
            }
            return true;
        }, 40);
    });
    menu->signal_unmap().connect([this]() {
        gradeHoverConn_.disconnect();
        endQuickPreview();
    });
}

void ToolPanelCoordinator::previewGradeStyle(int style)
{
    if (!ipc || maskModeActive_ || style < 0 || style >= int(SteepAutoLook::Style::Count)) {
        return;
    }
    auto look = steepAutoLook();
    look.style = static_cast<SteepAutoLook::Style>(style);
    look.grade = gradeAmount_->getIntValue() > 0 ? gradeAmount_->getIntValue() : 100;
    requestQuickAutoParams(1, M("QUICKEDIT_AUTOGRADE"), false, &look);
}

void ToolPanelCoordinator::applyGradeStyle()
{
    // A pick made while the last one is still being worked out waits for it.
    gradeApplyConn_.disconnect();
    gradeApplyConn_ = Glib::signal_timeout().connect([this]() {
        if (!ipc || maskModeActive_) {
            return false;
        }
        if (quickAutoEditCommitPending_) {
            return true;
        }
        if (gradeAmount_->getIntValue() <= 0) {
            gradeAmount_->setValue(100);
        }
        gradeStrength_ = gradeAmount_->getValue();
        auto look = steepAutoLook();
        look.style = static_cast<SteepAutoLook::Style>(gradeStyle_->get_active_row_number());
        look.grade = gradeAmount_->getIntValue();
        requestQuickAutoParams(1, M("QUICKEDIT_AUTOGRADE") + " · " + gradeStyle_->get_active_text(), true, &look);
        return false;
    }, 15);
}

void ToolPanelCoordinator::scaleGrade(double value)
{
    const double previous = gradeStrength_;
    gradeStrength_ = value;

    if (!ipc) {
        return;
    }

    // The widgets, not the engine: an earlier step may still be on its way.
    ProcParams params;
    ipc->getParams(&params);
    colorgrading->write(&params);
    auto& grade = params.colorGrading;

    if (!grade.enabled) {
        if (value > 0) {
            applyGradeStyle();
        }
        return;
    }

    if (!(grade == gradeScaled_)) {
        gradeBase_ = grade;
        gradeBaseStrength_ = previous > 0 ? previous : 100.0;
    }

    const double factor = value / gradeBaseStrength_;
    grade = gradeBase_;
    for (double* saturation : {&grade.shadowsSat, &grade.midtonesSat, &grade.highlightsSat, &grade.globalSat}) {
        *saturation = std::min(1.0, *saturation * factor);
    }
    for (double* level : {&grade.shadowsLum, &grade.midtonesLum, &grade.highlightsLum, &grade.globalLum}) {
        *level = std::max(-100.0, std::min(100.0, *level * factor));
    }
    colorgrading->read(&params);
    colorgrading->write(&params);
    gradeScaled_ = grade;
    panelChanged(EvColorGradingStrength, Glib::ustring::format(int(value + 0.5)));
}

void ToolPanelCoordinator::requestQuickAutoParams(int mode, const Glib::ustring& descr, bool commit,
                                                 const SteepAutoLook* wheels)
{
    if (gradingPresets_) gradingPresets_->dismiss();
    toolPanelEditLog(
        "[quickEdit] request descr=%s mode=%d commit=%d ipc=%d thumbnail=%s\n",
        descr.c_str(),
        mode,
        commit ? 1 : 0,
        ipc ? 1 : 0,
        quickAutoEditThumbnail_ ? quickAutoEditThumbnail_->getFileName().c_str() : "none");
    if (!ipc || !quickAutoEditThumbnail_ || !quickAutoEditPool_ || !quickAutoEditGeneration_) {
        return;
    }
    if (!commit && quickAutoEditCommitPending_) {
        return;
    }

    quickPreviewFinalizeConn_.disconnect();
    quickPreviewRestoreConn_.disconnect();

    ProcParams source;
    if (quickPreviewActive_) {
        source = quickPreviewRestore_;
    } else {
        ipc->getParams(&source);
    }
    if (!commit && !quickPreviewActive_) {
        quickPreviewRestore_ = source;
        quickPreviewActive_ = true;
    }

    const SteepAutoLook look = wheels ? *wheels : steepAutoLook();
    if (!wheels && quickAutoResult_ && quickAutoResult_->mode == mode
            && quickAutoResult_->look == look && quickAutoResult_->source == source) {
        quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel);
        quickAutoEditCommitPending_ = false;
        applyQuickEditParams(quickAutoResult_->params, descr, commit);
        return;
    }

    if (wheels) {
        if (!quickWheels_) {
            quickWheels_ = std::make_shared<QuickWheels>();
        }
        ProcParams edit = source;
        edit.colorGrading = ColorGradingParams();
        ColorGradingParams grade;
        if (quickWheels_->find(look, edit, grade)) {
            quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel);
            quickAutoEditCommitPending_ = false;
            if (commit) {
                commitGradeWheels(grade, descr);
                endQuickPreview();
            } else {
                source.colorGrading = grade;
                applyQuickEditParams(std::move(source), descr, false);
            }
            return;
        }
    }

    if (!quickAutoPreview_) {
        quickAutoPreview_ = std::make_shared<SteepAutoPreview>();
    }
    quickAutoEditCommitPending_ = commit;
    const unsigned generation = quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto generationState = quickAutoEditGeneration_;
    Thumbnail* const thumbnail = quickAutoEditThumbnail_;
    rtengine::StagedImageProcessor* const targetIpc = ipc;
    thumbnail->increaseRef();

    quickAutoEditPool_->push([
        this,
        generationState,
        generation,
        thumbnail,
        targetIpc,
        preview = quickAutoPreview_,
        look,
        wheelCache = wheels ? quickWheels_ : nullptr,
        source = std::move(source),
        mode,
        descr,
        commit
    ]() mutable {
        if (generationState->load(std::memory_order_acquire) != generation) {
            thumbnail->decreaseRef();
            return;
        }

        ProcParams params;
        const auto previousGrade = source.colorGrading;
        std::shared_ptr<QuickAutoResult> result;
        const bool wheelsOnly = wheelCache != nullptr;
        bool valid = true;
        if (wheelsOnly) {
            source.colorGrading = ColorGradingParams();
            valid = wheelCache->find(look, source, params.colorGrading);
            if (!valid) {
                auto grades = buildSteepAutoWheels(*thumbnail, source, look);
                {
                    // Kept even if this row was left meanwhile: the next one
                    // hovered needs the same reading.
                    const std::lock_guard<std::mutex> lock(wheelCache->mutex);
                    wheelCache->look = look;
                    wheelCache->source = source;
                    wheelCache->grades = std::move(grades);
                }
                valid = wheelCache->find(look, source, params.colorGrading);
            }
        } else {
            buildSteepAutoEditParams(
                *thumbnail,
                mode >= 3 ? SteepAutoEditMode::GradedFilm
                          : mode == 2 ? SteepAutoEditMode::GradeFilm
                          : mode == 1 ? SteepAutoEditMode::Grade : SteepAutoEditMode::Neutral,
                source,
                params, look, preview.get());
            result.reset(new QuickAutoResult{mode, look, source, params});
        }
        toolPanelEditLog(
            "[quickEdit] analyzed descr=%s commit=%d exposure=%.4f brightness=%d contrast=%d film=%s file=%s\n",
            descr.c_str(),
            commit ? 1 : 0,
            params.toneCurve.expcomp,
            params.toneCurve.brightness,
            params.toneCurve.contrast,
            params.filmPresets.enabled ? params.filmPresets.preset.c_str() : "off",
            thumbnail->getFileName().c_str());
        thumbnail->decreaseRef();

        if (generationState->load(std::memory_order_acquire) != generation) {
            return;
        }

        idle_register.add([
            this,
            generationState,
            generation,
            thumbnail,
            targetIpc,
            params = std::move(params),
            result,
            wheelsOnly,
            previousGrade,
            valid,
            descr,
            commit
        ]() mutable -> bool {
            if (generationState->load(std::memory_order_acquire) != generation
                    || !ipc
                    || ipc != targetIpc
                    || quickAutoEditThumbnail_ != thumbnail) {
                // A stale commit must still release the pending flag, or all
                // future hover previews stay blocked for this session.
                if (commit && generationState->load(std::memory_order_acquire) == generation) {
                    quickAutoEditCommitPending_ = false;
                }
                return false;
            }
            if (result) {
                quickAutoResult_.reset(new QuickAutoResult(std::move(*result)));
            }
            if (commit) {
                quickAutoEditCommitPending_ = false;
            } else if (!quickPreviewActive_) {
                return false;
            }
            if (wheelsOnly) {
                if (valid && !maskModeActive_) {
                    // A manual wheel edit made during analysis takes priority.
                    ProcParams current;
                    if (quickPreviewSource(current) && current.colorGrading == previousGrade) {
                        if (!commit) {
                            current.colorGrading = params.colorGrading;
                            applyQuickEditParams(std::move(current), descr, false);
                            return false;
                        }
                        commitGradeWheels(params.colorGrading, descr);
                    }
                }
                endQuickPreview();   // nothing was committed: back to the edit
            } else {
                applyQuickEditParams(std::move(params), descr, commit);
            }
            return false;
        });
    });
}

ProcParams ToolPanelCoordinator::makeQuickBWParams(int mode) const
{
    ProcParams pp;
    if (quickPreviewActive_) {
        pp = quickPreviewRestore_;
    } else if (ipc) {
        ipc->getParams(&pp);
    }

    pp.blackwhite.enabled = true;
    pp.blackwhite.enabledcc = true;
    pp.blackwhite.method = mode == 0 ? "Desaturation" : "ChannelMixer";
    pp.blackwhite.filter = "None";
    pp.blackwhite.setting = "RGB-Rel";
    pp.blackwhite.neutrals = 0;
    pp.blackwhite.tone = 0;
    pp.blackwhite.strength = 100;

    switch (mode) {
        case 1:
            pp.blackwhite.method = "Perceptual";
            pp.blackwhite.setting = "Portrait";
            pp.blackwhite.neutrals = 8;
            pp.blackwhite.tone = 4;
            break;
        case 2:
            pp.blackwhite.method = "ChannelMixer";
            pp.blackwhite.setting = "HighContrast";
            pp.blackwhite.neutrals = -10;
            pp.blackwhite.tone = 10;
            pp.toneCurve.contrast = std::min(100, pp.toneCurve.contrast + 8);
            break;
        case 3:
            pp.blackwhite.method = "ChannelMixer";
            pp.blackwhite.filter = "Red";
            pp.blackwhite.setting = "Panchromatic";
            pp.blackwhite.neutrals = -4;
            break;
        case 4:
            pp.blackwhite.method = "ChannelMixer";
            pp.blackwhite.filter = "Green";
            pp.blackwhite.setting = "Orthochromatic";
            pp.blackwhite.neutrals = 4;
            break;
        case 5:
            pp.blackwhite.method = "ChannelMixer";
            pp.blackwhite.filter = "Red";
            pp.blackwhite.setting = "InfraRed";
            pp.blackwhite.tone = 18;
            pp.toneCurve.contrast = std::min(100, pp.toneCurve.contrast + 5);
            break;
        default:
            break;
    }

    return pp;
}

void ToolPanelCoordinator::beginQuickPreview(const ProcParams& params, const Glib::ustring& descr)
{
    if (!ipc) {
        return;
    }
    if (!quickPreviewActive_) {
        ipc->getParams(&quickPreviewRestore_);
        quickPreviewActive_ = true;
    }
    applyQuickEditParams(params, descr, false);
}

bool ToolPanelCoordinator::quickPreviewSource(ProcParams& params) const
{
    if (!ipc) {
        return false;
    }
    if (quickPreviewActive_) {
        params = quickPreviewRestore_;
    } else {
        ipc->getParams(&params);
    }
    return true;
}

void ToolPanelCoordinator::cancelQuickPreview()
{
    endQuickPreview();
}

void ToolPanelCoordinator::endQuickPreview()
{
    quickPreviewVariant_ = -1;
    if (quickAutoEditCommitPending_) {
        return;   // the preview stays up until the committed edit replaces it
    }
    if (quickAutoEditGeneration_) {
        quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel);
    }
    if (!quickPreviewActive_) {
        return;
    }

    // A menu closes just before the clicked row reports its click. Wait for
    // that, or every click would flash the unedited photo first.
    quickPreviewRestoreConn_.disconnect();
    quickPreviewRestoreConn_ = Glib::signal_timeout().connect([this]() {
        if (!ipc || !quickPreviewActive_ || quickAutoEditCommitPending_) {
            return false;
        }
        quickPreviewActive_ = false;
        applyQuickEditParams(quickPreviewRestore_, "Preview", false);

        rtengine::StagedImageProcessor* const targetIpc = ipc;
        quickPreviewFinalizeConn_ = Glib::signal_timeout().connect(
            [this, targetIpc]() -> bool {
                if (!ipc || ipc != targetIpc) {
                    return false;
                }
                ipc->startProcessing(M_HIGHQUAL | M_MONITOR);
                return false;
            },
            kQuickPreviewHighDetailDelayMs,
            G_PRIORITY_LOW);
        return false;
    }, 50);
}

void ToolPanelCoordinator::dropQuickPreview(ProcParams* params)
{
    if (!quickPreviewActive_) {
        return;
    }
    quickPreviewActive_ = false;
    quickPreviewVariant_ = -1;
    quickPreviewRestoreConn_.disconnect();
    quickPreviewFinalizeConn_.disconnect();
    *params = quickPreviewRestore_;
}

void ToolPanelCoordinator::panelChanged(const rtengine::ProcEvent& event, const Glib::ustring& descr)
{
    if (gradingPresets_) gradingPresets_->dismiss();
    if (!ipc) {
        toolPanelEditLog("panelChanged no-ipc event=%d descr=%s\n", int(event), descr.c_str());
        deferredPanelChangePending_ = false;
        return;
    }

    noteRawLoadForegroundActivity();

    if (event == rtengine::EvCTRotate || event == rtengine::EvCTHFlip || event == rtengine::EvCTVFlip) {
        rotate->cancelAutoLevel();   // it was looking at the old orientation
    }

    // Account for the next GTK input and submission while the engine is
    // finishing the current frame. Configured delays still set the minimum.
    {
        const unsigned int passMs = rtengine::getInteractivePassMs(ipc);
        const unsigned int floorMs = rtengine::editpacing::delay(passMs);
        delayed_helper::maxDelayFloorMs().store(floorMs, std::memory_order_relaxed);

        if (rtengine::edittrace::enabled()) {
            rtengine::edittrace::logf("pacing passMs=%u floorMs=%u", passMs, floorMs);
        }
    }

    const long long guiStartUs =
        rtengine::edittrace::enabled() ? rtengine::edittrace::nowUs() : 0;

    int changeFlags = rtengine::RefreshMapper::getInstance()->getAction(event);
    toolPanelEditLog("panelChanged start event=%d flags=%d descr=%s\n", int(event), changeFlags, descr.c_str());

    ProcParams* params = ipc->tryBeginUpdateParams();
    if (!params) {
        toolPanelEditLog("panelChanged busy event=%d flags=%d\n", int(event), changeFlags);
        deferPanelChanged(event, descr);
        return;
    }

    if (quickPreviewActive_) {
        changeFlags |= rtengine::refreshBetween(*params, quickPreviewRestore_);
        dropQuickPreview(params);
    }

    if (event == rtengine::EvLocallabSpotSelected || event == rtengine::EvLocallabSpotDeleted
            || event == rtengine::EvLocallabSpotCreated || event == rtengine::EvLocallabSpotSelectedWithMask) {
        if (canvasMaskActive_ && locallab) locallab->resetSidebarHover();
        stopCanvasMask();
        hoverMaskDebounce_.disconnect();
    }

    // SpotSelection reads the chosen spot into the inspector. No global
    // widgets need writing back, and the old spot's sliders must not be
    // applied to the newly selected spot. Mixed and deferred edits still
    // go through the complete write/bridge below.
    if (event == rtengine::EvLocallabSpotSelected && maskModeActive_ && locallab
        && !hoverMaskApplied_ && hoverPreviewSpot_ < 0 && !deferredPanelChangeTimerActive_
        && pendingMaskGroupReset_.empty() && !rtengine::isPreviewShowingMask(ipc)
        && locallab->isPlainSelection(*params)) {
        hoverMaskDebounce_.disconnect();
        hoverMaskWatchdog_.disconnect();
        hoverRestoreSpot_ = -1;
        locallab->write(params);
        locallab->resetMaskVisibility();
        // Selection only moves the inspector. A real overlay transition
        // still takes the normal notification path.
        if (rtengine::endSpotSelection(ipc)) {
            hasChanged = true;
            for (auto listener : paramcListeners) {
                listener->procParamsChanged(params, event, descr);
            }
        }
        loadSpotIntoGlobalTools();
        return;
    }

    refreshMaskModeGlobals(params);

    // In mask mode, locallab tool widgets are hidden and have stale/default values.
    // Skip their write() to prevent overwriting bridged spot settings (expcomp,
    // lightness, etc.) that were set by bridgeGlobalToSpot in a previous cycle.
    // The control spot geometry (center, size, shape) is still written from the treemodel.
    if (maskModeActive_) {
        locallab->setSkipToolWrites(true);
    }

    for (auto toolPanel : toolPanels) {
        toolPanel->write(params);
    }

    if (maskModeActive_) {
        locallab->setSkipToolWrites(false);
        // At this point the global fields still contain the mask controls
        // as displayed. Reuse this write before the bridge restores globals.
        updateResetButtons(params);
        updateActiveMaskLabel(params);
    }

    // Light Effects' halation stands down while Film Lab draws its own; read()
    // only runs on loads, so a Film Lab edit has to tell it here.
    if (lighteffects) {
        lighteffects->updateFilmLabHalation(params->filmPresets);
    }

    // Manual edits establish a new center for every strip. Strip-generated
    // edits retain the existing centers so revisiting a position is absolute.
    if (!previewStripChangeSource_) {
        // One snapshot for the five of them, not a full copy each.
        const auto stripParams = std::make_shared<const ProcParams>(*params);
        PreviewStrip* strips[] = {exposureStrip_, colorStrip_, detailStrip_, effectsStrip_, bwStrip_};
        for (auto* strip : strips) {
            if (strip) strip->setCurrentParams(stripParams);
        }
    }

    // Bridge global tool values to the gradient locallab spot.
    // Only bridge when the event triggers processing that uses globals (tone curve,
    // locallab, or crop). For unrelated events (sharpening, noise reduction, monitor
    // changes), skip bridging entirely — the previous cycle's results are still valid.
    // M_LUMACURVE is in this set because the whole L* tab lives there: without
    // it the bridge never saw EvLBrightness, EvLContrast or EvLLCurve, so
    // those controls were written to the globals, reverted by the mask-mode
    // restore, and appeared to do nothing at all on the mask pane.
    // White balance and Colour Grading carry other refresh flags but are
    // bridged on the Mask pane too; once bridged, the globals they touched are
    // put back below, so the pass only needs the local-adjustment stage.
    const int eventId = event;
    const bool colourBridgeEvent = maskModeActive_
        && (eventId == rtengine::EvWBTemp || eventId == rtengine::EvWBGreen || eventId == rtengine::EvWBMethod
            || eventId == EvPreviewStripColor || eventId == rtengine::EvColorGradingShadows
            || eventId == rtengine::EvColorGradingMidtones || eventId == rtengine::EvColorGradingHighlights
            || eventId == rtengine::EvColorGradingGlobal || eventId == rtengine::EvColorGradingEnabled
            || eventId == EvColorGradingStrength
            // Sharpening refreshes with M_LUMINANCE|M_COLOR, which the flag
            // gate below never let through, so its bridge could not run.
            || eventId == rtengine::EvShrAmount || eventId == rtengine::EvShrRadius
            || eventId == rtengine::EvShrEnabled || eventId == rtengine::EvShrThresh
            || eventId == rtengine::EvShrMethod || eventId == rtengine::EvShrDRadius
            || eventId == rtengine::EvShrDAmount || eventId == rtengine::EvShrDDamping
            || eventId == rtengine::EvShrDIterations
            || eventId == rtengine::EvSHEnabled || eventId == rtengine::EvSHRadius
            || eventId == rtengine::EvSHHLTonalW || eventId == rtengine::EvSHSHTonalW
            || eventId == rtengine::EvVibranceEnabled || eventId == rtengine::EvVibranceProtectSkins
            || eventId == rtengine::EvVibranceAvoidColorShift || eventId == rtengine::EvVibrancePastSatTog
            || eventId == rtengine::EvVibrancePastSatThreshold
            || isDetailBridgeEvent(eventId)
            || isBWBridgeEvent(eventId)
            || eventId == rtengine::EvToneCurve1 || eventId == rtengine::EvToneCurve2
            || eventId == rtengine::EvToneCurveMode1 || eventId == rtengine::EvToneCurveMode2
            || eventId == rtengine::EvLLCurve
            || (eventId == rtengine::EvProfileChanged && !pendingMaskGroupReset_.empty()));
    if (colourBridgeEvent && bridgeGlobalToSpot(params, event)) {
        changeFlags = M_AUTOEXP;
    } else if ((changeFlags & (M_AUTOEXP | M_RGBCURVE | M_LUMACURVE | M_CROP))
            && bridgeGlobalToSpot(params, event)) {
        // Ensure locallab runs. For most bridgeable events (EvExpComp etc.),
        // M_AUTOEXP is already in changeFlags — this is a no-op OR.
        // For RGBCURVE-only events, this adds the locallab trigger.
        changeFlags |= M_AUTOEXP;
    }

    // When in mask mode, tool widgets show spot-local values. The write() loop
    // above wrote those into global params. Restore the saved globals so that
    // non-bridged events (color grading, denoising, etc.) don't corrupt them.
    if (maskModeActive_) {
        params->toneCurve = savedToneCurve_;
        params->vibrance = savedVibrance_;
        params->sharpening = savedSharpening_;
        params->sh = savedSH_;
        params->blackwhite = savedBlackWhite_;
        params->labCurve = savedLabCurve_;
        restoreColourMaskGlobals(*params);
    }

    // Compensate rotation on flip
    if (event == rtengine::EvCTHFlip || event == rtengine::EvCTVFlip) {
        if (fabs(params->rotate.degree) > 0.001) {
            params->rotate.degree *= -1;
            changeFlags |= rtengine::RefreshMapper::getInstance()->getAction(rtengine::EvROTDegree);
            rotate->read(params);
        }
    }

    int tr = TR_NONE;

    if (params->coarse.rotate == 90) {
        tr = TR_R90;
    } else if (params->coarse.rotate == 180) {
        tr = TR_R180;
    } else if (params->coarse.rotate == 270) {
        tr = TR_R270;
    }

    // Update "on preview" geometry
    if (event == rtengine::EvPhotoLoaded || event == rtengine::EvProfileChanged || event == rtengine::EvHistoryBrowsed || event == rtengine::EvCTRotate) {
        // updating the "on preview" geometry
        int fw, fh;
        ipc->getInitialImage()->getImageSource()->getFullSize(fw, fh, tr);
        gradient->updateGeometry(params->gradient.centerX, params->gradient.centerY, params->gradient.feather, params->gradient.degree, fw, fh);
    }

    // some transformations make the crop change for convenience
    if (event == rtengine::EvCTHFlip) {
        crop->hFlipCrop();
        crop->write(params);
    } else if (event == rtengine::EvCTVFlip) {
        crop->vFlipCrop();
        crop->write(params);
    } else if (event == rtengine::EvCTRotate) {
        crop->rotateCrop(params->coarse.rotate, params->coarse.hflip, params->coarse.vflip);
        crop->write(params);
        resize->update(params->crop.enabled, params->crop.w, params->crop.h, ipc->getFullWidth(), ipc->getFullHeight());
        resize->write(params);
        framing->update(ipc->getFullWidth(), ipc->getFullHeight());
        framing->write(params);
    } else if (event == rtengine::EvCrop) {
        resize->update(params->crop.enabled, params->crop.w, params->crop.h);
        resize->write(params);
        framing->update(ipc->getFullWidth(), ipc->getFullHeight());
        framing->write(params);
    }

    /*
     * Manage Locallab mask visibility:
     * - Mask preview is updated when choosing a mask preview method
     * - Mask preview is also updated when modifying (to avoid hiding a potentially visible mask combobox):
     *   - Color&Light invers
     *   - Exposure inversex
     *   - Shadow Highlight inverssh
     *   - Soft Light softMethod
     * - Mask preview is stopped when creating, deleting or selecting a spot
     * - Mask preview is also stopped when removing a spot or resetting all mask visibility
     */
    // A freshly created mask opens the Masking group so the user sees it;
    // the group otherwise stays collapsed until it has content.
    if (locallab && maskingGroup && event == rtengine::EvLocallabSpotCreated) {
        maskingGroup->setExpanded(true);
    }

    if (locallab && event == rtengine::EvlocallabshowmaskMethod) {
        const Locallab::llMaskVisibility maskStruc = locallab->getMaskVisibility();
        ipc->setLocallabMaskVisibility(maskStruc.previewDeltaE, maskStruc.showMaskOverlay, maskStruc.colorMask, maskStruc.colorMaskinv, maskStruc.expMask, maskStruc.expMaskinv,
                maskStruc.SHMask, maskStruc.SHMaskinv, maskStruc.vibMask, maskStruc.softMask,
                maskStruc.blMask, maskStruc.tmMask, maskStruc.retiMask, maskStruc.sharMask,
                maskStruc.lcMask, maskStruc.cbMask, maskStruc.logMask, maskStruc.maskMask, maskStruc.cieMask);
    } else if (locallab && (event == rtengine::EvLocallabSpotCreated || event == rtengine::EvLocallabSpotSelected ||
            event == rtengine::EvLocallabSpotSelectedWithMask ||
            event == rtengine::EvLocallabSpotDeleted /*|| event == rtengine::Evlocallabshowreset*/ ||
            event == rtengine::EvlocallabToolRemovedWithRefresh)) {
        stopCanvasMask();
        locallab->resetMaskVisibility();
        hoverMaskApplied_ = false;
        hoverPreviewSpot_ = -1;
        hoverRestoreSpot_ = -1;
        hoverMaskDebounce_.disconnect();
        hoverMaskWatchdog_.disconnect();
        ipc->setLocallabMaskVisibility(false, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    } else if (locallab && hoverMaskApplied_) {
        // Hover overlay is active — re-apply mask visibility so the reprocess
        // triggered by this parameter change renders the overlay with updated values.
        const Locallab::llMaskVisibility mv = locallab->getMaskVisibility();
        ipc->setLocallabMaskVisibility(mv.previewDeltaE, mv.showMaskOverlay,
            mv.colorMask, mv.colorMaskinv, mv.expMask, mv.expMaskinv,
            mv.SHMask, mv.SHMaskinv, mv.vibMask, mv.softMask,
            mv.blMask, mv.tmMask, mv.retiMask, mv.sharMask,
            mv.lcMask, mv.cbMask, mv.logMask, mv.maskMask, mv.cieMask);
    }

    toolPanelEditLog("panelChanged commit event=%d flags=%d expcomp=%.4f brightness=%d contrast=%d wbTemp=%.1f\n",
        int(event), changeFlags, params->toneCurve.expcomp, params->toneCurve.brightness,
        params->toneCurve.contrast, static_cast<double>(params->wb.temperature));

    if (rtengine::edittrace::enabled()) {
        rtengine::edittrace::logf("panelChangedGui event=%d flags=0x%x guiMs=%.1f",
                                  int(event), changeFlags,
                                  (rtengine::edittrace::nowUs() - guiStartUs) / 1000.0);
    }

    // Judge the reset buttons from these params while they are still ours.
    if (!maskModeActive_) {
        updateResetButtons(params);
    }

    ipc->endUpdateParams(changeFlags);    // starts the IPC processing

    hasChanged = true;

    for (auto paramcListener : paramcListeners) {
        paramcListener->procParamsChanged(params, event, descr);
    }

    // When spot changes in mask mode, reload spot values into global tools
    if (maskModeActive_ &&
        (event == rtengine::EvLocallabSpotSelectedWithMask ||
         event == rtengine::EvLocallabSpotSelected ||
         event == rtengine::EvLocallabSpotCreated ||
         event == rtengine::EvLocallabSpotDeleted)) {
        loadSpotIntoGlobalTools();
    }

    // Locallab spot curves are set visible if at least one photo has been loaded (to avoid
    // segfault) and locallab panel is active
    // When a new photo is loaded, Locallab spot curves need to be set visible again
const auto func =
    [this]() -> bool
    {
        if (locallab && photoLoadedOnce && modeButtonBar->getActiveMode() == EditorMode::MASK) {
            locallab->subscribe();
       }

        return false;
    };

if (event == rtengine::EvPhotoLoaded) {
    idle_register.add(func);
}

    photoLoadedOnce = true;

}

void ToolPanelCoordinator::profileChange(
    const PartialProfile* nparams,
    const rtengine::ProcEvent& event,
    const Glib::ustring& descr,
    const ParamsEdited* paramsEdited,
    bool fromLastSave
)
{
    if (gradingPresets_) gradingPresets_->dismiss();
    int fw, fh, tr;

    if (!ipc) {
        return;
    }

    const bool logProfile = toolPanelEditLogEnabled();
    const auto profileStart = std::chrono::steady_clock::now();
    auto lastStep = profileStart;
    const auto logStep =
        [&](const char* step) {
            if (!logProfile) {
                return;
            }

            const auto now = std::chrono::steady_clock::now();
            const long long stepMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastStep).count();
            const long long totalMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - profileStart).count();
            toolPanelEditLog(
                "profileChange step event=%d fromLastSave=%d step=%s stepMs=%lld totalMs=%lld\n",
                int(event), fromLastSave ? 1 : 0, step, stepMs, totalMs);
            lastStep = now;
        };

    if (logProfile) {
        toolPanelEditLog(
            "profileChange start event=%d fromLastSave=%d panels=%zu descr=%s\n",
            int(event), fromLastSave ? 1 : 0, toolPanels.size(), descr.c_str());
    }

    ProcParams *params = ipc->beginUpdateParams();
    const bool compareParams = event == rtengine::EvProfileChanged || event == rtengine::EvHistoryBrowsed;
    std::unique_ptr<ProcParams> engineParams;   // what the engine was last given
    if (compareParams) {
        engineParams.reset(new ProcParams(*params));
    }
    dropQuickPreview(params);
    logStep("begin-update");

    ProcParams *mergedParams = new ProcParams();

    // Copy the current params as default values for the fusion
    *mergedParams = *params;

    // Reset IPTC values when switching procparams from the History
    if (event == rtengine::EvHistoryBrowsed) {
        mergedParams->metadata.iptc.clear();
        mergedParams->metadata.exif.clear();
    }

    // And apply the partial profile nparams to mergedParams
    nparams->applyTo(mergedParams, fromLastSave);
    logStep("apply-profile");

    // Derive the effective changes, if it's a profile change, to prevent slow RAW rerendering if not necessary
    bool filterRawRefresh = false;

    if (event != rtengine::EvPhotoLoaded) {
        ParamsEdited pe(true);
        std::vector<rtengine::procparams::ProcParams> lParams(2);
        lParams[0] = *params;
        lParams[1] = *mergedParams;
        pe.initFrom(lParams);

        filterRawRefresh = pe.raw.isUnchanged() && pe.lensProf.isUnchanged() && pe.retinex.isUnchanged() && pe.pdsharpening.isUnchanged();
    }

    // Snapshot for the spot-only fast path below. Only history browsing can
    // take that path, so nothing else pays for the copy.
    const bool mayBeSpotOnly = (event == rtengine::EvHistoryBrowsed);
    ProcParams prevParams;
    if (mayBeSpotOnly) {
        prevParams = *params;
    }

    *params = *mergedParams;
    delete mergedParams;
    logStep("merge-params");

    tr = TR_NONE;

    if (params->coarse.rotate == 90) {
        tr = TR_R90;
    } else if (params->coarse.rotate == 180) {
        tr = TR_R180;
    } else if (params->coarse.rotate == 270) {
        tr = TR_R270;
    }

    // trimming overflowing cropped area
    ipc->getInitialImage()->getImageSource()->getFullSize(fw, fh, tr);
    crop->trim(params, fw, fh);
    logStep("crop-trim");

    // Undoing a brush stroke used to re-run the whole non-raw pipeline,
    // because EvHistoryBrowsed maps to ALL regardless of what the step
    // actually changed. When only spot entries differ, the spot refresh
    // action is exactly right — undo then costs what painting cost.
    // Whole-struct compare, so a param added later can never silently
    // slip through this path.
    bool spotOnlyChange = false;
    if (mayBeSpotOnly && !(prevParams.spot == params->spot)) {
        ProcParams probe(prevParams);
        probe.spot = params->spot;
        spotOnlyChange = (probe == *params);
    }

    std::shared_ptr<ProcParams> deferredMetadataParams;

    // Opening a photo: start the engine now instead of after ~100 panel
    // reads, the strips and the listeners (tens of ms on the GUI thread, all
    // on the switch's critical path). Everything below then reads a private
    // snapshot, so the worker never races the GUI over the engine's own
    // params — the reason the start used to sit at the very end. Engine
    // callbacks reach the GUI through idles, i.e. after this method returns,
    // so they still land after the panels have been read.
    std::unique_ptr<ProcParams> loadSnapshot;
    bool engineStarted = false;

    // Before the engine starts: it reports automatic values to these tools.
    updateAdvancedTools(*params, event == rtengine::EvPhotoLoaded);
    logStep("advanced-tools");

    if (event == rtengine::EvPhotoLoaded && !spotOnlyChange && !filterRawRefresh) {
        loadSnapshot.reset(new ProcParams(*params));
        ipc->setLocallabMaskVisibility(false, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        ipc->endUpdateParams(event);
        engineStarted = true;
        params = loadSnapshot.get();
        logStep("early-engine-start");
    }

    // updating the GUI with updated values
    for (size_t i = 0; i < toolPanels.size(); i++) {
        // The metadata panel's read() re-opens the file through Exiv2 and
        // rebuilds the whole Exif tree. Off the critical path for EVERY
        // event, not just photo load: it used to run synchronously on the
        // GTK thread for each undo/redo and profile change, stalling the
        // image update behind a metadata parse.
        if (toolPanels[i] == metadata) {
            deferredMetadataParams = std::make_shared<ProcParams>(*params);
            metadata->deferRead(deferredMetadataParams);
            continue;
        }

        const auto readStart = std::chrono::steady_clock::now();
        toolPanels[i]->read(params);
        const long long readMs = toolPanelDurationMs(readStart);

        if (logProfile && readMs > 0) {
            toolPanelEditLog(
                "profileChange tool-read event=%d index=%zu name=%s ms=%lld\n",
                int(event), i, toolPanels[i]->getToolName().c_str(), readMs);
        }

        if (event == rtengine::EvPhotoLoaded || event == rtengine::EvProfileChanged) {
            const auto curveStart = std::chrono::steady_clock::now();
            toolPanels[i]->autoOpenCurve();
            const long long curveMs = toolPanelDurationMs(curveStart);

            if (logProfile && curveMs > 0) {
                toolPanelEditLog(
                    "profileChange auto-open event=%d index=%zu name=%s ms=%lld\n",
                    int(event), i, toolPanels[i]->getToolName().c_str(), curveMs);
            }
        }
    }
    logStep("tool-reads");

    if (deferredMetadataParams && metadata) {
        const unsigned metadataGeneration = ++deferredMetadataReadGeneration_;
        idle_register.add(
            [this, deferredMetadataParams, metadataGeneration]() -> bool
            {
                if (metadata && metadataGeneration == deferredMetadataReadGeneration_) {
                    metadata->read(deferredMetadataParams.get());
                }

                return false;
            });
    }
    logStep("metadata-defer");

    if ((event == rtengine::EvPhotoLoaded || event == rtengine::EvProfileChanged) && locallab) {
        const auto locallabStart = std::chrono::steady_clock::now();
        // Reset Locallab expander visibility once per loaded profile, not once per tool.
        locallab->openAllTools();

        if (logProfile) {
            toolPanelEditLog(
                "profileChange locallab-open-all event=%d ms=%lld\n",
                int(event), toolPanelDurationMs(locallabStart));
        }
    }
    logStep("locallab-open-all");

    // Update preview strips with new params
    {
        const auto stripParams = std::make_shared<const ProcParams>(*params);
        PreviewStrip* strips[] = {exposureStrip_, colorStrip_, detailStrip_, effectsStrip_, bwStrip_};
        for (auto* strip : strips) {
            if (strip) {
                strip->setCurrentParams(stripParams);
            }
        }
    }
    logStep("preview-strips");

    if (event == rtengine::EvPhotoLoaded || event == rtengine::EvProfileChanged || event == rtengine::EvHistoryBrowsed || event == rtengine::EvCTRotate) {
        // updating the "on preview" geometry
        gradient->updateGeometry(params->gradient.centerX, params->gradient.centerY, params->gradient.feather, params->gradient.degree, fw, fh);
    }
    logStep("gradient-geometry");

    const bool maskShown = rtengine::isPreviewShowingMask(ipc);
    stopCanvasMask();
    // Reset Locallab mask visibility — overlay off by default (hover-driven)
    if (locallab) {
        locallab->resetMaskVisibility();
    }
    hoverMaskApplied_ = false;
    hoverMaskDebounce_.disconnect();
    ipc->setLocallabMaskVisibility(false, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    logStep("reset-mask-visibility");

    hasChanged = event != rtengine::EvProfileChangeNotification;

    // Only opening a photograph re-establishes what "as opened" means. Every
    // other profile change is an edit -- Auto Edit committing, a preset being
    // applied, a step browsed in history -- and taking those as the new clean
    // state is what used to leave the groups with no X to press afterwards.
    if (event == rtengine::EvPhotoLoaded) {
        captureBaseline();
    }
    updateResetButtons();
    logStep("baseline-reset-buttons");

    for (auto paramcListener : paramcListeners) {
        paramcListener->procParamsChanged(params, event, descr);
    }
    logStep("param-listeners");

    // Locallab spot curves are set visible if at least one photo has been loaded (to avoid
    // segfault) and locallab panel is active
    // When a new photo is loaded, Locallab spot curves need to be set visible again
    const auto func =
        [this]() -> bool
        {
            if (locallab && photoLoadedOnce && modeButtonBar->getActiveMode() == EditorMode::MASK) {
                locallab->subscribe();
            }

            return false;
        };

    if (event == rtengine::EvPhotoLoaded) {
        idle_register.add(func);
    }
    logStep("idle-subscribe");

    photoLoadedOnce = true;

    // Start IPC processing after profile GUI state and listeners have finished
    // consuming the update params. Starting earlier lets the worker race the
    // tail of this method during photo-load/profile-change handoff (photo
    // load avoids that race by reading a snapshot; see above).
    if (engineStarted) {
        // already running
    } else if (spotOnlyChange) {
        ipc->endUpdateParams(SPOTADJUST);
    } else if (compareParams) {
        ipc->endUpdateParams(rtengine::refreshBetween(*engineParams, *params) | (maskShown ? TONE : 0));
    } else if (filterRawRefresh) {
        ipc->endUpdateParams(rtengine::RefreshMapper::getInstance()->getAction(event) & ALLNORAW);
    } else {
        ipc->endUpdateParams(event);
    }
    logStep("end-update");
}

void ToolPanelCoordinator::setDefaults(const ProcParams* defparams)
{
    if (defparams) {
        toolDefaults_.reset(new ProcParams(*defparams));   // for tools built later
        for (auto toolPanel : toolPanels) {
            toolPanel->setDefaults(defparams);
        }
    }
}

CropGUIListener* ToolPanelCoordinator::getCropGUIListener()
{

    return crop;
}

void ToolPanelCoordinator::setDoubleExposureBrowserFilterProvider(std::function<BrowserFilter()> provider)
{
    if (doubleExposure) {
        doubleExposure->setBrowserFilterProvider(std::move(provider));
    }
}

void ToolPanelCoordinator::setDoubleExposureBrowserDirProvider(std::function<Glib::ustring()> provider)
{
    if (doubleExposure) {
        doubleExposure->setBrowserDirProvider(std::move(provider));
    }
}

void ToolPanelCoordinator::setDoubleExposureOpenPartnerHandler(std::function<void(const Glib::ustring&, const Glib::ustring&)> handler)
{
    if (doubleExposure) {
        doubleExposure->setOpenPartnerHandler(std::move(handler));
    }
}

void ToolPanelCoordinator::initImage(rtengine::StagedImageProcessor* ipc_, bool raw)
{

    ++deferredMetadataReadGeneration_;
    ipc = ipc_;
    toneCurve->disableListener();
    toneCurve->enableAll();
    toneCurve->enableListener();

    // A pick still waiting on the previous image must not land on this one.
    cancelPendingAIMaskPick();

    // The globals stashed on entering mask mode describe the photo that was
    // open then. Staying in mask mode while opening another one must not
    // stamp the first photo's tone curve, vibrance, sharpening, shadows or
    // black-and-white onto it.
    maskGlobalsValid_ = false;

    // And neither must its mask preview. That preview is session state rather
    // than a parameter -- flags on the coordinator, plus the hover bookkeeping
    // here -- and while any of it is set, dcrop renders the mask instead of
    // the photograph: black and white, colour toning, the RGB curves, the
    // channel mixer, the HSV equaliser, film simulation, vibrance and the Lab
    // curves all switched off, and iplocallab writing a = 0 over the frame.
    stopCanvasMask();
    // Left standing across an image change, the next photo opened grey with
    // every colour tool disabled, which is neither a parameter anyone could
    // see in a .pp3 nor anything a relaunch would reproduce.
    hoverMaskApplied_ = false;
    pendingHoverState_ = false;
    hoverPreviewSpot_ = -1;
    hoverMaskDebounce_.disconnect();
    hoverMaskWatchdog_.disconnect();

    if (locallab) {
        locallab->setHoverMaskOverlay(false);
    }

    if (ipc) {
        // Start the new image's processor with no mask preview, whatever the
        // panel still remembers about the last one.
        ipc->setLocallabMaskVisibility(false, false,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);

        const rtengine::FramesMetaData* pMetaData = ipc->getInitialImage()->getMetaData();
        metadata->setImageData(pMetaData);

        // A fresh coordinator starts disarmed; re-arm background Smart Mask
        // analysis when the masking pane is already the one showing.
        ipc->setSmartMaskAnalysisWanted(prevMode == EditorMode::MASK);

        if (spot) {
            const auto* data = dynamic_cast<const rtengine::FramesData*>(pMetaData);
            int sensorW = 0, sensorH = 0;
            ipc->getInitialImage()->getImageSource()->getFullSize(sensorW, sensorH);
            spot->setDustSensor(raw && data && !data->getSerialNumber().empty() ?
                data->getCamera() + "|" + data->getSerialNumber() + "|" + data->getOrientation()
                    + "|" + std::to_string(sensorW) + "x" + std::to_string(sensorH) : "");
            spot->setDustDetector([this](int maxSpots, double sensitivity) {
                return ipc ? ipc->requestDustSpots(maxSpots, sensitivity)
                           : std::shared_future<std::vector<rtengine::procparams::SpotEntry>>{};
            });
            spot->setSmartRepairProvider([this]() { return ipc ? ipc->getSmartRepairStatus() : rtengine::SmartRepairStatus{}; },
                [this]() { if (ipc) ipc->cancelSmartRepairs(); }, [this]() { if (ipc) ipc->retrySmartRepairs(); });
        }

        connectAdvancedListeners();
        ipc->setAutoExpListener(toneCurve);
        ipc->setAutoBlackListener(bayerrawexposure);
        ipc->setAutoBlackxListener(xtransrawexposure);
        ipc->setAutoBWListener(blackwhite);
        ipc->setFrameCountListener(bayerprocess);
        ipc->setFlatFieldAutoClipListener (flatfield);
        ipc->setBayerAutoContrastListener (bayerprocess);
        ipc->setXtransAutoContrastListener (xtransprocess);
        ipc->setpdSharpenAutoContrastListener (pdSharpening);
        ipc->setpdSharpenAutoRadiusListener (pdSharpening);
        ipc->setAutoWBListener(whitebalance);
        ipc->setAutoprimListener(icm);
        ipc->setAutoChromaListener(dirpyrdenoise);
        ipc->setSizeListener(crop);
        ipc->setSizeListener(resize);
        if (locallab) {
            ipc->setLocallabListener(locallab);
        }
        ipc->setImageTypeListener(this);
        ipc->setFilmNegListener(filmNegative);
        flatfield->setShortcutPath(Glib::path_get_dirname(ipc->getInitialImage()->getFileName()));
        aidenoise->setImagePath(ipc->getInitialImage()->getFileName());
        doubleExposure->setEditedFilePath(ipc->getInitialImage()->getFileName());
        locallab->setEditedFilePath(ipc->getInitialImage()->getFileName());
        aidenoise->setImProcCoordinator(ipc);

        icm->setRawMeta(raw, (const rtengine::FramesData*)pMetaData);
        lensProf->setRawMeta(raw, pMetaData);
        perspective->setMetadata(pMetaData);
    }


    toneCurve->setRaw(raw);
    hasChanged = true;
    isRawImage_ = raw;
    captureNeutralReference();
    captureBaseline();
    updateResetButtons();
}


void ToolPanelCoordinator::closeImage()
{
    ++deferredMetadataReadGeneration_;
    if (metadata) {
        metadata->setImageData(nullptr);
    }
    ++autoLevelGeneration_;
    rotate->cancelAutoLevel();
    stopCanvasMask();
    hoverMaskDebounce_.disconnect();
    if (imageArea_) imageArea_->maskDisplay.reset();
    if (gradingPresets_) gradingPresets_->dismiss();
    if (quickAutoEditGeneration_) {
        quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel);
    }
    quickAutoEditThumbnail_ = nullptr;
    quickAutoPreview_.reset();
    quickAutoResult_.reset();
    quickWheels_.reset();
    quickAutoEditCommitPending_ = false;
    quickPreviewActive_ = false;
    quickPreviewFinalizeConn_.disconnect();
    quickPreviewRestoreConn_.disconnect();
    gradeApplyConn_.disconnect();
    gradeHoverConn_.disconnect();
    deferredPanelChangePending_ = false;
    deferredPanelChangeTimerActive_ = false;
    deferredPanelChangeConn_.disconnect();
    previewStripChangeSource_ = nullptr;
    deferredPreviewStripChangeSource_ = nullptr;

    // Just disconnect — don't call stopProcessing() here.
    // The caller (EditorPanel::close) defers the blocking join
    // and destruction to a background thread.
    ipc = nullptr;
    aidenoise->setImProcCoordinator(nullptr);
}

void ToolPanelCoordinator::closeAllTools()
{
    const auto& options = App::get().options();
    for (size_t i = 0; i < options.tpOpen.size(); ++i) {
        if (i < expList.size() && expList[i]) {
            expList[i]->set_expanded(false);
        }
    }
}

void ToolPanelCoordinator::openAllTools()
{
    const auto& options = App::get().options();
    for (size_t i = 0; i < options.tpOpen.size(); ++i) {
        if (i < expList.size() && expList[i]) {
            expList[i]->set_expanded(true);
        }
    }
}

void ToolPanelCoordinator::updateToolState()
{
    const auto& options = App::get().options();
    if (options.tpOpen.empty()) {
        for (auto expander : expList) {
            if (expander) {
                expander->set_expanded(false);
            }
        }

        if (wavelet) {
            wavelet->updateToolState({});
        }
        if (retinex) {
            retinex->updateToolState({});
        }

        return;
    }

    for (size_t i = 0; i < options.tpOpen.size(); ++i) {
        if (i < expList.size() && expList[i]) {
            expList[i]->set_expanded(options.tpOpen[i]);
        }
    }

    if (options.tpOpen.size() > expList.size()) {
        const size_t sizeWavelet = options.tpOpen.size() - expList.size();

        std::vector<int> temp;

        for (size_t i = 0; i < sizeWavelet; ++i) {
            temp.push_back(options.tpOpen[i + expList.size()]);
        }

        if (wavelet) {
            wavelet->updateToolState(temp);
        }
        if (retinex) {
            retinex->updateToolState(temp);
        }
    }
}

void ToolPanelCoordinator::readOptions()
{

    crop->readOptions();

    // Apply UI complexity filtering
    applyUIComplexity(App::get().options().uiComplexity);
}

void ToolPanelCoordinator::writeOptions()
{

    crop->writeOptions();

    auto& options = App::get().mut_options();
    if (options.autoSaveTpOpen) {
        writeToolExpandedStatus(options.tpOpen);
    }
}


void ToolPanelCoordinator::writeToolExpandedStatus(std::vector<int> &tpOpen)
{
    tpOpen.clear();

    for (size_t i = 0; i < expList.size(); i++) {
        tpOpen.push_back(expList[i] && expList[i]->get_expanded());
    }

    // The sections inside these two follow the list, 11 and 1 of them.
    if (wavelet) {
        wavelet->writeOptions(tpOpen);
    } else {
        tpOpen.insert(tpOpen.end(), 11, 0);
    }
    if (retinex) {
        retinex->writeOptions(tpOpen);
    } else {
        tpOpen.push_back(0);
    }

}


void ToolPanelCoordinator::updateShowtooltipVisibility (bool showtooltip)
{
    if (locallab) {
        locallab->updateShowtooltipVisibility(showtooltip);
    }
}


void ToolPanelCoordinator::spotWBselected(int x, int y, Thumbnail* thm)
{
    if (!ipc) {
        return;
    }

//    toolBar->setTool (TOOL_HAND);
    int rect = whitebalance->getSize();
    int ww = ipc->getFullWidth();
    int hh = ipc->getFullHeight();

    if (x - rect > 0 && y - rect > 0 && x + rect < ww && y + rect < hh) {
        double temp;
        double green;
        ipc->getSpotWB(x, y, rect, temp, green);
        whitebalance->setWB(temp, green);
    }
}

void ToolPanelCoordinator::aiMaskPickSelected(int x, int y)
{
    if (toolBar) {
        // One-shot picker: hand the cursor back before anything else.
        toolBar->setTool(TMHand);
    }

#ifdef RT_AI_MASKING
    cancelPendingAIMaskPick();
    if (!locallab || !ipc || !ipc->getInitialImage()) {
        return;
    }

    aiMaskPickX_ = x;
    aiMaskPickY_ = y;
    if (completeAIMaskPick()) {
        return;
    }

    // The image has not been segmented yet: a pick can be the first thing
    // the user does on the pane, and background analysis may be switched
    // off. Ask for a one-shot analysis and finish the pick when it lands;
    // give up quietly after ~20 s (a busy GPU can push one inference past
    // 2 s, and the user may have moved on).
    ipc->requestSmartMaskAnalysis();
    aiMaskPickAttempts_ = 0;
    aiMaskPickPoll_ = Glib::signal_timeout().connect([this]() -> bool {
        if (completeAIMaskPick()) {
            return false;
        }
        if (++aiMaskPickAttempts_ >= 100) {
            aiMaskPickX_ = aiMaskPickY_ = -1;
            return false;
        }
        return true;
    }, 200);
#endif
}

bool ToolPanelCoordinator::completeAIMaskPick()
{
#ifdef RT_AI_MASKING
    if (aiMaskPickX_ < 0 || aiMaskPickY_ < 0 || !locallab || !ipc || !ipc->getInitialImage()) {
        aiMaskPickX_ = aiMaskPickY_ = -1;
        return true;
    }

    const std::string imageId = ipc->getInitialImage()->getFileName().raw();
    auto& cache = rtengine::AIMaskCache::getInstance();
    if (!cache.hasCachedMasks(imageId)) {
        return false;
    }

    const int classIndex = cache.getDominantClassAt(imageId, aiMaskPickX_, aiMaskPickY_);
    const int fullW = cache.getFullWidth();
    const int fullH = cache.getFullHeight();
    const int pickX = aiMaskPickX_;
    const int pickY = aiMaskPickY_;
    aiMaskPickX_ = aiMaskPickY_ = -1;
    if (classIndex >= 0) {
        if (rtengine::SamSelector::getInstance().available() && fullW > 0 && fullH > 0) {
            // Mask the object that was clicked, not every pixel of its class:
            // the click rides along as a SAM prompt in the spot's paint.
            rtengine::MaskPaint paint;
            rtengine::MaskStroke prompt;
            prompt.kind = rtengine::MaskStroke::Kind::POINT;
            prompt.add = true;
            prompt.points.push_back({(pickX + 0.5) / fullW, (pickY + 0.5) / fullH});
            paint.strokes.push_back(prompt);
            locallab->createAIMaskSpot(classIndex, paint.encode());
        } else {
            locallab->createAIMaskSpot(classIndex);
        }
    }
#endif
    return true;
}

void ToolPanelCoordinator::cancelPendingAIMaskPick()
{
    aiMaskPickPoll_.disconnect();
    aiMaskPickX_ = aiMaskPickY_ = -1;
}

void ToolPanelCoordinator::pointColorSelected(int x, int y, Thumbnail* thm)
{
    if (!ipc) {
        return;
    }

    int ww = ipc->getFullWidth();
    int hh = ipc->getFullHeight();

    if (x > 3 && y > 3 && x + 3 < ww && y + 3 < hh) {
        float h, s, v;
        ipc->getSpotHSV(x, y, 3, h, s, v);
        pointcolor->addTargetFromPick(h, s, v);
    }

    toolBar->setTool(TMHand);
}

void ToolPanelCoordinator::sharpMaskSelected(bool sharpMask)
{
    if (!ipc) {
        return;
    }

    ipc->beginUpdateParams();
    ipc->endUpdateParams (ipc->setSharpMask(sharpMask));
}

int ToolPanelCoordinator::getSpotWBRectSize() const
{
    return whitebalance->getSize();
}

void ToolPanelCoordinator::cropSelectionReady()
{
    toolBar->setTool (TMHand);

    if (!ipc) {
        return;
    }
}

void ToolPanelCoordinator::rotateSelectionReady(double rotate_deg, Thumbnail* thm)
{
    toolBar->setTool (TMHand);

    if (!ipc) {
        return;
    }

    if (rotate_deg != 0.0) {
        rotate->straighten (rotate_deg);
    }
}

ToolBar* ToolPanelCoordinator::getToolBar() const
{
    return toolBar;
}

CropGUIListener* ToolPanelCoordinator::startCropEditing(Thumbnail* thm)
{
    return crop;
}

void ToolPanelCoordinator::autoCropRequested()
{

    if (!ipc) {
        return;
    }

    int x1, y1, x2, y2, w, h;
    ipc->getAutoCrop(crop->getRatio(), x1, y1, w, h);
    x2 = x1 + w - 1;
    y2 = y1 + h - 1;
    crop->cropInit(x1, y1, w, h);
    crop->cropResized(x1, y1, x2, y2);
    crop->cropManipReady();
}

const rtengine::RawImage* ToolPanelCoordinator::getDF()
{
    if (!ipc) {
        return nullptr;
    }

    const rtengine::FramesMetaData *imd = ipc->getInitialImage()->getMetaData();

    if (imd) {
        int iso = imd->getISOSpeed();
        double shutter = imd->getShutterSpeed();
        std::string maker(imd->getMake());
        std::string model(imd->getModel());
        time_t timestamp = imd->getDateTimeAsTS();

        return rtengine::DFManager::getInstance().searchDarkFrame(maker, model, iso, shutter, timestamp);
    }

    return nullptr;
}

rtengine::RawImage* ToolPanelCoordinator::getFF()
{
    if (!ipc) {
        return nullptr;
    }

    const rtengine::FramesMetaData *imd = ipc->getInitialImage()->getMetaData();

    if (imd) {
        // int iso = imd->getISOSpeed();              temporarily removed because unused
        // double shutter = imd->getShutterSpeed();   temporarily removed because unused
        double aperture = imd->getFNumber();
        double focallength = imd->getFocalLen();
        std::string maker(imd->getMake());
        std::string model(imd->getModel());
        std::string lens(imd->getLens());
        time_t timestamp = imd->getDateTimeAsTS();

        return rtengine::ffm.searchFlatField(maker, model, lens, focallength, aperture, timestamp);
    }

    return nullptr;
}

Glib::ustring ToolPanelCoordinator::GetCurrentImageFilePath()
{
    if (!ipc) {
        return "";
    }

    return ipc->getInitialImage()->getFileName();
}

void ToolPanelCoordinator::straightenRequested()
{

    if (!ipc) {
        return;
    }

    toolBar->setTool(TMStraighten);
}

void ToolPanelCoordinator::requestAutoLevel()
{
    const unsigned generation = ++autoLevelGeneration_;
    auto* const source = ipc ? dynamic_cast<rtengine::ImageSource*>(ipc->getInitialImage()) : nullptr;
    std::function<rtengine::PerspectiveCorrection::AutoLevelResult()> detect;

    if (source && quickAutoEditPool_) {
        rtengine::procparams::ProcParams params;
        ipc->getParams(&params);
        detect = rtengine::PerspectiveCorrection::prepareAutoLevel(source, &params);
    }

    if (!detect) {
        rotate->finishAutoLevel(false, 0.0);
        return;
    }

    quickAutoEditPool_->push([this, generation, detect]() {
        rtengine::PerspectiveCorrection::AutoLevelResult result;
        try {
            result = detect();
        } catch (const std::exception& e) {
            toolPanelEditLog("auto level failed: %s\n", e.what());
        }
        idle_register.add([this, generation, result]() -> bool {
            // Another photo, or a newer request, has its own answer coming.
            if (ipc && generation == autoLevelGeneration_) {
                rotate->finishAutoLevel(result.success, result.angle);
            }
            return false;
        });
    });
}

bool ToolPanelCoordinator::autoLevelRequested(double& correction)
{
    correction = 0.0;
    if (!ipc) {
        return false;
    }

    rtengine::ImageSource *src = dynamic_cast<rtengine::ImageSource *>(ipc->getInitialImage());
    if (!src) {
        return false;
    }

    rtengine::procparams::ProcParams params;
    ipc->getParams(&params);
    const auto result = rtengine::PerspectiveCorrection::autoLevel(src, &params);
    if (!result.success) {
        return false;
    }

    correction = result.angle;
    return true;
}

void ToolPanelCoordinator::autoPerspRequested (bool corr_pitch, bool corr_yaw, double& rot, double& pitch, double& yaw, const std::vector<rtengine::ControlLine> *lines)
{
    if (!(ipc && (corr_pitch || corr_yaw))) {
        return;
    }

    rtengine::ImageSource *src = dynamic_cast<rtengine::ImageSource *>(ipc->getInitialImage());
    if (!src) {
        return;
    }

    rtengine::procparams::ProcParams params;
    ipc->getParams(&params);

    // If focal length or crop factor are undetermined, use the defaults.
    if (params.perspective.camera_focal_length <= 0) {
        params.perspective.camera_focal_length =
            PerspectiveParams::DEFAULT_CAMERA_FOCAL_LENGTH;
    }
    if (params.perspective.camera_crop_factor <= 0) {
        params.perspective.camera_crop_factor =
            PerspectiveParams::DEFAULT_CAMERA_CROP_FACTOR;
    }

    auto res = rtengine::PerspectiveCorrection::autocompute(src, corr_pitch, corr_yaw, &params, src->getMetaData(), lines);
    rot = res.angle;
    pitch = res.pitch;
    yaw = res.yaw;
}

double ToolPanelCoordinator::autoDistorRequested()
{
    if (!ipc) {
        return 0.0;
    }

    return rtengine::ImProcFunctions::getAutoDistor(ipc->getInitialImage()->getFileName(), 400);
}

void ToolPanelCoordinator::spotWBRequested(int size)
{

    if (!ipc) {
        return;
    }

    toolBar->setTool(TMSpotWB);
}

void ToolPanelCoordinator::pointColorPickRequested()
{
    if (!ipc) {
        return;
    }

    toolBar->setTool(TMPointColorPick);
}

void ToolPanelCoordinator::cropSelectRequested()
{

    if (!ipc) {
        return;
    }

    toolBar->setTool(TMCropSelect);
}

void ToolPanelCoordinator::controlLineEditModeChanged(bool active)
{
    if (!ipc) {
        return;
    }

    if (active) {
        toolBar->setTool(TMPerspective);
    }
}

void ToolPanelCoordinator::saveInputICCReference(const Glib::ustring& fname, bool apply_wb)
{
    if (ipc) {
        ipc->saveInputICCReference(fname, apply_wb);
    }
}

void ToolPanelCoordinator::updateCurveBackgroundHistogram(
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
)
{
    if (colorappearance) {
        colorappearance->updateCurveBackgroundHistogram(histToneCurve, histLCurve, histCCurve, histLCAM,  histCCAM, histRed, histGreen, histBlue, histLuma, histLRETI);
    }
    toneCurve->updateCurveBackgroundHistogram(histToneCurve, histLCurve, histCCurve,histLCAM,  histCCAM, histRed, histGreen, histBlue, histLuma, histLRETI);
    lcurve->updateCurveBackgroundHistogram(histToneCurve, histLCurve, histCCurve, histLCAM, histCCAM, histRed, histGreen, histBlue, histLuma, histLRETI);
    rgbcurves->updateCurveBackgroundHistogram(histToneCurve, histLCurve, histCCurve, histLCAM, histCCAM, histRed, histGreen, histBlue, histLuma, histLRETI);
    if (retinex) {
        retinex->updateCurveBackgroundHistogram(histToneCurve, histLCurve, histCCurve, histLCAM, histCCAM, histRed, histGreen, histBlue, histLuma, histLRETI);
    }
}

void ToolPanelCoordinator::applyPreviewStripVisibility()
{
    const int hidden = App::get().options().hiddenPreviewStrips;
    PreviewStrip* const strips[] = {exposureStrip_, colorStrip_, detailStrip_, effectsStrip_, bwStrip_};

    for (int i = 0; i < 5; ++i) {
        PreviewStrip* strip = strips[i];
        if (!strip) {
            continue;
        }
        const bool shown = !(hidden & (1 << i));
        // no_show_all, or a later show_all() of the group brings it back.
        strip->set_no_show_all(!shown);
        if (shown && !strip->get_visible()) {
            strip->show();
            strip->regenerateThumbnails();
        } else if (!shown) {
            strip->hide();
        }
    }
}

void ToolPanelCoordinator::showPreviewStripMenu(GdkEventButton* event)
{
    previewStripMenu_.reset(new Gtk::Menu());

    auto* title = Gtk::manage(new Gtk::MenuItem(M("TP_PREVIEWSTRIPS_MENU")));
    title->set_sensitive(false);
    previewStripMenu_->append(*title);

    const auto& groupKeys = steep::editorvisibility::groups;
    const int hidden = App::get().options().hiddenPreviewStrips;

    for (int i = 0; i < 5; ++i) {
        auto* item = Gtk::manage(new Gtk::CheckMenuItem(M(groupKeys[i])));
        item->set_active(!(hidden & (1 << i)));
        item->signal_toggled().connect([this, item, i]() {
            int& mask = App::get().mut_options().hiddenPreviewStrips;
            mask = item->get_active() ? (mask & ~(1 << i)) : (mask | (1 << i));
            try {
                Options::saveAsync();
            } catch (Options::Error& error) {
                std::cerr << "Failed to save options: " << error.get_msg() << std::endl;
            }
            steep::editorvisibility::stripsChanged().emit();
        });
        previewStripMenu_->append(*item);
    }

    previewStripMenu_->show_all();
    previewStripMenu_->popup_at_pointer(reinterpret_cast<GdkEvent*>(event));
}

void ToolPanelCoordinator::foldAllButOne(Gtk::Box* parent, FoldableToolPanel* openedSection)
{

    for (auto toolPanel : toolPanels) {
        if (toolPanel->getParent() != nullptr) {
            ToolPanel* currentTP = toolPanel;

            if (currentTP->getParent() == parent) {
                // Section in the same tab, we unfold it if it's not the one that has been clicked
                if (currentTP != openedSection) {
                    currentTP->setExpanded(false);
                } else {
                    if (!currentTP->getExpanded()) {
                        currentTP->setExpanded(true);
                    }
                }
            }
        }
    }

    // Auto-scroll to the opened section so it's visible
    if (openedSection && openedSection->getExpander()) {
        MyExpander* exp = openedSection->getExpander();
        // Find the parent ScrolledWindow and scroll to show the expander
        Gtk::Widget* widget = exp;
        while (widget) {
            Gtk::ScrolledWindow* sw = dynamic_cast<Gtk::ScrolledWindow*>(widget->get_parent());
            if (sw) {
                // Use idle callback to scroll after layout is complete
                Glib::signal_idle().connect_once([exp, sw]() {
                    int x, y;
                    if (exp->translate_coordinates(*sw, 0, 0, x, y)) {
                        auto vadj = sw->get_vadjustment();
                        if (vadj) {
                            vadj->set_value(vadj->get_value() + y);
                        }
                    }
                });
                break;
            }
            widget = widget->get_parent();
        }
    }
}

void ToolPanelCoordinator::applyUIComplexity(int complexityLevel)
{
    // Define which tools are visible at each complexity level.
    // Beginner: essential tools only (~12)
    // Standard: most tools except advanced (Retinex, ColorAppearance, Wavelet) and Locallab
    // Expert: all tools (default)

    static const std::unordered_set<Tool, ScopedEnumHash> beginnerTools = {
        Tool::WHITE_BALANCE,
        Tool::TONE_CURVE,
        Tool::SHADOWS_HIGHLIGHTS,
        Tool::VIBRANCE,
        Tool::SHARPENING_TOOL,
        Tool::DIR_PYR_DENOISE,
        Tool::CROP_TOOL,
        Tool::RESIZE_TOOL,
        Tool::LENS_PROF,
        Tool::FILM_SIMULATION,
        Tool::DEHAZE,
        Tool::FATTAL,
    };

    static const std::unordered_set<Tool, ScopedEnumHash> advancedOnlyTools = {
        Tool::RETINEX_TOOL,
        Tool::COLOR_APPEARANCE,
        Tool::WAVELET,
        Tool::LOCALLAB,
        Tool::DIR_PYR_EQUALIZER,
        Tool::EPD,
        Tool::COMPRESSGAMUT_TOOL,
    };

    // All Tool enum values for iteration
    static const std::vector<Tool> allTools = {
        Tool::TONE_CURVE, Tool::SHADOWS_HIGHLIGHTS, Tool::TONE_EQUALIZER,
        Tool::IMPULSE_DENOISE, Tool::DEFRINGE_TOOL, Tool::COMPRESSGAMUT_TOOL,
        Tool::SPOT, Tool::DIR_PYR_DENOISE, Tool::EPD,
        Tool::SHARPENING_TOOL, Tool::LOCAL_CONTRAST, Tool::SHARPEN_EDGE,
        Tool::SHARPEN_MICRO, Tool::L_CURVE, Tool::RGB_CURVES,
        Tool::COLOR_TONING, Tool::COLOR_GRADING, Tool::LENS_GEOM, Tool::LENS_PROF,
        Tool::DISTORTION, Tool::ROTATE, Tool::VIBRANCE,
        Tool::COLOR_APPEARANCE, Tool::WHITE_BALANCE, Tool::VIGNETTING,
        Tool::RETINEX_TOOL, Tool::GRADIENT, Tool::LOCALLAB,
        Tool::PC_VIGNETTE, Tool::PERSPECTIVE, Tool::CA_CORRECTION,
        Tool::CH_MIXER, Tool::BLACK_WHITE, Tool::RESIZE_TOOL,
        Tool::PR_SHARPENING, Tool::FRAMING, Tool::CROP_TOOL,
        Tool::ICM, Tool::WAVELET, Tool::DIR_PYR_EQUALIZER,
        Tool::HSV_EQUALIZER, Tool::POINT_COLOR, Tool::TEXTURE, Tool::CLARITY,
        Tool::GRAIN, Tool::LIGHT_EFFECTS, Tool::FILM_PRESETS, Tool::FILM_SIMULATION, Tool::SOFT_LIGHT,
        Tool::DEHAZE, Tool::DOUBLE_EXPOSURE, Tool::SENSOR_BAYER, Tool::SENSOR_XTRANS,
        Tool::BAYER_PROCESS, Tool::XTRANS_PROCESS, Tool::BAYER_PREPROCESS,
        Tool::PREPROCESS, Tool::DARKFRAME_TOOL, Tool::FLATFIELD_TOOL,
        Tool::RAW_CA_CORRECTION, Tool::RAW_EXPOSURE, Tool::PREPROCESS_WB,
        Tool::BAYER_RAW_EXPOSURE, Tool::XTRANS_RAW_EXPOSURE, Tool::FATTAL,
        Tool::FILM_NEGATIVE, Tool::PD_SHARPENING,
    };

    for (const auto& tool : allTools) {
        // Spot and Locallab are always visible on the Mask page
        if (tool == Tool::SPOT || tool == Tool::LOCALLAB) continue;
        // These show only while a photo uses them, whatever the level.
        if (findAdvancedTool(tool)) continue;

        FoldableToolPanel* panel = getFoldableToolPanel(tool);
        if (!panel) continue;

        bool visible = true;

        if (complexityLevel == Options::UI_BEGINNER) {
            visible = beginnerTools.count(tool) > 0;
        } else if (complexityLevel == Options::UI_STANDARD) {
            visible = advancedOnlyTools.count(tool) == 0;
        }
        // UI_EXPERT: all visible

        if (visible) {
            panel->show();
        } else {
            panel->hide();
        }
    }
}

void ToolPanelCoordinator::updateToolLocations(
    const std::vector<Glib::ustring> &favorites, bool cloneFavoriteTools)
{
    // Update favorite tool panels list (kept for legacy compatibility)
    favoritesToolPanels.clear();
    for (const auto &favorite_name : favorites) {
        Tool tool;
        try {
            tool = getToolFromName(favorite_name.raw());
        } catch (const std::out_of_range &e) {
            if (rtengine::settings->verbose) {
                std::cerr
                    << "Unrecognized favorite tool \"" << favorite_name << "\""
                    << std::endl;
            }
            continue;
        }
        if (isFavoritable(tool)) {
            if (FoldableToolPanel* const panel = getFoldableToolPanel(tool)) {
                favoritesToolPanels.push_back(panel);
            }
        }
    }
}

bool ToolPanelCoordinator::handleShortcutKey(GdkEventKey* event)
{
    bool alt = event->state & GDK_MOD1_MASK;

    if (alt) {
        switch (event->keyval) {
            case GDK_KEY_p:
                modeButtonBar->setActiveMode(EditorMode::PRESETS);
                return true;

            case GDK_KEY_e:
                modeButtonBar->setActiveMode(EditorMode::EDIT);
                return true;

            case GDK_KEY_t:
            case GDK_KEY_c:
                modeButtonBar->setActiveMode(EditorMode::CROPPING);
                return true;

            case GDK_KEY_r:
            case GDK_KEY_o:
                modeButtonBar->setActiveMode(EditorMode::MASK);
                return true;
        }
    }

    return false;
}

void ToolPanelCoordinator::updateVScrollbars(bool hide)
{
    GThreadLock lock; // All GUI access from idle_add callbacks or separate thread HAVE to be protected
    Gtk::PolicyType policy = hide ? Gtk::POLICY_NEVER : Gtk::POLICY_AUTOMATIC;
    editPanelSW->set_policy         (Gtk::POLICY_NEVER, policy);
    transformPanelSW->set_policy    (Gtk::POLICY_NEVER, policy);
    locallabPanelSW->set_policy     (Gtk::POLICY_NEVER, policy);

    for (auto currExp : expList) {
        if (currExp) {
            currExp->updateVScrollbars(hide);
        }
    }
}

void ToolPanelCoordinator::updateTPVScrollbar(bool hide)
{
    updateVScrollbars(hide);
}

void ToolPanelCoordinator::toolDeselected(ToolMode tool)
{
    if (tool == TMPerspective) {
        perspective->requestApplyControlLines();
        perspective->setDragEditMode(false);
    }
    if (tool == TMPerspectiveGrid) {
        perspective->setGridEditMode(false);
    }
}

void ToolPanelCoordinator::expandTransformSection(Gtk::Box* content, SectionHeader* header)
{
    if (content && !content->get_visible()) {
        content->set_no_show_all(false);
        content->show_all();
        content->set_no_show_all(true);
        if (header) {
            header->setExpanded(true);
        }
    }
}

void ToolPanelCoordinator::toolSelected(ToolMode tool)
{
    GThreadLock lock; // All GUI access from idle_add callbacks or separate thread HAVE to be protected

    // Block mode signal to prevent recursive callbacks
    modeconn.block(true);

    switch (tool) {
        case TMCropSelect: {
            toolBar->blockEditDeactivation(false);
            crop->setExpanded(true);
            modeButtonBar->setActiveMode(EditorMode::CROPPING);
            modeChanged(EditorMode::CROPPING);
            break;
        }

        case TMSpotWB: {
            toolBar->blockEditDeactivation(false);
            whitebalance->setExpanded(true);
            modeButtonBar->setActiveMode(EditorMode::EDIT);
            modeChanged(EditorMode::EDIT);
            break;
        }

        case TMStraighten: {
            toolBar->blockEditDeactivation(false);
            rotate->setExpanded(true);
            modeButtonBar->setActiveMode(EditorMode::CROPPING);
            modeChanged(EditorMode::CROPPING);
            break;
        }

        case TMPerspective: {
            toolBar->blockEditDeactivation(false);
            perspective->setDragEditMode(true);
            perspective->setExpanded(true);
            expandTransformSection(perspSectionContent_, perspSectionHeader_);
            modeButtonBar->setActiveMode(EditorMode::CROPPING);
            modeChanged(EditorMode::CROPPING);
            break;
        }

        case TMPerspectiveGrid: {
            toolBar->blockEditDeactivation(false);
            perspective->setGridEditMode(true);
            perspective->setExpanded(true);
            expandTransformSection(perspSectionContent_, perspSectionHeader_);
            modeButtonBar->setActiveMode(EditorMode::CROPPING);
            modeChanged(EditorMode::CROPPING);
            break;
        }

        default:
            break;
    }

    modeconn.block(false);
}

void ToolPanelCoordinator::editModeSwitchedOff()
{
    if (editDataProvider) {
        editDataProvider->switchOffEditMode();
    }
}

void ToolPanelCoordinator::dirSelected(const Glib::ustring& dirname, const Glib::ustring& openfile)
{
    if (flatfield) {
        flatfield->setShortcutPath(dirname);
    }
}

void ToolPanelCoordinator::setProcessingActivity(bool inProcessing)
{
    // Only the Spot tool needs this today: its smart tools run for seconds
    // and show a busy cursor until their result lands.
    if (spot) {
        spot->setProcessingActive(inProcessing);
    }
}

void ToolPanelCoordinator::setEditProvider(EditDataProvider *provider)
{
    editDataProvider = provider;
    stopCanvasMask();
    imageArea_ = dynamic_cast<ImageArea*>(provider);

    for (size_t i = 0; i < toolPanels.size(); i++) {
        toolPanels.at(i)->setEditProvider(provider);
    }
}

void ToolPanelCoordinator::setLevelingGridCallback(std::function<void(bool)> cb)
{
    rotate->setLevelingGridCallback(std::move(cb));
}

bool ToolPanelCoordinator::getFilmNegativeSpot(rtengine::Coord spot, int spotSize, RGB &refInput, RGB &refOutput)
{
    return ipc && ipc->getFilmNegativeSpot(spot.x, spot.y, spotSize, refInput, refOutput);
}


void ToolPanelCoordinator::setProgressListener(rtengine::ProgressListener *pl)
{
    metadata->setProgressListener(pl);
}

FoldableToolPanel *ToolPanelCoordinator::getFoldableToolPanel(Tool tool) const
{
    switch (tool) {
        case Tool::TONE_CURVE:
            return toneCurve;
        case Tool::SHADOWS_HIGHLIGHTS:
            return shadowshighlights;
        case Tool::TONE_EQUALIZER:
            return toneEqualizer;
        case Tool::IMPULSE_DENOISE:
            return impulsedenoise;
        case Tool::AI_DENOISE:
            return aidenoise;
        case Tool::DEFRINGE_TOOL:
            return defringe;
        case Tool::COMPRESSGAMUT_TOOL:
            return compressgamut;
        case Tool::SPOT:
            return spot;
        case Tool::DIR_PYR_DENOISE:
            return dirpyrdenoise;
        case Tool::EPD:
            return epd;
        case Tool::SHARPENING_TOOL:
            return sharpening;
        case Tool::LOCAL_CONTRAST:
            return localContrast;
        case Tool::SHARPEN_EDGE:
            return sharpenEdge;
        case Tool::SHARPEN_MICRO:
            return sharpenMicro;
        case Tool::L_CURVE:
            return lcurve;
        case Tool::RGB_CURVES:
            return rgbcurves;
        case Tool::COLOR_TONING:
            return colortoning;
        case Tool::COLOR_GRADING:
            return colorgrading;
        case Tool::LENS_GEOM:
            return lensgeom;
        case Tool::LENS_PROF:
            return lensProf;
        case Tool::DISTORTION:
            return distortion;
        case Tool::ROTATE:
            return rotate;
        case Tool::VIBRANCE:
            return vibrance;
        case Tool::COLOR_APPEARANCE:
            return colorappearance;
        case Tool::WHITE_BALANCE:
            return whitebalance;
        case Tool::VIGNETTING:
            return vignetting;
        case Tool::RETINEX_TOOL:
            return retinex;
        case Tool::GRADIENT:
            return gradient;
        case Tool::LOCALLAB:
            return locallab;
        case Tool::PC_VIGNETTE:
            return pcvignette;
        case Tool::PERSPECTIVE:
            return perspective;
        case Tool::CA_CORRECTION:
            return cacorrection;
        case Tool::CH_MIXER:
            return chmixer;
        case Tool::BLACK_WHITE:
            return blackwhite;
        case Tool::RESIZE_TOOL:
            return resize;
        case Tool::PR_SHARPENING:
            return prsharpening;
        case Tool::FRAMING:
            return framing;
        case Tool::CROP_TOOL:
            return crop;
        case Tool::ICM:
            return icm;
        case Tool::WAVELET:
            return wavelet;
        case Tool::DIR_PYR_EQUALIZER:
            return dirpyrequalizer;
        case Tool::HSV_EQUALIZER:
            return hsvequalizer;
        case Tool::POINT_COLOR:
            return pointcolor;
        case Tool::TEXTURE:
            return texture;
        case Tool::CLARITY:
            return clarity;
        case Tool::GRAIN:
            return grain;
        case Tool::LIGHT_EFFECTS:
            return lighteffects;
        case Tool::LENS_BLUR:
            return lensblur;
        case Tool::FILM_PRESETS:
            return filmPresets;
        case Tool::FILM_SIMULATION:
            return filmSimulation;
        case Tool::SOFT_LIGHT:
            return softlight;
        case Tool::DEHAZE:
            return dehaze;
        case Tool::DOUBLE_EXPOSURE:
            return doubleExposure;
        case Tool::SENSOR_BAYER:
            return sensorbayer;
        case Tool::SENSOR_XTRANS:
            return sensorxtrans;
        case Tool::BAYER_PROCESS:
            return bayerprocess;
        case Tool::XTRANS_PROCESS:
            return xtransprocess;
        case Tool::BAYER_PREPROCESS:
            return bayerpreprocess;
        case Tool::PREPROCESS:
            return preprocess;
        case Tool::DARKFRAME_TOOL:
            return darkframe;
        case Tool::FLATFIELD_TOOL:
            return flatfield;
        case Tool::RAW_CA_CORRECTION:
            return rawcacorrection;
        case Tool::RAW_EXPOSURE:
            return rawexposure;
        case Tool::PREPROCESS_WB:
            return preprocessWB;
        case Tool::BAYER_RAW_EXPOSURE:
            return bayerrawexposure;
        case Tool::XTRANS_RAW_EXPOSURE:
            return xtransrawexposure;
        case Tool::FATTAL:
            return fattal;
        case Tool::FILM_NEGATIVE:
            return filmNegative;
        case Tool::PD_SHARPENING:
            return pdSharpening;
    };
    assert(false);
    return nullptr;
}

FoldableToolPanel *ToolPanelCoordinator::getFoldableToolPanel(const ToolTree &toolTree) const
{
    return getFoldableToolPanel(toolTree.id);
}

void ToolPanelCoordinator::setThumbnail(Thumbnail* thm)
{
    if (quickAutoEditGeneration_) {
        quickAutoEditGeneration_->fetch_add(1, std::memory_order_acq_rel);
    }
    quickAutoEditThumbnail_ = thm;
    quickAutoPreview_.reset();
    quickAutoResult_.reset();
    quickWheels_.reset();
    quickAutoEditCommitPending_ = false;
    toolPanelEditLog(
        "[quickEdit] thumbnail=%s\n",
        thm ? thm->getFileName().c_str() : "none");
    PreviewStrip* strips[] = {exposureStrip_, colorStrip_, detailStrip_, effectsStrip_, bwStrip_};
    for (auto* strip : strips) {
        if (strip) {
            strip->setThumbnail(thm);
        }
    }
}

void ToolPanelCoordinator::captureBaseline()
{
    // Capture what write() actually produces as the "clean" state.
    // This handles quirks like Camera WB writing camera metadata temp
    // instead of ProcParams default temp.
    ProcParams bp;
    for (auto toolPanel : toolPanels) {
        toolPanel->write(&bp);
    }
    baselineParams_ = bp;
}

void ToolPanelCoordinator::resetGroupToNeutral(
    std::initializer_list<ToolPanel*> panels, PreviewStrip* strip)
{
    const ProcParams& neutral = neutralReference();

    for (ToolPanel* panel : panels) {
        if (!panel) {
            continue;
        }
        panel->disableListener();
        panel->read(&neutral);
        panel->enableListener();
    }

    if (strip) {
        strip->resetScrubber();
    }

    // On the Mask pane the widgets show the selected mask's values, so the
    // group's reset X resets that mask. It used to neutralise the photo's
    // stashed globals instead: one click on the Mask pane wiped the whole
    // photo's grade while the mask kept its own values. The bridge applies
    // it, after the tools write, so nothing stale lands on top.
    if (maskModeActive_) {
        if (!maskGlobalsValid_ && ipc) {
            ProcParams live;
            ipc->getParams(&live);
            refreshMaskModeGlobals(&live);
        }
        pendingMaskGroupReset_.assign(panels.begin(), panels.end());
    }

    // panelChanged re-reads every panel and settles the group's X itself. If
    // some part of the group did not actually come back, the X stays lit and
    // says so, rather than being hidden by hand while the edit is still there.
    panelChanged(rtengine::EvProfileChanged, M("GENERAL_CHANGED"));
    pendingMaskGroupReset_.clear();    // never left for a later profile load
}

void ToolPanelCoordinator::captureNeutralReference()
{
    // The photograph with nothing on it. Not "the state it was opened in":
    // a photo opened after Auto Edit ran on it, or with a preset already
    // applied, arrives edited, and taking that as clean is what used to make
    // the group X vanish exactly when there was most to undo.
    //
    // The default processing profile is what the application itself would have
    // applied had no profile existed, so it is the honest zero -- and using it
    // rather than a bare ProcParams means a user who has set their own raw
    // default does not see every group permanently marked as edited.
    ProcParams profile;

    if (const ProcParams* def =
            ProfileStore::getInstance()->getDefaultProcParams(isRawImage_)) {
        profile = *def;
    }

    // Cached by value rather than by the store's pointer. Saving or renaming
    // any preset re-parses the whole profile store, which deletes and rebuilds
    // the very object the default profile points at -- and the allocator
    // usually hands back the same address, so a pointer check would report a
    // hit and keep serving a reference built from the profile as it was before
    // the edit. Comparing the profile itself costs one struct compare per
    // photo opened, against a read and a write over twenty-odd panels.
    if (neutralValid_ && isRawImage_ == neutralIsRaw_ && profile == neutralSource_) {
        // The round trip below depends on nothing else about this photograph:
        // the one value that IS per-photo, camera white balance, is excluded
        // from the comparison and re-derived by the panel on reset.
        return;
    }

    // Put the profile through the panels and take it back out.
    //
    // Several controls do not store what they show: highlight compression is
    // minus a fifth of its slider and comes back quantised, camera white
    // balance is read off the file rather than out of the profile. Compared
    // field by field against what write() produces, a stored profile never
    // matches itself, and every group would sit there reporting an edit that
    // does not exist. Round-tripping states the reference in the panels' own
    // vocabulary, which is the vocabulary the comparison is made in.
    //
    // Safe here and only here: initImage runs before the photograph's own
    // profile is loaded, so these widgets are about to be overwritten anyway.
    // Only the panels the groups actually compare are cycled -- Locallab in
    // particular must not be torn down and rebuilt for a measurement.
    const std::vector<ToolPanel*> panels = groupToolPanels();

    for (ToolPanel* panel : panels) {
        if (!panel) {
            continue;
        }
        panel->disableListener();
        panel->read(&profile);
        panel->enableListener();
    }

    ProcParams roundTripped;

    for (ToolPanel* panel : panels) {
        if (panel) {
            panel->write(&roundTripped);
        }
    }

    neutralParams_ = roundTripped;
    neutralSource_ = std::move(profile);
    neutralIsRaw_ = isRawImage_;
    neutralValid_ = true;
}

std::vector<ToolPanel*> ToolPanelCoordinator::groupToolPanels() const
{
    // Every panel whose parameters a tool group's X judges and restores.
    return {
        // Light
        toneCurve, shadowshighlights, rgbcurves,
        // Black & white
        blackwhite,
        // Colour
        whitebalance, vibrance, hsvequalizer, colorgrading, pointcolor,
        // Detail
        sharpening, dirpyrdenoise, dehaze,
        // Effects
        texture, clarity, grain, lighteffects, lensblur, pcvignette,
        filmPresets, doubleExposure, softlight,
        // Spot removal
        spot,
    };
}

namespace {

rtengine::procparams::WBEntry::Type wbMethodType(const Glib::ustring& method)
{
    for (const auto& entry : rtengine::procparams::WBParams::getWbEntries()) {
        if (entry.ppLabel == method) {
            return entry.type;
        }
    }

    // WhiteBalance::read falls back to Camera for a method it does not know.
    return rtengine::procparams::WBEntry::Type::CAMERA;
}

// White balance the user did not choose.
//
// Some of what sits in WBParams never came from the profile and cannot survive
// a trip through the panel, so comparing it field by field reports an edit
// nobody made. Which fields those are depends on the method, and
// WhiteBalance::read is the authority: Camera takes temperature and tint off
// the file and pins the equaliser to 1, the auto methods have the engine
// measure them and push them into the sliders, and a named preset takes its
// temperature from the entry table. Only under Custom is every number one
// that somebody typed.
rtengine::procparams::WBParams wbAsChosen(const rtengine::procparams::WBParams& wb)
{
    using Type = rtengine::procparams::WBEntry::Type;

    rtengine::procparams::WBParams out = wb;

    // Not a setting at all: a file-format marker, stamped to 0 or 1 when a
    // sidecar written by an older release is read. Left in the comparison it
    // reported the Colour group as edited on every legacy photo, permanently.
    out.compat_version = 0;

    switch (wbMethodType(out.method)) {
        case Type::CAMERA:
            out.temperature = 0;
            out.green = 0.0;
            out.equal = 0.0;
            break;

        case Type::AUTO:
            out.temperature = 0;
            out.green = 0.0;
            break;

        case Type::CUSTOM:
            break;

        default:
            // A named preset's temperature is the table's, but its tint is
            // still the user's and read()/write() carry that faithfully.
            out.temperature = 0;
            break;
    }

    return out;
}

bool wbDiffers(const rtengine::procparams::WBParams& a,
               const rtengine::procparams::WBParams& b)
{
    return !(wbAsChosen(a) == wbAsChosen(b));
}

bool toneCurveDiffers(const rtengine::procparams::ToneCurveParams& a,
                      const rtengine::procparams::ToneCurveParams& b)
{
    rtengine::procparams::ToneCurveParams x = a;
    rtengine::procparams::ToneCurveParams y = b;

    // Bookkeeping rather than a setting, and asymmetric besides: ICMPanel::write
    // forces it false on every pass over the tool panels, so the side of the
    // comparison built from all of them can never carry it, and the Light group
    // would sit permanently lit with an X that could not clear itself.
    x.fromHistMatching = false;
    y.fromHistMatching = false;

    return !(x == y);
}

}  // namespace

void ToolPanelCoordinator::updateResetButtons(const ProcParams* written)
{
    if (!ipc) return;
    if (!lightGroup) return;
    if (suppressResetUpdate_) return;

    // During a control edit use the panel values before the mask bridge.
    // Only callers without a live write need a fresh set of parameters.
    std::unique_ptr<ProcParams> ownWrite;
    if (!written) {
        ownWrite.reset(new ProcParams());
        for (auto toolPanel : toolPanels) {
            toolPanel->write(ownWrite.get());
        }
        written = ownWrite.get();
    }
    const ProcParams& current = *written;

    // Tool groups are judged against the unedited photograph, geometry against
    // the file as it was opened. An edit is an edit whoever made it -- Auto
    // Edit, a preset, or the user in a previous session -- and each group's X
    // is the only way to take that group's share of it back off.
    const ProcParams& n = neutralParams_;
    const ProcParams& b = baselineParams_;

    // Light group: toneCurve + shadowshighlights + rgbcurves.
    // This is where most of Auto Edit's brightening lands: exposure
    // compensation, brightness, black point, highlight compression and the
    // master RGB curve.
    bool lightDirty = toneCurveDiffers(current.toneCurve, n.toneCurve)
                   || !(current.sh == n.sh)
                   || !(current.rgbCurves == n.rgbCurves);
    lightGroup->setResetVisible(lightDirty);

    bool bwDirty = !(current.blackwhite == n.blackwhite);
    bwGroup->setResetVisible(bwDirty);

    // Color group: wb + vibrance + hsvequalizer + colorgrading + pointcolor.
    // Colour grading carries per-zone luminance, so Auto Edit lightens here too.
    bool wbDirty = wbDiffers(current.wb, n.wb);
    bool vibDirty = !(current.vibrance == n.vibrance);
    bool hsvDirty = !(current.hsvequalizer == n.hsvequalizer);
    bool cgDirty = !(current.colorGrading == n.colorGrading);
    bool pcDirty = !(current.pointcolor == n.pointcolor);
    bool colorDirty = wbDirty || vibDirty || hsvDirty || cgDirty || pcDirty;
    colorGroup->setResetVisible(colorDirty);

    // Detail group: sharpening + dirpyrdenoise + dehaze
    bool detailDirty = !(current.sharpening == n.sharpening)
                    || !(current.dirpyrDenoise == n.dirpyrDenoise)
                    || !(current.dehaze == n.dehaze);
    detailGroup->setResetVisible(detailDirty);

    // Effects group: texture + clarity + grain + lens blur + pcvignette + filmPresets + softlight.
    // Film Lab applies its own exposure and print curve, the last place Auto
    // Edit can change how bright the picture reads.
    bool effectsDirty = !(current.texture == n.texture)
                     || !(current.clarity == n.clarity)
                     || !(current.grain == n.grain)
                     || !(current.lightEffects == n.lightEffects)
                     || !(current.lensBlur == n.lensBlur)
                     || !(current.pcvignette == n.pcvignette)
                     || !(current.filmPresets == n.filmPresets)
                     || !(current.doubleExposure == n.doubleExposure)

                     || !(current.softlight == n.softlight);
    effectsGroup->setResetVisible(effectsDirty);

    bool spotDirty = !(current.spot == n.spot);
    spotGroup->setResetVisible(spotDirty);

    // Guarded at the call site: this runs on every slider tick, and the
    // sub-struct comparisons below walk the tone and RGB curve vectors.
    if (toolPanelEditLogEnabled()) {
        toolPanelEditLog(
            "[groupReset] light=%d(tone=%d sh=%d rgb=%d) bw=%d color=%d(wb=%d vib=%d hsv=%d cg=%d pc=%d)"
            " detail=%d(sharp=%d denoise=%d dehaze=%d) effects=%d spot=%d\n",
            lightDirty ? 1 : 0,
            toneCurveDiffers(current.toneCurve, n.toneCurve) ? 1 : 0,
            (current.sh == n.sh) ? 0 : 1,
            (current.rgbCurves == n.rgbCurves) ? 0 : 1,
            bwDirty ? 1 : 0,
            colorDirty ? 1 : 0, wbDirty ? 1 : 0, vibDirty ? 1 : 0, hsvDirty ? 1 : 0,
            cgDirty ? 1 : 0, pcDirty ? 1 : 0,
            detailDirty ? 1 : 0,
            (current.sharpening == n.sharpening) ? 0 : 1,
            (current.dirpyrDenoise == n.dirpyrDenoise) ? 0 : 1,
            (current.dehaze == n.dehaze) ? 0 : 1,
            effectsDirty ? 1 : 0, spotDirty ? 1 : 0);
    }

    // Masking group — dirty when any spots exist in the control panel.
    // Can't use locallab->write() (doesn't populate spots on a fresh ProcParams)
    // and can't use ipc->beginUpdateParams() (interferes with processing pipeline).
    // Query the control panel's treemodel directly via Locallab's expsettings.
    bool maskingDirty = locallab && locallab->getSpotCount() > 0;
    maskingGroup->setResetVisible(maskingDirty);

    // Crop section: crop + rotate
    if (cropResetBtn_) {
        bool cropDirty = !(current.crop == b.crop)
                      || !(current.rotate == b.rotate);
        if (cropDirty) {
            cropResetBtn_->set_no_show_all(false);
            cropResetBtn_->set_visible(true);
            cropResetBtn_->show_all();
        } else {
            cropResetBtn_->set_visible(false);
            cropResetBtn_->set_no_show_all(true);
        }
    }

    // Perspective section
    if (perspResetBtn_) {
        bool perspDirty = !(current.perspective == b.perspective);
        if (perspDirty) {
            perspResetBtn_->set_no_show_all(false);
            perspResetBtn_->set_visible(true);
            perspResetBtn_->show_all();
        } else {
            perspResetBtn_->set_visible(false);
            perspResetBtn_->set_no_show_all(true);
        }
    }
}
