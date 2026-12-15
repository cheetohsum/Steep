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
#include "panelshot.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <gtkmm.h>

#include "guiutils.h"
#include "options.h"
#include "rtscalable.h"
#include "tools/lensblur.h"
#include "tools/pcvignette.h"
#include "tools/rgbcurves.h"
#include "widgets/curves/mydiagonalcurve.h"

#include "rtengine/procparams.h"
#include "rtengine/rtapp.h"

namespace
{

void addCss(const Glib::ustring &path, int priority)
{
    auto provider = Gtk::CssProvider::create();
    try {
        provider->load_from_path(path);
        Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), provider, priority);
    } catch (...) {
        std::fprintf(stderr, "panelshot: cannot load %s\n", path.c_str());
    }
}

// The same stack RTWindow loads: palette defaults, the theme, steep's widget
// layer at +200 and the forced font.
void loadTheme()
{
    const Options &options = App::get().options();
    const int app = GTK_STYLE_PROVIDER_PRIORITY_APPLICATION;
    const Glib::ustring themes = Glib::build_filename(App::get().argv0(), "themes");
    Glib::ustring theme = Glib::build_filename(themes, options.theme + ".css");
    if (!Glib::file_test(theme, Glib::FILE_TEST_EXISTS)) {
        theme = Glib::build_filename(themes, "Walnut.css");
    }
    addCss(Glib::build_filename(themes, "common", "palette-defaults.css"), app);
    addCss(theme, app);
    addCss(Glib::build_filename(themes, "common", "widgets.css"), app + 200);

    Glib::ustring css;
    if (options.fontFamily != "default") {
        css = Glib::ustring::compose("* { font-family: %1; font-size: %2pt }", options.fontFamily, options.fontSize);
    } else {
        Glib::ustring name;
        Gtk::Settings::get_default()->get_property("gtk-font-name", name);
        const Pango::FontDescription font(name);
        css = Glib::ustring::compose("* { font-family: Jost, %1; font-size: %2pt }", font.get_family(),
                                     font.get_size() / Pango::SCALE + 1);
    }
    auto forced = Gtk::CssProvider::create();
    forced->load_from_data(css);
    Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), forced, app);
}

Glib::ustring hexColour(const Gdk::RGBA &c)
{
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", static_cast<unsigned>(c.get_red() * 255 + 0.5),
                  static_cast<unsigned>(c.get_green() * 255 + 0.5), static_cast<unsigned>(c.get_blue() * 255 + 0.5));
    return buf;
}

void settle()
{
    for (int i = 0; i < 60; ++i) {
        while (Gtk::Main::events_pending()) {
            Gtk::Main::iteration(false);
        }
        Glib::usleep(10000);
    }
}

void collect(Gtk::Widget &widget, std::vector<Gtk::Widget *> &all)
{
    all.push_back(&widget);
    if (auto *container = dynamic_cast<Gtk::Container *>(&widget)) {
        container->foreach([&all](Gtk::Widget &child) { collect(child, all); });
    }
}

// Scrolls up over a point of the graph, 0..1 from its top left.
void scrollGraph(Gtk::Widget &graph, double x, double y, int steps)
{
    GdkEvent *event = gdk_event_new(GDK_SCROLL);
    event->scroll.window = GDK_WINDOW(g_object_ref(graph.get_window()->gobj()));
    event->scroll.direction = GDK_SCROLL_UP;
    event->scroll.x = x * graph.get_allocated_width();
    event->scroll.y = y * graph.get_allocated_height();
    for (int i = 0; i < steps; ++i) {
        gtk_widget_event(graph.gobj(), event);
    }
    gdk_event_free(event);
}

void hover(Gtk::Widget &widget)
{
    GdkEvent *event = gdk_event_new(GDK_ENTER_NOTIFY);
    event->crossing.window = GDK_WINDOW(g_object_ref(widget.get_window()->gobj()));
    event->crossing.detail = GDK_NOTIFY_NONLINEAR;
    gtk_widget_event(widget.gobj(), event);
    gdk_event_free(event);
}

// The RGB curve: as it opens, zoomed at a point, and with the pointer over
// each compact button in turn.
void shootCurves(const std::string &base, int width)
{
    auto *window = new Gtk::OffscreenWindow();
    auto *frame = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
    frame->set_border_width(8);
    window->add(*frame);
    auto *panel = new RGBCurves();
    rtengine::procparams::ProcParams pp;
    pp.rgbCurves.enabled = true;
    pp.rgbCurves.rcurve = {DCT_Spline, 0, 0, 0.3, 0.2, 0.7, 0.85, 1, 1};
    pp.rgbCurves.bcurve = {DCT_Spline, 0, 0.1, 0.5, 0.45, 1, 0.9};
    panel->setDefaults(&pp);
    panel->read(&pp);
    panel->setExpanded(true);
    auto *expander = panel->getExpander();
    expander->set_size_request(RTScalable::scalePixelSize(width), -1);
    frame->pack_start(*expander, Gtk::PACK_SHRINK);
    window->show_all();
    panel->setExpanded(false);
    panel->setExpanded(true);
    panel->show_all();

    const auto shoot = [&](const std::string &name) {
        settle();
        if (auto pixbuf = window->get_pixbuf()) {
            pixbuf->save(base + "-curve-" + name + ".png", "png");
            std::printf("panelshot: wrote curve-%s\n", name.c_str());
        }
    };
    shoot("open");

    std::vector<Gtk::Widget *> widgets;
    collect(*expander, widgets);
    int button = 0;
    for (auto *widget : widgets) {
        if (widget->get_mapped() && widget->get_window() && dynamic_cast<Gtk::ToggleButton *>(widget)) {
            hover(*widget);
            shoot("hover" + std::to_string(++button));
        }
    }
    for (auto *widget : widgets) {
        auto *graph = dynamic_cast<MyDiagonalCurve *>(widget);
        if (graph && graph->get_mapped()) {
            scrollGraph(*graph, 0.3, 0.7, 4);
            shoot("zoomed");
        }
    }
}

} // namespace

bool runSteepPanelShot()
{
    const char *out = std::getenv("STEEP_PANEL_SHOT");
    if (!out || !*out) {
        return false;
    }

    Gtk::IconTheme::get_default()->append_search_path(Glib::build_filename(App::get().argv0(), "icons"));
    Gtk::Settings::get_default()->property_gtk_icon_theme_name() = "rawtherapee";
    loadTheme();

    // One offscreen window per state, each saved as <out>-<n>.png.
    Gtk::OffscreenWindow scaleProbe;
    RTScalable::init(&scaleProbe);

    struct State {
        const char *lens;
        int focusMode;
        bool open;
    };
    const State states[] = {
        {"", 0, false},
        {"zeiss-planar-50-1.4", 0, true},
        {"", 1, true},
    };
    const std::string base(out);
    int n = 0;

    for (const State &state : states) {
        auto *window = new Gtk::OffscreenWindow();   // leaked on purpose: the process ends here
        auto *frame = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        frame->set_border_width(8);
        window->add(*frame);

        auto *panel = new LensBlur();
        rtengine::procparams::ProcParams pp;
        pp.lensBlur.enabled = true;
        pp.lensBlur.amount = 50;
        pp.lensBlur.model = 2;
        pp.lensBlur.lens = state.lens;
        pp.lensBlur.aperture = state.lens[0] ? 1.4 : 2.0;
        pp.lensBlur.focusMode = state.focusMode;
        panel->setDefaults(&pp);
        panel->read(&pp);
        panel->setExpanded(true);
        if (state.open) {
            panel->toggleBokeh();
            panel->toggleFocus();
        }
        auto *expander = panel->getExpander();
        const char *width = std::getenv("STEEP_PANEL_SHOT_WIDTH");
        expander->set_size_request(RTScalable::scalePixelSize(width ? std::atoi(width) : 340), -1);
        frame->pack_start(*expander, Gtk::PACK_SHRINK);
        window->show_all();
        settle();
        if (auto pixbuf = window->get_pixbuf()) {
            const std::string file = base + "-" + std::to_string(++n) + ".png";
            pixbuf->save(file, "png");
            std::printf("panelshot: wrote %s (%dx%d)\n", file.c_str(), pixbuf->get_width(), pixbuf->get_height());
        }
    }

    {
        const char *width = std::getenv("STEEP_PANEL_SHOT_WIDTH");
        shootCurves(base, width ? std::atoi(width) : 340);
    }

    // A panel that has been in use for years, drawn the same way, to tell
    // the rig's own quirks from the Lens Blur panel's.
    {
        auto *window = new Gtk::OffscreenWindow();
        auto *frame = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        frame->set_border_width(8);
        window->add(*frame);
        auto *panel = new PCVignette();
        rtengine::procparams::ProcParams pp;
        pp.pcvignette.enabled = true;
        panel->setDefaults(&pp);
        panel->read(&pp);
        panel->setExpanded(true);
        auto *expander = panel->getExpander();
        const char *width = std::getenv("STEEP_PANEL_SHOT_WIDTH");
        expander->set_size_request(RTScalable::scalePixelSize(width ? std::atoi(width) : 340), -1);
        frame->pack_start(*expander, Gtk::PACK_SHRINK);
        window->show_all();
        settle();
        if (auto pixbuf = window->get_pixbuf()) {
            pixbuf->save(base + "-reference.png", "png");
        }
    }

    // The lens list as the dropdown shows it: the same rows and the same
    // heading rule (greyed, bold, not choosable), drawn in a real Gtk::Menu
    // lifted out of its popup window.
    const char *menuOut = std::getenv("STEEP_PANEL_SHOT_MENU");
    if (menuOut && *menuOut) {
        auto *probe = new LensBlur();
        auto model = probe->lens->get_model();
        auto *menu = Gtk::manage(new Gtk::Menu());
        for (const auto &r : model->children()) {
            Glib::ustring text, id;
            r.get_value(0, text);
            r.get_value(1, id);
            auto *item = Gtk::manage(new Gtk::MenuItem());
            auto *label = Gtk::manage(new Gtk::Label());
            label->set_halign(Gtk::ALIGN_START);
            if (id.compare(0, 6, "group:") == 0) {
                label->set_markup("<b><span size=\"smaller\" foreground=\"" + hexColour(lensHeadingColour(*label))
                                  + "\">" + Glib::Markup::escape_text(text) + "</span></b>");
                label->set_margin_start(2);
                label->set_margin_top(3);
                item->set_sensitive(false);
            } else {
                label->set_text(text);
                label->set_margin_start(10);
            }
            item->add(*label);
            menu->append(*item);
        }
        Gtk::OffscreenWindow menuWindow;
        if (auto *popup = dynamic_cast<Gtk::Container *>(menu->get_parent())) {
            popup->remove(*menu);
        }
        for (auto *child : menu->get_children()) {
            child->show_all();
        }
        menu->show();
        int minH = 0, natH = 0;
        menu->get_preferred_height(minH, natH);
        std::printf("panelshot: %d list rows, menu height %d/%d\n", static_cast<int>(menu->get_children().size()), minH, natH);
        menu->set_size_request(RTScalable::scalePixelSize(300), natH);   // a menu asks only for one row; its popup sizes it
        auto *frame = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
        frame->set_border_width(12);
        frame->pack_start(*menu, Gtk::PACK_SHRINK);
        menuWindow.add(*frame);
        menuWindow.show_all();
        settle();
        if (auto pixbuf = menuWindow.get_pixbuf()) {
            pixbuf->save(menuOut, "png");
            std::printf("panelshot: wrote %s (%dx%d)\n", menuOut, pixbuf->get_width(), pixbuf->get_height());
        }
    }

    std::fflush(stdout);
    return true;
}
