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
#include <algorithm>
#include <cmath>
#include <cstring>

#include <gdkmm/types.h>
#include "guiutils.h"

#include "mydiagonalcurve.h"

#include "multilangmgr.h"
#include "editcallbacks.h"

#include "rtengine/curves.h"

MyDiagonalCurve::MyDiagonalCurve () :
    MyCurve(),
    closest_point(0),
    clampedX(0.0),
    clampedY(0.0),
    deltaX(0.0),
    deltaY(0.0),
    distanceX(0.0),
    distanceY(0.0),
    ugpX(0.0),
    ugpY(0.0),
    activeParam(-1),
    bghistvalid(false),
    bghistTintR(1.0), bghistTintG(1.0), bghistTintB(1.0),
    bghistTinted(false),
    bghistRGBvalid(false),
    locallabRef(0.0)

{

    grab_point = -1;
    lit_point = -1;

    bghist = new unsigned int[256];
    bghistR = new unsigned int[256];
    bghistG = new unsigned int[256];
    bghistB = new unsigned int[256];

    editedPos.resize(2);
    editedPos.at(0) = editedPos.at(1) = 0.0;

    signal_event().connect( sigc::mem_fun(*this, &MyDiagonalCurve::handleEvents) );

    curve.type = DCT_Spline;

    curve.x.push_back(0.);
    curve.y.push_back(0.);
    curve.x.push_back(1.);
    curve.y.push_back(1.);
}

MyDiagonalCurve::~MyDiagonalCurve ()
{
    idle_register.destroy();

    delete [] bghist;
    delete [] bghistR;
    delete [] bghistG;
    delete [] bghistB;
}

std::vector<double> MyDiagonalCurve::get_vector (int veclen)
{

    std::vector<double> vector;
    vector.resize (veclen);

    if (curve.type != DCT_Parametric) {
        // count active points:
        double prev = - 1.0;
        int active = 0;
        int firstact = -1;

        for (int i = 0; i < (int)curve.x.size(); ++i)
            if (curve.x.at(i) > prev) {
                if (firstact < 0) {
                    firstact = i;
                }

                prev = curve.x.at(i);
                ++active;
            }

        // handle degenerate case:
        if (active < 2) {
            double ry;

            if (active > 0) {
                ry = curve.y.at(firstact);
            } else {
                ry = 0.0;
            }

            if (ry < 0.0) {
                ry = 0.0;
            }

            if (ry > 1.0) {
                ry = 1.0;
            }

            for (int x = 0; x < veclen; ++x) {
                vector.at(x) = ry;
            }

            return vector;
        }
    }

    // calculate remaining points
    std::vector<double> curveDescr = getPoints ();
    rtengine::DiagonalCurve rtcurve(curveDescr, veclen * 1.2);
    std::vector<double> t;
    t.resize (veclen);

    for (int i = 0; i < veclen; i++) {
        t[i] = (double) i / (veclen - 1.0);
    }

    rtcurve.getVal (t, vector);
    return vector;
}

void MyDiagonalCurve::updateLocallabBackground(double ref)
{
    locallabRef = ref;

     mcih->pending++;

     idle_register.add(
        [this]() -> bool
        {
            if (mcih->destroyed) {
                if (mcih->pending == 1) {
                    delete mcih;
                } else {
                    --mcih->pending;
                }

                 return false;
            }

            mcih->clearPixmap();

             --mcih->pending;

             return false;
        }
    );
}


void MyDiagonalCurve::get_LUT (LUTf &lut)
{

    int size = lut.getSize();

    if (curve.type != DCT_Parametric) {
        // count active points:
        double prev = - 1.0;
        int active = 0;
        int firstact = -1;

        for (int i = 0; i < (int)curve.x.size(); ++i)
            if (curve.x.at(i) > prev) {
                if (firstact < 0) {
                    firstact = i;
                }

                prev = curve.x.at(i);
                ++active;
            }

        // handle degenerate case:
        if (active < 2) {
            double ry;

            if (active > 0) {
                ry = curve.y.at(firstact);
            } else {
                ry = 0.0;
            }

            if (ry < 0.0) {
                ry = 0.0;
            }

            if (ry > 1.0) {
                ry = 1.0;
            }

            for (int x = 0; x < size; ++x) {
                lut[x] = ry;
            }

            return;
        }
    }

    // calculate remaining points
    std::vector<double> curveDescr = getPoints ();
    rtengine::DiagonalCurve rtcurve(curveDescr, lut.getUpperBound() * 1.2);

    double maxVal = double(lut.getUpperBound());

    for (int i = 0; i < size; i++) {
        double t = double(i) / maxVal;
        lut[i] = rtcurve.getVal (t);
    }

    return;
}

void MyDiagonalCurve::enableZoom()
{
    zoomEnabled_ = true;
    add_events(Gdk::SCROLL_MASK | Gdk::SMOOTH_SCROLL_MASK);
    set_tooltip_text(M("TP_RGBCURVES_ZOOM"));
}

void MyDiagonalCurve::calcGraphDimensions()
{
    MyCurve::calcDimensions();
    if (zoom_ > 1.0) {
        // Project the whole graph into the widget's clip. Drawing, picking,
        // snapping and drag deltas all use this same pixel coordinate system.
        graphW = graphH = std::round(graphW * zoom_);
        graphX -= viewLeft_ * graphW;
        graphY += viewBottom_ * graphH;
    }
}

void MyDiagonalCurve::zoomAtCursor(const GdkEventScroll& event)
{
    if (!zoomEnabled_ || grab_point >= 0) {
        return;
    }
    double steps = 0.0;
    switch (event.direction) {
        case GDK_SCROLL_UP: steps = 1.0; break;
        case GDK_SCROLL_DOWN: steps = -1.0; break;
        case GDK_SCROLL_SMOOTH: steps = -event.delta_y; break;
        default: return;
    }
    const double next = std::max(1.0, std::min(8.0, zoom_ * std::pow(1.25, steps)));
    if (next == zoom_) {
        return;
    }

    // Preserve the input/output pair beneath the pointer. At the edges,
    // constrain the visible window to the unit square.
    const double x = (event.x - graphX) / graphW;
    const double y = (graphY - event.y) / graphH;
    MyCurve::calcDimensions();
    const double width = std::round(graphW * next);
    const double maxOffset = 1.0 - graphW / width;
    viewLeft_ = std::max(0.0, std::min(maxOffset, x - (event.x - graphX) / width));
    viewBottom_ = std::max(0.0, std::min(maxOffset, y - (graphY - event.y) / width));
    zoom_ = next;
    calcGraphDimensions();
    lit_point = -1;
    addPreview_ = false;
    queue_draw();
}

void MyDiagonalCurve::setChannelPreview(const CurveOverlay& channel, const LUTu* histogram)
{
    preview_ = channel;
    previewHistogram_.clear();
    if (histogram && histogram->getSize() >= 256) {
        for (int i = 0; i < 256; ++i) {
            previewHistogram_.push_back((*histogram)[i]);
        }
    }
    queue_draw();
}

void MyDiagonalCurve::interpolate ()
{

    prevGraphW = graphW;
    prevGraphH = graphH;
    unsigned int nbPoints = (unsigned int)graphW;
    point(nbPoints);
    get_LUT (point);
    upoint.reset();
    lpoint.reset ();

    if (curve.type == DCT_Parametric && activeParam > 0) {
        double tmp = curve.x.at(activeParam - 1);

        if (activeParam >= 4) {
            upoint(nbPoints);
            lpoint(nbPoints);
            curve.x.at(activeParam - 1) = 100;
            get_LUT(upoint);
            curve.x.at(activeParam - 1) = -100;
            get_LUT (lpoint);
            curve.x.at(activeParam - 1) = tmp;
        }
    }

    curveIsDirty = false;
}

void MyDiagonalCurve::updateDrawingArea (const int handle, const ::Cairo::RefPtr< Cairo::Context> &cr)
{
    if (!get_realized()) {
        return;
    }

    if (curveIsDirty || point.getSize() != static_cast<unsigned int>(graphW)) {
        interpolate();
    }

    Gtk::StateFlags state = !is_sensitive() ? Gtk::STATE_FLAG_INSENSITIVE : Gtk::STATE_FLAG_NORMAL;

    Glib::RefPtr<Gtk::StyleContext> style = get_style_context();

    // Setup drawing
    cr->set_line_cap(Cairo::LINE_CAP_SQUARE);
    cr->set_operator (Cairo::OPERATOR_OVER);

    // Render background
    style->render_background(cr, graphX, graphY-graphH, graphW, graphH);

    Gdk::RGBA c;

    cr->set_line_width (1.0);

    // Draw Locallab reference value in the background
    if (locallabRef > 0.0) {
        cr->set_line_width(1.0);
        cr->move_to(double(graphX + 1), double(graphY - 1));
        c = style->get_color(state);
        cr->set_source_rgba(c.get_red(), c.get_green(), c.get_blue(), 0.2);
        cr->line_to(double(graphX + 1), double(graphY - 1) -  double(graphH - 2));
        cr->line_to(double(graphX) + 1.5 + locallabRef*double(graphW -2), double(graphY - 1) - double(graphH - 2));
        cr->line_to(double(graphX) + 1.5 + locallabRef*double(graphW -2), double(graphY - 1));
        cr->close_path();
        cr->fill();
        cr->stroke();
    }

    // draw the left colored bar
    if (leftBar) {
        // first the background
        leftBar->setColoredBarSize(1., graphY - graphH - 0.5, CBAR_WIDTH, graphH);
        leftBar->updateColoredBar(cr);

        // now the border
        c = themeColor(*this, "steep_wash", Gdk::RGBA("#ffffff"));
        cr->set_source_rgba (c.get_red(), c.get_green(), c.get_blue(), 0.2);
        cr->rectangle(0.5, graphY - graphH - 0.5 - 0.5, CBAR_WIDTH + 1, (double)graphH + 1. + 1.);
        cr->stroke();
    }

    // draw the bottom colored bar
    if (bottomBar) {
        // first the background
        bottomBar->setColoredBarSize(graphX - 0.5, graphY + RADIUS + CBAR_MARGIN + 1., graphW + 1., CBAR_WIDTH);
        bottomBar->updateColoredBar(cr);

        // now the border
        c = themeColor(*this, "steep_wash", Gdk::RGBA("#ffffff"));
        cr->set_source_rgba (c.get_red(), c.get_green(), c.get_blue(), 0.2);
        cr->rectangle(graphX - 0.5 - 0.5, graphY + CBAR_MARGIN + 0.5, graphW + 1. + 0.5, CBAR_WIDTH + 1.);
        cr->stroke();
    }

    // histogram in the background
    const bool preview = !preview_.points.empty();
    if (!preview && bghistRGBvalid) {
        // find shared max across all 3 channels
        unsigned int valMax = 0;
        for (int i = 0; i < 256; i++) {
            if (bghistR[i] > valMax) valMax = bghistR[i];
            if (bghistG[i] > valMax) valMax = bghistG[i];
            if (bghistB[i] > valMax) valMax = bghistB[i];
        }

        if (valMax > 0) {
            double stepSize = graphW / 255.0;
            cr->set_line_width(1.0);

            // Draw order: B, G, R (red on top)
            const unsigned int* channels[] = {bghistB, bghistG, bghistR};
            const double colors[][4] = {
                {0.25, 0.35, 0.85, 0.35},  // B
                {0.2,  0.75, 0.2,  0.30},  // G
                {0.85, 0.2,  0.2,  0.30},  // R
            };

            for (int ch = 0; ch < 3; ch++) {
                // Filled area
                cr->set_source_rgba(colors[ch][0], colors[ch][1], colors[ch][2], colors[ch][3] * 0.5);
                cr->move_to(graphX, graphY);
                for (int i = 0; i < 256; i++) {
                    double val = double(channels[ch][i]) * double(graphH - 2) / double(valMax);
                    cr->line_to(graphX + double(i) * stepSize, graphY - val);
                }
                cr->line_to(graphX + 255.0 * stepSize, graphY);
                cr->close_path();
                cr->fill();

                // Stroke outline for definition
                cr->set_source_rgba(colors[ch][0], colors[ch][1], colors[ch][2], colors[ch][3]);
                cr->set_line_width(1.0);
                cr->move_to(graphX, graphY);
                for (int i = 0; i < 256; i++) {
                    double val = double(channels[ch][i]) * double(graphH - 2) / double(valMax);
                    cr->line_to(graphX + double(i) * stepSize, graphY - val);
                }
                cr->stroke();
            }
        }
    } else if (preview ? !previewHistogram_.empty() : bghistvalid) {
        const auto* hist = preview ? previewHistogram_.data() : bghist;
        const double red = preview ? preview_.r : bghistTintR;
        const double green = preview ? preview_.g : bghistTintG;
        const double blue = preview ? preview_.b : bghistTintB;
        // find highest bin
        unsigned int valMax = 1;

        for (int i = 0; i < 256; i++)
            if (hist[i] > valMax) {
                valMax = hist[i];
            }

        // draw histogram - use tint color if set, otherwise default gray
        cr->set_line_width (1.0);
        double stepSize = graphW / 255.0;
        cr->move_to (graphX, graphY);
        if (preview || bghistTinted) {
            cr->set_source_rgba(red, green, blue, 0.25);
        } else {
            c = style->get_color(state);
            cr->set_source_rgba (c.get_red(), c.get_green(), c.get_blue(), 0.2);
        }

        for (int i = 0; i < 256; i++) {
            double val = double(hist[i]) * double(graphH - 2) / double(valMax);
            cr->line_to (graphX + double(i)*stepSize, graphY - val);
        }

        cr->line_to (graphX + 255.*stepSize, graphY);
        cr->close_path();
        cr->fill ();

        // Stroke outline for definition when tinted
        if (preview || bghistTinted) {
            cr->set_source_rgba(red, green, blue, 0.4);
            cr->set_line_width(1.0);
            cr->move_to(graphX, graphY);
            for (int i = 0; i < 256; i++) {
                double val = double(hist[i]) * double(graphH - 2) / double(valMax);
                cr->line_to(graphX + double(i) * stepSize, graphY - val);
            }
            cr->stroke();
        }
    }

    // draw the grid lines: quarters, with fainter eighths between them,
    // so the tonal zones read without the grid competing with the curve.
    cr->set_line_width (1.0);
    c = themeColor(*this, "steep_wash", Gdk::RGBA("#ffffff"));
    const Gdk::RGBA accent = themeColor(*this, "steep_accent", Gdk::RGBA("#2d7fd3"));
    cr->set_antialias (Cairo::ANTIALIAS_NONE);

    // Finer steps as the graph is zoomed, still with every other one faint.
    const int divisions = zoom_ >= 5.0 ? 32 : zoom_ >= 2.0 ? 16 : 8;
    for (int pass = 0; pass < 2; ++pass) {
        cr->set_source_rgba (c.get_red(), c.get_green(), c.get_blue(), pass == 0 ? 0.04 : 0.10);

        for (int i = 0; i <= divisions; i++) {
            if ((i % 2 == 0) != (pass == 1)) {
                continue;
            }

            // horizontal lines
            cr->move_to     (graphX - 0.5 - 0.5, graphY + 0.5 + 0.5 - (graphH + 1. + 1.) * (double)i / divisions);
            cr->rel_line_to (graphW + 1. + 1., 0.);
            // vertical lines
            cr->move_to     (graphX - 0.5 - 0.5 + (graphW + 1. + 1.) * (double)i / divisions, graphY + 0.5 + 0.5);
            cr->rel_line_to (0., -graphH - 1. - 1.);
        }

        cr->stroke ();
    }

    // draw f(x)=x line
    if (snapToElmt == -2) {
        cr->set_source_rgb (accent.get_red(), accent.get_green(), accent.get_blue());
    } else {
        cr->set_source_rgba (c.get_red(), c.get_green(), c.get_blue(), 0.18);
    }

    const std::valarray<double> ds = {3., 4.};
    cr->set_dash (ds, 0);
    cr->move_to (graphX - 0.5 - 0.5, graphY + 0.5 + 0.5);
    cr->rel_line_to (graphW + 1. + 1., -(graphH + 1. + 1.));
    cr->stroke ();
    cr->unset_dash ();

    cr->set_antialias (Cairo::ANTIALIAS_SUBPIXEL);
    cr->set_line_width (1.0);

    if (preview) {
        // The hover preview must never replace the editable points or LUT.
        rtengine::DiagonalCurve channel(preview_.points, CURVES_MIN_POLY_POINTS);
        cr->set_source_rgb(preview_.r, preview_.g, preview_.b);
        cr->set_line_width(1.6);
        cr->move_to(graphX, graphY - graphH * channel.getVal(0.0));
        for (int i = 1; i <= graphW; ++i) {
            cr->line_to(graphX + i, graphY - graphH * channel.getVal(i / graphW));
        }
        cr->stroke();
        if (preview_.points.front() != DCT_Parametric) {
            for (size_t i = 1; i + 1 < preview_.points.size(); i += 2) {
                cr->arc(graphX + graphW * preview_.points[i], graphY - graphH * preview_.points[i + 1],
                        RADIUS, 0, 2 * rtengine::RT_PI);
                cr->fill();
            }
        }
        return;
    }

    // draw upper and lower bounds
    if (curve.type == DCT_Parametric && activeParam > 0 && lpoint.getUpperBound() > 1 && upoint.getUpperBound() > 1) {
        steepui::setSource(cr, themeColor(*this, "steep_wash", Gdk::RGBA("#ffffff")), 0.1);
        cr->move_to (graphX, static_cast<double>(getVal(upoint, 0)) * -graphH + graphY);

        for (int i = 1; i < graphW - 2; ++i) {
            cr->line_to ((double)i + graphX, static_cast<double>(getVal(upoint, i)) * -graphH + graphY);
        }

        for (int i = graphW - 3; i >= 0; --i) {
            cr->line_to ((double)i + graphX, static_cast<double>(getVal(lpoint, i)) * -graphH + graphY);
        }

        cr->fill ();
    }

    // draw the pipette values
    if (pipetteR > -1.f || pipetteG > -1.f || pipetteB > -1.f) {
        int n = 0;

        if (pipetteR > -1.f) {
            ++n;
        }

        if (pipetteG > -1.f) {
            ++n;
        }

        if (pipetteB > -1.f) {
            ++n;
        }

        if (n > 1) {
            if (pipetteR > -1.f) {
                cr->set_source_rgba (1., 0., 0., 0.5); // WARNING: assuming that red values are stored in pipetteR, which might not be the case!
                cr->move_to (graphX + graphW * static_cast<double>(pipetteR), graphY + 1.);
                cr->rel_line_to (0, -graphH - 1.);
                cr->stroke ();
            }

            if (pipetteG > -1.f) {
                cr->set_source_rgba (0., 1., 0., 0.5); // WARNING: assuming that green values are stored in pipetteG, which might not be the case!
                cr->move_to (graphX + graphW * static_cast<double>(pipetteG), graphY + 1.);
                cr->rel_line_to (0, -graphH - 1.);
                cr->stroke ();
            }

            if (pipetteB > -1.f) {
                cr->set_source_rgba (0., 0., 1., 0.5); // WARNING: assuming that blue values are stored in pipetteB, which might not be the case!
                cr->move_to (graphX + graphW * static_cast<double>(pipetteB), graphY + 1.);
                cr->rel_line_to (0, -graphH - 1.);
                cr->stroke ();
            }
        }

        if (pipetteVal > -1.f) {
            cr->set_line_width (2.);
            c = style->get_color (state);
            cr->set_source_rgb (c.get_red(), c.get_green(), c.get_blue());
            cr->move_to (graphX + graphW * static_cast<double>(pipetteVal), graphY + 1.);
            cr->rel_line_to (0, -graphH - 1.);
            cr->stroke ();
            cr->set_line_width (1.);
        }
    }

    c = style->get_color (state);

    // draw the cage of the NURBS curve
    if (curve.type == DCT_NURBS) {
        unsigned int nbPoints;
        const std::valarray<double> ch_ds = {2.};
        cr->set_dash (ch_ds, 0);
        cr->set_line_width (0.75);
        cr->set_source_rgb (c.get_red(), c.get_green(), c.get_blue());
        std::vector<double> points = getPoints();
        nbPoints = ((int)points.size() - 1) / 2;

        for (unsigned int i = 1; i < nbPoints; i++) {
            int pos = i * 2 + 1;

            double x1 = graphX + graphW * points[pos - 2]; // project (curve.at(i), 0, 1, graphW);
            double y1 = graphY - graphH * points[pos - 1]; // project (curve.y.at(i)i], 0, 1, graphH);
            double x2 = graphX + graphW * points[pos    ]; // project (curve.at(i), 0, 1, graphW);
            double y2 = graphY - graphH * points[pos + 1]; // project (curve.y.at(i), 0, 1, graphH);

            // set the color of the line when the point is snapped to the cage
            if (curve.x.size() == nbPoints && snapToElmt >= 1000 && ((int(i) == (snapToElmt - 1000)) || (int(i) == (snapToElmt - 999)))) {
                cr->set_source_rgb (1.0, 0.0, 0.0);
            } else {
                cr->set_source_rgb (c.get_red(), c.get_green(), c.get_blue());
            }

            cr->move_to (x1, y1);
            cr->line_to (x2, y2);
            cr->stroke ();
        }

        cr->unset_dash ();
        cr->set_line_width (1.0);
    }

    // draw master curve
    cr->set_line_width (2.0);
    if (hasCustomColor_) {
        cr->set_source_rgb(customR_, customG_, customB_);
    } else {
        cr->set_source_rgb (c.get_red(), c.get_green(), c.get_blue());
    }
    cr->move_to (graphX, static_cast<double>(getVal(point, 0)) * -graphH + graphY);

    for (int i = 1; i < graphW; ++i) {
        cr->line_to ((double)i + graphX, (double)getVal(point, i) * -graphH + graphY);
    }

    cr->stroke ();
    cr->set_line_width (1.0);

    // draw R/G/B channel overlay curves - only when a channel has a non-identity curve
    {
        for (size_t idx = 0; idx < overlays_.size(); idx++) {
            const auto& ov = overlays_[idx];

            // Only draw if the channel has its own non-identity curve
            std::unique_ptr<rtengine::DiagonalCurve> chanCurve;
            if (ov.points.size() >= 5) {
                chanCurve.reset(new rtengine::DiagonalCurve(ov.points, CURVES_MIN_POLY_POINTS));
                if (chanCurve->isIdentity()) {
                    continue; // skip identity channels
                }
            } else {
                continue; // no curve data, skip
            }

            // Faint: the other channels are context, not the curve in hand.
            cr->set_source_rgba(ov.r, ov.g, ov.b, 0.35);
            cr->set_line_width(1.2);

            float val0 = getVal(point, 0);
            double y0 = chanCurve->getVal(static_cast<double>(val0));
            cr->move_to(graphX, y0 * -graphH + graphY);

            for (int i = 1; i < graphW; ++i) {
                float baseVal = getVal(point, i);
                double y = chanCurve->getVal(static_cast<double>(baseVal));
                cr->line_to(double(i) + graphX, y * -graphH + graphY);
            }
            cr->stroke();
        }
    }

    // draw bullets: rings in the curve's own colour, filled with the well;
    // the point in hand fills solid with a soft halo, plus dotted guides to
    // both axes so its input and output can be read off.
    if (curve.type != DCT_Parametric) {
        c = style->get_color (state);
        Gdk::RGBA ink = c;

        if (hasCustomColor_) {
            ink.set_rgba(customR_, customG_, customB_, 1.0);
        }

        const Gdk::RGBA well = themeColor(*this, "steep_surface_0", Gdk::RGBA("#1a1e24"));

        for (int i = 0; i < (int)curve.x.size(); ++i) {
            if (curve.x.at(i) == -1) {
                continue;
            }

            bool hot;

            if (snapToElmt >= 1000) {
                const int pt = snapToElmt - 1000;
                hot = i >= (pt - 1) && i <= (pt + 1);
            } else {
                hot = i == handle || i == snapToElmt || i == edited_point;
            }

            double x = graphX + graphW * curve.x.at(i); // project (curve.x.at(i), 0, 1, graphW);
            double y = graphY - graphH * curve.y.at(i); // project (curve.y.at(i), 0, 1, graphH);

            if (hot) {
                const std::valarray<double> guide = {1., 3.};
                cr->set_dash(guide, 0);
                cr->set_source_rgba(ink.get_red(), ink.get_green(), ink.get_blue(), 0.45);
                cr->move_to(x, graphY);
                cr->line_to(x, y);
                cr->line_to(graphX, y);
                cr->stroke();
                cr->unset_dash();

                cr->set_source_rgba(accent.get_red(), accent.get_green(), accent.get_blue(), 0.25);
                cr->arc(x, y, RADIUS + 4.0, 0, 2 * rtengine::RT_PI);
                cr->fill();
                cr->set_source_rgb(ink.get_red(), ink.get_green(), ink.get_blue());
                cr->arc(x, y, RADIUS + 1.5, 0, 2 * rtengine::RT_PI);
                cr->fill();
            } else {
                cr->set_source_rgb(well.get_red(), well.get_green(), well.get_blue());
                cr->arc(x, y, RADIUS + 0.5, 0, 2 * rtengine::RT_PI);
                cr->fill();
                cr->set_line_width(1.5);
                cr->set_source_rgb(ink.get_red(), ink.get_green(), ink.get_blue());
                cr->arc(x, y, RADIUS + 0.5, 0, 2 * rtengine::RT_PI);
                cr->stroke();
                cr->set_line_width(1.);
            }

            if (i == edited_point) {
                cr->set_line_width(2.);
                cr->set_source_rgb(accent.get_red(), accent.get_green(), accent.get_blue());
                cr->arc (x, y, RADIUS + 3., 0, 2 * rtengine::RT_PI);
                cr->stroke();
                cr->set_line_width(1.);
            }

        }

        // Where a click would land. The cursor showed "+" both when about to
        // take hold of an existing node and when about to make a new one,
        // which are different things to be about to do. Near a node the
        // cursor is now a move and the node is lit; away from one, this lights
        // the stretch of curve under the pointer and marks the node it would
        // gain -- a hollow ring, so it reads as not there yet.
        if (addPreview_ && grab_point == -1 && edited_point == -1) {
            const int lastCol = static_cast<int>(graphW) - 1;
            const int col = rtengine::LIM(addPreviewCol_, 0, lastCol);
            const double px = graphX + col;
            const double py = static_cast<double>(getVal(point, col)) * -graphH + graphY;

            cr->save();
            cr->set_line_width(2.5);
            // Add-point preview in the theme's strong ink (white was lost on light themes).
            const Gdk::RGBA previewInk = themeColor(*this, "steep_text_hi", Gdk::RGBA("#ffffff"));
            steepui::setSource(cr, previewInk, 0.35);
            const int from = rtengine::LIM(col - 14, 0, lastCol);
            const int to = rtengine::LIM(col + 14, 0, lastCol);
            cr->move_to(graphX + from, static_cast<double>(getVal(point, from)) * -graphH + graphY);

            for (int i = from + 1; i <= to; ++i) {
                cr->line_to(graphX + i, static_cast<double>(getVal(point, i)) * -graphH + graphY);
            }

            cr->stroke();

            cr->set_line_width(1.5);
            steepui::setSource(cr, previewInk, 0.9);
            cr->arc(px, py, RADIUS + 1.5, 0, 2 * rtengine::RT_PI);
            cr->stroke();
            cr->restore();
        }
    }
}

bool MyDiagonalCurve::on_draw(const ::Cairo::RefPtr< Cairo::Context> &cr)
{
    // Draw drawing area
    // Note: As drawing area surface is updated inside on_draw function, hidpi is automatically supported
    calcGraphDimensions();
    if (graphW > 1 && graphH > 1) {
        updateDrawingArea(lit_point, cr);
    }

    return false;
}

bool MyDiagonalCurve::handleEvents (GdkEvent* event)
{

    CursorShape new_type = cursor_type;

    bool retval = false;
    int num = (int)curve.x.size();

    /* graphW and graphH are the size of the graph */
    calcGraphDimensions();

    if (graphW <= 1 || graphH <= 1) {
        return false;
    }

    double minDistanceX = double(MIN_DISTANCE) / graphW;
    double minDistanceY = double(MIN_DISTANCE) / graphH;

    switch (event->type) {
    case GDK_SCROLL:
        // Fully zoomed in or out the wheel still belongs to the curve: letting
        // it through would scroll the tool panel away under the pointer.
        zoomAtCursor(event->scroll);
        return zoomEnabled_;
    case GDK_BUTTON_PRESS:
        snapToElmt = -100;

        if (curve.type != DCT_Parametric) {
            if (edited_point == -1) {
                if (event->button.button == 1) {
                    std::vector<double>::iterator itx, ity;
                    buttonPressed = true;
                    add_modal_grab ();

                    // get the pointer position
                    getCursorPosition(Gdk::EventType(event->type), event->motion.is_hint != 0, int(event->button.x), int(event->button.y), Gdk::ModifierType(event->button.state));
                    findClosestPoint();

                    new_type = CSMove2D; // Shown when dragging a node.

                    if (distanceX > minDistanceX) {
                        if (mod_type & GDK_CONTROL_MASK) {
                            clampedY = point.getVal01(clampedX);
                        }

                        /* insert a new control point */
                        if (num > 0) {
                            if (clampedX > curve.x.at(closest_point)) {
                                ++closest_point;
                            }
                        }

                        itx = curve.x.begin();
                        ity = curve.y.begin();

                        for (int i = 0; i < closest_point; i++) {
                            ++itx;
                            ++ity;
                        }

                        curve.x.insert (itx, 0);
                        curve.y.insert (ity, 0);

                        // the graph is refreshed only if a new point is created
                        curve.x.at(closest_point) = clampedX;
                        curve.y.at(closest_point) = clampedY;

                        curveIsDirty = true;
                        queue_draw();
                        notifyListener ();
                    }

                    grab_point = closest_point;
                    lit_point = closest_point;
                    addPreview_ = false;
                    ugpX = curve.x.at(closest_point);
                    ugpY = curve.y.at(closest_point);
                } else if (event->button.button == 3) {
                    // Right-click resets the curve to identity
                    reset(std::vector<double>(), 0.5);
                    curveIsDirty = true;
                    queue_draw();
                    notifyListener();
                }
            } else { // if (edited_point > -1)
                if (event->button.button == 3) {
                    // Right-click resets the curve to identity
                    reset(std::vector<double>(), 0.5);
                    curveIsDirty = true;
                    queue_draw();
                    notifyListener();
                }
            }
            retval = true;
        }

        break;

    case GDK_BUTTON_RELEASE:
        snapToElmt = -100;

        if (curve.type != DCT_Parametric && edited_point == -1) {
            if (buttonPressed && event->button.button == 1) {
                std::vector<double>::iterator itx, ity;
                int src, dst;
                buttonPressed = false;
                /*  get the pointer position  */
                getCursorPosition(Gdk::EventType(event->type), event->motion.is_hint != 0, int(event->button.x), int(event->button.y), Gdk::ModifierType(event->button.state));
                findClosestPoint();

                remove_modal_grab ();
                int previous_lit_point = lit_point;
                /* delete inactive points: */
                itx = curve.x.begin();
                ity = curve.y.begin();

                for (src = dst = 0; src < num; ++src)
                    if (curve.x.at(src) >= 0.0) {
                        curve.x.at(dst) = curve.x.at(src);
                        curve.y.at(dst) = curve.y.at(src);
                        ++dst;
                        ++itx;
                        ++ity;
                    }

                if (dst < src) {
                    curve.x.erase (itx, curve.x.end());
                    curve.y.erase (ity, curve.y.end());

                    if (curve.x.empty()) {
                        curve.x.push_back (0);
                        curve.y.push_back (0);
                        curveIsDirty = true;
                        queue_draw();
                    }
                }

                if (distanceX <= minDistanceX) {
                    new_type = CSMove2D; // Shown on node release.
                    lit_point = closest_point;
                } else {
                    new_type = CSPlus;
                    lit_point = -1;
                }

                if (lit_point != previous_lit_point) {
                    queue_draw();
                }

                grab_point = -1;
                retval = true;
                notifyListener ();
            }
        }

        break;

    case GDK_LEAVE_NOTIFY:

        // Pointer can LEAVE even when dragging the point, so we don't modify the cursor in this case
        // The cursor will have to LEAVE another time after the drag...
        if (!buttonPressed) {
            if (grab_point == -1) {
                new_type = CSArrow;
                lit_point = -1;
                addPreview_ = false;
                pipetteR = pipetteG = pipetteB = -1.f;
                queue_draw();
            }
        }

        retval = true;
        break;

    case GDK_MOTION_NOTIFY:
        snapToElmt = -100;

        if (curve.type == DCT_Linear || curve.type == DCT_Spline || curve.type == DCT_NURBS || curve.type == DCT_CatumullRom) {

            snapToMinDistY = snapToMinDistX = 10.;
            snapToValY = snapToValX = 0.;
            snapToElmt = -100;

            // get the pointer position
            getCursorPosition(Gdk::EventType(event->type), event->motion.is_hint != 0, int(event->button.x), int(event->button.y), Gdk::ModifierType(event->button.state));

            if (grab_point == -1) {
                if (edited_point == -1) {
                    // there's no point currently being moved
                    int previous_lit_point = lit_point;
                    findClosestPoint();

                    const bool previousAddPreview = addPreview_;
                    const int previousAddCol = addPreviewCol_;

                    {
                    int extendedGraphW = graphW + RADIUS + 1;
                    int extendedGraphH = graphH + RADIUS + 1;

                    if (cursorX < -RADIUS || cursorX > extendedGraphW || cursorY < -RADIUS || cursorY > extendedGraphH) {
                        // the cursor has left the graph area
                        new_type = CSArrow;
                        lit_point = -1;
                        addPreview_ = false;
                    } else if (distanceX <= minDistanceX) {
                        // The cursor is close to an existing point: a press
                        // takes hold of that one rather than making another,
                        // and the cursor says so.
                        new_type = CSMove2D;
                        lit_point = closest_point;
                        addPreview_ = false;
                    } else {
                        // the cursor is inside the graph but away from existing points
                        new_type = CSPlus;
                        lit_point = -1;
                        addPreview_ = curve.type != DCT_Parametric;
                        addPreviewCol_ = cursorX;
                    }
                    }

                    if (addPreview_ != previousAddPreview
                            || (addPreview_ && addPreviewCol_ != previousAddCol)) {
                        queue_draw();
                    }

                    if (lit_point != previous_lit_point) {
                        queue_draw();

                        if (lit_point > -1) {
                            editedPos.at(0) = curve.x.at(lit_point);
                            editedPos.at(1) = curve.y.at(lit_point);
                        }

                        coordinateAdjuster->setPos(editedPos);
                    }

                    if (lit_point == -1 && new_type == CSPlus) {
                        editedPos.at(0) = clampedX;
                        editedPos.at(1) = clampedY;
                        coordinateAdjuster->setPos(editedPos);
                    }
                } else { // if (edited_point > -1)
                    // there's no point currently being moved
                    int previous_lit_point = lit_point;
                    findClosestPoint();

                    if (distanceX <= minDistanceX) {
                        // the cursor is close to an existing point
                        lit_point = closest_point;
                    } else {
                        // the cursor is outside the graph or inside the graph but away from existing points
                        lit_point = -1;
                    }

                    if (lit_point != previous_lit_point) {
                        queue_draw();
                    }
                }
            } else {
                // a point is being moved

                // bounds of the grabbed point
                double leftBound         = (grab_point == 0    ) ? 0. : curve.x.at(grab_point - 1);
                double rightBound        = (grab_point == num - 1) ? 1. : curve.x.at(grab_point + 1);
                double const bottomBound = 0.;
                double const topBound    = 1.;

                double leftDeletionBound   = leftBound   - minDistanceX;
                double rightDeletionBound  = rightBound  + minDistanceX;
                double bottomDeletionBound = bottomBound - minDistanceY;
                double topDeletionBound    = topBound    + minDistanceY;

                // we memorize the previous position of the point, for optimization purpose
                double prevPosX = curve.x.at(grab_point);
                double prevPosY = curve.y.at(grab_point);

                // we memorize the previous position of the point, for optimization purpose
                ugpX += deltaX;
                ugpY += deltaY;

                // the unclamped grabbed point is brought back in the range when snapTo is active
                if (snapTo) {
                    ugpY = CLAMP(ugpY, 0.0, 1.0);
                }

                // handling limitations along X axis
                if (ugpX >= rightDeletionBound && (grab_point > 0 && grab_point < (num - 1))) {
                    curve.x.at(grab_point) = -1.;
                } else if (ugpX <= leftDeletionBound && (grab_point > 0 && grab_point < (num - 1))) {
                    curve.x.at(grab_point) = -1.;
                } else
                    // nextPosX is in bounds
                {
                    curve.x.at(grab_point) = CLAMP(ugpX, leftBound, rightBound);
                }

                // Handling limitations along Y axis
                if (ugpY >= topDeletionBound && grab_point != 0 && grab_point != num - 1) {
                    curve.x.at(grab_point) = -1.;
                } else if (ugpY <= bottomDeletionBound && grab_point != 0 && grab_point != num - 1) {
                    curve.x.at(grab_point) = -1.;
                } else {
                    // snapping point to specific values
                    if (snapTo && curve.x.at(grab_point) != -1.) {
                        if (grab_point > 0 && unsigned(grab_point) < (curve.y.size() - 1)) {
                            double prevX = curve.x.at(grab_point - 1);
                            double prevY = curve.y.at(grab_point - 1);
                            double nextX = curve.x.at(grab_point + 1);
                            double nextY = curve.y.at(grab_point + 1);

                            double ratio = (curve.x.at(grab_point) - prevX) / (nextX - prevX);
                            double y = (nextY - prevY) * ratio + prevY;

                            if (snapCoordinateY(y, ugpY)) {
                                snapToElmt = 1000 + grab_point;
                            }
                        }

                        if (grab_point > 0) {
                            int prevP = grab_point - 1;

                            if (snapCoordinateY(curve.y.at(prevP), ugpY)) {
                                snapToElmt = prevP;
                            }
                        }

                        if (grab_point < int(curve.y.size() - 1)) {
                            int nextP = grab_point + 1;

                            if (snapCoordinateY(curve.y.at(nextP), ugpY)) {
                                snapToElmt = nextP;
                            }
                        }

                        if (snapCoordinateY(1.0,                    ugpY)) {
                            snapToElmt = -3;
                        }

                        if (snapCoordinateY(curve.x.at(grab_point), ugpY)) {
                            snapToElmt = -2;
                        }

                        if (snapCoordinateY(0.0,                    ugpY)) {
                            snapToElmt = -1;
                        }

                        curve.y.at(grab_point) = snapToValY;
                    } else {
                        // nextPosY is in the bounds
                        curve.y.at(grab_point) = CLAMP(ugpY, 0.0, 1.0);
                    }
                }

                if (curve.x.at(grab_point) != prevPosX || curve.y.at(grab_point) != prevPosY) {
                    // we recalculate the curve only if we have to
                    curveIsDirty = true;
                    queue_draw();
                    notifyListener ();

                    if (coordinateAdjuster->is_visible()) {
                        editedPos.at(0) = curve.x.at(grab_point);
                        editedPos.at(1) = curve.y.at(grab_point);
                        coordinateAdjuster->setPos(editedPos);
                    }
                }
            }
        }

        retval = true;
        break;

    default:
        break;
    }

    if (new_type != cursor_type) {
        cursor_type = new_type;
        CursorManager::setCursorOfMainWindow(get_window(), cursor_type);
    }

    return retval;
}

CursorShape MyDiagonalCurve::motionNotify(CursorShape type, double minDistanceX, double minDistanceY, int num)
{
    CursorShape new_type = type;

    return new_type;
}

void MyDiagonalCurve::pipetteMouseOver (CurveEditor *ce, EditDataProvider *provider, int modifierKey)
{
    if (!provider) {
        // occurs when leaving the preview area -> cleanup the curve editor
        pipetteR = pipetteG = pipetteB = -1.f;
        lit_point = -1;
        return;
    }

    pipetteR = provider->getPipetteVal1();
    pipetteG = provider->getPipetteVal2();
    pipetteB = provider->getPipetteVal3();
    pipetteVal = 0.f;

    if (listener) {
        pipetteVal = listener->blendPipetteValues(ce, pipetteR, pipetteG, pipetteB);
    } else {
        int n = 0;

        if (pipetteR != -1.f) {
            pipetteVal += pipetteR;
            ++n;
        }

        if (pipetteG != -1.f) {
            pipetteVal += pipetteG;
            ++n;
        }

        if (pipetteB != -1.f) {
            pipetteVal += pipetteB;
            ++n;
        }

        if (n > 1) {
            pipetteVal /= n;
        } else if (!n) {
            pipetteVal = -1.f;
        }
    }

    /* graphW and graphH are the size of the graph */
    calcGraphDimensions();

    if (graphW < 0. || graphH < 0.) {
        return;
    }

    double minDistanceX = MIN_DISTANCE / graphW;

    if (curve.type == DCT_Linear || curve.type == DCT_Spline || curve.type == DCT_NURBS || curve.type == DCT_CatumullRom) {
        // get the pointer position
        getCursorPositionFromCurve(pipetteVal);

        if (edited_point == -1) {
            if (grab_point == -1) {
                // there's no point currently being moved
                int previous_lit_point = lit_point;
                findClosestPoint();

                if (cursorX < 0 || cursorX > graphW || cursorY < 0 || cursorY > graphH) {
                    // the cursor has left the graph area
                    lit_point = -1;
                } else if (distanceX <= minDistanceX) {
                    lit_point = closest_point;
                } else {
                    lit_point = -1;
                }

                if (lit_point != previous_lit_point) {
                    queue_draw();
                }
            }
        } else {
            queue_draw();
        }

        if (edited_point == -1) {
            editedPos.at(0) = pipetteVal;
            editedPos.at(1) = point.getVal01(pipetteVal);
            coordinateAdjuster->setPos(editedPos);
        }
    }
}

// returns true if a point is being dragged
bool MyDiagonalCurve::pipetteButton1Pressed(EditDataProvider *provider, int modifierKey)
{
    if (edited_point > 1) {
        return false;
    }

    int num = (int)curve.x.size();

    /* graphW and graphH are the size of the graph */
    calcGraphDimensions();

    if (graphW < 0. || graphH < 0.) {
        return false;
    }

    double minDistanceX = double(MIN_DISTANCE) / graphW;

    snapToElmt = -100;

    if (curve.type != DCT_Parametric) {
        std::vector<double>::iterator itx, ity;
        buttonPressed = true;

        // get the pointer position
        getCursorPositionFromCurve(pipetteVal);
        findClosestPoint();

        if (distanceX > minDistanceX) {
            /* insert a new control point */
            if (num > 0) {
                if (clampedX > curve.x.at(closest_point)) {
                    ++closest_point;
                }
            }

            itx = curve.x.begin();
            ity = curve.y.begin();

            for (int i = 0; i < closest_point; i++) {
                ++itx;
                ++ity;
            }

            lit_point = closest_point;
            curve.x.insert (itx, 0);
            curve.y.insert (ity, 0);

            // the graph is refreshed only if a new point is created (snapped to a pixel)
            if (lit_point >= 0) {
                curve.x.at(lit_point) = clampedX;
                curve.y.at(lit_point) = clampedY;
            }

            if (lit_point > -1 && grab_point == -1 && coordinateAdjuster->is_visible()) {
                std::vector<double> position;
                position.resize(2);
                position.at(0) = clampedX;
                position.at(1) = clampedY;
                coordinateAdjuster->setPos(position);
            }

            curveIsDirty = true;
            queue_draw();
            notifyListener ();
        }

        grab_point = closest_point;
        lit_point = closest_point;
        ugpX = curve.x.at(closest_point);
        ugpY = curve.y.at(closest_point);

        return true;
    }

    return false;
}

void MyDiagonalCurve::pipetteButton1Released(EditDataProvider *provider)
{
    if (edited_point > 1) {
        return;
    }

    /* graphW and graphH are the size of the graph */
    calcGraphDimensions();

    if (graphW < 0. || graphH < 0.) {
        return;
    }

    double minDistanceX = double(MIN_DISTANCE) / graphW;

    snapToElmt = -100;

    if (curve.type != DCT_Parametric) {
        buttonPressed = false;
        /*  get the pointer position  */
        getCursorPosition(Gdk::EventType(Gdk::BUTTON_RELEASE), false, graphY, 0, Gdk::ModifierType(0));
        findClosestPoint();

        int previous_lit_point = lit_point;

        if (distanceX <= minDistanceX) {
            lit_point = closest_point;
        } else {
            lit_point = -1;
        }

        if (lit_point != previous_lit_point) {
            queue_draw();
        }

        grab_point = -1;
        //notifyListener ();
    }
}

void MyDiagonalCurve::pipetteDrag(EditDataProvider *provider, int modifierKey)
{
    if (edited_point > -1 || curve.type == DCT_Parametric || graphW < 0 || graphH < 0) {
        return;
    }

    snapToMinDistY = snapToMinDistX = 10.;
    snapToValY = snapToValX = 0.;
    snapToElmt = -100;

    /* graphW and graphH are the size of the graph */
    calcGraphDimensions();

    getCursorPosition(Gdk::MOTION_NOTIFY, false, cursorX + graphX, graphY - cursorY + provider->deltaPrevScreen.y, Gdk::ModifierType(modifierKey));

    // we memorize the previous position of the point, for optimization purpose
    double prevPosX = curve.x.at(grab_point);
    double prevPosY = curve.y.at(grab_point);

    // we memorize the previous position of the point, for optimization purpose
    ugpX += deltaX;
    ugpY += deltaY;

    // the unclamped grabbed point is brought back in the range
    ugpY = CLAMP(ugpY, 0.0, 1.0);

    // snapping point to specific values
    if (snapTo && curve.x.at(grab_point) != -1.) {
        if (grab_point > 0 && unsigned(grab_point) < (curve.y.size() - 1)) {
            double prevX = curve.x.at(grab_point - 1);
            double prevY = curve.y.at(grab_point - 1);
            double nextX = curve.x.at(grab_point + 1);
            double nextY = curve.y.at(grab_point + 1);

            double ratio = (curve.x.at(grab_point) - prevX) / (nextX - prevX);
            double y = (nextY - prevY) * ratio + prevY;

            if (snapCoordinateY(y, ugpY)) {
                snapToElmt = 1000 + grab_point;
            }
        }

        if (grab_point > 0) {
            int prevP = grab_point - 1;

            if (snapCoordinateY(curve.y.at(prevP), ugpY)) {
                snapToElmt = prevP;
            }
        }

        if (grab_point < int(curve.y.size() - 1)) {
            int nextP = grab_point + 1;

            if (snapCoordinateY(curve.y.at(nextP), ugpY)) {
                snapToElmt = nextP;
            }
        }

        if (snapCoordinateY(1.0,                    ugpY)) {
            snapToElmt = -3;
        }

        if (snapCoordinateY(curve.x.at(grab_point), ugpY)) {
            snapToElmt = -2;
        }

        if (snapCoordinateY(0.0,                    ugpY)) {
            snapToElmt = -1;
        }

        curve.y.at(grab_point) = snapToValY;
    } else {
        // nextPosY is in the bounds
        curve.y.at(grab_point) = ugpY;
    }

    if (curve.x.at(grab_point) != prevPosX || curve.y.at(grab_point) != prevPosY) {
        // we recalculate the curve only if we have to
        curveIsDirty = true;
        queue_draw();
        notifyListener ();

        if (lit_point > -1 && coordinateAdjuster->is_visible()) {
            std::vector<double> position;
            position.resize(2);
            position.at(0) = curve.x.at(grab_point);
            position.at(1) = curve.y.at(grab_point);
            coordinateAdjuster->setPos(position);
        }

    }
}

void MyDiagonalCurve::getCursorPositionFromCurve(float x)
{

    // the graph is refreshed only if a new point is created (snapped to a pixel)
    clampedX = x;
    clampedY = point.getVal01(x);

    cursorX = (int)(clampedX * graphW + graphX);
    cursorY = (int)(graphY - clampedY * graphH);
}

// x = cursor position found in the event
void MyDiagonalCurve::getCursorPositionFromCurve(int x)
{

    // the graph is refreshed only if a new point is created (snapped to a pixel)
    cursorX = x - graphX;
    clampedX = (double)cursorX / graphW;
    clampedY = point.getVal01(clampedX);
    cursorY = (int)(graphY - (1. - clampedY) * graphH);
}

void MyDiagonalCurve::getCursorPosition(Gdk::EventType evType, bool isHint, int evX, int evY, Gdk::ModifierType modifierKey)
{
    int tx, ty;
    int prevCursorX, prevCursorY;
    double incrementX = 1. / graphW;
    double incrementY = 1. / graphH;

    // getting the cursor position
    switch (evType) {
    case (Gdk::MOTION_NOTIFY) :
        if (isHint) {
            get_window()->get_pointer (tx, ty, mod_type);
        } else {
            tx = evX;
            ty = evY;
            mod_type = modifierKey;
        }

        break;

    case (Gdk::BUTTON_PRESS) :
    case (Gdk::BUTTON_RELEASE) :
        tx = evX;
        ty = evY;
        mod_type = modifierKey;
        break;

    default :
        // The cursor position is not available
        return;
        break;
    }

    if (grab_point != -1) {
        prevCursorX = cursorX;
        prevCursorY = cursorY;
    }

    cursorX = tx - graphX;
    cursorY = graphY - ty;

    snapTo = ST_None;

    // update deltaX/Y if the user drags a point
    if (grab_point != -1) {
        // set the dragging factor
        int control_key = mod_type & GDK_CONTROL_MASK;
        int shift_key = mod_type & GDK_SHIFT_MASK;

        // the increment get smaller if modifier key are used, and "snap to" may be enabled
        if (control_key) {
            incrementX *= 0.05;
            incrementY *= 0.05;
        }

        if (shift_key)   {
            snapTo = true;
        }

        deltaX = double(cursorX - prevCursorX) * incrementX;
        deltaY = double(cursorY - prevCursorY) * incrementY;
    }
    // otherwise set the position of the new point (modifier keys has no effect here)
    else {
        double tempCursorX = cursorX * incrementX;
        double tempCursorY = cursorY * incrementY;
        clampedX = CLAMP (tempCursorX, 0., 1.);  // X position of the pointer from the origin of the graph
        clampedY = CLAMP (tempCursorY, 0., 1.); // Y position of the pointer from the origin of the graph
    }

}

void MyDiagonalCurve::findClosestPoint()
{
    distanceX = 10.0;
    distanceY = 10.0;
    closest_point = -1;

    if (curve.type != DCT_Parametric) {
        for (int i = 0; i < (int)curve.x.size(); i++) {
            double dX = curve.x.at(i) - clampedX;
            double dY = curve.y.at(i) - clampedY;
            double currDistX = dX < 0. ? -dX : dX; //abs (dX);
            double currDistY = dY < 0. ? -dY : dY; //abs (dY);

            if (currDistX < distanceX) {
                distanceX = currDistX;
                distanceY = currDistY;
                closest_point = i;
            } else if (currDistX == distanceX && currDistY < distanceY) {
                // there is more than 1 point for that X coordinate, we select the closest point to the cursor
                distanceY = currDistY;
                closest_point = i;
            }
        }
    }
}

std::vector<double> MyDiagonalCurve::getPoints ()
{
    std::vector<double> result;

    if (curve.type == DCT_Parametric) {
        result.push_back ((double)(DCT_Parametric));

        for (int i = 0; i < (int)curve.x.size(); i++) {
            result.push_back (curve.x.at(i));
        }
    } else {
        // the first value gives the type of the curve
        if (curve.type == DCT_Linear) {
            result.push_back (double(DCT_Linear));
        } else if (curve.type == DCT_Spline) {
            result.push_back (double(DCT_Spline));
        } else if (curve.type == DCT_NURBS) {
            result.push_back (double(DCT_NURBS));
        } else if (curve.type == DCT_CatumullRom) {
            result.push_back (double(DCT_CatumullRom));
        }

        // then we push all the points coordinate
        for (int i = 0; i < (int)curve.x.size(); i++) {
            if (curve.x.at(i) >= 0) {
                result.push_back (curve.x.at(i));
                result.push_back (curve.y.at(i));
            }
        }
    }

    return result;
}

void MyDiagonalCurve::setPoints (const std::vector<double>& p)
{
    int ix = 0;
    stopNumericalAdjustment();
    DiagonalCurveType t = (DiagonalCurveType)p[ix++];
    curve.type = t;

    if (t == DCT_Parametric) {
        curve.x.clear ();
        curve.y.clear ();

        for (size_t i = 1; i < p.size(); i++) {
            curve.x.push_back (p[ix++]);
        }
    } else {
        curve.x.clear ();
        curve.y.clear ();

        for (size_t i = 0; i < p.size() / 2; i++) {
            curve.x.push_back (p[ix++]);
            curve.y.push_back (p[ix++]);
        }

        activeParam = -1;
    }

    curveIsDirty = true;
    queue_draw ();
}

void MyDiagonalCurve::setPos(double pos, int chanIdx)
{
    assert (edited_point > -1);

    if (chanIdx == 0) {
        curve.x.at(edited_point) = pos;
    } else if (chanIdx == 1) {
        curve.y.at(edited_point) = pos;
    }

    curveIsDirty = true;
    queue_draw();
    notifyListener ();
}

void MyDiagonalCurve::stopNumericalAdjustment()
{
    if (edited_point > -1) {
        edited_point = grab_point = lit_point = -1;
        coordinateAdjuster->stopNumericalAdjustment();
        queue_draw();
    }
}

void MyDiagonalCurve::setType (DiagonalCurveType t)
{

    curve.type = t;
    queue_draw();
}

void MyDiagonalCurve::setActiveParam (int ac)
{
    activeParam = ac;
    queue_draw ();
}

void MyDiagonalCurve::updateBackgroundHistogram (const LUTu & hist)
{
    // Single-channel histogram replaces any previous RGB histogram
    bghistRGBvalid = false;

    if (hist) {
        for (int i = 0; i < 256; i++) {
            bghist[i] = hist[i];
        }

        bghistvalid = true;
    } else {
        bghistvalid = false;
    }

    mcih->pending++;

    idle_register.add(
        [this]() -> bool
        {
            if (mcih->destroyed) {
                if (mcih->pending == 1) {
                    delete mcih;
                } else {
                    --mcih->pending;
                }

                return false;
            }

            mcih->clearPixmap();

            --mcih->pending;

            return false;
        }
    );
}

void MyDiagonalCurve::updateBackgroundHistogramRGB (const LUTu & histR, const LUTu & histG, const LUTu & histB)
{
    if (histR && histG && histB) {
        for (int i = 0; i < 256; i++) {
            bghistR[i] = histR[i];
            bghistG[i] = histG[i];
            bghistB[i] = histB[i];
        }
        bghistRGBvalid = true;
    } else {
        bghistRGBvalid = false;
    }

    mcih->pending++;

    idle_register.add(
        [this]() -> bool
        {
            if (mcih->destroyed) {
                if (mcih->pending == 1) {
                    delete mcih;
                } else {
                    --mcih->pending;
                }

                return false;
            }

            mcih->clearPixmap();

            --mcih->pending;

            return false;
        }
    );
}

void MyDiagonalCurve::reset(const std::vector<double> &resetCurve, double identityValue)
{
    stopNumericalAdjustment();

    if (!resetCurve.empty()) {
        setPoints(resetCurve);
        return;
    }

    switch (curve.type) {
    case DCT_Spline :
    case DCT_NURBS :
    case DCT_CatumullRom:
        curve.x.resize(2);
        curve.y.resize(2);
        curve.x.at(0) = 0.;
        curve.y.at(0) = 0.;
        curve.x.at(1) = 1.;
        curve.y.at(1) = 1.;
        grab_point = -1;
        lit_point = -1;
        curveIsDirty = true;
        break;

    case DCT_Parametric :
        curve.x.resize(7);
        curve.y.clear();
        // the SHCSelector values doesn't really matter for the identity curve display
        curve.x.at(0) = 0.25;
        curve.x.at(1) = 0.50;
        curve.x.at(2) = 0.75;
        curve.x.at(3) = 0.00;
        curve.x.at(4) = 0.00;
        curve.x.at(5) = 0.00;
        curve.x.at(6) = 0.00;
        grab_point = -1;  // not sure that it's necessary
        lit_point = -1;   // not sure that it's necessary
        curveIsDirty = true;
        break;

    default:
        break;
    }

    queue_draw();
}

void MyDiagonalCurve::setCurveLineColor(double r, double g, double b)
{
    hasCustomColor_ = true;
    customR_ = r;
    customG_ = g;
    customB_ = b;
}

void MyDiagonalCurve::clearCurveLineColor()
{
    hasCustomColor_ = false;
}

void MyDiagonalCurve::setOverlayCurves(const std::vector<CurveOverlay>& overlays)
{
    overlays_ = overlays;
}

void MyDiagonalCurve::clearOverlayCurves()
{
    overlays_.clear();
}

void MyDiagonalCurve::setBackgroundHistogramTint(double r, double g, double b)
{
    bghistTintR = r;
    bghistTintG = g;
    bghistTintB = b;
    bghistTinted = true;
}

void MyDiagonalCurve::clearBackgroundHistogramTint()
{
    bghistTinted = false;
}
