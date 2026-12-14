/*
 *  This file is part of RawTherapee.
 *
 *  Copyright (c) 2004-2010 Gabor Horvath <hgabor@rawtherapee.com>, Oliver Duis <www.oliverduis.de>
 *
 *  RawTherapee is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  RawTherapee is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  GNU General Public License for more details.
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *
 *  You should have received a copy of the GNU General Public License
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */
#include <iomanip>
#include <sstream>

#include <glibmm/miscutils.h>
#include <glibmm/ustring.h>
#include <sigc++/slot.h>

#include "addsetids.h"
#include "cachemanager.h"
#include "backgroundtasks.h"
#include "rtengine/aimaskstorage.h"
#include <atomic>
#include "dirbrowser.h"
#include "dircleanupwindow.h"
#include "editorvisibility.h"
#include "dircleanupcore.h"
#include <algorithm>
#include "externaleditorpreferences.h"
#include "guiutils.h"
#include "motion.h"
#include "multilangmgr.h"
#include "preferences.h"
#include "rtimage.h"
#include "rtwindow.h"
#include "splash.h"
#include "toollocationpref.h"

#include "rtengine/aimodels.h"
#include "rtengine/dfmanager.h"
#include "rtengine/ffmanager.h"
#include "rtengine/iccstore.h"
#include "rtengine/procparams.h"

#ifdef _OPENMP
#include <omp.h>
#endif

namespace {
void placeSpinBox(Gtk::Container* where, Gtk::SpinButton* &spin, const std::string &labelText, int digits, int inc0, int inc1, int maxLength, int range0, int range1, const std::string &toolTip = "") {
    Gtk::Box* HB = Gtk::manage ( new Gtk::Box () );
    HB->set_spacing (4);
    if (!toolTip.empty()) {
        HB->set_tooltip_text (M (toolTip));
    }
    Gtk::Label* label = Gtk::manage ( new Gtk::Label (M (labelText), Gtk::ALIGN_START));
    spin = Gtk::manage ( new Gtk::SpinButton () );
    spin->set_digits (digits);
    spin->set_increments (inc0, inc1);
    spin->set_max_length (maxLength); // Will this be sufficient? :)
    spin->set_range (range0, range1);
    HB->pack_start (*label, Gtk::PACK_SHRINK, 0);
    HB->pack_end (*spin, Gtk::PACK_SHRINK, 0);
    where->add(*HB);
}
}

// The provider the startup theme was loaded into (rtwindow.cc). Switching a
// theme reloads THIS one rather than stacking a second provider on top of
// it: see switchThemeTo for why that distinction is load-bearing.
extern Glib::RefPtr<Gtk::CssProvider> cssRT;
Glib::RefPtr<Gtk::CssProvider> fontcss;

Preferences::Preferences(RTWindow *rtwindow, PreferencesPage initialPage)
    : Gtk::Dialog(M("MAIN_BUTTON_PREFERENCES"), *rtwindow, true)
    , regex(Glib::Regex::create (THEMEREGEXSTR, Glib::RegexCompileFlags::REGEX_CASELESS))
    , splash(nullptr)
    , rprofiles(nullptr)
    , iprofiles(nullptr)
    , parent(rtwindow)
    , newFont(false)
    , newCPFont(false)
    , toolLocationPreference(nullptr)
    , swFavorites(nullptr)
{
    const auto& options = App::get().options();
    moptions.copyFrom(&App::get().mut_options());

    set_size_request(820, -1);
    // Never narrower than the sidebar plus a comfortable page, even when a
    // smaller size was remembered from the tabbed layout.
    set_default_size(std::max(options.preferencesWidth, 1120), std::max(options.preferencesHeight, 760));

    auto headerBar = Gtk::manage(new Gtk::HeaderBar());
    headerBar->set_title(M("MAIN_BUTTON_PREFERENCES"));
    headerBar->set_show_close_button(true);
    set_titlebar(*headerBar);

    // Request default font and size from Gtk::Settings
    const auto defaultSettings = Gtk::Settings::get_default();
    Glib::ustring defaultFont;
    defaultSettings->get_property("gtk-font-name", defaultFont);
    const Pango::FontDescription defaultFontDesc = Pango::FontDescription(defaultFont);
    initialFontFamily = defaultFontDesc.get_family();
#if defined(__APPLE__)
    // Default MacOS font (i.e. "") is not correctly handled
    // in Gtk css. Replacing it by "-apple-system" to avoid this
    if (initialFontFamily == ".AppleSystemUIFont") {
        initialFontFamily = "-apple-system";
    }
#endif
    initialFontSize = defaultFontDesc.get_size() / Pango::SCALE; // Font size is managed in ()"pt" * Pango::SCALE) by Pango (also refer to notes in rtscalable.h)

    Gtk::Box* mainBox = get_content_area();
//GTK318
#if GTK_MAJOR_VERSION == 3 && GTK_MINOR_VERSION < 20
    mainBox->set_spacing(8);
#endif
//GTK318

    // A list of pages down the side and the page itself beside it. The page
    // container keeps the old notebook's name so the compact styling that
    // targets its contents still applies.
    Gtk::Box* layout = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 0));
    Gtk::ListBox* sidebar = Gtk::manage(new Gtk::ListBox());
    sidebar->set_name("PrefSidebar");
    sidebar->set_selection_mode(Gtk::SELECTION_BROWSE);
    sidebar->set_size_request(190, -1);
    Gtk::Stack* nb = Gtk::manage(new Gtk::Stack());
    nb->set_name("PrefNotebook");
    nb->set_transition_type(Gtk::STACK_TRANSITION_TYPE_CROSSFADE);
    steep::motion::configureStack(*nb, steep::motion::Duration::Standard);
    nb->set_hexpand(true);
    layout->pack_start(*sidebar, Gtk::PACK_SHRINK);
    layout->pack_start(*nb, Gtk::PACK_EXPAND_WIDGET);
    mainBox->pack_start(*layout);

    std::vector<Glib::ustring> pageNames;
    const auto addPage = [&](Gtk::Widget* panel, const Glib::ustring& title, const char* icon) {
        const Glib::ustring name = Glib::ustring::format(pageNames.size());
        pageNames.push_back(name);

        Gtk::Box* page = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6));
        Gtk::Label* heading = Gtk::manage(new Gtk::Label(title, Gtk::ALIGN_START));
        heading->get_style_context()->add_class("pref-page-title");
        page->pack_start(*heading, Gtk::PACK_SHRINK);
        page->pack_start(*panel, Gtk::PACK_EXPAND_WIDGET);
        nb->add(*page, name);

        Gtk::Box* entry = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 10));
        entry->pack_start(*Gtk::manage(new RTImage(icon, Gtk::ICON_SIZE_BUTTON)), Gtk::PACK_SHRINK);
        Gtk::Label* label = Gtk::manage(new Gtk::Label(title, Gtk::ALIGN_START));
        label->set_ellipsize(Pango::ELLIPSIZE_END);
        entry->pack_start(*label, Gtk::PACK_EXPAND_WIDGET);
        Gtk::ListBoxRow* row = Gtk::manage(new Gtk::ListBoxRow());
        row->add(*entry);
        sidebar->append(*row);
    };

    Gtk::Button* about  = Gtk::manage(new Gtk::Button(M("GENERAL_ABOUT")));
    Gtk::Button* ok     = Gtk::manage(new Gtk::Button(M("GENERAL_OK")));
    Gtk::Button* cancel = Gtk::manage(new Gtk::Button(M("GENERAL_CANCEL")));

    about->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::aboutPressed));
    ok->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::okPressed));
    cancel->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::cancelPressed));

    ok->get_style_context()->add_class("suggested-action");
    get_action_area()->pack_start(*about);
    get_action_area()->pack_end(*ok);
    get_action_area()->pack_end(*cancel);

    addPage(getGeneralPanel(), M("PREFERENCES_TAB_GENERAL"), "preferences");
    addPage(getFileBrowserPanel(), M("PREFERENCES_TAB_BROWSER"), "nav-filebrowser");
    const int placesIndex = int(pageNames.size());
    addPage(getPlacesPanel(), M("PREFERENCES_TAB_PLACES"), "places-favorites");
    addPage(getImageProcessingPanel(), M("PREFERENCES_TAB_IMPROC"), "exposure");
    addPage(getFavoritesPanel(), M("PREFERENCES_TAB_FAVORITES"), "star");
    addPage(getDynamicProfilePanel(), M("PREFERENCES_TAB_DYNAMICPROFILE"), "profile-user");
    addPage(getColorManPanel(), M("PREFERENCES_TAB_COLORMGR"), "gamut-plus");
    addPage(getBatchProcPanel(), M("PREFERENCES_BATCH_PROCESSING"), "nav-queue");
    addPage(getPerformancePanel(), M("PREFERENCES_TAB_PERFORMANCE"), "gears");
    const int cacheIndex = int(pageNames.size());
    addPage(getCachePanel(), M("PREFERENCES_TAB_CACHE"), "menu-cache-partial");
    addPage(getAIModelsPanel(), M("PREFERENCES_TAB_AIMODELS"), "mask-ai");
    // Sounds only on Windows and Linux
#if defined(_WIN32) || defined(__linux__)
    addPage(getSoundsPanel(), M("PREFERENCES_TAB_SOUND"), "info");
#endif
    sidebar->signal_row_selected().connect([nb, pageNames](Gtk::ListBoxRow* row) {
        if (row && row->get_index() >= 0 && row->get_index() < static_cast<int>(pageNames.size())) {
            nb->set_visible_child(pageNames[row->get_index()]);
        }
    });


    ProfileStore::getInstance()->addListener(this);

    fillPreferences();
    show_all_children();
    // Select only after the stack children are visible. A hidden child
    // cannot become the active page in GTK.
    const int index = initialPage == PreferencesPage::Places ? placesIndex
        : initialPage == PreferencesPage::Cache ? cacheIndex : 0;
    sidebar->select_row(*sidebar->get_row_at_index(index));
    nb->set_visible_child(pageNames[index]);
}


Preferences::~Preferences()
{
    maskUsageTimer_.disconnect();
    ProfileStore::getInstance()->removeListener(this);
    auto& options = App::get().mut_options();
    get_size(options.preferencesWidth, options.preferencesHeight);
}

int Preferences::getThemeRowNumber (const Glib::ustring& name)
{
    for (size_t i = 0 ; i < themeNames.size(); ++i) {
        if (themeNames.at(i) == name) {
            return (int)i;
        }
    }

    return -1;
}

void Preferences::themeSetActiveRow(int row)
{
    if (row < 0 || row >= static_cast<int>(themeNames.size())) {
        return;
    }

    themeActiveRow = row;
    themeBtn->set_label(themeNames.at(row));

    // set_active on a CheckMenuItem re-emits activate; the handler is
    // idempotent (same row, same theme), so no signal gymnastics needed.
    if (row < static_cast<int>(themeItems.size()) && !themeItems[row]->get_active()) {
        themeItems[row]->set_active(true);
    }
}

Gtk::Widget* Preferences::getBatchProcPanel()
{
    swBatchProc = Gtk::manage(new Gtk::ScrolledWindow());
    swBatchProc->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Box* vbBatchProc = Gtk::manage (new Gtk::Box(Gtk::ORIENTATION_VERTICAL));

    Gtk::ScrolledWindow* behscrollw = Gtk::manage(new Gtk::ScrolledWindow());
    behscrollw->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    behscrollw->set_size_request(-1, 60);
    Gtk::Box* vbbeh = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    vbbeh->pack_start(*behscrollw, Gtk::PACK_EXPAND_WIDGET);
    Gtk::Frame* behFrame = Gtk::manage(new Gtk::Frame(M("PREFERENCES_BEHAVIOR")));
    behFrame->add(*vbbeh);
    vbBatchProc->pack_start (*behFrame, Gtk::PACK_EXPAND_WIDGET, 4);
    Gtk::TreeView* behTreeView = Gtk::manage(new Gtk::TreeView());
    behscrollw->add(*behTreeView);

    behModel = Gtk::TreeStore::create(behavColumns);
    behTreeView->set_model(behModel);

    behTreeView->append_column(M("PREFERENCES_PROPERTY"), behavColumns.label);
    behTreeView->append_column_editable(M("PREFERENCES_ADD"), behavColumns.badd);
    behTreeView->append_column_editable(M("PREFERENCES_SET"), behavColumns.bset);

    Gtk::CellRendererToggle* cr_add = static_cast<Gtk::CellRendererToggle*>(behTreeView->get_column(1)->get_first_cell());
    Gtk::CellRendererToggle* cr_set = static_cast<Gtk::CellRendererToggle*>(behTreeView->get_column(2)->get_first_cell());

    cr_add->set_radio(true);
    cr_add->set_property("xalign", 0.0f);
    sigc::connection addc = cr_add->signal_toggled().connect(sigc::mem_fun(*this, &Preferences::behAddRadioToggled));
    cr_set->set_radio(true);
    cr_set->set_property("xalign", 0.0f);
    sigc::connection setc = cr_set->signal_toggled().connect(sigc::mem_fun(*this, &Preferences::behSetRadioToggled));

    behTreeView->get_column(1)->add_attribute(*cr_add, "visible", behavColumns.visible);
    behTreeView->get_column(2)->add_attribute(*cr_set, "visible", behavColumns.visible);

    // fill model
    Gtk::TreeModel::iterator mi, ci;

    /*
     * The TRUE/FALSE values of appendBehavList are replaced by the one defined in options.cc,
     */
    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_EXPOSURE_LABEL"));
    appendBehavList(mi, M("TP_EXPOSURE_EXPCOMP"), ADDSET_TC_EXPCOMP, false);
    appendBehavList(mi, M("TP_EXPOSURE_COMPRHIGHLIGHTS"), ADDSET_TC_HLCOMPAMOUNT, false);
    appendBehavList(mi, M("TP_EXPOSURE_COMPRHIGHLIGHTSTHRESHOLD"), ADDSET_TC_HLCOMPTHRESH, false);
    appendBehavList(mi, M("TP_EXPOSURE_BLACKLEVEL"), ADDSET_TC_BLACKLEVEL, false);
    appendBehavList(mi, M("TP_EXPOSURE_COMPRSHADOWS"), ADDSET_TC_SHCOMP, false);
    appendBehavList(mi, M("TP_EXPOSURE_BRIGHTNESS"), ADDSET_TC_BRIGHTNESS, false);
    appendBehavList(mi, M("TP_EXPOSURE_CONTRAST"), ADDSET_TC_CONTRAST, false);
    appendBehavList(mi, M("TP_EXPOSURE_SATURATION"), ADDSET_TC_SATURATION, false);

    mi = behModel->append ();
    mi->set_value(behavColumns.label, M("TP_EPD_LABEL"));
    appendBehavList(mi, M("TP_EPD_STRENGTH"), ADDSET_EPD_STRENGTH, false);
    appendBehavList(mi, M("TP_EPD_GAMMA"), ADDSET_EPD_GAMMA, false);
    appendBehavList(mi, M("TP_EPD_EDGESTOPPING"), ADDSET_EPD_EDGESTOPPING, false);
    appendBehavList(mi, M("TP_EPD_SCALE"), ADDSET_EPD_SCALE, false);
    appendBehavList(mi, M("TP_EPD_REWEIGHTINGITERATES"), ADDSET_EPD_REWEIGHTINGITERATES, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_TM_FATTAL_LABEL"));
    appendBehavList (mi, M ("TP_TM_FATTAL_AMOUNT"), ADDSET_FATTAL_AMOUNT, false);
    appendBehavList (mi, M ("TP_TM_FATTAL_THRESHOLD"), ADDSET_FATTAL_THRESHOLD, false);
    appendBehavList (mi, M ("TP_TM_FATTAL_ANCHOR"), ADDSET_FATTAL_ANCHOR, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_RETINEX_LABEL"));
    appendBehavList(mi, M("TP_RETINEX_STRENGTH"), ADDSET_RETI_STR, false);
    appendBehavList(mi, M("TP_RETINEX_NEIGHBOR"), ADDSET_RETI_NEIGH, false);
    appendBehavList(mi, M("TP_RETINEX_VARIANCE"), ADDSET_RETI_VART, false);
    appendBehavList(mi, M("TP_RETINEX_GAMMA"), ADDSET_RETI_GAM, false);
    appendBehavList(mi, M("TP_RETINEX_SLOPE"), ADDSET_RETI_SLO, false);
    appendBehavList(mi, M("TP_RETINEX_GAIN"), ADDSET_RETI_GAIN, false);
    appendBehavList(mi, M("TP_RETINEX_OFFSET"), ADDSET_RETI_OFFS, false);
    appendBehavList(mi, M("TP_RETINEX_THRESHOLD"), ADDSET_RETI_LIMD, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_SHADOWSHLIGHTS_LABEL"));
    appendBehavList(mi, M("TP_SHADOWSHLIGHTS_HIGHLIGHTS"), ADDSET_SH_HIGHLIGHTS, false);
    appendBehavList(mi, M("TP_SHADOWSHLIGHTS_SHADOWS"), ADDSET_SH_SHADOWS, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_TONE_EQUALIZER_LABEL"));
    appendBehavList(mi, M("TP_TONE_EQUALIZER_BANDS"), ADDSET_TONE_EQUALIZER_BANDS, false);
    appendBehavList(mi, M("TP_TONE_EQUALIZER_PIVOT"), ADDSET_TONE_EQUALIZER_PIVOT, false);
    appendBehavList(mi, M("TP_TONE_EQUALIZER_DETAIL"), ADDSET_TONE_EQUALIZER_REGULARIZATION, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_LABCURVE_LABEL"));
    appendBehavList(mi, M("TP_LABCURVE_BRIGHTNESS"), ADDSET_LC_BRIGHTNESS, false);
    appendBehavList(mi, M("TP_LABCURVE_CONTRAST"), ADDSET_LC_CONTRAST, false);
    appendBehavList(mi, M("TP_LABCURVE_CHROMATICITY"), ADDSET_LC_CHROMATICITY, false);

    mi = behModel->append();  // Used for both Resize and Post-Resize sharpening
    mi->set_value(behavColumns.label, M("TP_SHARPENING_LABEL"));
    appendBehavList (mi, M ("TP_SHARPENING_CONTRAST"), ADDSET_SHARP_CONTRAST, false);
    appendBehavList(mi, M("TP_SHARPENING_RADIUS"), ADDSET_SHARP_RADIUS, false);
    appendBehavList(mi, M("TP_SHARPENING_AMOUNT"), ADDSET_SHARP_AMOUNT, false);
    appendBehavList(mi, M("TP_SHARPENING_RLD_DAMPING"), ADDSET_SHARP_DAMPING, false);
    appendBehavList(mi, M("TP_SHARPENING_RLD_ITERATIONS"), ADDSET_SHARP_ITER, false);
    appendBehavList(mi, M("TP_SHARPENING_EDTOLERANCE"), ADDSET_SHARP_EDGETOL, false);
    appendBehavList(mi, M("TP_SHARPENING_HALOCONTROL"), ADDSET_SHARP_HALOCTRL, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_LOCALCONTRAST_LABEL"));
    appendBehavList(mi, M("TP_LOCALCONTRAST_RADIUS"), ADDSET_LOCALCONTRAST_RADIUS, false);
    appendBehavList(mi, M("TP_LOCALCONTRAST_AMOUNT"), ADDSET_LOCALCONTRAST_AMOUNT, false);
    appendBehavList(mi, M("TP_LOCALCONTRAST_DARKNESS"), ADDSET_LOCALCONTRAST_DARKNESS, false);
    appendBehavList(mi, M("TP_LOCALCONTRAST_LIGHTNESS"), ADDSET_LOCALCONTRAST_LIGHTNESS, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_SHARPENEDGE_LABEL"));
    appendBehavList(mi, M("TP_SHARPENEDGE_PASSES"), ADDSET_SHARPENEDGE_PASS, false);
    appendBehavList(mi, M("TP_SHARPENEDGE_AMOUNT"), ADDSET_SHARPENEDGE_AMOUNT, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_SHARPENMICRO_LABEL"));
    appendBehavList(mi, M("TP_SHARPENMICRO_AMOUNT"), ADDSET_SHARPENMICRO_AMOUNT, false);
    appendBehavList (mi, M ("TP_SHARPENMICRO_CONTRAST"), ADDSET_SHARPENMICRO_CONTRAST, false);
    appendBehavList(mi, M("TP_SHARPENMICRO_UNIFORMITY"), ADDSET_SHARPENMICRO_UNIFORMITY, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_DIRPYRDENOISE_LABEL"));
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_LUMINANCE_SMOOTHING"), ADDSET_DIRPYRDN_LUMA, true);
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_LUMINANCE_DETAIL"), ADDSET_DIRPYRDN_LUMDET, true);
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_CHROMINANCE_MASTER"), ADDSET_DIRPYRDN_CHROMA, true);
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_CHROMINANCE_REDGREEN"), ADDSET_DIRPYRDN_CHROMARED, true);
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_CHROMINANCE_BLUEYELLOW"), ADDSET_DIRPYRDN_CHROMABLUE, true);
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_MAIN_GAMMA"), ADDSET_DIRPYRDN_GAMMA, true);
    appendBehavList (mi, M ("TP_DIRPYRDENOISE_MEDIAN_PASSES"), ADDSET_DIRPYRDN_PASSES, true);

    mi = behModel->append();
    mi->set_value ( behavColumns.label, M ("TP_DEHAZE_LABEL") );
    appendBehavList ( mi, M ( "TP_DEHAZE_STRENGTH" ), ADDSET_DEHAZE_STRENGTH, true );

    mi = behModel->append ();
    mi->set_value(behavColumns.label, M("TP_WBALANCE_LABEL"));
    appendBehavList(mi, M("TP_WBALANCE_TEMPERATURE"), ADDSET_WB_TEMPERATURE, true);
    appendBehavList(mi, M("TP_WBALANCE_GREEN"), ADDSET_WB_GREEN, true);
    appendBehavList(mi, M("TP_WBALANCE_EQBLUERED"), ADDSET_WB_EQUAL, true);
    appendBehavList(mi, M("TP_WBALANCE_TEMPBIAS"), ADDSET_WB_TEMPBIAS, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_COLORAPP_LABEL"));
    appendBehavList (mi, M("TP_COLORAPP_LABEL_SCENE") + " - " + M("TP_COLORAPP_ABSOLUTELUMINANCE"), ADDSET_CAT_ADAPTSCENE, true);
    appendBehavList (mi, M("TP_COLORAPP_LABEL_VIEWING") + " - " + M("TP_COLORAPP_ABSOLUTELUMINANCE"), ADDSET_CAT_ADAPTVIEWING, true);
    appendBehavList(mi, M("TP_COLORAPP_CIECAT_DEGREE"), ADDSET_CAT_DEGREE, true);
    appendBehavList(mi, M("TP_COLORAPP_LIGHT"), ADDSET_CAT_LIGHT, true);
    appendBehavList(mi, M("TP_COLORAPP_BRIGHT"), ADDSET_CAT_BRIGHT, true);
    appendBehavList(mi, M("TP_COLORAPP_CHROMA"), ADDSET_CAT_CHROMA, true);
    appendBehavList(mi, M ("TP_COLORAPP_CHROMA_S"), ADDSET_CAT_CHROMA_S, true);
    appendBehavList(mi, M ("TP_COLORAPP_CHROMA_S_RED"), ADDSET_CAT_CHROMA_S_RED, true);
    appendBehavList(mi, M ("TP_COLORAPP_CHROMA_S_GREEN"), ADDSET_CAT_CHROMA_S_GREEN, true);
    appendBehavList(mi, M ("TP_COLORAPP_CHROMA_S_BLUE"), ADDSET_CAT_CHROMA_S_BLUE, true);
    appendBehavList(mi, M ("TP_COLORAPP_CHROMA_M"), ADDSET_CAT_CHROMA_M, true);
    appendBehavList(mi, M("TP_COLORAPP_RSTPRO"), ADDSET_CAT_RSTPRO, true);
    appendBehavList(mi, M("TP_COLORAPP_CONTRAST"), ADDSET_CAT_CONTRAST, true);
    appendBehavList(mi, M("TP_COLORAPP_CONTRAST_Q"), ADDSET_CAT_CONTRAST_Q, true);
    appendBehavList(mi, M("TP_COLORAPP_HUE"), ADDSET_CAT_HUE, true);
    appendBehavList(mi, M("TP_COLORAPP_HUE_RED"), ADDSET_CAT_HUE_RED, true);
    appendBehavList(mi, M("TP_COLORAPP_HUE_GREEN"), ADDSET_CAT_HUE_GREEN, true);
    appendBehavList(mi, M("TP_COLORAPP_HUE_BLUE"), ADDSET_CAT_HUE_BLUE, true);
    appendBehavList(mi, M("TP_COLORAPP_CIECAT_DEGREEOUT"), ADDSET_CAT_DEGREEOUT, true);
    appendBehavList(mi, M("TP_WBALANCE_TEMPERATURE"), ADDSET_CAT_TEMPOUT, true);
    appendBehavList(mi, M("TP_COLORAPP_BADPIXSL"), ADDSET_CAT_BADPIX, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_VIBRANCE_LABEL"));
    appendBehavList(mi, M("TP_VIBRANCE_PASTELS"), ADDSET_VIBRANCE_PASTELS, false);
    appendBehavList(mi, M("TP_VIBRANCE_SATURATED"), ADDSET_VIBRANCE_SATURATED, false);


    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_CHMIXER_LABEL"));
    appendBehavList(mi, M("TP_CHMIXER_RED") + ", " + M("TP_CHMIXER_GREEN") + ", " + M("TP_CHMIXER_BLUE"), ADDSET_CHMIXER, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_BWMIX_LABEL"));
    appendBehavList(mi, M("TP_BWMIX_MIXC"), ADDSET_BLACKWHITE_HUES, false);
    appendBehavList(mi, M("TP_BWMIX_GAMMA"), ADDSET_BLACKWHITE_GAMMA, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_FILMSIMULATION_LABEL"));
    appendBehavList(mi, M("TP_FILMSIMULATION_STRENGTH"), ADDSET_FILMSIMULATION_STRENGTH, true);

    mi = behModel->append();
    mi->set_value ( behavColumns.label, M ("TP_SOFTLIGHT_LABEL") );
    appendBehavList ( mi, M ( "TP_SOFTLIGHT_STRENGTH" ), ADDSET_SOFTLIGHT_STRENGTH, true );

    mi = behModel->append ();
    mi->set_value(behavColumns.label, M("TP_COLORTONING_LABEL"));
    appendBehavList(mi, M("TP_COLORTONING_SPLITCOCO"), ADDSET_COLORTONING_SPLIT, true);
    appendBehavList(mi, M("TP_COLORTONING_SATURATIONTHRESHOLD"), ADDSET_COLORTONING_SATTHRESHOLD, true);
    appendBehavList(mi, M("TP_COLORTONING_SATURATEDOPACITY"), ADDSET_COLORTONING_SATOPACITY, true);
    appendBehavList(mi, M("TP_COLORTONING_BALANCE"), ADDSET_COLORTONING_BALANCE, true);
    appendBehavList(mi, M("TP_COLORTONING_STRENGTH"), ADDSET_COLORTONING_STRENGTH, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_ROTATE_LABEL"));
    appendBehavList(mi, M("TP_ROTATE_DEGREE"), ADDSET_ROTATE_DEGREE, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_RESIZE_LABEL"));
    appendBehavList(mi, M("TP_RESIZE_SCALE"), ADDSET_RESIZE_SCALE, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_FRAMING_LABEL"));
    appendBehavList(mi, M("TP_FRAMING_BORDER_SIZE"), ADDSET_FRAMING_RELATIVE_SCALE, false);
    appendBehavList(mi, M("TP_FRAMING_RED"), ADDSET_FRAMING_BORDER_RED, false);
    appendBehavList(mi, M("TP_FRAMING_GREEN"), ADDSET_FRAMING_BORDER_GREEN, false);
    appendBehavList(mi, M("TP_FRAMING_BLUE"), ADDSET_FRAMING_BORDER_BLUE, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_LENSGEOM_SCALE"));
    appendBehavList(mi, M("TP_LENSGEOM_SCALE"), ADDSET_LENSGEOM_SCALE, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_LENSGEOM_SCALE_HORIZONTALLY"));
    appendBehavList(mi, M("TP_LENSGEOM_SCALE_HORIZONTALLY"), ADDSET_LENSGEOM_SCALE_HORIZONTALLY, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_LENSGEOM_SCALE_VERTICALLY"));
    appendBehavList(mi, M("TP_LENSGEOM_SCALE_VERTICALLY"), ADDSET_LENSGEOM_SCALE_VERTICALLY, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_DISTORTION_LABEL"));
    appendBehavList(mi, M("TP_DISTORTION_AMOUNT"), ADDSET_DIST_AMOUNT, false);
    appendBehavList(mi, M("TP_DISTORTION_DEFISH"), ADDSET_DIST_DEFISH, false);
    appendBehavList(mi, M("TP_DISTORTION_FOCAL_LENGTH"), ADDSET_DIST_FOCAL_LENGTH, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_PERSPECTIVE_LABEL"));
    appendBehavList(mi, M("TP_PERSPECTIVE_METHOD_SIMPLE") + " - " + M("TP_PERSPECTIVE_HORIZONTAL") + ", " + M("TP_PERSPECTIVE_VERTICAL"), ADDSET_PERSPECTIVE, false);
    appendBehavList(mi, M("TP_PERSPECTIVE_CAMERA_FOCAL_LENGTH") + ", " + M("TP_PERSPECTIVE_CAMERA_CROP_FACTOR"), ADDSET_PERSP_CAM_FOCAL_LENGTH, false);
    appendBehavList(mi, M("TP_PERSPECTIVE_CAMERA_FRAME") + " - " + M("TP_PERSPECTIVE_CAMERA_SHIFT_HORIZONTAL") + ", " + M("TP_PERSPECTIVE_CAMERA_SHIFT_VERTICAL"), ADDSET_PERSP_CAM_SHIFT, false);
    appendBehavList(mi, M("TP_PERSPECTIVE_CAMERA_FRAME") + " - " + M("TP_PERSPECTIVE_CAMERA_ROLL") + ", " + M("TP_PERSPECTIVE_CAMERA_YAW") + ", " + M("TP_PERSPECTIVE_CAMERA_PITCH"), ADDSET_PERSP_CAM_ANGLE, false);
    appendBehavList(mi, M("TP_PERSPECTIVE_POST_CORRECTION_ADJUSTMENT_FRAME") + " - " + M("TP_PERSPECTIVE_PROJECTION_SHIFT_HORIZONTAL") + ", " + M("TP_PERSPECTIVE_PROJECTION_SHIFT_VERTICAL"), ADDSET_PERSP_PROJ_SHIFT, false);
    appendBehavList(mi, M("TP_PERSPECTIVE_PROJECTION_ROTATE"), ADDSET_PERSP_PROJ_ROTATE, false);
    appendBehavList(mi, M("TP_PERSPECTIVE_RECOVERY_FRAME") + " - " + M("TP_PERSPECTIVE_PROJECTION_YAW") + ", " + M("TP_PERSPECTIVE_PROJECTION_PITCH"), ADDSET_PERSP_PROJ_ANGLE, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_GRADIENT_LABEL"));
    appendBehavList(mi, M("TP_GRADIENT_DEGREE"), ADDSET_GRADIENT_DEGREE, false);
    appendBehavList(mi, M("TP_GRADIENT_FEATHER"), ADDSET_GRADIENT_FEATHER, false);
    appendBehavList(mi, M("TP_GRADIENT_STRENGTH"), ADDSET_GRADIENT_STRENGTH, false);
    appendBehavList(mi, M("TP_GRADIENT_CENTER_X") + ", " + M("TP_GRADIENT_CENTER_Y"), ADDSET_GRADIENT_CENTER, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_PCVIGNETTE_LABEL"));
    appendBehavList(mi, M("TP_PCVIGNETTE_STRENGTH"), ADDSET_PCVIGNETTE_STRENGTH, false);
    appendBehavList(mi, M("TP_PCVIGNETTE_FEATHER"), ADDSET_PCVIGNETTE_FEATHER, false);
    appendBehavList(mi, M("TP_PCVIGNETTE_ROUNDNESS"), ADDSET_PCVIGNETTE_ROUNDNESS, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_CACORRECTION_LABEL"));
    appendBehavList(mi, M("TP_CACORRECTION_BLUE") + ", " + M("TP_CACORRECTION_RED"), ADDSET_CA, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_VIGNETTING_LABEL"));
    appendBehavList(mi, M("TP_VIGNETTING_AMOUNT"), ADDSET_VIGN_AMOUNT, false);
    appendBehavList(mi, M("TP_VIGNETTING_RADIUS"), ADDSET_VIGN_RADIUS, false);
    appendBehavList(mi, M("TP_VIGNETTING_STRENGTH"), ADDSET_VIGN_STRENGTH, false);
    appendBehavList(mi, M("TP_VIGNETTING_CENTER_X") + ", " + M("TP_VIGNETTING_CENTER_Y"), ADDSET_VIGN_CENTER, false);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_DIRPYREQUALIZER_LABEL"));
    appendBehavList(mi, M("TP_EXPOSURE_CONTRAST"), ADDSET_DIRPYREQ, true);
    appendBehavList(mi, M("TP_DIRPYREQUALIZER_THRESHOLD"), ADDSET_DIRPYREQ_THRESHOLD, true);
    appendBehavList(mi, M("TP_DIRPYREQUALIZER_SKIN"), ADDSET_DIRPYREQ_SKINPROTECT, true);

    mi = behModel->append();
    mi->set_value(behavColumns.label, M("TP_WAVELET_LABEL"));
    appendBehavList(mi, M("TP_WAVELET_LEVELS"), ADDSET_WA_THRES, true);
    appendBehavList(mi, M("TP_WAVELET_THRESHOLD"), ADDSET_WA_THRESHOLD, true);
    appendBehavList(mi, M("TP_WAVELET_THRESHOLD2"), ADDSET_WA_THRESHOLD2, true);
    appendBehavList(mi, M("TP_WAVELET_CHRO"), ADDSET_WA_CHRO, true);
    appendBehavList(mi, M("TP_WAVELET_CHR"), ADDSET_WA_CHROMA, true);
    appendBehavList(mi, M("TP_WAVELET_SKIN"), ADDSET_WA_SKINPROTECT, true);
    appendBehavList(mi, M("TP_WAVELET_EDRAD"), ADDSET_WA_EDGRAD, true);
    appendBehavList(mi, M("TP_WAVELET_EDVAL"), ADDSET_WA_EDGVAL, true);
    appendBehavList(mi, M("TP_WAVELET_RESCON"), ADDSET_WA_RESCON, true);
    appendBehavList(mi, M("TP_WAVELET_THR"), ADDSET_WA_THRR, true);
    appendBehavList(mi, M("TP_WAVELET_RESCONH"), ADDSET_WA_RESCONH, true);
    appendBehavList(mi, M("TP_WAVELET_THRH"), ADDSET_WA_THRRH, true);
    appendBehavList (mi, M ("TP_WAVELET_RADIUS"), ADDSET_WA_RADIUS, true);
    appendBehavList(mi, M("TP_WAVELET_RESCHRO"), ADDSET_WA_RESCHRO, true);
    appendBehavList(mi, M("TP_WAVELET_TMSTRENGTH"), ADDSET_WA_TMRS, true);
    appendBehavList (mi, M ("TP_WAVELET_TMEDGS"), ADDSET_WA_EDGS, true);
    appendBehavList (mi, M ("TP_WAVELET_TMSCALE"), ADDSET_WA_SCALE, true);
    appendBehavList(mi, M("TP_WAVELET_SKY"), ADDSET_WA_SKYPROTECT, true);
    appendBehavList(mi, M("TP_WAVELET_CONTRA"), ADDSET_WA_CONTRAST, true);
    appendBehavList(mi, M("TP_WAVELET_STRENGTH"), ADDSET_WA_STRENGTH, true);
    appendBehavList(mi, M("TP_WAVELET_COMPGAMMA"), ADDSET_WA_GAMMA, true);
    appendBehavList(mi, M("TP_WAVELET_EDGEDETECT"), ADDSET_WA_EDGEDETECT, true);
    appendBehavList(mi, M("TP_WAVELET_EDGEDETECTTHR"), ADDSET_WA_EDGEDETECTTHR, true);
    appendBehavList(mi, M("TP_WAVELET_EDGEDETECTTHR2"), ADDSET_WA_EDGEDETECTTHR2, true);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_RAW_SENSOR_BAYER_LABEL"));
    appendBehavList (mi, M ("TP_RAW_FALSECOLOR"), ADDSET_BAYER_FALSE_COLOR_SUPPRESSION, false);
    appendBehavList (mi, M ("TP_RAW_DCBITERATIONS") + ", " + M("TP_RAW_LMMSEITERATIONS"), ADDSET_BAYER_ITER, false);
    appendBehavList (mi, M ("TP_RAW_DUALDEMOSAICCONTRAST"), ADDSET_BAYER_DUALDEMOZCONTRAST, false);
    appendBehavList (mi, M ("TP_RAW_PIXELSHIFTSIGMA"), ADDSET_BAYER_PS_SIGMA, false);
    appendBehavList (mi, M ("TP_RAW_PIXELSHIFTSMOOTH"), ADDSET_BAYER_PS_SMOOTH, false);
    appendBehavList (mi, M ("TP_RAW_PIXELSHIFTEPERISO"), ADDSET_BAYER_PS_EPERISO, false);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_RAW_SENSOR_XTRANS_LABEL"));
    appendBehavList (mi, M ("TP_RAW_FALSECOLOR"), ADDSET_XTRANS_FALSE_COLOR_SUPPRESSION, false);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_PREPROCESS_LABEL"));
    appendBehavList (mi, M ("TP_PREPROCESS_GREENEQUIL"), ADDSET_PREPROCESS_GREENEQUIL, false);
    appendBehavList (mi, M ("TP_PREPROCESS_LINEDENOISE"), ADDSET_PREPROCESS_LINEDENOISE, true);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_EXPOS_WHITEPOINT_LABEL"));
    appendBehavList (mi, M ("TP_RAWEXPOS_LINEAR"), ADDSET_RAWEXPOS_LINEAR, false);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_EXPOS_BLACKPOINT_LABEL"));
    appendBehavList (mi, M ("TP_RAWEXPOS_RGB"), ADDSET_RAWEXPOS_BLACKS, false);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_FLATFIELD_LABEL"));
    appendBehavList (mi, M ("TP_FLATFIELD_CLIPCONTROL"), ADDSET_RAWFFCLIPCONTROL, true);

    mi = behModel->append ();
    mi->set_value (behavColumns.label, M("MAIN_TAB_RAW") + " - " + M("TP_RAWCACORR_LABEL"));
    appendBehavList (mi, M ("TP_RAWCACORR_CARED") + ", " + M ("TP_RAWCACORR_CABLUE"), ADDSET_RAWCACORR, true);

    behTreeView->expand_all();

    behAddAll = Gtk::manage(new Gtk::Button(M("PREFERENCES_BEHADDALL")));
    behSetAll = Gtk::manage(new Gtk::Button(M("PREFERENCES_BEHSETALL")));
    behAddAll->set_tooltip_markup(M("PREFERENCES_BEHADDALLHINT"));
    behSetAll->set_tooltip_markup(M("PREFERENCES_BEHSETALLHINT"));

    behAddAll->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::behAddAllPressed));
    behSetAll->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::behSetAllPressed));

    Gtk::Box* buttonpanel1 = Gtk::manage(new Gtk::Box());
    buttonpanel1->pack_end(*behSetAll, Gtk::PACK_SHRINK, 4);
    buttonpanel1->pack_end(*behAddAll, Gtk::PACK_SHRINK, 4);
    vbbeh->pack_start(*buttonpanel1, Gtk::PACK_SHRINK, 4);

    chOverwriteOutputFile = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_OVERWRITEOUTPUTFILE")));
    vbBatchProc->pack_start (*chOverwriteOutputFile, Gtk::PACK_SHRINK, 4);

    swBatchProc->add(*vbBatchProc);
    return swBatchProc;
}

void Preferences::appendBehavList(Gtk::TreeModel::iterator& parent, Glib::ustring label, int id, bool set)
{

    Gtk::TreeModel::iterator ci = behModel->append(parent->children());
    ci->set_value(behavColumns.label, label);
    ci->set_value(behavColumns.visible, true);
    ci->set_value(behavColumns.badd, !set);
    ci->set_value(behavColumns.bset, set);
    ci->set_value(behavColumns.addsetid, id);
}

void Preferences::behAddSetRadioToggled(const Glib::ustring& path, bool add)
{
    Gtk::TreeModel::iterator iter = behModel->get_iter(path);
    iter->set_value(behavColumns.badd, add);
    iter->set_value(behavColumns.bset, !add);
}

void Preferences::behAddRadioToggled(const Glib::ustring& path)
{
    behAddSetRadioToggled(path, true);
}

void Preferences::behSetRadioToggled(const Glib::ustring& path)
{
    behAddSetRadioToggled(path, false);
}

namespace
{
// References point to fields of Preferences::moptions, which is applied
// only once the user clicks OK.
Gtk::CheckButton* optionCheck(const char* key, bool& value)
{
    auto* button = Gtk::manage(new Gtk::CheckButton(M(key)));
    button->set_active(value);
    button->signal_toggled().connect([button, &value]() { value = button->get_active(); });
    return button;
}
}

Gtk::Widget *Preferences::getFavoritesPanel()
{
    if (!toolLocationPreference) {
        toolLocationPreference = Gtk::manage(new ToolLocationPreference(moptions));
    }
    if (!swFavorites) {
        swFavorites = Gtk::manage(new Gtk::ScrolledWindow());
        swFavorites->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);
        auto* content = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
        auto* frame = Gtk::manage(new Gtk::Frame(M("TP_PREVIEWSTRIPS_MENU")));
        auto* grid = Gtk::manage(new Gtk::Grid());
        grid->set_border_width(8);
        grid->set_column_spacing(14);
        grid->set_row_spacing(4);
        int index = 0;
        for (const auto* key : steep::editorvisibility::groups) {
            auto* toggle = Gtk::manage(new Gtk::CheckButton(M(key)));
            const int bit = 1 << index;
            toggle->set_active(!(moptions.hiddenPreviewStrips & bit));
            toggle->signal_toggled().connect([this, toggle, bit]() {
                if (toggle->get_active()) moptions.hiddenPreviewStrips &= ~bit;
                else moptions.hiddenPreviewStrips |= bit;
            });
            grid->attach(*toggle, index % 3, index / 3, 1, 1);
            ++index;
        }
        frame->add(*grid);
        content->pack_start(*frame, Gtk::PACK_SHRINK);
        auto* rating = Gtk::manage(new Gtk::Frame(M("PREFERENCES_RATING_PALETTE")));
        auto* row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 14));
        row->set_border_width(8);
        row->pack_start(*optionCheck("FILEBROWSER_RATINGPALETTE_STARS", moptions.filmstripRatingStars), Gtk::PACK_SHRINK);
        row->pack_start(*optionCheck("FILEBROWSER_RATINGPALETTE_LABELS", moptions.filmstripRatingLabels), Gtk::PACK_SHRINK);
        rating->add(*row);
        content->pack_start(*rating, Gtk::PACK_SHRINK);
        content->pack_start(*toolLocationPreference, Gtk::PACK_EXPAND_WIDGET);
        swFavorites->add(*content);
    }
    return swFavorites;
}

Gtk::Widget *Preferences::getDynamicProfilePanel()
{
    swDynamicProfile = Gtk::manage(new Gtk::ScrolledWindow());
    swDynamicProfile->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    dynProfilePanel = Gtk::manage(new DynamicProfilePanel());

    swDynamicProfile->add(*dynProfilePanel);
    return swDynamicProfile;
}


Gtk::Widget* Preferences::getImageProcessingPanel ()
{
    swImageProcessing = Gtk::manage(new Gtk::ScrolledWindow());
    swImageProcessing->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Box* vbImageProcessing = Gtk::manage (new Gtk::Box(Gtk::ORIENTATION_VERTICAL));

    Gtk::Frame* fpp = Gtk::manage(new Gtk::Frame(M("PREFERENCES_IMPROCPARAMS")));
    Gtk::Box* vbpp = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    Gtk::Label* drlab = Gtk::manage(new Gtk::Label(M("PREFERENCES_FORRAW"), Gtk::ALIGN_START));
    rprofiles = Gtk::manage(new ProfileStoreComboBox());
    const ProfileStoreEntry* dynpse = ProfileStore::getInstance()->getInternalDynamicPSE();
    rprofiles->addRow(dynpse);
    setExpandAlignProperties(rprofiles, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    rprofiles->set_size_request(50, -1);
    rpconn = rprofiles->signal_changed().connect(sigc::mem_fun(*this, &Preferences::forRAWComboChanged));
    Gtk::Label* drimg = Gtk::manage(new Gtk::Label(M("PREFERENCES_FORIMAGE"), Gtk::ALIGN_START));
    iprofiles = Gtk::manage(new ProfileStoreComboBox());
    iprofiles->addRow(dynpse);
    iprofiles->set_size_request(50, -1);
    setExpandAlignProperties(iprofiles, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);
    ipconn = iprofiles->signal_changed().connect(sigc::mem_fun(*this, &Preferences::forImageComboChanged));

    Gtk::Grid* defpt = Gtk::manage(new Gtk::Grid());
    defpt->set_row_spacing(2);
    defpt->attach(*drlab, 0, 0, 1, 1);
    defpt->attach(*rprofiles, 1, 0, 1, 1);
    defpt->attach(*drimg, 0, 1, 1, 1);
    defpt->attach(*iprofiles, 1, 1, 1, 1);
    vbpp->pack_start(*defpt, Gtk::PACK_SHRINK, 4);

    useBundledProfiles = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_USEBUNDLEDPROFILES")));
    bpconn = useBundledProfiles->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::bundledProfilesChanged));
    vbpp->pack_start(*useBundledProfiles, Gtk::PACK_SHRINK, 4);
    fpp->add(*vbpp);
    vbImageProcessing->pack_start (*fpp, Gtk::PACK_SHRINK, 4);

    // Custom profile builder box
    Gtk::Frame* cpfrm = Gtk::manage(new Gtk::Frame(M("PREFERENCES_CUSTPROFBUILD")));
    Gtk::Label* cplab = Gtk::manage(new Gtk::Label(M("PREFERENCES_CUSTPROFBUILDPATH"), Gtk::ALIGN_START));
    txtCustProfBuilderPath = Gtk::manage(new Gtk::Entry());
    txtCustProfBuilderPath->set_tooltip_markup(M("PREFERENCES_CUSTPROFBUILDHINT"));
    txtCustProfBuilderPath->set_hexpand();
    Gtk::Label* cpltypelab = Gtk::manage(new Gtk::Label(M("PREFERENCES_CUSTPROFBUILDKEYFORMAT"), Gtk::ALIGN_START));
    custProfBuilderLabelType = Gtk::manage(new Gtk::ComboBoxText());
    custProfBuilderLabelType->append(M("PREFERENCES_CUSTPROFBUILDKEYFORMAT_TID"));
    custProfBuilderLabelType->append(M("PREFERENCES_CUSTPROFBUILDKEYFORMAT_NAME"));
    custProfBuilderLabelType->append(M("PREFERENCES_CUSTPROFBUILDKEYFORMAT_TID") + "_" + M("PREFERENCES_CUSTPROFBUILDKEYFORMAT_NAME"));
    Gtk::Grid* cpbt = Gtk::manage(new Gtk::Grid());
    cpbt->set_row_spacing(2);
    cpbt->attach(*cplab, 0, 0, 1, 1);
    cpbt->attach(*txtCustProfBuilderPath, 1, 0, 1, 1);
    cpbt->attach(*cpltypelab, 0, 1, 1, 1);
    cpbt->attach(*custProfBuilderLabelType, 1, 1, 1, 1);
    cpfrm->add(*cpbt);
    vbImageProcessing->pack_start (*cpfrm, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* fdp = Gtk::manage(new Gtk::Frame(M("PREFERENCES_PROFILEHANDLING")));
    Gtk::Grid* vbdp = Gtk::manage(new Gtk::Grid());
    saveParamsPreference = Gtk::manage(new Gtk::ComboBoxText());
    saveParamsPreference->append(M("PREFERENCES_PROFILESAVEINPUT"));
    saveParamsPreference->append(M("PREFERENCES_PROFILESAVECACHE"));
    saveParamsPreference->append(M("PREFERENCES_PROFILESAVEBOTH"));
    Gtk::Label *splab = Gtk::manage (new Gtk::Label (M ("PREFERENCES_PROFILESAVELOCATION"), Gtk::ALIGN_START));
    Gtk::Label* lplab = Gtk::manage (new Gtk::Label (M ("PREFERENCES_PROFILELOADPR"), Gtk::ALIGN_START));
    loadParamsPreference = Gtk::manage(new Gtk::ComboBoxText());
    loadParamsPreference->append(M("PREFERENCES_PROFILEPRCACHE"));
    loadParamsPreference->append(M("PREFERENCES_PROFILEPRFILE"));
    vbdp->set_row_spacing(2);
    vbdp->attach(*splab, 0, 0, 1, 1);
    vbdp->attach(*saveParamsPreference, 1, 0, 1, 1);
    vbdp->attach(*lplab, 0, 1, 1, 1);
    vbdp->attach(*loadParamsPreference, 1, 1, 1, 1);
    fdp->add(*vbdp);
    vbImageProcessing->pack_start (*fdp, Gtk::PACK_SHRINK, 4);

    // Metadata
    Gtk::Frame *mf = Gtk::manage(new Gtk::Frame(M("PREFERENCES_METADATA")));
    Gtk::Grid *mtbl = Gtk::manage(new Gtk::Grid());
    setExpandAlignProperties(mtbl, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    metadataSyncCombo = Gtk::manage(new Gtk::ComboBoxText());
    metadataSyncCombo->set_active(0);
    metadataSyncCombo->append(M("PREFERENCES_METADATA_SYNC_NONE"));
    metadataSyncCombo->append(M("PREFERENCES_METADATA_SYNC_READ"));
    metadataSyncCombo->append(M("PREFERENCES_METADATA_SYNC_READWRITE"));
    Gtk::Label *mlbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_METADATA_SYNC")));
    mtbl->attach(*mlbl, 0, 0, 1, 1);
    mtbl->attach_next_to(*metadataSyncCombo, *mlbl, Gtk::POS_RIGHT, 1, 1);
    setExpandAlignProperties(mlbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    setExpandAlignProperties(metadataSyncCombo, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    xmpSidecarCombo = Gtk::manage(new Gtk::ComboBoxText());
    xmpSidecarCombo->set_active(0);
    xmpSidecarCombo->append(M("PREFERENCES_XMP_SIDECAR_MODE_STD"));
    xmpSidecarCombo->append(M("PREFERENCES_XMP_SIDECAR_MODE_EXT"));

    mlbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_XMP_SIDECAR_MODE")));
    mtbl->attach(*mlbl, 0, 2, 1, 1);
    mtbl->attach_next_to(*xmpSidecarCombo, *mlbl, Gtk::POS_RIGHT, 1, 1);
    setExpandAlignProperties(mlbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    setExpandAlignProperties(xmpSidecarCombo, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    mf->add(*mtbl);
    vbImageProcessing->pack_start(*mf, Gtk::PACK_SHRINK, 4);

    // Directories
    Gtk::Frame* cdf = Gtk::manage(new Gtk::Frame(M("PREFERENCES_DIRECTORIES")));
    Gtk::Grid* dirgrid = Gtk::manage(new Gtk::Grid());
    setExpandAlignProperties(dirgrid, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    // Dark Frames Dir
    Gtk::Label *dfLab = Gtk::manage(new Gtk::Label(M("PREFERENCES_DIRDARKFRAMES")));
    setExpandAlignProperties(dfLab, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    darkFrameDir = Gtk::manage(new MyFileChooserButton(M("PREFERENCES_DIRDARKFRAMES"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    setExpandAlignProperties(darkFrameDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    dfLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_FOUND")));
    setExpandAlignProperties(dfLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    dirgrid->attach_next_to(*dfLab, Gtk::POS_TOP, 1, 1);
    dirgrid->attach_next_to(*darkFrameDir, *dfLab, Gtk::POS_RIGHT, 1, 1);
    dirgrid->attach_next_to(*dfLabel, *darkFrameDir, Gtk::POS_RIGHT, 1, 1);

    dfconn = darkFrameDir->signal_selection_changed().connect ( sigc::mem_fun (*this, &Preferences::darkFrameChanged));

    // Flatfield Dir
    Gtk::Label *ffLab = Gtk::manage(new Gtk::Label(M("PREFERENCES_FLATFIELDSDIR")));
    setExpandAlignProperties(ffLab, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    flatFieldDir = Gtk::manage(new MyFileChooserButton(M("PREFERENCES_FLATFIELDSDIR"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    setExpandAlignProperties(flatFieldDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    ffLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_FOUND")));
    setExpandAlignProperties(ffLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    dirgrid->attach_next_to(*ffLab, *dfLab, Gtk::POS_BOTTOM, 1, 1);
    dirgrid->attach_next_to(*flatFieldDir, *ffLab, Gtk::POS_RIGHT, 1, 1);
    dirgrid->attach_next_to(*ffLabel, *flatFieldDir, Gtk::POS_RIGHT, 1, 1);

    ffconn = flatFieldDir->signal_selection_changed().connect ( sigc::mem_fun (*this, &Preferences::flatFieldChanged));

    //Cluts Dir
    Gtk::Label *clutsDirLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_CLUTSDIR")));
    setExpandAlignProperties(clutsDirLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    clutsDir = Gtk::manage(new MyFileChooserButton(M("PREFERENCES_CLUTSDIR"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    setExpandAlignProperties(clutsDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    dirgrid->attach_next_to(*clutsDirLabel, *ffLab, Gtk::POS_BOTTOM, 1, 1);
    dirgrid->attach_next_to(*clutsDir, *clutsDirLabel, Gtk::POS_RIGHT, 1, 1);

    //Camera Profiles Dir
    Gtk::Label *cameraProfilesDirLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_CAMERAPROFILESDIR")));
    setExpandAlignProperties(cameraProfilesDirLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    cameraProfilesDir = Gtk::manage(new MyFileChooserButton(M("PREFERENCES_CAMERAPROFILESDIR"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    setExpandAlignProperties(cameraProfilesDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    dirgrid->attach_next_to(*cameraProfilesDirLabel, *clutsDirLabel, Gtk::POS_BOTTOM, 1, 1);
    dirgrid->attach_next_to(*cameraProfilesDir, *cameraProfilesDirLabel, Gtk::POS_RIGHT, 1, 1);

    //Lens Profiles Dir
    Gtk::Label *lensProfilesDirLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_LENSPROFILESDIR")));
    lensProfilesDirLabel->set_tooltip_text(M("PREFERENCES_LENSPROFILESDIR_TOOLTIP"));
    setExpandAlignProperties(lensProfilesDirLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    lensProfilesDir = Gtk::manage(new MyFileChooserButton(M("PREFERENCES_LENSPROFILESDIR"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    setExpandAlignProperties(lensProfilesDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    dirgrid->attach_next_to(*lensProfilesDirLabel, *cameraProfilesDirLabel, Gtk::POS_BOTTOM, 1, 1);
    dirgrid->attach_next_to(*lensProfilesDir, *lensProfilesDirLabel, Gtk::POS_RIGHT, 1, 1);

    // Lensfun DB dir
    Gtk::Label *lensfunDbDirLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_LENSFUNDBDIR")));
    lensfunDbDirLabel->set_tooltip_text(M("PREFERENCES_LENSFUNDBDIR_TOOLTIP"));
    setExpandAlignProperties(lensfunDbDirLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    lensfunDbDir = Gtk::manage(new MyFileChooserEntry(M("PREFERENCES_LENSFUNDBDIR"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    lensfunDbDir->set_placeholder_text(Glib::ustring::compose("(%1)", M("GENERAL_AUTO")));
    setExpandAlignProperties(lensfunDbDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    dirgrid->attach_next_to(*lensfunDbDirLabel, *lensProfilesDirLabel, Gtk::POS_BOTTOM, 1, 1);
    dirgrid->attach_next_to(*lensfunDbDir, *lensfunDbDirLabel, Gtk::POS_RIGHT, 1, 1);

    //Pack directories to Image Processing panel
    cdf->add(*dirgrid);
    vbImageProcessing->pack_start (*cdf, Gtk::PACK_SHRINK, 4 );

    // Crop
    Gtk::Frame *cropFrame = Gtk::manage(new Gtk::Frame(M("PREFERENCES_CROP")));
    cropFrame->set_label_align (0.025, 0.5);
    Gtk::Grid *cropGrid = Gtk::manage(new Gtk::Grid());
    Gtk::Label *cropGuidesLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_CROP_GUIDES"), Gtk::ALIGN_START));
    cropGuidesCombo = Gtk::manage(new Gtk::ComboBoxText());
    cropGuidesCombo->append(M("PREFERENCES_CROP_GUIDES_NONE"));
    cropGuidesCombo->append(M("PREFERENCES_CROP_GUIDES_FRAME"));
    cropGuidesCombo->append(M("PREFERENCES_CROP_GUIDES_FULL"));
    cropAutoFitCB = Gtk::manage(new Gtk::CheckButton());
    Gtk::Label *cropAutoFitLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_CROP_AUTO_FIT"), Gtk::ALIGN_START));
    cropAutoFitLbl->set_line_wrap(true);
    cropAutoFitCB->add(*cropAutoFitLbl);
    cropGrid->attach(*cropGuidesLbl, 0, 0, 1, 1);
    cropGrid->attach(*cropGuidesCombo, 1, 0, 1, 1);
    cropGrid->attach(*cropAutoFitCB, 0, 1, 2, 1);
    cropFrame->add(*cropGrid);
    vbImageProcessing->pack_start(*cropFrame, Gtk::PACK_SHRINK, 4);

    Gtk::Frame *rawDecoderFrame = Gtk::manage(new Gtk::Frame(M("PREFERENCES_RAW_DECODER")));
    Gtk::Box *rawDecoderContainer = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    rawDecoderFrame->add(*rawDecoderContainer);
    enableLibRaw = Gtk::manage(new Gtk::CheckButton());
    enableLibRaw->add(*Gtk::manage(new Gtk::Label(M("PREFERENCES_RAW_DECODER_ENABLE_LIBRAW"))));
    rawDecoderContainer->pack_start(*enableLibRaw);
    vbImageProcessing->pack_start(*rawDecoderFrame, Gtk::PACK_SHRINK, 4);

    // Other: max zoom
    {
      Gtk::Frame *frame = Gtk::manage(new Gtk::Frame(M("GENERAL_OTHER")));
      frame->set_label_align (0.025, 0.5);
      Gtk::Grid *grid = Gtk::manage(new Gtk::Grid());

      Gtk::Label *label = Gtk::manage(new Gtk::Label(M("PREFERENCES_MAX_ZOOM_TITLE"), Gtk::ALIGN_START));
      label->set_line_wrap(true);
      grid->attach(*label, 0, 0);

      maxZoomCombo = Gtk::manage(new Gtk::ComboBoxText());

      // Labels order matches to Options::MaxZoom enum
      for (int i = 1; i <= 8; ++i) {
        maxZoomCombo->append(Glib::ustring::compose("%100%%", i));
      }
      maxZoomCombo->append("1600%");

      grid->attach(*maxZoomCombo, 1, 0, 1, 1);
      frame->add(*grid);
      vbImageProcessing->pack_start(*frame, Gtk::PACK_SHRINK, 4);
    }

    swImageProcessing->add(*vbImageProcessing);

    return swImageProcessing;
}

Gtk::Widget* Preferences::getPerformancePanel()
{
    swPerformance = Gtk::manage(new Gtk::ScrolledWindow());
    swPerformance->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Box* vbPerformance = Gtk::manage ( new Gtk::Box(Gtk::ORIENTATION_VERTICAL) );
    vbPerformance->set_spacing (4);

    Gtk::Frame* fprevdemo = Gtk::manage(new Gtk::Frame(M("PREFERENCES_PREVDEMO")));
    Gtk::Box* hbprevdemo = Gtk::manage(new Gtk::Box());
    hbprevdemo->set_spacing(4);
    Gtk::Label* lprevdemo = Gtk::manage (new Gtk::Label (M("PREFERENCES_PREVDEMO_LABEL"), Gtk::ALIGN_START));
    cprevdemo = Gtk::manage(new Gtk::ComboBoxText());
    cprevdemo->append(M("PREFERENCES_PREVDEMO_FAST"));
    cprevdemo->append(M("PREFERENCES_PREVDEMO_SIDECAR"));
    cprevdemo->set_active(1);
    hbprevdemo->pack_start(*lprevdemo, Gtk::PACK_SHRINK);
    hbprevdemo->pack_start(*cprevdemo);
    fprevdemo->add(*hbprevdemo);
    vbPerformance->pack_start (*fprevdemo, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* ftiffserialize = Gtk::manage(new Gtk::Frame(M("PREFERENCES_SERIALIZE_TIFF_READ")));
    Gtk::Box* htiffserialize = Gtk::manage(new Gtk::Box());
    htiffserialize->set_spacing(4);
    ctiffserialize = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SERIALIZE_TIFF_READ_LABEL")));
    ctiffserialize->set_tooltip_text(M("PREFERENCES_SERIALIZE_TIFF_READ_TOOLTIP"));
    htiffserialize->pack_start(*ctiffserialize);
    ftiffserialize->add(*htiffserialize);
    vbPerformance->pack_start (*ftiffserialize, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* fclut = Gtk::manage(new Gtk::Frame(M("PREFERENCES_CLUTSCACHE")));
#ifdef _OPENMP
    placeSpinBox(fclut, clutCacheSizeSB, "PREFERENCES_CLUTSCACHE_LABEL", 0, 1, 5, 2, 1, 3 * omp_get_num_procs());
#else
    placeSpinBox(fclut, clutCacheSizeSB, "PREFERENCES_CLUTSCACHE_LABEL", 0, 1, 5, 2, 1, 12);
#endif
    vbPerformance->pack_start (*fclut, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* fchunksize = Gtk::manage ( new Gtk::Frame (M ("PREFERENCES_CHUNKSIZES")) );
    fchunksize->set_label_align(0.025, 0.5);
    Gtk::Box* chunkSizeVB = Gtk::manage ( new Gtk::Box(Gtk::ORIENTATION_VERTICAL) );

    Gtk::Box* measureHB = Gtk::manage ( new Gtk::Box () );
    measureHB->set_spacing (4);
    measureCB = Gtk::manage ( new Gtk::CheckButton (M ("PREFERENCES_PERFORMANCE_MEASURE")) );
    measureCB->set_tooltip_text (M ("PREFERENCES_PERFORMANCE_MEASURE_HINT"));
    measureHB->pack_start(*measureCB, Gtk::PACK_SHRINK, 0);
    chunkSizeVB->add(*measureHB);

    placeSpinBox(chunkSizeVB, chunkSizeAMSB, "PREFERENCES_CHUNKSIZE_RAW_AMAZE", 0, 1, 5, 2, 1, 16);
    placeSpinBox(chunkSizeVB, chunkSizeCASB, "PREFERENCES_CHUNKSIZE_RAW_CA", 0, 1, 5, 2, 1, 16);
    placeSpinBox(chunkSizeVB, chunkSizeRCDSB, "PREFERENCES_CHUNKSIZE_RAW_RCD", 0, 1, 5, 2, 1, 16);
    placeSpinBox(chunkSizeVB, chunkSizeRGBSB, "PREFERENCES_CHUNKSIZE_RGB", 0, 1, 5, 2, 1, 16);
    placeSpinBox(chunkSizeVB, chunkSizeXTSB, "PREFERENCES_CHUNKSIZE_RAW_XT", 0, 1, 5, 2, 1, 16);

    fchunksize->add (*chunkSizeVB);

    vbPerformance->pack_start (*fchunksize, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* finspect = Gtk::manage ( new Gtk::Frame (M ("PREFERENCES_INSPECT_LABEL")) );
    finspect->set_label_align(0.025, 0.5);
    Gtk::Box* inspectorvb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    placeSpinBox(inspectorvb, maxInspectorBuffersSB, "PREFERENCES_INSPECT_MAXBUFFERS_LABEL", 0, 1, 5, 2, 1, 12, "PREFERENCES_INSPECT_MAXBUFFERS_TOOLTIP");

    Gtk::Box* insphb = Gtk::manage(new Gtk::Box());
    thumbnailInspectorMode = Gtk::manage(new Gtk::ComboBoxText());
    thumbnailInspectorMode->append(M("PREFERENCES_THUMBNAIL_INSPECTOR_JPEG"));
    thumbnailInspectorMode->append(M("PREFERENCES_THUMBNAIL_INSPECTOR_RAW"));
    thumbnailInspectorMode->append(M("PREFERENCES_THUMBNAIL_INSPECTOR_RAW_IF_NO_JPEG_FULLSIZE"));
    insphb->pack_start(*Gtk::manage(new Gtk::Label(M("PREFERENCES_THUMBNAIL_INSPECTOR_MODE"))), Gtk::PACK_SHRINK, 4);
    insphb->pack_start(*thumbnailInspectorMode);
    inspectorvb->pack_start(*insphb);
    finspect->add (*inspectorvb);
    vbPerformance->pack_start (*finspect, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* threadsFrame = Gtk::manage ( new Gtk::Frame (M ("PREFERENCES_PERFORMANCE_THREADS")) );
    threadsFrame->set_label_align(0.025, 0.5);
    Gtk::Box* threadsVBox = Gtk::manage ( new Gtk::Box(Gtk::ORIENTATION_VERTICAL) );

#ifdef _OPENMP
    int maxThreadNumber = omp_get_max_threads();
#else
    int maxThreadNumber = 10;
#endif


    placeSpinBox(threadsVBox, threadsSpinBtn, "PREFERENCES_PERFORMANCE_THREADS_LABEL", 0, 1, 5, 2, 0, maxThreadNumber);

    threadsFrame->add (*threadsVBox);

    vbPerformance->pack_start (*threadsFrame, Gtk::PACK_SHRINK, 4);
    swPerformance->add(*vbPerformance);

    return swPerformance;
}

Gtk::Widget* Preferences::getAIModelsPanel()
{
    namespace aimodels = rtengine::aimodels;

    Gtk::ScrolledWindow* const scrolled = Gtk::manage(new Gtk::ScrolledWindow());
    scrolled->set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
    Gtk::Box* const page = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));

    Gtk::Label* const intro = Gtk::manage(new Gtk::Label(M("PREFERENCES_AIMODELS_INTRO"), Gtk::ALIGN_START));
    intro->set_line_wrap(true);
    intro->set_xalign(0.f);
    intro->set_max_width_chars(80);
    page->pack_start(*intro, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* const frame = Gtk::manage(new Gtk::Frame(M("PREFERENCES_AIMODELS_FRAME")));
    frame->set_label_align(0.025, 0.5);
    Gtk::Grid* const grid = Gtk::manage(new Gtk::Grid());
    grid->set_row_spacing(4);
    grid->set_column_spacing(12);
    grid->set_border_width(8);

    const auto megabytes = [](long long mb) {
        return mb >= 1000
            ? Glib::ustring::compose("%1 GB", Glib::ustring::format(std::fixed, std::setprecision(1), mb / 1000.0))
            : Glib::ustring::compose("%1 MB", mb);
    };
    int row = 0;
    // A chooser: "Automatic" (id "auto": whatever is best of what is
    // installed), then every installed model by name and size. With nothing
    // installed the row says so and where the files go.
    const auto chooser = [&](Gtk::ComboBoxText*& combo, aimodels::Role role, const char* labelKey, const char* tipKey,
                             bool nextStart) {
        Glib::ustring text = M(labelKey);
        if (nextStart) {
            text += Glib::ustring(" (") + M("PREFERENCES_APPLNEXTSTARTUP") + ")";
        }
        Gtk::Label* const label = Gtk::manage(new Gtk::Label(text, Gtk::ALIGN_START));
        label->set_tooltip_text(M(tipKey));
        combo = Gtk::manage(new Gtk::ComboBoxText());
        combo->set_hexpand(true);
        combo->set_tooltip_text(M(tipKey));
        const auto installed = aimodels::installed(role);
        if (installed.empty()) {
            combo->append("auto", M("PREFERENCES_AIMODELS_NONE"));
            combo->set_sensitive(false);
        } else if (role == aimodels::Role::WideFill) {
            combo->append("auto", Glib::ustring::compose(M("PREFERENCES_AIMODELS_ON"), installed.front().name,
                                                         megabytes(installed.front().megabytes)));
            combo->append(aimodels::kOff, M("PREFERENCES_AIMODELS_OFF"));
        } else {
            combo->append("auto", Glib::ustring::compose(M("PREFERENCES_AIMODELS_AUTO"), installed.front().name));
            for (const auto& choice : installed) {
                combo->append(choice.id, Glib::ustring::compose("%1  \u2014  %2", choice.name, megabytes(choice.megabytes)));
            }
        }
        combo->set_active_id("auto");
        grid->attach(*label, 0, row, 1, 1);
        grid->attach(*combo, 1, row, 1, 1);
        ++row;
    };
    chooser(aiModelScene, aimodels::Role::Scene, "PREFERENCES_AIMODELS_SCENE", "PREFERENCES_AIMODELS_SCENE_TIP", true);
    chooser(aiModelSubject, aimodels::Role::Subject, "PREFERENCES_AIMODELS_SUBJECT", "PREFERENCES_AIMODELS_SUBJECT_TIP", true);
    chooser(aiModelSelect, aimodels::Role::Select, "PREFERENCES_AIMODELS_SELECT", "PREFERENCES_AIMODELS_SELECT_TIP", false);
    chooser(aiModelWideFill, aimodels::Role::WideFill, "PREFERENCES_AIMODELS_WIDEFILL", "PREFERENCES_AIMODELS_WIDEFILL_TIP", false);
    frame->add(*grid);
    page->pack_start(*frame, Gtk::PACK_SHRINK, 4);

    Gtk::Frame* const memoryFrame = Gtk::manage(new Gtk::Frame(M("PREFERENCES_AIMODELS_MEMORY")));
    memoryFrame->set_label_align(0.025, 0.5);
    Gtk::Box* const memoryBox = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
    memoryBox->set_border_width(8);
    aiKeepLoaded = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_AIMODELS_KEEP")));
    aiKeepLoaded->set_tooltip_text(M("PREFERENCES_AIMODELS_KEEP_TIP"));
    memoryBox->pack_start(*aiKeepLoaded, Gtk::PACK_SHRINK);
    memoryFrame->add(*memoryBox);
    page->pack_start(*memoryFrame, Gtk::PACK_SHRINK, 4);

    // Where the files live, so a model can be added by hand.
    Gtk::Label* const where = Gtk::manage(new Gtk::Label(Glib::ustring::compose(
        M("PREFERENCES_AIMODELS_FOLDERS"),
        Glib::build_filename(App::get().argv0(), "models"),
        Glib::build_filename(Options::rtdir, "models")), Gtk::ALIGN_START));
    where->set_line_wrap(true);
    where->set_xalign(0.f);
    where->set_selectable(true);
    where->set_max_width_chars(80);
    where->get_style_context()->add_class("dim-label");
    page->pack_start(*where, Gtk::PACK_SHRINK, 4);

    scrolled->add(*page);
    return scrolled;
}

Gtk::Widget* Preferences::getColorManPanel ()
{
    swColorMan = Gtk::manage(new Gtk::ScrolledWindow());
    swColorMan->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Box* vbColorMan = Gtk::manage (new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    vbColorMan->set_spacing (4);

    iccDir = Gtk::manage(new MyFileChooserButton(M("PREFERENCES_ICCDIR"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    setExpandAlignProperties(iccDir, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    Gtk::Label* pdlabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_ICCDIR"), Gtk::ALIGN_START));
    setExpandAlignProperties(pdlabel, false, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);

    Gtk::Grid* iccdgrid = Gtk::manage(new Gtk::Grid());
    setExpandAlignProperties(iccdgrid, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);
    iccdgrid->set_column_spacing(4);


    iccdgrid->attach(*pdlabel, 0, 0, 1, 1);
    iccdgrid->attach(*iccDir, 1, 0, 1, 1);

    iccDir->signal_selection_changed().connect(sigc::mem_fun(this, &Preferences::iccDirChanged));

    vbColorMan->pack_start (*iccdgrid, Gtk::PACK_SHRINK);


    //------------------------- MONITOR ----------------------

    Gtk::Frame* fmonitor = Gtk::manage(new Gtk::Frame(M("PREFERENCES_MONITOR")));
    Gtk::Grid* gmonitor = Gtk::manage(new Gtk::Grid());
    gmonitor->set_column_spacing(4);

    monProfile = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(monProfile, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    Gtk::Label* mplabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_MONPROFILE"), Gtk::ALIGN_START));
    setExpandAlignProperties(mplabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    monIntent = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(monIntent, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    Gtk::Label* milabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_MONINTENT"), Gtk::ALIGN_START));
    setExpandAlignProperties(milabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    monProfile->append(M("PREFERENCES_PROFILE_NONE"));
    monProfile->set_active(0);

    const std::vector<Glib::ustring> profiles = rtengine::ICCStore::getInstance()->getProfiles(rtengine::ICCStore::ProfileType::MONITOR);

    for (const auto& profile : profiles) {
        if (profile.find("file:") != 0) {
            monProfile->append(profile);
        }
    }

    // same order as the enum
    monIntent->append(M("PREFERENCES_INTENT_PERCEPTUAL"));
    monIntent->append(M("PREFERENCES_INTENT_RELATIVE"));
    monIntent->append(M("PREFERENCES_INTENT_ABSOLUTE"));
    monIntent->set_active(1);
    monIntent->set_size_request(120, -1);

    monBPC = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_CMMBPC")));
    setExpandAlignProperties(monBPC, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    monBPC->set_active(true);

    cbAutoMonProfile = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_AUTOMONPROFILE")));
    setExpandAlignProperties(cbAutoMonProfile, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    autoMonProfileConn = cbAutoMonProfile->signal_toggled().connect(sigc::mem_fun(*this, &Preferences::autoMonProfileToggled));

    int row = 0;
    gmonitor->attach(*mplabel, 0, row, 1, 1);
    gmonitor->attach(*monProfile, 1, row, 1, 1);
    ++row;
    gmonitor->attach(*cbAutoMonProfile, 1, row, 1, 1);
#if defined(__APPLE__)
    cbAutoMonProfile->set_active(false);
    cbAutoMonProfile->set_sensitive(false);
    cbAutoMonProfile->set_tooltip_text(M("PREFERENCES_AUTOMONPROFILE_WARNOSX"));
#endif
    ++row;
    gmonitor->attach(*milabel, 0, row, 1, 1);
    gmonitor->attach(*monIntent, 1, row, 1, 1);
    ++row;
    gmonitor->attach(*monBPC, 0, row, 2, 1);

    autoMonProfileToggled();

    fmonitor->add(*gmonitor);

    vbColorMan->pack_start (*fmonitor, Gtk::PACK_SHRINK);

    //------------------------- PRINTER ----------------------

    Gtk::Frame* fprinter = Gtk::manage(new Gtk::Frame(M("PREFERENCES_PRINTER")));
    Gtk::Grid* gprinter = Gtk::manage(new Gtk::Grid());
    gprinter->set_column_spacing(4);
    prtProfile = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(prtProfile, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    Gtk::Label* pplabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_PRTPROFILE")));
    setExpandAlignProperties(pplabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    prtIntent = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(prtIntent, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_CENTER);
    Gtk::Label* pilabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_PRTINTENT")));
    setExpandAlignProperties(pilabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    prtProfile->append(M("PREFERENCES_PROFILE_NONE"));
    prtProfile->set_active(0);

    const std::vector<Glib::ustring> prtprofiles = rtengine::ICCStore::getInstance()->getProfiles(rtengine::ICCStore::ProfileType::PRINTER);

    for (const auto& prtprofile : prtprofiles) {
        prtProfile->append(prtprofile);
    }

    // same order as the enum
    prtIntent->append(M("PREFERENCES_INTENT_PERCEPTUAL"));
    prtIntent->append(M("PREFERENCES_INTENT_RELATIVE"));
    prtIntent->append(M("PREFERENCES_INTENT_ABSOLUTE"));
    prtIntent->set_active(1);

    prtBPC = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_CMMBPC")));
    setExpandAlignProperties(prtBPC, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    prtBPC->set_active(true);

    row = 0;
    gprinter->attach(*pplabel, 0, row, 1, 1);
    gprinter->attach(*prtProfile, 1, row, 1, 1);
    ++row;
    gprinter->attach(*pilabel, 0, row, 1, 1);
    gprinter->attach(*prtIntent, 1, row, 1, 1);
    ++row;
    gprinter->attach(*prtBPC, 0, row, 2, 1);

    autoMonProfileToggled();

    fprinter->add(*gprinter);

    vbColorMan->pack_start (*fprinter, Gtk::PACK_SHRINK);

    //-------------CIECAM
    Gtk::Frame* fcie = Gtk::manage(new Gtk::Frame(M("PREFERENCES_CIE")));
    Gtk::Grid* gcie = Gtk::manage(new Gtk::Grid());
    gcie->set_column_spacing(4);
    mcie = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_CIEARTIF")));
    setExpandAlignProperties(mcie, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    mcie->set_active(true);
    int rowc = 0;
    gcie->attach(*mcie, 0, rowc, 1, 1);
    fcie->add(*gcie);

    vbColorMan->pack_start (*fcie, Gtk::PACK_SHRINK);


    //------------White-Balance auto temperature correlation

    Gtk::Frame* fwbacorr = Gtk::manage(new Gtk::Frame(M("PREFERENCES_WBACORR")));
    fwbacorr->set_tooltip_text(M("PREFERENCES_WBACORR_TOOLTIP"));
    fwbacorr->set_label_align(0.025, 0.5);
    Gtk::Box* wbaVB = Gtk::manage ( new Gtk::Box(Gtk::ORIENTATION_VERTICAL) );
    Gtk::Box* wbah = Gtk::manage ( new Gtk::Box () );
    wbah->set_spacing (4);

    mwbaena = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_WBAENA")));
    setExpandAlignProperties(mwbaena, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    mwbaena->set_active(true);
    wbah->pack_start(*mwbaena, Gtk::PACK_SHRINK, 0);
    wbaVB->add(*wbah);

    fwbacorr->add (*wbaVB);
    vbColorMan->pack_start (*fwbacorr, Gtk::PACK_SHRINK);
    //-------------

    swColorMan->add(*vbColorMan);
    return swColorMan;
}

Gtk::Widget* Preferences::getGeneralPanel()
{
    swGeneral = Gtk::manage(new Gtk::ScrolledWindow());
    swGeneral->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Grid* vbGeneral = Gtk::manage ( new Gtk::Grid () );
    vbGeneral->set_column_spacing (4);
    vbGeneral->set_row_spacing (4);

    Gtk::Frame* fworklflow = Gtk::manage(new Gtk::Frame(M("PREFERENCES_WORKFLOW")));
    setExpandAlignProperties(fworklflow, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_START);
    Gtk::Grid* workflowGrid = Gtk::manage(new Gtk::Grid());
    workflowGrid->set_column_spacing(4);
    workflowGrid->set_row_spacing(4);
    setExpandAlignProperties(workflowGrid, false, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);

    Gtk::Label* flayoutlab = Gtk::manage(new Gtk::Label(M("PREFERENCES_EDITORLAYOUT")));
    setExpandAlignProperties(flayoutlab, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    editorLayout = Gtk::manage (new MyComboBoxText ());
    setExpandAlignProperties(editorLayout, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_BASELINE);
    editorLayout->append(M("PREFERENCES_SINGLETAB"));
    editorLayout->append(M("PREFERENCES_SINGLETABVERTAB"));
    editorLayout->append(M("PREFERENCES_MULTITAB"));
    editorLayout->append(M("PREFERENCES_MULTITABDUALMON"));
    editorLayout->set_active(2);
    Gtk::CellRendererText* cellRenderer = dynamic_cast<Gtk::CellRendererText*>(editorLayout->get_first_cell());
    cellRenderer->property_ellipsize() = Pango::ELLIPSIZE_MIDDLE;
    cellRenderer->property_ellipsize_set() = true;
    editorLayout->signal_changed().connect(sigc::mem_fun(*this, &Preferences::layoutComboChanged));
    layoutComboChanged(); // update the tooltip
    workflowGrid->attach_next_to(*flayoutlab, Gtk::POS_LEFT, 1, 1);
    workflowGrid->attach_next_to(*editorLayout, *flayoutlab, Gtk::POS_RIGHT, 1, 1);

    Gtk::Label* curveBBoxPosL = Gtk::manage(new Gtk::Label(M("PREFERENCES_CURVEBBOXPOS")));
    setExpandAlignProperties(curveBBoxPosL, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    curveBBoxPosC = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(curveBBoxPosC, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_BASELINE);
    curveBBoxPosC->append(M("PREFERENCES_CURVEBBOXPOS_ABOVE"));
    curveBBoxPosC->append(M("PREFERENCES_CURVEBBOXPOS_RIGHT"));
    curveBBoxPosC->append(M("PREFERENCES_CURVEBBOXPOS_BELOW"));
    curveBBoxPosC->append(M("PREFERENCES_CURVEBBOXPOS_LEFT"));
    curveBBoxPosC->set_active(1);
    workflowGrid->attach_next_to(*curveBBoxPosL, *flayoutlab, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*curveBBoxPosC, *editorLayout, Gtk::POS_BOTTOM, 1, 1);


    // Filmstrip belongs with the other editor-layout settings, not under
    // File Browser: it is part of the editor, and nobody looks for it there.
    filmstripAtBottomCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_FSTRIP_AT_BOTTOM")));
    filmstripAtBottomCB->set_tooltip_text(M("PREFERENCES_FSTRIP_AT_BOTTOM_TIP"));
    setExpandAlignProperties(filmstripAtBottomCB, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    workflowGrid->attach_next_to(*filmstripAtBottomCB, *curveBBoxPosL, Gtk::POS_BOTTOM, 2, 1);

    // Previously only reachable from the browser title's context menu.
    browserTitlePin = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_FSTRIP_FOLDER_NAME")));
    browserTitlePin->set_tooltip_text(M("PREFERENCES_FSTRIP_FOLDER_NAME_TIP"));
    setExpandAlignProperties(browserTitlePin, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    workflowGrid->attach_next_to(*browserTitlePin, *filmstripAtBottomCB, Gtk::POS_BOTTOM, 2, 1);

    reduceMotionCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_REDUCEMOTION")));
    setExpandAlignProperties(reduceMotionCB, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    workflowGrid->attach_next_to(*reduceMotionCB, *browserTitlePin, Gtk::POS_BOTTOM, 2, 1);

    Gtk::Label* complexityL = Gtk::manage(new Gtk::Label(M("PREFERENCES_COMPLEXITYLOC")));
    setExpandAlignProperties(complexityL, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    complexitylocal = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(complexitylocal, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_BASELINE);
    complexitylocal->append(M("PREFERENCES_COMPLEXITY_EXP"));
    complexitylocal->append(M("PREFERENCES_COMPLEXITY_NORM"));
    complexitylocal->append(M("PREFERENCES_COMPLEXITY_SIMP"));
    complexitylocal->set_active(2);
    workflowGrid->attach_next_to(*complexityL, *reduceMotionCB, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*complexitylocal, *curveBBoxPosC, Gtk::POS_BOTTOM, 1, 1);


    Gtk::Label* spotlocalL = Gtk::manage(new Gtk::Label(M("PREFERENCES_SPOTLOC")));
    setExpandAlignProperties(spotlocalL, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    spotlocal = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(spotlocal, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_BASELINE);
    spotlocal->append(M("TP_LOCALLAB_EXNORM"));
    spotlocal->append(M("TP_LOCALLAB_EXECLU"));
    spotlocal->append(M("TP_LOCALLAB_EXFULL"));
    spotlocal->append(M("TP_LOCALLAB_EXMAIN"));
    spotlocal->set_active(2);
    workflowGrid->attach_next_to(*spotlocalL, *complexityL, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*spotlocal, *complexitylocal, Gtk::POS_BOTTOM, 1, 1);


    zoomOnScrollCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_ZOOMONSCROLL")));
    setExpandAlignProperties(zoomOnScrollCB, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    //workflowGrid->attach_next_to(*zoomOnScrollCB, *complexityL, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*zoomOnScrollCB, *spotlocalL, Gtk::POS_BOTTOM, 1, 1);

    inspectorWindowCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_INSPECTORWINDOW")));
    setExpandAlignProperties(inspectorWindowCB, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
   // workflowGrid->attach_next_to(*inspectorWindowCB, *complexitylocal, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*inspectorWindowCB, *spotlocal, Gtk::POS_BOTTOM, 1, 1);

    soloModeCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_TOOLPANELSOLOMODE")));
    setExpandAlignProperties(soloModeCB, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    soloModeCB->set_tooltip_text(M("PREFERENCES_TOOLPANELSOLOMODE_TOOLTIP"));
    workflowGrid->attach_next_to(*soloModeCB, *zoomOnScrollCB, Gtk::POS_BOTTOM, 1, 1);

    Gtk::Label* uiComplexityL = Gtk::manage(new Gtk::Label(M("PREFERENCES_UICOMPLEXITY")));
    setExpandAlignProperties(uiComplexityL, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    uiComplexityCB = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(uiComplexityCB, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_BASELINE);
    uiComplexityCB->append(M("PREFERENCES_UICOMPLEXITY_BEGINNER"));
    uiComplexityCB->append(M("PREFERENCES_UICOMPLEXITY_STANDARD"));
    uiComplexityCB->append(M("PREFERENCES_UICOMPLEXITY_EXPERT"));
    uiComplexityCB->set_active(2);
    workflowGrid->attach_next_to(*uiComplexityL, *soloModeCB, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*uiComplexityCB, *uiComplexityL, Gtk::POS_RIGHT, 1, 1);

    ckbHistogramPositionLeft = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_HISTOGRAMPOSITIONLEFT")));
    setExpandAlignProperties(ckbHistogramPositionLeft, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    workflowGrid->attach_next_to(*ckbHistogramPositionLeft, *uiComplexityL, Gtk::POS_BOTTOM, 1, 1);

    ckbFileBrowserToolbarSingleRow = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_FILEBROWSERTOOLBARSINGLEROW")));
    setExpandAlignProperties(ckbFileBrowserToolbarSingleRow, false, false, Gtk::ALIGN_START, Gtk::ALIGN_START);
    ckbShowFilmStripToolBar = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SHOWFILMSTRIPTOOLBAR")));
    setExpandAlignProperties(ckbShowFilmStripToolBar, false, false, Gtk::ALIGN_START, Gtk::ALIGN_START);
    workflowGrid->attach_next_to(*ckbFileBrowserToolbarSingleRow, *ckbHistogramPositionLeft, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*ckbShowFilmStripToolBar, *ckbFileBrowserToolbarSingleRow, Gtk::POS_BOTTOM, 1, 1);

    Gtk::Label* hb4label = Gtk::manage(new Gtk::Label(M("PREFERENCES_TP_LABEL")));
    setExpandAlignProperties(hb4label, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    ckbHideTPVScrollbar = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_TP_VSCROLLBAR")));
    setExpandAlignProperties(ckbHideTPVScrollbar, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    workflowGrid->attach_next_to(*hb4label, *ckbShowFilmStripToolBar, Gtk::POS_BOTTOM, 1, 1);
    workflowGrid->attach_next_to(*ckbHideTPVScrollbar, *hb4label, Gtk::POS_RIGHT, 1, 1);
    ckbAutoSaveTpOpen = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_AUTOSAVE_TP_OPEN")));
    workflowGrid->attach_next_to(*ckbAutoSaveTpOpen, *hb4label, Gtk::POS_BOTTOM, 1, 1);
    btnSaveTpOpenNow = Gtk::manage(new Gtk::Button(M("PREFERENCES_SAVE_TP_OPEN_NOW")));
    setExpandAlignProperties(btnSaveTpOpenNow, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    workflowGrid->attach_next_to(*btnSaveTpOpenNow, *ckbAutoSaveTpOpen, Gtk::POS_RIGHT, 1, 1);

    auto save_tp_open_now =
    [&]() -> void {
        parent->writeToolExpandedStatus(moptions.tpOpen);
    };
    btnSaveTpOpenNow->signal_clicked().connect(save_tp_open_now);

    ckbshowtooltiplocallab = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SHOWTOOLTIP")));
    setExpandAlignProperties(ckbshowtooltiplocallab, false, false, Gtk::ALIGN_START, Gtk::ALIGN_START);
    workflowGrid->attach_next_to(*ckbshowtooltiplocallab, *ckbFileBrowserToolbarSingleRow, Gtk::POS_RIGHT, 1, 1);

    fworklflow->add(*workflowGrid);

    vbGeneral->attach_next_to (*fworklflow, Gtk::POS_TOP, 2, 1);

    // ---------------------------------------------

    Gtk::Frame* flang = Gtk::manage(new Gtk::Frame(M("PREFERENCES_LANG")));
    setExpandAlignProperties(flang, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_START);
    Gtk::Grid* langGrid = Gtk::manage(new Gtk::Grid());
    langGrid->set_column_spacing(4);
    langGrid->set_row_spacing(4);
    setExpandAlignProperties(langGrid, false, false, Gtk::ALIGN_FILL, Gtk::ALIGN_BASELINE);

    ckbLangAutoDetect =  Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_LANGAUTODETECT")));
    setExpandAlignProperties(ckbLangAutoDetect, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);

    Gtk::Label* langlab = Gtk::manage(new Gtk::Label(M("PREFERENCES_SELECTLANG")));
    setExpandAlignProperties(langlab, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    languages = Gtk::manage(new Gtk::ComboBoxText());
    setExpandAlignProperties(languages, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);

    std::vector<Glib::ustring> langs;
    parseDir(App::get().argv0() + "/languages", langs, "");

    for (const auto &lang : langs) {
        if ("default" != lang && "README" != lang && "LICENSE" != lang) {
            auto lang_metadata = langMgr.getMetadata(Glib::build_filename(App::get().argv0() + "/languages", lang));
            const auto &display_name =
                lang_metadata != nullptr
                    ? Glib::ustring(lang_metadata->getLanguageName(lang))
                    : lang;
            languages->append(lang, display_name);
        }
    }

    langGrid->attach_next_to(*ckbLangAutoDetect, Gtk::POS_LEFT, 2, 1);
    langGrid->attach_next_to(*langlab, *ckbLangAutoDetect, Gtk::POS_BOTTOM, 1, 1);
    langGrid->attach_next_to(*languages, *langlab, Gtk::POS_RIGHT, 1, 1);
    flang->add(*langGrid);
    vbGeneral->attach_next_to (*flang, *fworklflow, Gtk::POS_BOTTOM, 2, 1);

    // Appearance ---------------------------------------------

    Gtk::Frame* appearanceFrame = Gtk::manage(new Gtk::Frame(M("PREFERENCES_APPEARANCE")));

    Gtk::Grid* appearanceGrid = Gtk::manage(new Gtk::Grid());
    appearanceGrid->get_style_context()->add_class("grid-spacing");
    setExpandAlignProperties(appearanceGrid, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    Gtk::Label* themeLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_APPEARANCE_THEME")));
    setExpandAlignProperties(themeLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    parseThemeDir(Glib::build_filename(App::get().argv0(), "themes"));

    // MenuButton + menu instead of a combo: menu items report highlight
    // (signal_select), which a combo popup does not expose — highlighting a
    // theme live-previews it, activating commits it, closing the menu without
    // activating reverts to the committed one. Built through the popup
    // factory (GTK4 seam + Windows popup hygiene).
    themeBtn = Gtk::manage(new Gtk::MenuButton());
    themeBtn->set_label(themeNames.empty() ? Glib::ustring("-") : themeNames.front());
    themePopup_ = std::make_unique<steepui::PopupMenu>();

    themeItems = themePopup_->addRadioGroup(
        std::vector<Glib::ustring>(themeNames.begin(), themeNames.end()),
        0,
        [this](int i) {
            // Activate and popdown-hide can arrive in either order, so both
            // set the final theme; whichever runs last wins, same value.
            themeSetActiveRow(i);
            switchThemeTo(themeNames.at(i));
        });

    for (size_t i = 0; i < themeItems.size(); i++) {
        themeItems[i]->signal_select().connect([this, i]() {
            switchThemeTo(themeNames.at(i));
        });
    }

    themePopup_->menu().signal_hide().connect([this]() {
        // Leaving the menu without activating anything ends the preview.
        if (!themeNames.empty()) {
            switchThemeTo(themeNames.at(themeActiveRow));
        }
    });
    themePopup_->attachTo(*themeBtn);

    Gtk::Label* mainFontLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_APPEARANCE_MAINFONT")));
    setExpandAlignProperties(mainFontLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    const auto& options = App::get().options();
    mainFontFB = Gtk::manage(new Gtk::FontButton());
    mainFontFB->set_use_size(true);
    if (options.fontFamily == "default") {
        mainFontFB->set_font_name(Glib::ustring::compose("%1 %2", initialFontFamily, initialFontSize));
    } else {
        mainFontFB->set_font_name(Glib::ustring::compose("%1 %2", options.fontFamily, options.fontSize));
    }

    Gtk::Label* colorPickerFontLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_APPEARANCE_COLORPICKERFONT")));
    setExpandAlignProperties(colorPickerFontLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    colorPickerFontFB = Gtk::manage(new Gtk::FontButton());
    colorPickerFontFB->set_use_size(true);
    if (options.fontFamily == "default") {
        colorPickerFontFB->set_font_name(Glib::ustring::compose("%1 %2", initialFontFamily, initialFontSize));
    } else {
        colorPickerFontFB->set_font_name(Glib::ustring::compose("%1 %2", options.CPFontFamily, options.CPFontSize));
    }

    Gtk::Label* cropMaskColorLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_APPEARANCE_CROPMASKCOLOR")));
    setExpandAlignProperties(cropMaskColorLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    cropMaskColorCB = Gtk::manage(new Gtk::ColorButton());
    cropMaskColorCB->set_use_alpha(true);

    Gtk::Label* navGuideColorLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_APPEARANCE_NAVGUIDECOLOR")));
    setExpandAlignProperties(navGuideColorLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    navGuideColorCB = Gtk::manage(new Gtk::ColorButton());
    navGuideColorCB->set_use_alpha(true);

    Gtk::Separator *vSep = Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_VERTICAL));


    appearanceGrid->attach(*themeLbl,           0, 0, 1, 1);
    appearanceGrid->attach(*themeBtn,           1, 0, 1, 1);
    appearanceGrid->attach(*vSep,               2, 1, 1, 2);
    appearanceGrid->attach(*mainFontLbl,        0, 1, 1, 1);
    appearanceGrid->attach(*mainFontFB,         1, 1, 1, 1);
    appearanceGrid->attach(*cropMaskColorLbl,   3, 1, 1, 1);
    appearanceGrid->attach(*cropMaskColorCB,    4, 1, 1, 1);
    // Also reachable by right-clicking the Edit mode button, but a gesture
    // is not discoverable — the same setting belongs here.
    Gtk::Label* pillScaleLbl = Gtk::manage(new Gtk::Label(M("PREFERENCES_APPEARANCE_PILLSCALE")));
    setExpandAlignProperties(pillScaleLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    pillScaleLbl->set_tooltip_text(M("PREFERENCES_APPEARANCE_PILLSCALE_TIP"));

    pillScaleSB = Gtk::manage(new Gtk::SpinButton());
    pillScaleSB->set_digits(2);
    pillScaleSB->set_increments(0.05, 0.1);
    pillScaleSB->set_range(0.7, 2.2);
    pillScaleSB->set_tooltip_text(M("PREFERENCES_APPEARANCE_PILLSCALE_TIP"));

    appearanceGrid->attach(*colorPickerFontLbl, 0, 2, 1, 1);
    appearanceGrid->attach(*colorPickerFontFB,  1, 2, 1, 1);
    appearanceGrid->attach(*navGuideColorLbl,   3, 2, 1, 1);
    appearanceGrid->attach(*navGuideColorCB,    4, 2, 1, 1);
    appearanceGrid->attach(*pillScaleLbl,       0, 3, 1, 1);
    appearanceGrid->attach(*pillScaleSB,        1, 3, 1, 1);

    appearanceFrame->add(*appearanceGrid);
    vbGeneral->attach_next_to(*appearanceFrame, *flang, Gtk::POS_BOTTOM, 2, 1);

    // ---------------------------------------------

    Gtk::Frame* fclip = Gtk::manage(new Gtk::Frame(M("PREFERENCES_CLIPPINGIND")));
    setExpandAlignProperties(fclip, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);
    Gtk::Grid* clipGrid = Gtk::manage(new Gtk::Grid());
    clipGrid->set_column_spacing(4);
    clipGrid->set_row_spacing(4);
    setExpandAlignProperties(clipGrid, false, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);

    Gtk::Label* hll = Gtk::manage(new Gtk::Label(M("PREFERENCES_HLTHRESHOLD")));
    setExpandAlignProperties(hll, true, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    hlThresh = Gtk::manage(new Gtk::SpinButton());
    setExpandAlignProperties(hlThresh, false, false, Gtk::ALIGN_END, Gtk::ALIGN_BASELINE);
    hlThresh->set_digits(0);
    hlThresh->set_increments(1, 10);
    hlThresh->set_range(0, 255);
    clipGrid->attach_next_to(*hll, Gtk::POS_LEFT, 1, 1);
    clipGrid->attach_next_to(*hlThresh, *hll, Gtk::POS_RIGHT, 1, 1);

    Gtk::Label* shl = Gtk::manage(new Gtk::Label(M("PREFERENCES_SHTHRESHOLD")));
    setExpandAlignProperties(shl, true, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    shThresh = Gtk::manage(new Gtk::SpinButton());
    setExpandAlignProperties(shThresh, false, false, Gtk::ALIGN_END, Gtk::ALIGN_BASELINE);
    shThresh->show();
    shThresh->set_digits(0);
    shThresh->set_increments(1, 10);
    shThresh->set_range(0, 255);
    clipGrid->attach_next_to(*shl, *hll, Gtk::POS_BOTTOM, 1, 1);
    clipGrid->attach_next_to(*shThresh, *shl, Gtk::POS_RIGHT, 1, 1);

    fclip->add(*clipGrid);
    vbGeneral->attach_next_to (*fclip, *appearanceFrame, Gtk::POS_BOTTOM, 1, 1);

    // ---------------------------------------------

    Gtk::Frame* fnav = Gtk::manage(new Gtk::Frame(M("PREFERENCES_NAVIGATIONFRAME")));
    setExpandAlignProperties(fclip, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);
    Gtk::Grid* navigationGrid = Gtk::manage(new Gtk::Grid());
    navigationGrid->set_column_spacing(4);
    navigationGrid->set_row_spacing(4);
    setExpandAlignProperties(fclip, false, false, Gtk::ALIGN_START, Gtk::ALIGN_FILL);

    Gtk::Label* panFactorLabel = Gtk::manage(new Gtk::Label(M("PREFERENCES_PANFACTORLABEL"), Gtk::ALIGN_START));
    setExpandAlignProperties(panFactorLabel, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    panFactor = Gtk::manage(new Gtk::SpinButton());
    setExpandAlignProperties(panFactor, true, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    panFactor->set_digits(0);
    panFactor->set_increments(1, 5);
    panFactor->set_range(1, 10);
    navigationGrid->attach_next_to(*panFactorLabel, Gtk::POS_LEFT, 1, 1);
    navigationGrid->attach_next_to(*panFactor, *panFactorLabel, Gtk::POS_RIGHT, 1, 1);

    rememberZoomPanCheckbutton = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_REMEMBERZOOMPAN")));
    setExpandAlignProperties(rememberZoomPanCheckbutton, false, false, Gtk::ALIGN_START, Gtk::ALIGN_BASELINE);
    rememberZoomPanCheckbutton->set_tooltip_text(M("PREFERENCES_REMEMBERZOOMPAN_TOOLTIP"));

    navigationGrid->attach_next_to(*rememberZoomPanCheckbutton, *panFactorLabel, Gtk::POS_BOTTOM, 2, 1);

    fnav->add(*navigationGrid);
    vbGeneral->attach_next_to (*fnav, *fclip, Gtk::POS_RIGHT, 1, 1);

    // ---------------------------------------------

    Gtk::Frame* fdg = Gtk::manage(new Gtk::Frame(M("PREFERENCES_EXTERNALEDITOR")));
    setExpandAlignProperties(fdg, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_FILL);

    externalEditors = Gtk::manage(new ExternalEditorPreferences());
    externalEditors->set_size_request(-1, 200);

 //   fdg->add(*externaleditorGrid);
    editor_dir_temp = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_EXTEDITOR_DIR_TEMP")));
    editor_dir_current = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_EXTEDITOR_DIR_CURRENT")));
    editor_dir_custom = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_EXTEDITOR_DIR_CUSTOM")));
    editor_dir_custom_path = Gtk::manage(new MyFileChooserButton("", Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));
    Gtk::RadioButton::Group ge;
    ge = editor_dir_temp->get_group();
    editor_dir_current->set_group(ge);
    editor_dir_custom->set_group(ge);

    editor_float32 = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_EXTEDITOR_FLOAT32")));
    editor_bypass_output_profile = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_EXTEDITOR_BYPASS_OUTPUT_PROFILE")));
    {
        Gtk::Frame *f = Gtk::manage(new Gtk::Frame(M("PREFERENCES_EXTEDITOR_DIR")));
        setExpandAlignProperties(f, true, false, Gtk::ALIGN_FILL, Gtk::ALIGN_START);
        Gtk::Box *vb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        vb->pack_start(*editor_dir_temp);
        vb->pack_start(*editor_dir_current);
        Gtk::Box *hb = Gtk::manage(new Gtk::Box());
        hb->pack_start(*editor_dir_custom, Gtk::PACK_SHRINK);
        hb->pack_start(*editor_dir_custom_path, Gtk::PACK_EXPAND_WIDGET, 2);
        vb->pack_start(*hb);
        f->add(*vb);

        hb = Gtk::manage(new Gtk::Box());
        hb->pack_start(*externalEditors);
        hb->pack_start(*f, Gtk::PACK_EXPAND_WIDGET, 4);

        vb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        vb->pack_start(*hb);
        hb = Gtk::manage(new Gtk::Box());
        //I disabled these 2 functionalities...easy to enable
//        hb->pack_start(*editor_float32, Gtk::PACK_SHRINK);
//        hb->pack_start(*editor_bypass_output_profile, Gtk::PACK_SHRINK, 4);
        vb->pack_start(*hb, Gtk::PACK_SHRINK, 4);

        vb->show_all_children();
        vb->show();
        fdg->add(*vb);
    }


    vbGeneral->attach_next_to (*fdg, *fclip, Gtk::POS_BOTTOM, 2, 1);
    langAutoDetectConn = ckbLangAutoDetect->signal_toggled().connect(sigc::mem_fun(*this, &Preferences::langAutoDetectToggled));
    fconn = mainFontFB->signal_font_set().connect ( sigc::mem_fun (*this, &Preferences::fontChanged) );
    cpfconn = colorPickerFontFB->signal_font_set().connect ( sigc::mem_fun (*this, &Preferences::cpFontChanged) );

    swGeneral->add(*vbGeneral);
    return swGeneral;
}

// Edit the dialog's copy only. Cancel leaves the live browser and cleanup
// rules untouched. No directory enumeration is needed to build this page.
Gtk::Widget* Preferences::getPlacesPanel()
{
    auto* scroll = Gtk::manage(new Gtk::ScrolledWindow());
    scroll->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    auto* body = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 8));
    scroll->add(*body);
    const auto group = [body](const char* key) {
        auto* frame = Gtk::manage(new Gtk::Frame(M(key)));
        auto* grid = Gtk::manage(new Gtk::Grid());
        grid->set_column_spacing(12);
        grid->set_row_spacing(6);
        grid->set_border_width(8);
        frame->add(*grid);
        body->pack_start(*frame, Gtk::PACK_SHRINK);
        return grid;
    };
    auto* tree = group("DIRBROWSER_FOLDERS");
    auto* order = Gtk::manage(new Gtk::ComboBoxText());
    for (const auto* key : {"DIRBROWSER_ORDER_NAME", "DIRBROWSER_ORDER_NEWEST", "DIRBROWSER_ORDER_OLDEST"}) {
        order->append(M(key));
    }
    order->set_active(moptions.folderOrder);
    order->signal_changed().connect([this, order]() {
        moptions.folderOrder = std::max(0, order->get_active_row_number());
    });
    tree->attach(*Gtk::manage(new Gtk::Label(M("DIRBROWSER_ORDER"), Gtk::ALIGN_START)), 0, 0, 1, 1);
    tree->attach(*order, 1, 0, 1, 1);
    auto* width = Gtk::manage(new Gtk::SpinButton());
    width->set_range(200, 700);
    width->set_increments(10, 50);
    width->set_value(moptions.dirBrowserWidth);
    width->signal_value_changed().connect([this, width]() { moptions.dirBrowserWidth = width->get_value_as_int(); });
    tree->attach(*Gtk::manage(new Gtk::Label(M("DIRBROWSER_SIDEBAR_WIDTH"), Gtk::ALIGN_START)), 2, 0, 1, 1);
    tree->attach(*width, 3, 0, 1, 1);
    tree->attach(*optionCheck("FILEBROWSER_TITLE_FULLPATH", moptions.browserTitleShowFullPath), 0, 1, 2, 1);

    auto* details = group("PREFERENCES_FOLDER_DETAILS");
    details->attach(*optionCheck("DIRBROWSER_SHOW_COUNT", moptions.folderShowCount), 0, 0, 1, 1);
    details->attach(*optionCheck("DIRBROWSER_SHOW_STARS", moptions.folderShowStars), 1, 0, 1, 1);
    details->attach(*optionCheck("DIRBROWSER_SHOW_FLAGS", moptions.folderShowFlags), 2, 0, 1, 1);
    details->attach(*optionCheck("DIRBROWSER_SHOW_REJECTS", moptions.folderShowRejects), 3, 0, 1, 1);
    details->attach(*optionCheck("DIRBROWSER_SHOW_LABELS", moptions.folderShowLabels), 4, 0, 1, 1);

    auto* previews = group("PREFERENCES_FOLDERPREVIEWS");
    folderPreviewsCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SHOW_PREVIEWS")));
    folderPreviewsCB->set_tooltip_text(M("PREFERENCES_FOLDERPREVIEWS_TOOLTIP"));
    previews->attach(*folderPreviewsCB, 0, 0, 1, 1);
    auto* controls = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
    folderPreviewCountSB = Gtk::manage(new Gtk::SpinButton());
    folderPreviewCountSB->set_increments(1, 1);
    folderPreviewCountSB->set_range(1, 5);
    auto* size = Gtk::manage(new Gtk::ComboBoxText());
    for (const auto* name : {"S", "M", "L", "XL"}) size->append(name);
    size->set_active(moptions.folderPreviewSize);
    size->signal_changed().connect([this, size]() {
        moptions.folderPreviewSize = std::max(0, size->get_active_row_number());
    });
    controls->pack_start(*Gtk::manage(new Gtk::Label(M("DIRBROWSER_PREVIEWS_SIZE"))), Gtk::PACK_SHRINK);
    controls->pack_start(*size, Gtk::PACK_SHRINK);
    controls->pack_start(*Gtk::manage(new Gtk::Label(M("PREFERENCES_FOLDERPREVIEWS_COUNT"))), Gtk::PACK_SHRINK);
    controls->pack_start(*folderPreviewCountSB, Gtk::PACK_SHRINK);
    controls->pack_start(*optionCheck("DIRBROWSER_PREVIEWS_PREFERRATED", moptions.folderPreviewsPreferRated), Gtk::PACK_SHRINK);
    controls->set_sensitive(moptions.folderPreviews);
    folderPreviewsCB->signal_toggled().connect([this, controls]() {
        controls->set_sensitive(folderPreviewsCB->get_active());
    });
    previews->attach(*controls, 0, 1, 1, 1);

    // Use a bounded selector even with many starred or offline paths. Keep
    // the stored IDs, including volume prefixes, separate from display text.
    using Paths = std::vector<Glib::ustring>;
    enum class Kind { Starred, Hidden, Preferred };
    const auto pathRow = [this](Gtk::Grid* grid, int row, const char* label, Paths& paths,
                                const char* removeKey, Kind kind) {
        const bool hidden = kind == Kind::Hidden;
        auto* list = Gtk::manage(new Gtk::ComboBoxText());
        list->set_hexpand(true);
        for (auto* renderer : list->get_cells()) {
            if (auto* text = dynamic_cast<Gtk::CellRendererText*>(renderer)) {
                text->property_ellipsize() = Pango::ELLIPSIZE_MIDDLE;
                text->property_max_width_chars() = 44;
            }
        }
        auto* remove = Gtk::manage(new Gtk::Button(M(removeKey)));
        const auto refresh = [list, remove, &paths, hidden]() {
            list->remove_all();
            for (const auto& path : paths) {
                const auto sep = path.find(':');
                list->append(hidden && sep != Glib::ustring::npos ? path.substr(sep + 1) : path);
            }
            if (paths.empty()) list->append(M("PREFERENCES_NONE_SAVED"));
            list->set_active(paths.empty() ? 0 : int(paths.size()) - 1);
            list->set_sensitive(!paths.empty());
            remove->set_sensitive(!paths.empty());
        };
        list->signal_changed().connect([list]() { list->set_tooltip_text(list->get_active_text()); });
        remove->signal_clicked().connect([list, &paths, refresh]() {
            const int index = list->get_active_row_number();
            if (index >= 0 && size_t(index) < paths.size()) {
                paths.erase(paths.begin() + index);
                refresh();
            }
        });
        grid->attach(*Gtk::manage(new Gtk::Label(M(label), Gtk::ALIGN_START)), 0, row, 1, 1);
        grid->attach(*list, 1, row, 1, 1);
        grid->attach(*remove, 2, row, 1, 1);
        if (!hidden) {
            auto* add = Gtk::manage(new Gtk::Button(M("PREFERENCES_ADD_FOLDER")));
            add->signal_clicked().connect([this, &paths, refresh, kind]() {
                const auto folder = DirBrowser::chooseFolder(*this).raw();
                if (folder.empty()) return;
                const bool cleanup = kind == Kind::Preferred;
                const auto found = std::find_if(paths.begin(), paths.end(), [&](const Glib::ustring& p) {
                    return cleanup ? dircleanup::lowerAscii(p.raw()) == dircleanup::lowerAscii(folder)
                                   : Gio::File::create_for_path(p)->equal(Gio::File::create_for_path(folder));
                });
                if (found != paths.end()) {
                    if (!cleanup) return;
                    paths.erase(found);
                }
                paths.push_back(folder);
                refresh();
            });
            grid->attach(*add, 3, row, 1, 1);
        }
        refresh();
    };
    auto* places = group("MAIN_FRAME_PLACES");
    pathRow(places, 0, "PREFERENCES_STARRED_FOLDERS", moptions.favoriteDirs, "MAIN_FRAME_PLACES_DEL", Kind::Starred);
    pathRow(places, 1, "MAIN_FRAME_PLACES_HIDDEN_DRIVES", moptions.hiddenDriveRoots, "PREFERENCES_RESTORE", Kind::Hidden);

    auto* rules = group("DIRCLEANUP_TITLE");
    pathRow(rules, 0, "PREFERENCES_PREFERRED_EDITS", moptions.cleanupPreferFolders, "DIRCLEANUP_CLEARPREF", Kind::Preferred);
    auto* hint = Gtk::manage(new Gtk::Label(M("PREFERENCES_CLEANUP_HINT"), Gtk::ALIGN_START));
    hint->set_line_wrap(true);
    hint->set_max_width_chars(76);
    hint->get_style_context()->add_class("dim-label");
    rules->attach(*hint, 0, 1, 4, 1);
    return scroll;
}

Gtk::Widget* Preferences::getCachePanel()
{
    // Cache

    Gtk::Frame* frc = Gtk::manage (new Gtk::Frame(M("PREFERENCES_CACHEOPTS")));
    Gtk::Box* vbc = Gtk::manage (new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    frc->add(*vbc);

    Gtk::Grid* cacheGrid = Gtk::manage(new Gtk::Grid());
    cacheGrid->get_style_context()->add_class("grid-spacing");
    setExpandAlignProperties(cacheGrid, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    Gtk::Label* maxThumbHeightLbl = Gtk::manage (new Gtk::Label(M("PREFERENCES_CACHETHUMBHEIGHT")));
    setExpandAlignProperties(maxThumbHeightLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    maxThumbHeightSB = Gtk::manage (new Gtk::SpinButton());
    maxThumbHeightSB->set_digits (0);
    maxThumbHeightSB->set_increments (1, 10);
    maxThumbHeightSB->set_range (40, 800);

    Gtk::Label* maxCacheEntriesLbl = Gtk::manage (new Gtk::Label(M("PREFERENCES_CACHEMAXENTRIES")));
    setExpandAlignProperties(maxCacheEntriesLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    maxCacheEntriesSB = Gtk::manage (new Gtk::SpinButton());
    maxCacheEntriesSB->set_digits (0);
    maxCacheEntriesSB->set_increments (1, 10);
    maxCacheEntriesSB->set_range (10, 100000);

    // Separation is needed so that a button is not accidentally clicked when one wanted
    // to click a spinbox. Ideally, the separation wouldn't require attaching a widget, but how?
    Gtk::Separator *cacheSeparator = Gtk::manage (new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL));
    cacheSeparator->get_style_context()->add_class("grid-row-separator");

    Gtk::Label* clearThumbsLbl = Gtk::manage (new Gtk::Label(M("PREFERENCES_CACHECLEAR_ALLBUTPROFILES")));
    setExpandAlignProperties(clearThumbsLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    Gtk::Button* clearThumbsBtn = Gtk::manage (new Gtk::Button(M("PREFERENCES_CACHECLEAR")));

    Gtk::Label* clearProfilesLbl = Gtk::manage (new Gtk::Label(M("PREFERENCES_CACHECLEAR_ONLYPROFILES")));
    setExpandAlignProperties(clearProfilesLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    Gtk::Button* clearProfilesBtn = Gtk::manage (new Gtk::Button(M("PREFERENCES_CACHECLEAR")));

    Gtk::Label* clearAllLbl = Gtk::manage (new Gtk::Label(M("PREFERENCES_CACHECLEAR_ALL")));
    setExpandAlignProperties(clearAllLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    Gtk::Button* clearAllBtn = Gtk::manage (new Gtk::Button(M("PREFERENCES_CACHECLEAR")));

    cacheGrid->attach (*maxThumbHeightLbl, 0, 0, 1, 1);
    cacheGrid->attach (*maxThumbHeightSB, 1, 0, 1, 1);
    cacheGrid->attach (*maxCacheEntriesLbl, 0, 1, 1, 1);
    cacheGrid->attach (*maxCacheEntriesSB, 1, 1, 1, 1);
    cacheGrid->attach (*cacheSeparator, 0, 2, 2, 1);
    cacheGrid->attach (*clearThumbsLbl, 0, 3, 1, 1);
    cacheGrid->attach (*clearThumbsBtn, 1, 3, 1, 1);
    if (moptions.saveParamsCache) {
        cacheGrid->attach (*clearProfilesLbl, 0, 4, 1, 1);
        cacheGrid->attach (*clearProfilesBtn, 1, 4, 1, 1);
        cacheGrid->attach (*clearAllLbl, 0, 5, 1, 1);
        cacheGrid->attach (*clearAllBtn, 1, 5, 1, 1);
    }

    maskLimit_ = Gtk::manage(new Gtk::SpinButton());
    maskLimit_->set_range(0, 1048576);
    maskLimit_->set_increments(128, 1024);
    maskLimit_->set_digits(0);
    maskUsage_ = Gtk::manage(new Gtk::Label());
    auto* clearMasks = Gtk::manage(new Gtk::Button(M("PREFERENCES_MASK_CLEAR")));
    clearMasks->signal_clicked().connect([this]() { refreshMaskUsage(true); });
    cacheGrid->attach(*Gtk::manage(new Gtk::Label(M("PREFERENCES_MASK_LIMIT"))), 0, 6, 1, 1);
    cacheGrid->attach(*maskLimit_, 1, 6, 1, 1);
    cacheGrid->attach(*maskUsage_, 0, 7, 1, 1);
    cacheGrid->attach(*clearMasks, 1, 7, 1, 1);
    maskUsage_->signal_map().connect([this]() { refreshMaskUsage(false); });
    vbc->pack_start (*cacheGrid, Gtk::PACK_SHRINK, 4);

    Gtk::Label* clearSafetyLbl = Gtk::manage (new Gtk::Label(M("PREFERENCES_CACHECLEAR_SAFETY")));
    setExpandAlignProperties(clearSafetyLbl, false, false, Gtk::ALIGN_START, Gtk::ALIGN_START);
    clearSafetyLbl->set_line_wrap(true);
    vbc->pack_start(*clearSafetyLbl, Gtk::PACK_SHRINK, 4);

    clearThumbsBtn->signal_clicked().connect ( sigc::mem_fun (*this, &Preferences::clearThumbImagesPressed) );
    if (moptions.saveParamsCache) {
        clearProfilesBtn->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::clearProfilesPressed));
        clearAllBtn->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::clearAllPressed));
    }

    auto* scroll = Gtk::manage(new Gtk::ScrolledWindow());
    scroll->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    auto* box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    box->pack_start(*frc, Gtk::PACK_SHRINK);
    scroll->add(*box);
    return scroll;
}

Gtk::Widget* Preferences::getFileBrowserPanel()
{
    swFileBrowser = Gtk::manage(new Gtk::ScrolledWindow());
    swFileBrowser->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Box* vbFileBrowser = Gtk::manage ( new Gtk::Box(Gtk::ORIENTATION_VERTICAL) );

    Gtk::Frame* fsd = Gtk::manage(new Gtk::Frame(M("PREFERENCES_STARTUPIMDIR")));

    sdcurrent  = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_DIRSOFTWARE")));
    sdlast     = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_DIRLAST")));
    sdhome     = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_DIRHOME")));
    sdother    = Gtk::manage(new Gtk::RadioButton(M("PREFERENCES_DIROTHER")));
    startupdir = Gtk::manage(new MyFileChooserEntry(M("PREFERENCES_DIRSELECTDLG"), Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER));

    Gtk::RadioButton::Group opts = sdcurrent->get_group();
    sdlast->set_group(opts);
    sdhome->set_group(opts);
    sdother->set_group(opts);

    Gtk::Box* vbsd = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    vbsd->pack_start(*sdcurrent, Gtk::PACK_SHRINK, 0);
    vbsd->pack_start(*sdlast, Gtk::PACK_SHRINK, 0);
    vbsd->pack_start(*sdhome, Gtk::PACK_SHRINK, 0);
    Gtk::Box* otherbox = Gtk::manage(new Gtk::Box());
    otherbox->pack_start(*sdother, Gtk::PACK_SHRINK);
    otherbox->pack_start(*startupdir);
    vbsd->pack_start(*otherbox, Gtk::PACK_SHRINK, 0);

    fsd->add(*vbsd);
    vbFileBrowser->pack_start (*fsd, Gtk::PACK_SHRINK, 4);

//---


    Gtk::Frame* fro = Gtk::manage(new Gtk::Frame(M("PREFERENCES_FBROWSEROPTS")));
    showDateTime = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SHOWDATETIME")));
    showBasicExif = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SHOWBASICEXIF")));
    showExpComp = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_SHOWEXPOSURECOMPENSATION")));
    Gtk::Box* vbro = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    Gtk::Box* hbro1 = Gtk::manage(new Gtk::Box());
    Gtk::Box* hbro0 = Gtk::manage(new Gtk::Box());
    overlayedFileNames = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_OVERLAY_FILENAMES")));
    filmStripOverlayedFileNames = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_OVERLAY_FILENAMES_FILMSTRIP")));
    sameThumbSize = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_FSTRIP_SAME_THUMB_HEIGHT")));
    sameThumbSize->set_tooltip_text(M("PREFERENCES_FSTRIP_SAME_THUMB_HEIGHT_HINT"));
    ckbInternalThumbIfUntouched = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_INTERNALTHUMBIFUNTOUCHED")));

    vbro->pack_start(*showDateTime, Gtk::PACK_SHRINK, 0);
    Gtk::Label* dflab = Gtk::manage(new Gtk::Label(M("PREFERENCES_DATEFORMAT"), Gtk::ALIGN_START));
    dateformat = Gtk::manage(new Gtk::Entry());
    dateformat->set_tooltip_markup(M("PREFERENCES_DATEFORMATHINT"));
    dflab->set_tooltip_markup(M("PREFERENCES_DATEFORMATHINT"));
    hbro0->pack_start(*dflab, Gtk::PACK_SHRINK, 4);
    hbro0->pack_start(*dateformat, Gtk::PACK_SHRINK, 0);

    vbro->pack_start(*hbro0, Gtk::PACK_SHRINK, 0);
    hbro1->pack_start(*showBasicExif, Gtk::PACK_SHRINK, 0);
    hbro1->pack_start(*showExpComp, Gtk::PACK_SHRINK, 4);
    vbro->pack_start(*hbro1, Gtk::PACK_SHRINK, 0);
    vbro->pack_start(*overlayedFileNames, Gtk::PACK_SHRINK, 0);
    vbro->pack_start(*filmStripOverlayedFileNames, Gtk::PACK_SHRINK, 0);
    vbro->pack_start(*sameThumbSize, Gtk::PACK_SHRINK, 0);
    vbro->pack_start(*ckbInternalThumbIfUntouched, Gtk::PACK_SHRINK, 0);

    auto* upgrade = optionCheck("PREFERENCES_PROCESSED_RAW", moptions.processedRawPreviews);
    upgrade->set_margin_start(20);
    ckbInternalThumbIfUntouched->signal_toggled().connect([this, upgrade]() {
        upgrade->set_sensitive(ckbInternalThumbIfUntouched->get_active());
    });
    upgrade->set_sensitive(moptions.internalThumbIfUntouched);
    vbro->pack_start(*upgrade, Gtk::PACK_SHRINK);

    Gtk::Box* hbThumbSizes = Gtk::manage(new Gtk::Box());
    Gtk::Label* labFilmstripThumb = Gtk::manage(new Gtk::Label(M("PREFERENCES_FILMSTRIP_THUMB_SIZE"), Gtk::ALIGN_START));
    filmstripThumbSizeSB = Gtk::manage(new Gtk::SpinButton());
    filmstripThumbSizeSB->set_digits(0);
    filmstripThumbSizeSB->set_increments(5, 10);
    filmstripThumbSizeSB->set_range(40, 200);
    hbThumbSizes->pack_start(*labFilmstripThumb, Gtk::PACK_SHRINK, 4);
    hbThumbSizes->pack_start(*filmstripThumbSizeSB, Gtk::PACK_SHRINK, 4);
    Gtk::Label* labBrowserThumb = Gtk::manage(new Gtk::Label(M("PREFERENCES_BROWSER_THUMB_SIZE"), Gtk::ALIGN_START));
    browserThumbSizeSB = Gtk::manage(new Gtk::SpinButton());
    browserThumbSizeSB->set_digits(0);
    browserThumbSizeSB->set_increments(10, 50);
    browserThumbSizeSB->set_range(40, 800);
    hbThumbSizes->pack_start(*labBrowserThumb, Gtk::PACK_SHRINK, 4);
    hbThumbSizes->pack_start(*browserThumbSizeSB, Gtk::PACK_SHRINK, 4);
    vbro->pack_start(*hbThumbSizes, Gtk::PACK_SHRINK, 4);

    thumbnailRankColorMode = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_THUMBNAIL_RANK_COLOR_MODE")));
    vbro->pack_start(*thumbnailRankColorMode, Gtk::PACK_SHRINK, 0);

    auto* hideRejects = optionCheck("FILEBROWSER_HIDEREJECTS", moptions.browserHideRejects);
    hideRejects->set_tooltip_text(M("FILEBROWSER_HIDEREJECTSHINT"));
    vbro->pack_start(*hideRejects, Gtk::PACK_SHRINK);
    vbro->pack_start(*optionCheck("PREFERENCES_CONFIRM_DELETE", moptions.confirmDeleteFiles), Gtk::PACK_SHRINK);
    vbro->pack_start(*optionCheck("PREFERENCES_CONFIRM_SCAN", moptions.showGlobalScopeUnfilteredWarning), Gtk::PACK_SHRINK);

    groupByFolderCB = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_GROUPBYFOLDER")));
    groupByFolderCB->set_tooltip_text(M("PREFERENCES_GROUPBYFOLDER_TOOLTIP"));
    vbro->pack_start(*groupByFolderCB, Gtk::PACK_SHRINK, 0);

    Gtk::Box* hbrecent = Gtk::manage(new Gtk::Box());
    Gtk::Label* labrecent = Gtk::manage (new Gtk::Label (M("PREFERENCES_MAXRECENTFOLDERS"), Gtk::ALIGN_START));
    maxRecentFolders = Gtk::manage(new Gtk::SpinButton());
    hbrecent->pack_start(*labrecent, Gtk::PACK_SHRINK, 4);
    hbrecent->pack_start(*maxRecentFolders, Gtk::PACK_SHRINK, 4);
    maxRecentFolders->set_digits(0);
    maxRecentFolders->set_increments(1, 5);
    maxRecentFolders->set_range(1, 25);
    vbro->pack_start(*hbrecent, Gtk::PACK_SHRINK, 4);

    // Recursive browsing options.
    Gtk::Box *hbBrowseRecursive = Gtk::manage(new Gtk::Box());
    Gtk::Label *labBrowseRecursiveDepth = Gtk::manage(new Gtk::Label(M("PREFERENCES_BROWSERECURSIVEDEPTH")));
    browseRecursiveDepth = Gtk::manage(new Gtk::SpinButton());
    browseRecursiveDepth->set_digits(0);
    browseRecursiveDepth->set_increments(1, 5);
    browseRecursiveDepth->set_range(1, 999);
    Gtk::Label *labBrowseRecursiveMaxDirs = Gtk::manage(new Gtk::Label(M("PREFERENCES_BROWSERECURSIVEMAXDIRS")));
    browseRecursiveMaxDirs = Gtk::manage(new Gtk::SpinButton());
    browseRecursiveMaxDirs->set_digits(0);
    browseRecursiveMaxDirs->set_increments(1, 5);
    browseRecursiveMaxDirs->set_range(1, 999);
    hbBrowseRecursive->pack_start(*labBrowseRecursiveDepth, Gtk::PACK_SHRINK, 4);
    hbBrowseRecursive->pack_start(*browseRecursiveDepth, Gtk::PACK_SHRINK, 4);
    hbBrowseRecursive->pack_start(*labBrowseRecursiveMaxDirs, Gtk::PACK_SHRINK, 4);
    hbBrowseRecursive->pack_start(*browseRecursiveMaxDirs, Gtk::PACK_SHRINK, 4);
    vbro->pack_start(*hbBrowseRecursive, Gtk::PACK_SHRINK, 0);
#ifndef _WIN32
    browseRecursiveFollowLinks = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_BROWSERECURSIVEFOLLOWLINKS")));
    vbro->pack_start(*browseRecursiveFollowLinks, Gtk::PACK_SHRINK, 0);
#endif

    fro->add(*vbro);


    Gtk::Frame* frmnu = Gtk::manage(new Gtk::Frame(M("PREFERENCES_MENUOPTIONS")));

    Gtk::Grid* menuGrid = Gtk::manage(new Gtk::Grid());
    menuGrid->get_style_context()->add_class("grid-spacing");
    setExpandAlignProperties(menuGrid, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);

    ckbmenuGroupFileOperations = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_MENUGROUPFILEOPERATIONS")));
    setExpandAlignProperties(ckbmenuGroupFileOperations, false, false, Gtk::ALIGN_START, Gtk::ALIGN_CENTER);
    ckbmenuGroupExtProg = Gtk::manage(new Gtk::CheckButton(M("PREFERENCES_MENUGROUPEXTPROGS")));


    menuGrid->attach (*ckbmenuGroupFileOperations, 0, 0, 1, 1);
    menuGrid->attach (*ckbmenuGroupExtProg, 0, 1, 1, 1);

    frmnu->add (*menuGrid);

    Gtk::Frame* fre = Gtk::manage(new Gtk::Frame(M("PREFERENCES_PARSEDEXT")));
    Gtk::Box* vbre = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));

    Gtk::Box* hb0 = Gtk::manage(new Gtk::Box());
    Gtk::Label* elab = Gtk::manage (new Gtk::Label (M("PREFERENCES_PARSEDEXTADD"), Gtk::ALIGN_START));
    hb0->pack_start(*elab, Gtk::PACK_SHRINK, 4);
    extension = Gtk::manage(new Gtk::Entry());
    extension->set_width_chars(5);
    extension->set_max_width_chars(5);
    hb0->pack_start(*extension);
    addExt = Gtk::manage(new Gtk::Button());
    delExt = Gtk::manage(new Gtk::Button());
    moveExtUp = Gtk::manage(new Gtk::Button());
    moveExtDown = Gtk::manage(new Gtk::Button());
    addExt->set_sensitive(false);
    delExt->set_sensitive(false);
    addExt->set_tooltip_markup(M("PREFERENCES_PARSEDEXTADDHINT"));
    delExt->set_tooltip_markup(M("PREFERENCES_PARSEDEXTDELHINT"));
    moveExtUp->set_tooltip_text(M("PREFERENCES_PARSEDEXTUPHINT"));
    moveExtDown->set_tooltip_text(M("PREFERENCES_PARSEDEXTDOWNHINT"));
    Gtk::Image* addExtImg = Gtk::manage ( new RTImage ("add-small", Gtk::ICON_SIZE_BUTTON) );
    Gtk::Image* delExtImg = Gtk::manage ( new RTImage ("remove-small", Gtk::ICON_SIZE_BUTTON) );
    Gtk::Image* moveExtUpImg = Gtk::manage(new RTImage("arrow-up-small", Gtk::ICON_SIZE_BUTTON));
    Gtk::Image* moveExtDownImg = Gtk::manage(new RTImage("arrow-down-small", Gtk::ICON_SIZE_BUTTON));
    addExt->add(*addExtImg);
    delExt->add(*delExtImg);
    moveExtUp->set_image(*moveExtUpImg);
    moveExtDown->set_image(*moveExtDownImg);
    hb0->pack_end(*moveExtDown, Gtk::PACK_SHRINK, 4);
    hb0->pack_end(*moveExtUp, Gtk::PACK_SHRINK, 4);
    hb0->pack_end(*delExt, Gtk::PACK_SHRINK, 4);
    hb0->pack_end(*addExt, Gtk::PACK_SHRINK, 4);

    extensions = Gtk::manage(new Gtk::TreeView());
    Gtk::ScrolledWindow* hscrollw = Gtk::manage(new Gtk::ScrolledWindow());
    hscrollw->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_ALWAYS);
    hscrollw->add(*extensions);
    extensionModel = Gtk::ListStore::create(extensionColumns);
    extensions->set_model(extensionModel);
    extensions->append_column_editable("Enabled", extensionColumns.enabled);
    extensions->append_column(M("PREFERENCES_EXTENSION"), extensionColumns.ext);
    extensions->set_headers_visible(false);

    vbre->pack_start(*hb0, Gtk::PACK_SHRINK, 4);
    vbre->pack_start(*hscrollw);

    fre->add(*vbre);

    Gtk::Box* hb6 = Gtk::manage(new Gtk::Box());
    Gtk::Box* vb6 = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));

    vb6->pack_start(*fro);
    auto* culling = Gtk::manage(new Gtk::Frame(M("FILEBROWSER_AUTOCULL")));
    auto* thresholds = Gtk::manage(new Gtk::Grid());
    thresholds->get_style_context()->add_class("grid-spacing");
    const auto addTolerance = [thresholds](const char* key, int& value, int row) {
        auto* spin = Gtk::manage(new Gtk::SpinButton());
        spin->set_range(0, 100);
        spin->set_increments(1, 10);
        spin->set_value(value);
        spin->signal_value_changed().connect([spin, &value]() { value = spin->get_value_as_int(); });
        thresholds->attach(*Gtk::manage(new Gtk::Label(M(key), Gtk::ALIGN_START)), 0, row, 1, 1);
        thresholds->attach(*spin, 1, row, 1, 1);
    };
    addTolerance("FILEBROWSER_AUTOCULL_FOCUS", moptions.autoCullFocusTolerance, 0);
    addTolerance("FILEBROWSER_AUTOCULL_EXPOSURE", moptions.autoCullExposureTolerance, 1);
    culling->add(*thresholds);
    vb6->pack_start(*culling, Gtk::PACK_SHRINK);
    vb6->pack_start(*frmnu);
    hb6->pack_start(*vb6);
    hb6->pack_start(*fre);
    hb6->set_spacing(4);

    vbFileBrowser->pack_start (*hb6, Gtk::PACK_SHRINK, 4);

    extensions->signal_cursor_changed().connect(sigc::mem_fun(*this, &Preferences::extensionsChanged));
    extension->signal_changed().connect(sigc::mem_fun(*this, &Preferences::extensionChanged));

    addExt->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::addExtPressed));
    delExt->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::delExtPressed));
    moveExtUp->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::moveExtUpPressed));
    moveExtDown->signal_clicked().connect(sigc::mem_fun(*this, &Preferences::moveExtDownPressed));

    swFileBrowser->add(*vbFileBrowser);
    return swFileBrowser;
}

Gtk::Widget* Preferences::getSoundsPanel ()
{
    swSounds = Gtk::manage(new Gtk::ScrolledWindow());
    swSounds->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);

    Gtk::Box* vbSounds = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));

    ckbSndEnable = Gtk::manage(new Gtk::CheckButton(M("GENERAL_ENABLE")));
    sndEnableConn = ckbSndEnable->signal_toggled().connect(sigc::mem_fun(*this, &Preferences::sndEnableToggled));

    vbSounds->pack_start (*ckbSndEnable, Gtk::PACK_SHRINK, 4);

    Gtk::Box* hblSndHelp = Gtk::manage(new Gtk::Box());
    Gtk::Label* lSndHelp = Gtk::manage (new Gtk::Label (M("PREFERENCES_SND_HELP"), Gtk::ALIGN_START));
    hblSndHelp->pack_start(*lSndHelp, Gtk::PACK_SHRINK, 4);
    vbSounds->pack_start (*hblSndHelp, Gtk::PACK_SHRINK, 4);

    // BatchQueueDone
    Gtk::Box* pBatchQueueDone = Gtk::manage(new Gtk::Box());

    Gtk::Label* lSndBatchQueueDone = Gtk::manage (new Gtk::Label (M("PREFERENCES_SND_QUEUEDONE") + Glib::ustring (":"), Gtk::ALIGN_START));
    pBatchQueueDone->pack_start (*lSndBatchQueueDone, Gtk::PACK_SHRINK, 4);

    txtSndBatchQueueDone = Gtk::manage(new Gtk::Entry());
    pBatchQueueDone->pack_end(*txtSndBatchQueueDone, Gtk::PACK_EXPAND_WIDGET, 4);

    vbSounds->pack_start (*pBatchQueueDone, Gtk::PACK_SHRINK, 4);

    // LngEditProcDone
    Gtk::Box* pSndLngEditProcDone = Gtk::manage(new Gtk::Box());

    Gtk::Label* lSndLngEditProcDone = Gtk::manage (new Gtk::Label (M("PREFERENCES_SND_LNGEDITPROCDONE") + Glib::ustring (":"), Gtk::ALIGN_START));
    pSndLngEditProcDone->pack_start(*lSndLngEditProcDone, Gtk::PACK_SHRINK, 4);

    txtSndLngEditProcDone = Gtk::manage(new Gtk::Entry());
    pSndLngEditProcDone->pack_start(*txtSndLngEditProcDone, Gtk::PACK_EXPAND_WIDGET, 4);

    Gtk::Label* lSndLngEditProcDoneSecs = Gtk::manage (new Gtk::Label (M("PREFERENCES_SND_THRESHOLDSECS") + Glib::ustring (":"), Gtk::ALIGN_START));
    pSndLngEditProcDone->pack_start(*lSndLngEditProcDoneSecs, Gtk::PACK_SHRINK, 12);

    spbSndLngEditProcDoneSecs = Gtk::manage(new Gtk::SpinButton());
    spbSndLngEditProcDoneSecs->set_digits(1);
    spbSndLngEditProcDoneSecs->set_increments(0.5, 1);
    spbSndLngEditProcDoneSecs->set_range(0, 10);
    pSndLngEditProcDone->pack_end(*spbSndLngEditProcDoneSecs, Gtk::PACK_SHRINK, 4);

    vbSounds->pack_start (*pSndLngEditProcDone, Gtk::PACK_SHRINK, 4);

    sndEnableToggled();

    swSounds->add(*vbSounds);
    return swSounds;
}

void Preferences::parseDir(Glib::ustring dirname, std::vector<Glib::ustring>& items, Glib::ustring ext)
{

    if (dirname.empty()) {
        return;
    }

    // process directory
    Glib::Dir* dir = nullptr;

    try {
        dir = new Glib::Dir(dirname);
    } catch (const Glib::Error& e) {
        return;
    }

    for (Glib::DirIterator i = dir->begin(); i != dir->end(); ++i) {
        Glib::ustring fname = Glib::build_filename(dirname, *i);
        Glib::ustring sname = *i;

        // ignore directories
        if (!Glib::file_test(fname, Glib::FILE_TEST_IS_DIR) && sname.size() >= ext.size() && sname.substr(sname.size() - ext.size(), ext.size()).casefold() == ext) {
            items.push_back(sname.substr(0, sname.size() - ext.size()));
        }
    }

    std::sort(items.begin(), items.end());
    delete dir;
}

void Preferences::parseThemeDir(Glib::ustring dirname)
{

    if (dirname.empty()) {
        return;
    }

    // Process directory
    Glib::Dir* dir = nullptr;

    try {
        dir = new Glib::Dir(dirname);
    } catch (const Glib::Error& e) {
        return;
    }

    for (Glib::DirIterator i = dir->begin(); i != dir->end(); ++i) {
        Glib::ustring fname = *i;

        // Ignore directories and filter to keep css files only
        if (regex->match(fname, matchInfo) && !Glib::file_test(fname, Glib::FILE_TEST_IS_DIR) && fname.size() >= 4) {
            themeNames.push_back(fname.substr(0, fname.size() - 4));
        }
    }

    // The bundled themes in a deliberate order -- the Atelier pair, the
    // other dark themes, the light one -- then any others alphabetically.
    static const char* const bundledOrder[] = {"Walnut", "Linen", "Rem", "Graphite", "Darkroom", "Ocean", "Daylight"};
    const auto rank = [](const Glib::ustring& name) {
        for (int i = 0; i < static_cast<int>(sizeof(bundledOrder) / sizeof(bundledOrder[0])); ++i) {
            if (name == bundledOrder[i]) {
                return i;
            }
        }

        return 1000;
    };
    std::sort(themeNames.begin(), themeNames.end(), [&rank](const Glib::ustring & first, const Glib::ustring & second) {
        const int a = rank(first);
        const int b = rank(second);
        return a != b ? a < b : first < second;
    });

    delete dir;
}

void Preferences::storePreferences()
{

    // With the new mechanism, we can't be sure of the availability of the DEFPROFILE_RAW & DEFPROFILE_IMG profiles,
    // because useBundledProfiles may be false. We're now using DEFPROFILE_INTERNAL instead, which is always available.

    moptions.defProfRaw = rprofiles->getFullPathFromActiveRow();

    if (moptions.defProfRaw.empty()) {
        moptions.defProfRaw = DEFPROFILE_INTERNAL;
    }

    moptions.defProfImg = iprofiles->getFullPathFromActiveRow();

    if (moptions.defProfImg.empty()) {
        moptions.defProfImg = DEFPROFILE_INTERNAL;
    }

    moptions.dateFormat = dateformat->get_text();
    moptions.panAccelFactor = (int)panFactor->get_value();
    moptions.rememberZoomAndPan = rememberZoomPanCheckbutton->get_active();
    moptions.fbShowDateTime = showDateTime->get_active();
    moptions.fbShowBasicExif = showBasicExif->get_active();
    moptions.fbShowExpComp = showExpComp->get_active();
    moptions.menuGroupFileOperations = ckbmenuGroupFileOperations->get_active();
    moptions.menuGroupExtProg = ckbmenuGroupExtProg->get_active();
    moptions.highlightThreshold = (int)hlThresh->get_value();
    moptions.shadowThreshold = (int)shThresh->get_value();
    moptions.language = languages->get_active_id();
    moptions.languageAutoDetect = ckbLangAutoDetect->get_active();
    if (!themeNames.empty()) {
        moptions.theme = themeNames.at (themeActiveRow);
    }

    Gdk::RGBA cropCol = cropMaskColorCB->get_rgba();
    moptions.cutOverlayBrush[0] = cropCol.get_red();
    moptions.cutOverlayBrush[1] = cropCol.get_green();
    moptions.cutOverlayBrush[2] = cropCol.get_blue();
    moptions.cutOverlayBrush[3] = cropMaskColorCB->get_alpha() / 65535.0;

    Gdk::RGBA NavGuideCol = navGuideColorCB->get_rgba();
    moptions.navGuideBrush[0] = NavGuideCol.get_red();
    moptions.navGuideBrush[1] = NavGuideCol.get_green();
    moptions.navGuideBrush[2] = NavGuideCol.get_blue();
    moptions.navGuideBrush[3] = navGuideColorCB->get_alpha() / 65535.0;
    Pango::FontDescription fd (mainFontFB->get_font_name());


    // Same guard as fontChanged: never persist a size that would render the
    // interface unreadable.
    if (newFont && fd.get_size() / Pango::SCALE >= 4 && !fd.get_family().empty()) {
        moptions.fontFamily = fd.get_family();
        moptions.fontSize = fd.get_size() / Pango::SCALE;
    }

    Pango::FontDescription cpfd (colorPickerFontFB->get_font_name());

    if (newCPFont) {
        moptions.CPFontFamily = cpfd.get_family();
        moptions.CPFontSize = cpfd.get_size() / Pango::SCALE;
    }

    const std::vector<ExternalEditorPreferences::EditorInfo> &editors = externalEditors->getEditors();
    moptions.externalEditors.resize(editors.size());
    moptions.externalEditorIndex =
#ifdef __APPLE__
        editors.empty() ? -1 : 0;
#else
        -1;
#endif
    for (unsigned i = 0; i < editors.size(); i++) {
        moptions.externalEditors[i] = (ExternalEditor(
            editors[i].name, editors[i].command, editors[i].native_command, editors[i].icon_serialized));
        if (editors[i].other_data.selected) {
            // The current editor was marked before the list was edited. We
            // found the mark, so this is the editor that was active.
            moptions.externalEditorIndex = i;
        }
    }

    if (editor_dir_temp->get_active()) {
        moptions.editor_out_dir = Options::EDITOR_OUT_DIR_TEMP;
    } else if (editor_dir_current->get_active()) {
        moptions.editor_out_dir = Options::EDITOR_OUT_DIR_CURRENT;
    } else {
        moptions.editor_out_dir = Options::EDITOR_OUT_DIR_CUSTOM;
    }
    moptions.editor_custom_out_dir = editor_dir_custom_path->get_filename();
    moptions.editor_float32 = editor_float32->get_active();
    moptions.editor_bypass_output_profile = editor_bypass_output_profile->get_active();

    moptions.CPBPath = txtCustProfBuilderPath->get_text();
    moptions.CPBKeys = CPBKeyType(custProfBuilderLabelType->get_active_row_number());

    if (!prtProfile->get_active_row_number()) {
        moptions.rtSettings.printerProfile = "";
    } else {
        moptions.rtSettings.printerProfile = prtProfile->get_active_text();
    }

    switch (prtIntent->get_active_row_number()) {
        default:
        case 0:
            moptions.rtSettings.printerIntent = rtengine::RI_PERCEPTUAL;
            break;

        case 1:
            moptions.rtSettings.printerIntent = rtengine::RI_RELATIVE;
            break;

        case 2:
            moptions.rtSettings.printerIntent = rtengine::RI_ABSOLUTE;
            break;
    }

    moptions.rtSettings.printerBPC = prtBPC->get_active();

    if (!monProfile->get_active_row_number()) {
        moptions.rtSettings.monitorProfile = "";
    } else {
        moptions.rtSettings.monitorProfile = monProfile->get_active_text();
    }

    switch (monIntent->get_active_row_number()) {
        default:
        case 0:
            moptions.rtSettings.monitorIntent = rtengine::RI_PERCEPTUAL;
            break;

        case 1:
            moptions.rtSettings.monitorIntent = rtengine::RI_RELATIVE;
            break;

        case 2:
            moptions.rtSettings.monitorIntent = rtengine::RI_ABSOLUTE;
            break;
    }

    moptions.rtSettings.monitorBPC = monBPC->get_active();
    moptions.rtSettings.autoMonitorProfile = cbAutoMonProfile->get_active();
    moptions.rtSettings.autocielab = mcie->get_active();
    moptions.rtSettings.itcwb_enable = mwbaena->get_active();

    moptions.rtSettings.iccDirectory = iccDir->get_filename();

    moptions.prevdemo = (prevdemo_t)cprevdemo->get_active_row_number ();
    moptions.serializeTiffRead = ctiffserialize->get_active();

    if (sdcurrent->get_active()) {
        moptions.startupDir = STARTUPDIR_CURRENT;
    } else if (sdhome->get_active()) {
        moptions.startupDir = STARTUPDIR_HOME;
    } else if (sdlast->get_active()) {
        moptions.startupDir = STARTUPDIR_LAST;
    } else if (sdother->get_active()) {
        moptions.startupDir = STARTUPDIR_CUSTOM;
        moptions.startupPath = startupdir->get_filename();
    }

    moptions.parseExtensions.clear();
    moptions.parseExtensionsEnabled.clear();
    Gtk::TreeNodeChildren c = extensionModel->children();

    for (size_t i = 0; i < c.size(); i++) {
        moptions.parseExtensions.push_back(c[i][extensionColumns.ext]);
        moptions.parseExtensionsEnabled.push_back(c[i][extensionColumns.enabled]);
    }

    moptions.maxRecentFolders = (int)maxRecentFolders->get_value();
    moptions.maxThumbnailHeight = (int)maxThumbHeightSB->get_value ();
    moptions.maxCacheEntries = (int)maxCacheEntriesSB->get_value ();
    const auto maskDir = moptions.rtSettings.aiMaskCacheDir.raw();
    const auto limit = static_cast<unsigned>(maskLimit_->get_value_as_int());
    if (limit != steep::maskstorage::limitMiB(maskDir)) {
        if (steep::maskstorage::setLimit(maskDir, limit)) {
            steep::runBackground([maskDir]() {
                steep::maskstorage::maintain(maskDir, steep::maskstorage::Action::Prune);
            });
        } else {
            Gtk::MessageDialog(*this, M("PREFERENCES_MASK_ERROR"), false, Gtk::MESSAGE_ERROR).run();
        }
    }
    moptions.overlayedFileNames = overlayedFileNames->get_active();
    moptions.adjusterPillScale = pillScaleSB->get_value();
    moptions.filmStripOverlayedFileNames = filmStripOverlayedFileNames->get_active();
    moptions.sameThumbSize = sameThumbSize->get_active();
    moptions.browserTitlePinToEditor = browserTitlePin->get_active();
    moptions.filmstripAtBottom = filmstripAtBottomCB->get_active();
    moptions.reduceMotion = reduceMotionCB->get_active();
    moptions.thumbSizeTab = (int)filmstripThumbSizeSB->get_value();
    moptions.thumbSize = (int)browserThumbSizeSB->get_value();
    moptions.internalThumbIfUntouched = ckbInternalThumbIfUntouched->get_active();
    moptions.browseRecursiveDepth = static_cast<int>(browseRecursiveDepth->get_value());
    moptions.browseRecursiveMaxDirs = static_cast<int>(browseRecursiveMaxDirs->get_value());
    if (browseRecursiveFollowLinks) {
        moptions.browseRecursiveFollowLinks = browseRecursiveFollowLinks->get_active();
    }

    auto save_where = saveParamsPreference->get_active_row_number();
    moptions.saveParamsFile = save_where == 0 || save_where == 2;
    moptions.saveParamsCache = save_where == 1 || save_where == 2;
    moptions.paramsLoadLocation = (PPLoadLocation)loadParamsPreference->get_active_row_number();
    moptions.useBundledProfiles = useBundledProfiles->get_active();

    moptions.rtSettings.darkFramesPath = darkFrameDir->get_filename();
    moptions.rtSettings.flatFieldsPath = flatFieldDir->get_filename();
    moptions.clutsDir = clutsDir->get_filename();
    moptions.rtSettings.cameraProfilesPath = cameraProfilesDir->get_filename();
    moptions.rtSettings.lensProfilesPath = lensProfilesDir->get_filename();
    moptions.rtSettings.lensfunDbDirectory = lensfunDbDir->get_filename();

    moptions.baBehav.resize(ADDSET_PARAM_NUM);

    for (Gtk::TreeIter sections = behModel->children().begin(); sections != behModel->children().end(); sections++)
        for (Gtk::TreeIter adjs = sections->children().begin(); adjs != sections->children().end(); adjs++) {
            moptions.baBehav[adjs->get_value(behavColumns.addsetid)] = adjs->get_value(behavColumns.badd);
        }

    int editorMode = editorLayout->get_active_row_number();
    moptions.tabbedUI = (editorMode > 1);
    moptions.multiDisplayMode = editorMode == 3 ? 1 : 0;
    moptions.mainNBVertical = editorMode == 1;

    moptions.curvebboxpos = curveBBoxPosC->get_active_row_number();
    moptions.complexity = complexitylocal->get_active_row_number();
    moptions.spotmet = spotlocal->get_active_row_number();

    moptions.inspectorWindow = inspectorWindowCB->get_active();
    moptions.zoomOnScroll = zoomOnScrollCB->get_active();
    moptions.toolPanelSoloMode = soloModeCB->get_active();
    moptions.uiComplexity = uiComplexityCB->get_active_row_number();
    moptions.histogramPosition = ckbHistogramPositionLeft->get_active() ? 1 : 2;
    moptions.FileBrowserToolbarSingleRow = ckbFileBrowserToolbarSingleRow->get_active();
    moptions.showFilmStripToolBar = ckbShowFilmStripToolBar->get_active();
    moptions.hideTPVScrollbar = ckbHideTPVScrollbar->get_active();
    moptions.overwriteOutputFile = chOverwriteOutputFile->get_active();
    moptions.showtooltip = ckbshowtooltiplocallab->get_active();

    moptions.autoSaveTpOpen = ckbAutoSaveTpOpen->get_active();

    moptions.rgbDenoiseThreadLimit = threadsSpinBtn->get_value_as_int();
    moptions.clutCacheSize = clutCacheSizeSB->get_value_as_int();
    moptions.measure = measureCB->get_active();
    moptions.chunkSizeAMAZE = chunkSizeAMSB->get_value_as_int();
    moptions.chunkSizeCA = chunkSizeCASB->get_value_as_int();
    moptions.chunkSizeRCD = chunkSizeRCDSB->get_value_as_int();
    moptions.chunkSizeRGB = chunkSizeRGBSB->get_value_as_int();
    moptions.chunkSizeXT = chunkSizeXTSB->get_value_as_int();
    moptions.maxInspectorBuffers = maxInspectorBuffersSB->get_value_as_int();
    moptions.rtSettings.thumbnail_inspector_mode = static_cast<rtengine::Settings::ThumbnailInspectorMode>(thumbnailInspectorMode->get_active_row_number());

    {
        const auto chosen = [](Gtk::ComboBoxText* combo, Glib::ustring& value) {
            // An insensitive chooser means nothing is installed: keep what
            // was stored, so installing the model later restores the choice.
            if (!combo || !combo->get_sensitive()) return;
            const Glib::ustring id = combo->get_active_id();
            value = id == "auto" ? Glib::ustring() : id;
        };
        chosen(aiModelScene, moptions.rtSettings.aiModelScene);
        chosen(aiModelSubject, moptions.rtSettings.aiModelSubject);
        chosen(aiModelSelect, moptions.rtSettings.aiModelSelect);
        chosen(aiModelWideFill, moptions.rtSettings.aiModelWideFill);
        moptions.rtSettings.aiKeepLoaded = aiKeepLoaded->get_active();
    }

// Sounds only on Windows and Linux
#if defined(_WIN32) || defined(__linux__)
    moptions.sndEnable = ckbSndEnable->get_active();
    moptions.sndBatchQueueDone = txtSndBatchQueueDone->get_text();
    moptions.sndLngEditProcDone = txtSndLngEditProcDone->get_text();
    moptions.sndLngEditProcDoneSecs = spbSndLngEditProcDoneSecs->get_value();
#endif

    moptions.cropGuides = Options::CropGuidesMode(cropGuidesCombo->get_active_row_number());
    moptions.cropAutoFit = cropAutoFitCB->get_active();
    moptions.maxZoomLimit = Options::MaxZoom(maxZoomCombo->get_active_row_number());

    moptions.rtSettings.enableLibRaw = enableLibRaw->get_active();

    toolLocationPreference->updateOptions();

    moptions.rtSettings.metadata_xmp_sync = rtengine::Settings::MetadataXmpSync(metadataSyncCombo->get_active_row_number());
    moptions.rtSettings.xmp_sidecar_style = rtengine::Settings::XmpSidecarStyle(xmpSidecarCombo->get_active_row_number());

    moptions.thumbnailRankColorMode = thumbnailRankColorMode->get_active() ? Options::ThumbnailPropertyMode::XMP : Options::ThumbnailPropertyMode::PROCPARAMS;
    moptions.folderPreviews = folderPreviewsCB->get_active();
    moptions.browserGroupByFolder = groupByFolderCB->get_active();
    moptions.folderPreviewCount = folderPreviewCountSB->get_value_as_int();
}

void Preferences::fillPreferences()
{

    tconn.block(true);
    fconn.block(true);
    cpfconn.block(true);
    sconn.block(true);
    dfconn.block(true);
    ffconn.block(true);
    rpconn.block(true);
    ipconn.block(true);
    bpconn.block(true);

    rprofiles->setActiveRowFromFullPath(moptions.defProfRaw);
    forRAWComboChanged(); // update the tooltip
    iprofiles->setActiveRowFromFullPath(moptions.defProfImg);
    forImageComboChanged(); // update the tooltip
    dateformat->set_text(moptions.dateFormat);
    panFactor->set_value(moptions.panAccelFactor);
    rememberZoomPanCheckbutton->set_active(moptions.rememberZoomAndPan);
    ctiffserialize->set_active(moptions.serializeTiffRead);

    setActiveTextOrIndex(*prtProfile, moptions.rtSettings.printerProfile, 0);

    switch (moptions.rtSettings.printerIntent) {
        default:
        case rtengine::RI_PERCEPTUAL:
            prtIntent->set_active(0);
            break;

        case rtengine::RI_RELATIVE:
            prtIntent->set_active(1);
            break;

        case rtengine::RI_ABSOLUTE:
            prtIntent->set_active(2);
            break;
    }

    prtBPC->set_active(moptions.rtSettings.printerBPC);

    setActiveTextOrIndex(*monProfile, moptions.rtSettings.monitorProfile, 0);

    switch (moptions.rtSettings.monitorIntent) {
        default:
        case rtengine::RI_PERCEPTUAL:
            monIntent->set_active(0);
            break;

        case rtengine::RI_RELATIVE:
            monIntent->set_active(1);
            break;

        case rtengine::RI_ABSOLUTE:
            monIntent->set_active(2);
            break;
    }

    monBPC->set_active(moptions.rtSettings.monitorBPC);
    mcie->set_active(moptions.rtSettings.autocielab);
    mwbaena->set_active(moptions.rtSettings.itcwb_enable);

#if defined(__APPLE__)
    cbAutoMonProfile->set_active(false);
#else
    cbAutoMonProfile->set_active(moptions.rtSettings.autoMonitorProfile);
#endif

    if (Glib::file_test(moptions.rtSettings.iccDirectory, Glib::FILE_TEST_IS_DIR)) {
        iccDir->set_current_folder(moptions.rtSettings.iccDirectory);
    }

    cprevdemo->set_active (moptions.prevdemo);
    languages->set_active_id(moptions.language);
    ckbLangAutoDetect->set_active(moptions.languageAutoDetect);
    int themeNbr = getThemeRowNumber(moptions.theme);
    themeSetActiveRow (themeNbr == -1 ? 0 : themeNbr);

    Gdk::RGBA cropCol;
    cropCol.set_rgba(moptions.cutOverlayBrush[0], moptions.cutOverlayBrush[1], moptions.cutOverlayBrush[2]);
    cropMaskColorCB->set_rgba (cropCol);
    cropMaskColorCB->set_alpha ( (unsigned short) (moptions.cutOverlayBrush[3] * 65535.0));

    Gdk::RGBA NavGuideCol;
    NavGuideCol.set_rgba(moptions.navGuideBrush[0], moptions.navGuideBrush[1], moptions.navGuideBrush[2]);
    navGuideColorCB->set_rgba (NavGuideCol);
    navGuideColorCB->set_alpha ( (unsigned short) (moptions.navGuideBrush[3] * 65535.0));

    const auto& options = App::get().options();
    // Pango wants "Family Size". Built with a comma these parsed as a family
    // LIST with no size, so get_size() came back 0 and the whole UI font was
    // reset to nothing the next time these were read back.
    if (options.fontFamily == "default") {
        mainFontFB->set_font_name (Glib::ustring::compose ("%1 %2", initialFontFamily, initialFontSize));
    } else {
        mainFontFB->set_font_name (Glib::ustring::compose ("%1 %2", options.fontFamily, options.fontSize));
    }

    if (options.CPFontFamily == "default") {
        colorPickerFontFB->set_font_name (Glib::ustring::compose ("%1 %2", initialFontFamily, initialFontSize));
    } else {
        colorPickerFontFB->set_font_name (Glib::ustring::compose ("%1 %2", options.CPFontFamily, options.CPFontSize));
    }

    showDateTime->set_active(moptions.fbShowDateTime);
    showBasicExif->set_active(moptions.fbShowBasicExif);
    showExpComp->set_active(moptions.fbShowExpComp);
    ckbmenuGroupFileOperations->set_active(moptions.menuGroupFileOperations);
    ckbmenuGroupExtProg->set_active(moptions.menuGroupExtProg);

    hlThresh->set_value(moptions.highlightThreshold);
    shThresh->set_value(moptions.shadowThreshold);

    std::vector<ExternalEditorPreferences::EditorInfo> editorInfos;
    for (const auto &editor : moptions.externalEditors) {
        editorInfos.emplace_back(editor.name, editor.command, editor.icon_serialized, editor.native_command);
    }
    if (moptions.externalEditorIndex >= 0) {
        // Mark the current editor so we can track it.
        editorInfos[moptions.externalEditorIndex].other_data.selected = true;
    }
    externalEditors->setEditors(editorInfos);

    editor_dir_temp->set_active(moptions.editor_out_dir == Options::EDITOR_OUT_DIR_TEMP);
    editor_dir_current->set_active(moptions.editor_out_dir == Options::EDITOR_OUT_DIR_CURRENT);
    editor_dir_custom->set_active(moptions.editor_out_dir == Options::EDITOR_OUT_DIR_CUSTOM);
    if (Glib::file_test(moptions.editor_custom_out_dir, Glib::FILE_TEST_IS_DIR)) {
        editor_dir_custom_path->set_current_folder(moptions.editor_custom_out_dir);
    } else {
        editor_dir_custom_path->set_current_folder(Glib::get_tmp_dir());
    }
    editor_float32->set_active(moptions.editor_float32);
    editor_bypass_output_profile->set_active(moptions.editor_bypass_output_profile);

    txtCustProfBuilderPath->set_text(moptions.CPBPath);
    custProfBuilderLabelType->set_active(moptions.CPBKeys);


    if (moptions.startupDir == STARTUPDIR_CURRENT) {
        sdcurrent->set_active();
    } else if (moptions.startupDir == STARTUPDIR_LAST) {
        sdlast->set_active();
    } else if (moptions.startupDir == STARTUPDIR_HOME) {
        sdhome->set_active();
    } else if (moptions.startupDir == STARTUPDIR_CUSTOM) {
        sdother->set_active();
        startupdir->set_current_folder(moptions.startupPath);
    }

    extensionModel->clear();

    for (size_t i = 0; i < moptions.parseExtensions.size(); i++) {
        Gtk::TreeRow row = * (extensionModel->append());
        row[extensionColumns.enabled] = moptions.parseExtensionsEnabled[i];
        row[extensionColumns.ext]     = moptions.parseExtensions[i];
    }

    maxRecentFolders->set_value(moptions.maxRecentFolders);
    maxThumbHeightSB->set_value (moptions.maxThumbnailHeight);
    maxCacheEntriesSB->set_value (moptions.maxCacheEntries);
    maskLimit_->set_value(steep::maskstorage::limitMiB(moptions.rtSettings.aiMaskCacheDir.raw()));
    overlayedFileNames->set_active(moptions.overlayedFileNames);
    pillScaleSB->set_value(moptions.adjusterPillScale);
    filmStripOverlayedFileNames->set_active(moptions.filmStripOverlayedFileNames);
    sameThumbSize->set_active(moptions.sameThumbSize);
    browserTitlePin->set_active(moptions.browserTitlePinToEditor);
    filmstripAtBottomCB->set_active(moptions.filmstripAtBottom);
    reduceMotionCB->set_active(moptions.reduceMotion);
    filmstripThumbSizeSB->set_value(moptions.thumbSizeTab);
    browserThumbSizeSB->set_value(moptions.thumbSize);
    ckbInternalThumbIfUntouched->set_active(moptions.internalThumbIfUntouched);
    browseRecursiveDepth->set_value(moptions.browseRecursiveDepth);
    browseRecursiveMaxDirs->set_value(moptions.browseRecursiveMaxDirs);
    if (browseRecursiveFollowLinks) {
        browseRecursiveFollowLinks->set_active(moptions.browseRecursiveFollowLinks);
    }

    saveParamsPreference->set_active(moptions.saveParamsFile ? (moptions.saveParamsCache ? 2 : 0) : 1);

    loadParamsPreference->set_active(moptions.paramsLoadLocation);
    useBundledProfiles->set_active(moptions.useBundledProfiles);

    if (!moptions.tabbedUI) {
        editorLayout->set_active(moptions.mainNBVertical ? 1 : 0);
    } else {
        editorLayout->set_active(moptions.multiDisplayMode ? 3 : 2);
    }

    curveBBoxPosC->set_active(moptions.curvebboxpos);
    complexitylocal->set_active(moptions.complexity);
    spotlocal->set_active(moptions.spotmet);
    inspectorWindowCB->set_active(moptions.inspectorWindow);
    zoomOnScrollCB->set_active(moptions.zoomOnScroll);
    soloModeCB->set_active(moptions.toolPanelSoloMode);
    uiComplexityCB->set_active(moptions.uiComplexity);

    ckbHistogramPositionLeft->set_active(moptions.histogramPosition == 1);
    ckbFileBrowserToolbarSingleRow->set_active(moptions.FileBrowserToolbarSingleRow);
    ckbShowFilmStripToolBar->set_active(moptions.showFilmStripToolBar);
    ckbHideTPVScrollbar->set_active(moptions.hideTPVScrollbar);
    ckbshowtooltiplocallab->set_active(moptions.showtooltip);
    ckbAutoSaveTpOpen->set_active(moptions.autoSaveTpOpen);

    threadsSpinBtn->set_value (moptions.rgbDenoiseThreadLimit);
    clutCacheSizeSB->set_value (moptions.clutCacheSize);
    measureCB->set_active (moptions.measure);
    chunkSizeAMSB->set_value (moptions.chunkSizeAMAZE);
    chunkSizeCASB->set_value (moptions.chunkSizeCA);
    chunkSizeRGBSB->set_value (moptions.chunkSizeRGB);
    chunkSizeRCDSB->set_value (moptions.chunkSizeRCD);
    chunkSizeXTSB->set_value (moptions.chunkSizeXT);
    maxInspectorBuffersSB->set_value (moptions.maxInspectorBuffers);
    thumbnailInspectorMode->set_active(int(moptions.rtSettings.thumbnail_inspector_mode));

    {
        const auto show = [](Gtk::ComboBoxText* combo, const Glib::ustring& value) {
            // A stored model that is no longer installed reads as automatic.
            if (combo && (value.empty() || !combo->set_active_id(value))) {
                combo->set_active_id("auto");
            }
        };
        show(aiModelScene, moptions.rtSettings.aiModelScene);
        show(aiModelSubject, moptions.rtSettings.aiModelSubject);
        show(aiModelSelect, moptions.rtSettings.aiModelSelect);
        show(aiModelWideFill, moptions.rtSettings.aiModelWideFill);
        aiKeepLoaded->set_active(moptions.rtSettings.aiKeepLoaded);
    }

    darkFrameDir->set_current_folder(moptions.rtSettings.darkFramesPath);
    darkFrameChanged();

    flatFieldDir->set_current_folder(moptions.rtSettings.flatFieldsPath);
    flatFieldChanged();

    clutsDir->set_current_folder(moptions.clutsDir);

    cameraProfilesDir->set_current_folder(moptions.rtSettings.cameraProfilesPath);

    lensProfilesDir->set_current_folder(moptions.rtSettings.lensProfilesPath);

    lensfunDbDir->set_current_folder(moptions.rtSettings.lensfunDbDirectory);

    addc.block(true);
    setc.block(true);

    moptions.baBehav.resize(ADDSET_PARAM_NUM);

    for (Gtk::TreeIter sections = behModel->children().begin(); sections != behModel->children().end(); ++sections) {
        for (Gtk::TreeIter adjs = sections->children().begin(); adjs != sections->children().end(); ++adjs) {
            const bool add = moptions.baBehav[adjs->get_value(behavColumns.addsetid)];
            adjs->set_value(behavColumns.badd, add);
            adjs->set_value(behavColumns.bset, !add);
        }
    }

    cropGuidesCombo->set_active(moptions.cropGuides);
    cropAutoFitCB->set_active(moptions.cropAutoFit);
    maxZoomCombo->set_active(static_cast<int>(options.maxZoomLimit));

    enableLibRaw->set_active(moptions.rtSettings.enableLibRaw);

    addc.block(false);
    setc.block(false);
    cpfconn.block(false);
    fconn.block(false);
    tconn.block(false);
    sconn.block(false);
    dfconn.block(false);
    ffconn.block(false);
    rpconn.block(true);
    ipconn.block(true);
    bpconn.block(false);

    chOverwriteOutputFile->set_active(moptions.overwriteOutputFile);

    // Sounds only on Windows and Linux
#if defined(_WIN32) || defined(__linux__)
    ckbSndEnable->set_active(moptions.sndEnable);
    txtSndBatchQueueDone->set_text(moptions.sndBatchQueueDone);
    txtSndLngEditProcDone->set_text(moptions.sndLngEditProcDone);
    spbSndLngEditProcDoneSecs->set_value(moptions.sndLngEditProcDoneSecs);
#endif

    metadataSyncCombo->set_active(int(moptions.rtSettings.metadata_xmp_sync));
    xmpSidecarCombo->set_active(int(moptions.rtSettings.xmp_sidecar_style));

    thumbnailRankColorMode->set_active(moptions.thumbnailRankColorMode == Options::ThumbnailPropertyMode::XMP);
    folderPreviewCountSB->set_value(moptions.folderPreviewCount);
    folderPreviewsCB->set_active(moptions.folderPreviews);
    groupByFolderCB->set_active(moptions.browserGroupByFolder);
    folderPreviewCountSB->set_sensitive(moptions.folderPreviews);
}

/*
void Preferences::loadPressed () {

    moptions.copyFrom (&options);
    fillPreferences ();
}

void Preferences::savePressed () {

    storePreferences ();
    options.copyFrom (&moptions);
    Options::save ();
}
*/

void Preferences::autoMonProfileToggled()
{
    monProfile->set_sensitive(!cbAutoMonProfile->get_active());
}

/*
void Preferences::autocielabToggled () {
//  cbAutocielab->set_sensitive(cbAutocielab->get_active());
}
*/

void Preferences::sndEnableToggled()
{
    txtSndBatchQueueDone->set_sensitive(ckbSndEnable->get_active());
    txtSndLngEditProcDone->set_sensitive(ckbSndEnable->get_active());
    spbSndLngEditProcDoneSecs->set_sensitive(ckbSndEnable->get_active());
}

void Preferences::langAutoDetectToggled()
{
    languages->set_sensitive(!ckbLangAutoDetect->get_active());
}

void Preferences::okPressed()
{
    auto& options = App::get().mut_options();
    storePreferences();
    const bool stripsChanged = options.hiddenPreviewStrips != moptions.hiddenPreviewStrips;
    const bool paletteChanged = options.filmstripRatingStars != moptions.filmstripRatingStars
        || options.filmstripRatingLabels != moptions.filmstripRatingLabels;
    const bool previewsChanged = options.folderPreviews != moptions.folderPreviews
        || options.folderPreviewCount != moptions.folderPreviewCount
        || options.folderPreviewSize != moptions.folderPreviewSize
        || options.folderPreviewsPreferRated != moptions.folderPreviewsPreferRated;
    const bool resort = options.folderOrder != moptions.folderOrder;
    const bool placesChanged = options.hiddenDriveRoots != moptions.hiddenDriveRoots
        || options.favoriteDirs != moptions.favoriteDirs;
    const bool layoutChanged = resort || placesChanged
        || options.folderShowCount != moptions.folderShowCount
        || options.folderShowStars != moptions.folderShowStars
        || options.folderShowFlags != moptions.folderShowFlags
        || options.folderShowRejects != moptions.folderShowRejects
        || options.folderShowLabels != moptions.folderShowLabels;
    const bool widthChanged = options.dirBrowserWidth != moptions.dirBrowserWidth;
    const bool cleanupChanged = options.cleanupPreferFolders != moptions.cleanupPreferFolders;
    workflowUpdate();
    options.copyFrom(&moptions);
    options.filterOutParsedExtensions();
    steep::motion::applyReduceMotionSetting();
    // Click selection and the wide fill change model at once; the scene and
    // subject models are bound when the engine starts.
    rtengine::aimodels::applyLive(options.rtSettings);

    try {
        Options::save();
    } catch (Options::Error &e) {
        Gtk::MessageDialog msgd(getToplevelWindow(this), e.get_msg(), true, Gtk::MESSAGE_WARNING, Gtk::BUTTONS_CLOSE, true);
        msgd.run();
    }

    dynProfilePanel->save();
    // A badge, sort or unrelated settings change should not discard
    // every folder's preview strip and start a new disk scan.
    if (stripsChanged) steep::editorvisibility::stripsChanged().emit();
    if (paletteChanged) steep::editorvisibility::paletteChanged().emit();
    if (placesChanged) DirBrowser::favoritesChanged().emit();
    if (layoutChanged) DirBrowser::folderLayoutChanged().emit(resort);
    if (widthChanged) DirBrowser::sidebarWidthRequested().emit(options.dirBrowserWidth);
    if (previewsChanged) DirBrowser::previewSettingsChanged().emit();
    if (cleanupChanged) DirCleanupWindow::preferencesChanged();
    hide();
}

void Preferences::cancelPressed()
{
    auto& options = App::get().mut_options();
    // set the initial theme back
    if (!themeNames.empty() && themeNames.at (themeActiveRow) != options.theme) {
        switchThemeTo(options.theme);
    }

    // set the initial font back
    Pango::FontDescription fd (mainFontFB->get_font_name());

    if (fd.get_family() != options.fontFamily || (fd.get_size() / Pango::SCALE) != options.fontSize) {
        if (options.fontFamily == "default") {
            switchFontTo(initialFontFamily, initialFontSize);
        } else {
            switchFontTo(options.fontFamily, options.fontSize);
        }
    }

    // update the profileStore
    if (useBundledProfiles->get_active() != options.useBundledProfiles) {
        // we have to rescan with the old value
        bpconn.block(true);
        useBundledProfiles->set_active(false);
        bundledProfilesChanged();
        bpconn.block(false);
    }

    hide();
}

void Preferences::aboutPressed()
{

    splash = new Splash(*this);
    splash->set_transient_for(*this);
    splash->signal_delete_event().connect(sigc::mem_fun(*this, &Preferences::splashClosed));
    splash->show();
}


void Preferences::forRAWComboChanged()
{
    if (!rprofiles) {
        return;
    }

    const ProfileStoreEntry *selectedEntry = rprofiles->getSelectedEntry();

    if (!selectedEntry) {
        return;
    }

    if (selectedEntry->type == PSET_FOLDER) {
        rpconn.block(true);
        rprofiles->set_active(currRawRow);
        rpconn.block(false);
    } else {
        currRawRow = rprofiles->get_active();
    }

    rprofiles->set_tooltip_text(selectedEntry->label);
}

void Preferences::forImageComboChanged()
{
    if (!iprofiles) {
        return;
    }

    const ProfileStoreEntry *selectedEntry = iprofiles->getSelectedEntry();

    if (!selectedEntry) {
        return;
    }

    if (selectedEntry->type == PSET_FOLDER) {
        ipconn.block(true);
        iprofiles->set_active(currImgRow);
        ipconn.block(false);
    } else {
        currImgRow = rprofiles->get_active();
    }

    iprofiles->set_tooltip_text(iprofiles->getSelectedEntry()->label);
}

void Preferences::layoutComboChanged()
{
    editorLayout->set_tooltip_text(editorLayout->get_active_text());
}

void Preferences::bundledProfilesChanged()
{
    rpconn.block(true);
    ipconn.block(true);

    auto& options = App::get().mut_options();
    // parseProfiles does use options.useBundledProfiles, so we temporarily change its value
    bool currValue = options.useBundledProfiles;
    options.useBundledProfiles = useBundledProfiles->get_active();

    // rescan the file's tree
    ProfileStore::getInstance()->parseProfiles(); // This will call Preferences::updateProfileList in return

    // restoring back the old value
    options.useBundledProfiles = currValue;

    ipconn.block(false);
    rpconn.block(false);
}

void Preferences::iccDirChanged()
{
    const auto currentSelection = monProfile->get_active_text();
    const auto profiles = rtengine::ICCStore::getInstance()->getProfilesFromDir(iccDir->get_filename());

    monProfile->remove_all();

    monProfile->append(M("PREFERENCES_PROFILE_NONE"));

    for (const auto& profile : profiles) {
        monProfile->append(profile);
    }

    setActiveTextOrIndex(*monProfile, currentSelection, 0);
}

void Preferences::storeCurrentValue()
{
    // TODO: Find a way to get and restore the current selection; the following line can't work anymore
    storedValueRaw = rprofiles->getFullPathFromActiveRow();
    storedValueImg = iprofiles->getFullPathFromActiveRow();
}

void Preferences::updateProfileList()
{
    rprofiles->updateProfileList();
    iprofiles->updateProfileList();
    const ProfileStoreEntry* dynpse = ProfileStore::getInstance()->getInternalDynamicPSE();
    rprofiles->addRow(dynpse);
    iprofiles->addRow(dynpse);
}

void Preferences::restoreValue()
{
    if (!rprofiles->setActiveRowFromFullPath(storedValueRaw)) {
        moptions.defProfRaw = DEFPROFILE_INTERNAL;
        rpconn.block(true);
        rprofiles->setInternalEntry();
        rpconn.block(false);
    }

    currRawRow = rprofiles->get_active();

    if (!iprofiles->setActiveRowFromFullPath(storedValueImg)) {
        moptions.defProfImg = DEFPROFILE_INTERNAL;
        ipconn.block(true);
        iprofiles->setInternalEntry();
        ipconn.block(false);
    }

    currImgRow = iprofiles->get_active();

    storedValueRaw = "";
    storedValueImg = "";
}

void Preferences::switchThemeTo(Glib::ustring newTheme)
{

    Glib::ustring filename(Glib::build_filename(App::get().argv0(), "themes", newTheme + ".css"));

    // Reload the theme into the provider startup put it in, rather than adding
    // a second one above it. Stacking was wrong twice over:
    //
    //   * the old theme was never unloaded, so any rule the incoming theme did
    //     not restate stayed in force -- switching dark to light kept whatever
    //     the dark theme said about everything the light one is silent on;
    //   * the extra provider went in at GTK_STYLE_PROVIDER_PRIORITY_USER (800),
    //     which is exactly where common/widgets.css sits (APPLICATION + 200).
    //     Equal priority means last-added wins, so after a single switch the
    //     theme began overriding the widget structure layer that is supposed
    //     to sit above it, and widget geometry drifted.
    //
    // Reusing cssRT makes a switched theme identical to booting into it.
    if (!cssRT) {
        return;
    }

    try {
        cssRT->load_from_path(filename);
    } catch (Glib::Error &err) {
        printf("Error: Can't load css file \"%s\"\nMessage: %s\n", filename.c_str(), err.what().c_str());
    } catch (...) {
        printf("Error: Can't load css file \"%s\"\n", filename.c_str());
    }

    // The steep_* tokens may now resolve differently (cached values belong to
    // the previous theme).
    themeColorCacheInvalidate();

    // Switching between a dark and a light theme flips the icon line-art
    // (see rtwindow.cc). Re-render the cached icons and have every image
    // re-fetch them; this used to wait for a restart.
    Gdk::RGBA wash;
    if (get_style_context()->lookup_color("steep_wash", wash)) {
        const bool inkDark = wash.get_red() + wash.get_green() + wash.get_blue() < 1.5;

        const bool paletteChanged = RTScalable::setIconPaletteFrom(get_style_context());

        if (inkDark != RTScalable::getIconInkDark() || paletteChanged) {
            RTScalable::setIconInkDark(inkDark);
            RTImageCache::updateCache();
            RTScalable::notifyChanged();
        }
    }
}

void Preferences::fontChanged()
{
    Pango::FontDescription fd (mainFontFB->get_font_name());
    const int size = fd.get_size() / Pango::SCALE;

    // A description that carries no usable size would otherwise be applied as
    // "font-size: 0pt" and shrink every label in the program to nothing.
    if (size < 4 || fd.get_family().empty()) {
        return;
    }

    newFont = true;
    switchFontTo(fd.get_family(), size);
}

void Preferences::cpFontChanged()
{

    newCPFont = true;
}

void Preferences::switchFontTo(const Glib::ustring &newFontFamily, const int newFontSize)
{
    // Create CssProvider if not existing
    if (!fontcss) {
        fontcss = Gtk::CssProvider::create();
        Glib::RefPtr<Gdk::Screen> screen = Gdk::Screen::get_default();
        // APPLICATION, like the startup font provider in rtwindow.cc: at USER
        // (800 == widgets.css' APPLICATION+200, added later) its `* {
        // font-size }` overrode the whole tool-panel type ladder until restart.
        Gtk::StyleContext::add_provider_for_screen(screen, fontcss, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }

    // Create css to load based on new font name and size
    const auto css = Glib::ustring::compose ("* { font-family: %1; font-size: %2pt }", newFontFamily, newFontSize);

    // Load css to update font name and size
    try {
        fontcss->load_from_data (css);
    } catch (Glib::Error &err) {
        printf("Error: \"%s\"\n", err.what().c_str());
    } catch (...) {
        printf("Error: Can't load the desired font correctly\n");
    }
}

void Preferences::workflowUpdate()
{
    const auto& options = App::get().options();

    if (moptions.tabbedUI != options.tabbedUI) {
        parent->setEditorMode(moptions.tabbedUI);
    }

    if (moptions.hideTPVScrollbar != options.hideTPVScrollbar) {
        // Update the tool panels
        parent->updateTPVScrollbar(moptions.hideTPVScrollbar);
    }

    if (moptions.FileBrowserToolbarSingleRow != options.FileBrowserToolbarSingleRow) {
        // Update the position of the Query toolbar
        parent->updateFBQueryTB(moptions.FileBrowserToolbarSingleRow);
    }

    if (moptions.showFilmStripToolBar != options.showFilmStripToolBar) {
        // Update the visibility of FB toolbar
        parent->updateFBToolBarVisibility(moptions.showFilmStripToolBar);
    }

    if (moptions.browserGroupByFolder != options.browserGroupByFolder) {
        parent->updateFolderGrouping(moptions.browserGroupByFolder);
    }

    if (moptions.showtooltip != options.showtooltip) {
        // Update the visibility of tooltip
        parent->updateShowtooltipVisibility(moptions.showtooltip);
    }

    if (moptions.histogramPosition != options.histogramPosition) {
        // Update the position of the Histogram
        parent->updateHistogramPosition(options.histogramPosition, moptions.histogramPosition);
    }

    if (moptions.rtSettings.printerProfile != options.rtSettings.printerProfile
            || moptions.rtSettings.printerBPC     != options.rtSettings.printerBPC
            || moptions.rtSettings.printerIntent  != options.rtSettings.printerIntent) {
        // Update the position of the Histogram
        parent->updateProfiles (moptions.rtSettings.printerProfile, rtengine::RenderingIntent(moptions.rtSettings.printerIntent), moptions.rtSettings.printerBPC);
    }

    bool changed = moptions.externalEditorIndex != options.externalEditorIndex
        || moptions.externalEditors.size() != options.externalEditors.size();
    if (!changed) {
        auto &editors = options.externalEditors;
        auto &meditors = moptions.externalEditors;
        for (unsigned i = 0; i < editors.size(); i++) {
            if (editors[i] != meditors[i]) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        // Update the send to external editor widget.
        int selected_index = moptions.externalEditorIndex >= 0
                                  ? moptions.externalEditorIndex
                                  : static_cast<int>(moptions.externalEditors.size());
        parent->updateExternalEditorWidget(selected_index, moptions.externalEditors);
    }

    if (moptions.cloneFavoriteTools != options.cloneFavoriteTools ||
        moptions.favorites != options.favorites) {
        parent->updateToolPanelToolLocations(
            moptions.favorites, moptions.cloneFavoriteTools);
    }
}

void Preferences::extensionsChanged()
{
    const Glib::RefPtr<Gtk::TreeSelection> selection = extensions->get_selection();
    if (!selection) {
        delExt->set_sensitive(false);
        return;
    }

    const Gtk::TreeModel::iterator selected = selection->get_selected();
    if (!selected) {
        delExt->set_sensitive(false);
        return;
    }

    bool delOkay = true;
    for (auto const &x : moptions.knownExtensions) {
        if (x == (*selected)[extensionColumns.ext]) {
            delOkay = false;
            break;
        }
    }
    delExt->set_sensitive(delOkay);
}

void Preferences::extensionChanged()
{
    if (extension->get_text().empty()) {
        addExt->set_sensitive(false);
        return;
    }

    Gtk::TreeNodeChildren c = extensionModel->children();
    for (size_t i = 0; i < c.size(); i++) {
        if (c[i][extensionColumns.ext] == extension->get_text()) {
            addExt->set_sensitive(false);
            return;
        }
    }

    addExt->set_sensitive(true);
}

void Preferences::addExtPressed()
{
    Gtk::TreeNodeChildren c = extensionModel->children();

    for (size_t i = 0; i < c.size(); i++) {
        if (c[i][extensionColumns.ext] == extension->get_text()) {
            return;
        }
    }

    Gtk::TreeRow row = * (extensionModel->prepend());

    row[extensionColumns.enabled] = true;
    row[extensionColumns.ext]     = extension->get_text();

    extension->set_text("");
    addExt->set_sensitive(false);
}

void Preferences::delExtPressed()
{
    extensionModel->erase(extensions->get_selection()->get_selected());
}

void Preferences::moveExtUpPressed()
{
    const Glib::RefPtr<Gtk::TreeSelection> selection = extensions->get_selection();

    if (!selection) {
        return;
    }

    const Gtk::TreeModel::iterator selected = selection->get_selected();

    if (!selected || selected == extensionModel->children().begin()) {
        return;
    }

    Gtk::TreeModel::iterator previous = selected;
    --previous;
    extensionModel->iter_swap(selected, previous);
}

void Preferences::moveExtDownPressed()
{
    const Glib::RefPtr<Gtk::TreeSelection> selection = extensions->get_selection();

    if (!selection) {
        return;
    }

    const Gtk::TreeModel::iterator selected = selection->get_selected();

    if (!selected) {
        return;
    }

    Gtk::TreeModel::iterator next = selected;

    if (++next) {
        extensionModel->iter_swap(selected, next);
    }
}

namespace
{
// Cache-only presets can be the sole copy of an edit. Keep destructive
// commands out of the Steep menu and identify the scope before clearing.
bool confirmPresetRemoval(Gtk::Window& parent, const char* question)
{
    Gtk::MessageDialog dialog(parent, M(question), false, Gtk::MESSAGE_WARNING, Gtk::BUTTONS_NONE, true);
    dialog.set_secondary_text(M("PREFERENCES_CACHE_PRESET_WARNING"));
    dialog.add_button(M("GENERAL_CANCEL"), Gtk::RESPONSE_CANCEL);
    auto* clear = dialog.add_button(M("PREFERENCES_CACHECLEAR"), Gtk::RESPONSE_OK);
    clear->get_style_context()->add_class("destructive-action");
    dialog.set_default_response(Gtk::RESPONSE_CANCEL);
    return dialog.run() == Gtk::RESPONSE_OK;
}
}

void Preferences::clearProfilesPressed()
{
    if (confirmPresetRemoval(*this, "PREFERENCES_CLEAR_PRESETS")) cacheMgr->clearProfiles();
}


void Preferences::clearThumbImagesPressed()
{

    cacheMgr->clearImages();
}

void Preferences::refreshMaskUsage(bool clear)
{
    const auto dir = moptions.rtSettings.aiMaskCacheDir.raw();
    auto result = std::make_shared<std::atomic<long long>>(-1);
    maskUsageTimer_.disconnect();
    maskUsage_->set_text("...");
    steep::runBackground([dir, clear, result]() {
        using namespace steep::maskstorage;
        *result = maintain(dir, clear ? Action::Clear : Action::Inspect);
    });
    maskUsageTimer_ = Glib::signal_timeout().connect([this, result]() {
        const auto bytes = result->load();
        if (bytes < 0) {
            return true;
        }
        auto* size = g_format_size_full(bytes, G_FORMAT_SIZE_IEC_UNITS);
        maskUsage_->set_text(Glib::ustring::compose(M("PREFERENCES_MASK_USAGE"), size));
        g_free(size);
        return false;
    }, 150);
}

void Preferences::clearAllPressed()
{
    if (confirmPresetRemoval(*this, "PREFERENCES_CLEAR_ALL")) cacheMgr->clearAll();
}

void Preferences::darkFrameChanged()
{
    //Glib::ustring s(darkFrameDir->get_filename());
    Glib::ustring s(darkFrameDir->get_current_folder());
    //if( s.compare( rtengine::DFManager::getInstance().getPathname()) !=0 ){
    rtengine::DFManager::getInstance().init(s);
    updateDFinfos();
    //}
}

void Preferences::flatFieldChanged()
{
    //Glib::ustring s(flatFieldDir->get_filename());
    Glib::ustring s(flatFieldDir->get_current_folder());
    //if( s.compare( rtengine::ffm.getPathname()) !=0 ){
    rtengine::ffm.init(s);
    updateFFinfos();
    //}
}

void Preferences::updateDFinfos()
{
    int t1, t2;
    rtengine::DFManager::getInstance().getStat(t1, t2);
    Glib::ustring s = Glib::ustring::compose("%1: %2 %3, %4 %5", M("PREFERENCES_DARKFRAMEFOUND"), t1, M("PREFERENCES_DARKFRAMESHOTS"), t2, M("PREFERENCES_DARKFRAMETEMPLATES"));
    dfLabel->set_text(s);
}

void Preferences::updateFFinfos()
{
    int t1, t2;
    rtengine::ffm.getStat(t1, t2);
    Glib::ustring s = Glib::ustring::compose("%1: %2 %3, %4 %5", M("PREFERENCES_FLATFIELDFOUND"), t1, M("PREFERENCES_FLATFIELDSHOTS"), t2, M("PREFERENCES_FLATFIELDTEMPLATES"));
    ffLabel->set_text(s);
}

bool Preferences::splashClosed(GdkEventAny* event)
{
    delete splash;
    splash = nullptr;
    return true;
}

void Preferences::behAddSetAllPressed(bool add)
{
    moptions.baBehav.assign(ADDSET_PARAM_NUM, add);

    for (Gtk::TreeIter sections = behModel->children().begin(); sections != behModel->children().end(); ++sections) {
        for (Gtk::TreeIter adjs = sections->children().begin(); adjs != sections->children().end(); ++adjs) {
            adjs->set_value(behavColumns.badd, add);
            adjs->set_value(behavColumns.bset, !add);
        }
    }
}

void Preferences::behAddAllPressed()
{
    behAddSetAllPressed(true);
}

void Preferences::behSetAllPressed()
{
    behAddSetAllPressed(false);
}
