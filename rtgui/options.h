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

#include <set>
#include <vector>
#if defined __has_include
#if __has_include(<gtkmm/enums.h>)
#include <gtkmm/enums.h>
#else
#include <gtkmm-3.0/gtkmm/enums.h>
#endif
#else
#include <gtkmm/enums.h>
#endif
#include "rtengine/rtapp.h"
#include "rtengine/settings.h"
#include <exception>

#define STARTUPDIR_CURRENT 0
#define STARTUPDIR_HOME    1
#define STARTUPDIR_CUSTOM  2
#define STARTUPDIR_LAST    3

#define THEMEREGEXSTR      "^(.+)\\.css$"

// Default processing profile to use for Raw images
#define DEFPROFILE_RAW      "Neutral"
// Default bundled profile name to use for Standard images
#define DEFPROFILE_IMG      "Neutral"
// Profile name to use for internal values' profile
#define DEFPROFILE_INTERNAL "Neutral"
// Special name for the Dynamic profile
#define DEFPROFILE_DYNAMIC  "Dynamic"

struct ExternalEditor {
    ExternalEditor();
    ExternalEditor(const Glib::ustring &name, const Glib::ustring &command, bool native_command, const Glib::ustring &icon_serialized);
    Glib::ustring name;
    Glib::ustring command;
    bool native_command;
    Glib::ustring icon_serialized;

    bool operator==(const ExternalEditor & other) const;
    bool operator!=(const ExternalEditor & other) const;
};

struct SaveFormat {
    SaveFormat(
        const Glib::ustring& _format,
        int _png_bits,
        int _jpeg_quality,
        int _jpeg_sub_samp,
        int _tiff_bits,
        bool _tiff_float,
        bool _tiff_uncompressed,
        bool _big_tiff,
        bool _save_params
    ) :
        format(_format),
        pngBits(_png_bits),
        jpegQuality(_jpeg_quality),
        jpegSubSamp(_jpeg_sub_samp),
        tiffBits(_tiff_bits),
        tiffFloat(_tiff_float),
        tiffUncompressed(_tiff_uncompressed),
        bigTiff(_big_tiff),
        saveParams(_save_params)
    {
    }
    SaveFormat(
        const Glib::ustring& _format,
        int _png_bits,
        int _tiff_bits,
        bool _tiff_float
    ) :
        SaveFormat(
            _format,
            _png_bits,
            90,
            2,
            _tiff_bits,
            _tiff_float,
            true,
            false,
            true
        )
    {
    }
    SaveFormat() :
        SaveFormat("jpg", 8, 8, false)
    {
    }

    Glib::ustring format;
    int pngBits;
    int jpegQuality;
    int jpegSubSamp;  // 1=best compression, 3=best quality
    int tiffBits;
    bool tiffFloat;
    bool tiffUncompressed;
    bool bigTiff;
    bool saveParams;
};

struct WatermarkOptions {
    bool enabled = false;
    Glib::ustring text;
    Glib::ustring fontFamily = "Sans";
    int fontSize = 48;
    bool fontBold = false;
    bool fontItalic = false;
    int sizeMode = 1;        // 0=fixed pt, 1=% of short edge
    double sizePercent = 3.0;
    double textR = 1, textG = 1, textB = 1, textA = 1;
    double opacity = 1.0;
    bool strokeEnabled = true;
    double strokeR = 0, strokeG = 0, strokeB = 0, strokeA = 1;
    double strokeWidth = 2.0;
    bool shadowEnabled = false;
    double shadowR = 0, shadowG = 0, shadowB = 0, shadowA = 0.5;
    double shadowOffsetX = 3, shadowOffsetY = 3, shadowBlur = 3;
    int position = 8;        // 0-8 (TL/TC/TR/CL/C/CR/BL/BC/BR), default BR
    int marginX = 20, marginY = 20;
    double rotation = 0;
    // Logo/photo shown with (or instead of) the text. It shares the stroke,
    // shadow, opacity, position, margin and rotation settings above.
    bool imageEnabled = false;
    Glib::ustring imagePath;
    int imagePlacement = 0;      // 0=left of text, 1=right, 2=above, 3=below
    double imageSizePercent = 6.0; // height, as % of the photo's short edge
    int imageGap = 8;            // px between logo and text
};

enum ThFileType {FT_Invalid = -1, FT_None = 0, FT_Raw = 1, FT_Jpeg = 2, FT_Tiff = 3, FT_Png = 4, FT_Custom = 5, FT_Tiff16 = 6, FT_Png16 = 7, FT_Custom16 = 8};
enum PPLoadLocation {PLL_Cache = 0, PLL_Input = 1};
enum CPBKeyType {CPBKT_TID = 0, CPBKT_NAME = 1, CPBKT_TID_NAME = 2};
enum prevdemo_t {PD_Sidecar = 1, PD_Fast = 0};

namespace Glib
{

class KeyFile;

}

class Options
{
public:
    class Error: public std::exception
    {
    public:
        explicit Error (const Glib::ustring &msg): msg_ (msg) {}
        const char *what() const throw() override
        {
            return msg_.c_str();
        }
        const Glib::ustring &get_msg() const throw()
        {
            return msg_;
        }

    private:
        Glib::ustring msg_;
    };

private:
    enum class DefProfError : short {
        defProfRawMissing        = 1 << 0,
        bundledDefProfRawMissing = 1 << 1,
        defProfImgMissing        = 1 << 2,
        bundledDefProfImgMissing = 1 << 3
    };
    short defProfError;
    Glib::ustring userProfilePath;
    Glib::ustring globalProfilePath;
    bool checkProfilePath (Glib::ustring &path);
    bool checkDirPath (Glib::ustring &path, Glib::ustring errString);
    void updatePaths();
    int getString (const char* src, char* dst);
    void error (int line);
    /**
     * Safely reads a directory from the configuration file and only applies it
     * to the provided destination variable if there is a non-empty string in
     * the configuration.
     *
     * @param keyFile file to read configuration from
     * @param section name of the section in the configuration file
     * @param entryName name of the entry in the configuration file
     * @param destination destination variable to store to
     * @return @c true if @p destination was changed
     */
    bool safeDirGet (const Glib::KeyFile& keyFile, const Glib::ustring& section,
                     const Glib::ustring& entryName, Glib::ustring& destination);

public:
    enum class NavigatorUnit {
        PERCENT,
        R0_255,
        R0_1,
        _COUNT
    };

    enum class ScopeType {
        NONE = -1,
        HISTOGRAM,
        HISTOGRAM_RAW,
        PARADE,
        VECTORSCOPE_HC,
        VECTORSCOPE_HS,
        WAVEFORM
    };

    bool savesParamsAtExit;
    SaveFormat saveFormat, saveFormatBatch;
    WatermarkOptions watermark;
    bool exportMaxSizeEnabled;  // cap the pixel size of exported images
    int exportMaxLongEdge;      // long-edge cap in pixels
    Glib::ustring savePathTemplate;
    Glib::ustring savePathFolder;
    bool saveUsePathTemplate;
    Glib::ustring defProfRaw;
    Glib::ustring defProfImg;
    Glib::ustring dateFormat;
    // Debounce between a slider moving and the engine being asked to
    // reprocess. max is the one that matters during a continuous drag: the
    // min timer keeps being reset by incoming motion, so max sets the update
    // rate the user actually sees. Kept comfortably below the pipeline's own
    // per-edit cost, because the engine coalesces anything it cannot keep up
    // with -- over-driving it is free, under-driving it is visible.
    static constexpr int kAdjusterMinDelayDefault = 4;
    static constexpr int kAdjusterMaxDelayDefault = 12;
    int adjusterMinDelay;
    /// Type scale for the Edit pane's setting pills (right-click the Edit mode button).
    double adjusterPillScale;
    /// Put photos with no lens correction (or a stale manual one) on automatic matching.
    bool lensProfDefaultAuto;
    int adjusterMaxDelay;
    int  startupDir;
    Gtk::SortType dirBrowserSortType;
    // Folder tree order: 0 by name, 1 by the date in the folder name (newest
    // first), 2 by that date oldest first. Undated folders follow, by name.
    int folderOrder;
    Glib::ustring startupPath;
    Glib::ustring profilePath; // can be an absolute or relative path; depending on this value, bundled profiles may not be found
    bool useBundledProfiles;   // only used if multiUser == true
    Glib::ustring lastCopyMovePath;
    Glib::ustring loadSaveProfilePath;
    Glib::ustring lastSaveAsPath;
    int saveAsDialogWidth;
    int saveAsDialogHeight;
    int toolPanelWidth;
    int browserToolPanelWidth;
    int browserToolPanelHeight;
    bool browserToolPanelOpened;
    bool browserDirPanelOpened;
    bool editorFilmStripOpened;
    int historyPanelWidth;
    int windowX;
    int windowY;
    int windowWidth;
    int windowHeight;
    bool windowMaximized;
    int windowMonitor;
    int meowMonitor;
    bool meowMaximized;
    int meowWidth;
    int meowHeight;
    int meowX;
    int meowY;
    int detailWindowWidth;
    int detailWindowHeight;
    // The (most recent) detail window as last left open, so it reopens in
    // the next session. Position is a fraction of the image area; the anchor
    // is the spot of the photo it showed, as a fraction of the image size.
    bool detailWindowOpen;
    double detailWindowPosX;
    double detailWindowPosY;
    double detailWindowAnchorX;
    double detailWindowAnchorY;
    double detailWindowZoom;
    int dirBrowserWidth;
    int dirBrowserHeight;
    int albumPanelHeight;    // manual album sidebar height set by dragging its header; -1 = auto
    bool albumPanelCollapsed;
    bool browserTitleShowFullPath;  // browser title shows the full path instead of the folder name
    bool browserTitlePinToEditor;   // browser title also shown above the editor filmstrip
    bool filmstripAtBottom;         // filmstrip below the image instead of above it
    bool reduceMotion;              // skip UI animations (steep::motion + GTK revealers/stacks)
    bool showGlobalScopeUnfilteredWarning;  // warn before an unfiltered global-scope scan
    int preferencesWidth;
    int preferencesHeight;
    bool lastShowAllExif;
    int lastScale;
    int panAccelFactor;
    int lastCropSize;
    Glib::ustring fontFamily;    // RT's main font family
    int fontSize;                // RT's main font size (units: pt)
    Glib::ustring CPFontFamily;  // ColorPicker font family
    int CPFontSize;              // ColorPicker font size (units: pt)
    bool fbOnlyRaw;
    bool fbShowDateTime;
    bool fbShowBasicExif;
    bool fbShowExpComp;
    bool fbShowHidden;
    bool folderPreviews;         // a strip of photos under each folder in the folder tree
    int  folderPreviewCount;     // 1..5 photos in that strip
    int  folderPreviewSize;      // 0 small, 1 medium, 2 large, 3 extra large tiles
    bool folderPreviewsPreferRated; // starred/picked photos first, spread through the folder
    // Folder tree row details (right-click menu): photo count and the
    // rating / flag / reject / colour-label chips.
    bool folderShowCount;
    bool folderShowStars;
    bool folderShowFlags;
    bool folderShowRejects;
    bool folderShowLabels;
    bool filmstripRatingStars;   // the editor's rating palette shows the stars
    bool filmstripRatingLabels;  // ... and the colour labels
    int  hiddenPreviewStrips;    // edit pane preview strips hidden: bit 0 exposure, 1 color, 2 detail, 3 effects, 4 B&W
    int  fbArrangement;
    NavigatorUnit navRGBUnit;
    NavigatorUnit navHSVUnit;
    bool multiUser;
    static Glib::ustring rtdir;
    Glib::ustring version;
    int thumbSize, thumbSizeTab, thumbSizeQueue;
    bool browserHideRejects;        // standing "hide rejected photos" preference
    bool beforeAfterSnug;           // before/after images butt against the center divider
    int autoCullFocusTolerance;     // 0-100, higher = stricter focus culling
    int autoCullExposureTolerance;  // 0-100, higher = stricter exposure culling
    bool sameThumbSize;     // Will use only one thumb size for the file browser and the single editor tab, and avoid recomputing them
    bool showHistory;
    bool editorShowLeftSidebar;  // user's last left-sidebar choice in edit view (default collapsed)
    int showFilePanelState; // 0: normal, 1: maximized, 2: normal, 3: hidden
    bool showInfo;
    bool mainNBVertical;  // main notebook vertical tabs?
    bool showClippedHighlights;
    bool showClippedShadows;
    int highlightThreshold;
    int shadowThreshold;
    bool blinkClipped;
    int bgcolor;
    Glib::ustring language;
    bool languageAutoDetect;
    Glib::ustring theme;
    static Glib::ustring cacheBaseDir;
    bool autoSuffix;
    bool forceFormatOpts;
    int saveMethodNum;
    bool saveParamsFile;
    bool saveParamsCache;
    PPLoadLocation paramsLoadLocation;
    bool procQueueEnabled;
    Glib::ustring gimpDir;
    Glib::ustring psDir;
    Glib::ustring customEditorProg;
    std::vector<ExternalEditor> externalEditors;
    int externalEditorIndex;
    Glib::ustring CPBPath; // Custom Profile Builder's path
    CPBKeyType CPBKeys; // Custom Profile Builder's key type
    int editorToSendTo;
    enum EditorOutDir {
        EDITOR_OUT_DIR_TEMP,
        EDITOR_OUT_DIR_CURRENT,
        EDITOR_OUT_DIR_CUSTOM
    };
    EditorOutDir editor_out_dir; // output directory for "open in external editor"
    Glib::ustring editor_custom_out_dir;
    bool editor_float32;
    bool editor_bypass_output_profile;

    int maxThumbnailHeight;
    int maxThumbnailWidth;
    std::size_t maxCacheEntries;
    int thumbInterp; // 0: nearest, 1: bilinear

    std::vector<std::string> knownExtensions = {
        "3fr", "arw", "arq", "cr2",  "cr3", "crf", "crw",  "dcr", "dng",
        "fff", "iiq", "jpg", "jpeg", "jxl", "kdc", "mef",  "mos", "mrw",
        "nef", "nrw", "orf", "ori",  "pef", "png", "raf",  "raw", "rw2",
        "rwl", "rwz", "sr2", "srf",  "srw", "tif", "tiff", "x3f"};

    std::vector<Glib::ustring> parseExtensions;   // List containing all extensions type
    std::vector<int> parseExtensionsEnabled;      // List of bool to retain extension or not
    std::vector<Glib::ustring> parsedExtensions;  // List containing all retained extensions (lowercase)
    std::set<std::string> parsedExtensionsSet;  // Set containing all retained extensions (lowercase)
    std::vector<Glib::ustring> defaultFiletypeFilter; // Startup file-type filter (uppercase)
    bool browseRecursive;
    // Multi-folder views (global scope, sub-folder browsing) group thumbnails
    // under a coloured heading per source folder, in the grid and filmstrip.
    bool browserGroupByFolder;
    bool globalGroupByDate;      // global view: month groups instead of folder groups
    int browseRecursiveDepth;
    int browseRecursiveMaxDirs;
    bool browseRecursiveFollowLinks;
    std::vector<int> tpOpen;
    bool autoSaveTpOpen;
    //std::vector<int> crvOpen;
    std::vector<int> baBehav;
    rtengine::Settings rtSettings;
    bool showtooltip;
    std::vector<Glib::ustring> favoriteDirs;
    // Directory cleanup: when two copies of a photo carry different edits,
    // the copy in one of these folders wins.
    std::vector<Glib::ustring> cleanupPreferFolders;
    std::vector<Glib::ustring> hiddenDriveRoots;
    std::vector<Glib::ustring> renameTemplates;
    bool renameUseTemplates;
    bool internalThumbIfUntouched;
    // Upgrade untouched RAW thumbnails from the camera's embedded preview to
    // a render through the default profile (what the editor shows) once the
    // cheap first pass is on screen. Off keeps the embedded preview forever.
    bool processedRawPreviews;
    bool overwriteOutputFile;
    bool confirmDeleteFiles;
    int complexity;
    int spotmet;
    bool toolPanelSoloMode;

    enum UIComplexity {
        UI_BEGINNER = 0,
        UI_STANDARD = 1,
        UI_EXPERT = 2
    };
    int uiComplexity;

    bool inspectorWindow; // open inspector in separate window
    bool zoomOnScroll;    // translate scroll events to zoom

    std::vector<double> thumbnailZoomRatios;
    bool overlayedFileNames;
    bool filmStripOverlayedFileNames;
    bool showFileNames;
    bool filmStripShowFileNames;
    bool tabbedUI;
    bool rememberZoomAndPan;
    int multiDisplayMode;  // 0=none, 1=Edit panels on other display
    std::vector<double> cutOverlayBrush;  // Red;Green;Blue;Alpha , all ranging 0..1
    std::vector<double> navGuideBrush;  // Red;Green;Blue;Alpha , all ranging 0..1

    Glib::ustring sndBatchQueueDone;
    Glib::ustring sndLngEditProcDone;
    double sndLngEditProcDoneSecs;  // Minimum processing time seconds till the sound is played
    bool sndEnable;

    int histogramPosition;  // 0=disabled, 1=left pane, 2=right pane
    bool histogramRed, histogramGreen, histogramBlue;
    bool histogramLuma, histogramChroma;
    bool histogramBar;
    int histogramHeight;
    int rgbCurveSize;
    int histogramDrawMode;
    ScopeType histogramScopeType;
    bool histogramShowOptionButtons;
    float histogramTraceBrightness;
    bool FileBrowserToolbarSingleRow;
    bool hideTPVScrollbar;
    int whiteBalanceSpotSize;
    int curvebboxpos; // 0=above, 1=right, 2=below, 3=left

    bool showFilmStripToolBar;

    // cropping options
    int cropPPI;
    enum CropGuidesMode { CROP_GUIDE_NONE, CROP_GUIDE_FRAME, CROP_GUIDE_FULL };
    CropGuidesMode cropGuides;
    bool cropAutoFit;

    // Other options

    // Maximum zoom
    enum class MaxZoom: int {
      PERCENTS_100 = 0,
      PERCENTS_200,
      PERCENTS_300,
      PERCENTS_400,
      PERCENTS_500,
      PERCENTS_600,
      PERCENTS_700,
      PERCENTS_800,
      PERCENTS_1600,
    };
    MaxZoom maxZoomLimit;

    // Performance options
    Glib::ustring clutsDir;
    int rgbDenoiseThreadLimit; // maximum number of threads for the denoising tool ; 0 = use the maximum available
    int maxInspectorBuffers;   // maximum number of buffers (i.e. images) for the Inspector feature
    int inspectorDelay;
    int clutCacheSize;
    bool filledProfile;  // Used as reminder for the ProfilePanel "mode"
    std::vector<Glib::ustring> presetFavorites;  // virtual paths ("${G}/Cinema/Quiet Teal"), in the order they were starred
    prevdemo_t prevdemo; // Demosaicing method used for the <100% preview
    bool serializeTiffRead;
    bool measure;
    size_t chunkSizeAMAZE;
    size_t chunkSizeCA;
    size_t chunkSizeRCD;
    size_t chunkSizeRGB;
    size_t chunkSizeXT;
    bool menuGroupRank;
    bool menuGroupLabel;
    bool menuGroupFileOperations;
    bool menuGroupProfileOperations;
    bool menuGroupExtProg;

    // ICC Profile Creator
    Glib::ustring ICCPC_primariesPreset;
    double ICCPC_redPrimaryX;
    double ICCPC_redPrimaryY;
    double ICCPC_greenPrimaryX;
    double ICCPC_greenPrimaryY;
    double ICCPC_bluePrimaryX;
    double ICCPC_bluePrimaryY;
    Glib::ustring ICCPC_gammaPreset;
    double ICCPC_gamma;
    double ICCPC_slope;
    Glib::ustring ICCPC_profileVersion;
    Glib::ustring ICCPC_illuminant;
    Glib::ustring ICCPC_description;
    Glib::ustring ICCPC_copyright;
    bool ICCPC_appendParamsToDesc;

    // AI Denoise (RawRefinery) paths
    Glib::ustring rawrefineryPath;  // Path to rawrefinery_cli.py or rawrefinery_cli executable
    Glib::ustring pythonPath;       // Path to python interpreter for rawrefinery

    // MCP Server
    bool mcpAutoStart;  // Auto-start MCP server when RawTherapee launches

    // fast export options
    bool fastexport_bypass_sharpening;
    bool fastexport_bypass_sharpenEdge;
    bool fastexport_bypass_sharpenMicro;
    //bool fastexport_bypass_lumaDenoise;
    //bool fastexport_bypass_colorDenoise;
    bool fastexport_bypass_defringe;
    bool fastexport_bypass_dirpyrDenoise;
    bool fastexport_bypass_dirpyrequalizer;
    bool fastexport_bypass_wavelet;
    Glib::ustring fastexport_raw_bayer_method;
    //bool fastexport_bypass_raw_bayer_all_enhance;
    bool fastexport_bypass_raw_bayer_dcb_iterations;
    bool fastexport_bypass_raw_bayer_dcb_enhance;
    bool fastexport_bypass_raw_bayer_lmmse_iterations;
    bool fastexport_bypass_raw_bayer_linenoise;
    bool fastexport_bypass_raw_bayer_greenthresh;
    Glib::ustring fastexport_raw_xtrans_method;
    bool fastexport_bypass_raw_ccSteps;
    bool fastexport_bypass_raw_ca;
    bool fastexport_bypass_raw_df;
    bool fastexport_bypass_raw_ff;
    Glib::ustring fastexport_icm_input_profile;
    Glib::ustring fastexport_icm_working_profile;
    Glib::ustring fastexport_icm_output_profile;
    int fastexport_icm_outputIntent;
    bool          fastexport_icm_outputBPC;
    Glib::ustring fastexport_icm_custom_output_profile;
    bool          fastexport_resize_enabled;
    double        fastexport_resize_scale;
    Glib::ustring fastexport_resize_appliesTo;
    Glib::ustring fastexport_resize_method;
    int           fastexport_resize_dataspec;
    int           fastexport_resize_width;
    int           fastexport_resize_height;
    int           fastexport_resize_longedge;
    int           fastexport_resize_shortedge;
    bool fastexport_use_fast_pipeline;

    std::vector<Glib::ustring> favorites;
    bool cloneFavoriteTools;
    // Dialog settings
    Glib::ustring lastIccDir;
    Glib::ustring lastDarkframeDir;
    Glib::ustring lastFlatfieldDir;
    Glib::ustring lastCameraProfilesDir;
    Glib::ustring lastLensProfilesDir;
    Glib::ustring lastRgbCurvesDir;
    Glib::ustring lastLabCurvesDir;
    Glib::ustring lastRetinexDir;
    Glib::ustring lastDenoiseCurvesDir;
    Glib::ustring lastWaveletCurvesDir;
    Glib::ustring lastIcmCurvesDir;
    Glib::ustring lastlocalCurvesDir;
    Glib::ustring lastlocalCurvesDirghs;
    Glib::ustring lastPFCurvesDir;
    Glib::ustring lastHsvCurvesDir;
    Glib::ustring lastToneCurvesDir;
    Glib::ustring lastColorToningCurvesDir;
    Glib::ustring lastVibranceCurvesDir;
    Glib::ustring lastProfilingReferenceDir;
    Glib::ustring lastBWCurvesDir;
    Glib::ustring lastLensProfileDir;
    Glib::ustring lastICCProfCreatorDir;
    bool gimpPluginShowInfoDialog;

    size_t maxRecentFolders;                   // max. number of recent folders stored in options file
    std::vector<Glib::ustring> recentFolders;  // List containing all recent folders
    bool globalScanSubfolders;                 // global-scope scans descend into subfolders
    // Double Exposure picker: last-used scope, filters, preview tier and grid
    // scroll, restored the next time the picker opens.
    bool dePickerGlobalScope;
    bool dePickerPickedOnly;
    int dePickerMinStars;
    bool dePickerHighRes;
    double dePickerScroll;

    enum class ThumbnailPropertyMode {
        PROCPARAMS, // store rank and color in procparams sidecars
        XMP // store rank and color xmp sidecar
    };
    ThumbnailPropertyMode thumbnailRankColorMode;

    enum SortMethod {
        SORT_BY_NAME,
        SORT_BY_DATE,
        SORT_BY_EXIF,
        SORT_BY_RANK,
        SORT_BY_LABEL,
        SORT_BY_FILETYPE,
        SORT_METHOD_COUNT,
    };
    SortMethod sortMethod; // remembers current state of file browser
    bool sortDescending;


    Options ();

    Options* copyFrom        (Options* other);
    void filterOutParsedExtensions ();
    void setDefaults     ();
    void readFromFile (Glib::ustring fname);
    /// The options file's contents, as saveToFile() would write them.
    Glib::ustring serializeKeyFile ();
    void saveToFile (Glib::ustring fname);
    static void load (bool lightweight = false);
    /// Writes the options file before returning. For the Preferences dialog
    /// and the exit path; it supersedes any saveAsync() still on its way.
    static void save();
    /// For interactive changes (a toggle, a menu choice, a sidebar state):
    /// the options are serialised here, so the snapshot is the caller's, and
    /// written by a background writer. Calls made while a write is under way
    /// coalesce -- the latest snapshot wins. A write failure is only logged.
    static void saveAsync();
    /// Returns once nothing handed to saveAsync() is still unwritten.
    static void flushPendingSave();

    // if multiUser=false, send back the global profile path
    Glib::ustring getPreferredProfilePath() const;
    Glib::ustring getUserProfilePath() const;
    Glib::ustring getGlobalProfilePath() const;
    Glib::ustring findProfilePath (Glib::ustring &profName) const;
    bool is_parse_extention (Glib::ustring fname) const;
    bool has_retained_extention (const Glib::ustring& fname) const;
    bool is_new_version() const;
    bool is_extention_enabled (const Glib::ustring& ext) const;
    bool is_defProfRawMissing() const;
    bool is_bundledDefProfRawMissing() const;
    bool is_defProfImgMissing() const;
    bool is_bundledDefProfImgMissing() const;
    void setDefProfRawMissing (bool value);
    void setBundledDefProfRawMissing (bool value);
    void setDefProfImgMissing (bool value);
    void setBundledDefProfImgMissing (bool value);
    static Glib::ustring getICCProfileCopyright();
};
