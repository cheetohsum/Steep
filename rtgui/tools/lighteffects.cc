/** -*- C++ -*-
 *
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
#include "lighteffects.h"
#include "motion.h"

#include "eventmapper.h"

#include "rtengine/procparams.h"

using namespace rtengine;
using namespace rtengine::procparams;

const Glib::ustring LightEffects::TOOL_NAME = "lighteffects";

LightEffects::LightEffects():
    FoldableToolPanel(this, TOOL_NAME, M("TP_LIGHTEFFECTS_LABEL"), false, true)
{
    auto m = ProcEventMapper::getInstance();
    EvEnabled        = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_ENABLED");
    EvThreshold      = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_THRESHOLD");
    EvGlow           = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_GLOW");
    EvGlowRadius     = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_GLOWRADIUS");
    EvHalation       = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_HALATION");
    EvHalationSize   = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_HALATIONSIZE");
    EvHalationWarmth = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_HALATIONWARMTH");
    EvFlare          = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_FLARE");
    EvFlareLength    = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_FLARELENGTH");
    EvFlareAngle     = m->newEvent(EFFECTS, "HISTORY_MSG_LIGHTEFFECTS_FLAREANGLE");

    glow           = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_GLOW"), 0., 100., 1., 0.));
    glowRadius     = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_GLOWRADIUS"), 0., 100., 1., 25.));
    halation       = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_HALATION"), 0., 100., 1., 0.));
    halationSize   = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_HALATIONSIZE"), 0., 100., 1., 30.));
    halationWarmth = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_HALATIONWARMTH"), 0., 100., 1., 70.));
    flare          = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_FLARE"), 0., 100., 1., 0.));
    flareLength    = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_FLARELENGTH"), 0., 100., 1., 40.));
    flareAngle     = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_FLAREANGLE"), -180., 180., 1., 0.));
    threshold      = Gtk::manage(new Adjuster(M("TP_LIGHTEFFECTS_THRESHOLD"), 0., 100., 1., 70.));

    for (Adjuster* a : {threshold, glow, glowRadius, halation, halationSize,
                        halationWarmth, flare, flareLength, flareAngle}) {
        a->setAdjusterListener(this);
    }

    // Halation warmth runs neutral -> the red-orange of light bouncing off
    // the film base, so show that on the slider itself.
    halationWarmth->setSliderGradient({
        GradientMilestone(0.0, 0.78, 0.78, 0.78),
        GradientMilestone(1.0, 1.00, 0.42, 0.20)
    });

    glow->set_tooltip_text(M("TP_LIGHTEFFECTS_GLOW_TOOLTIP"));
    halation->set_tooltip_text(M("TP_LIGHTEFFECTS_HALATION_TOOLTIP"));
    flare->set_tooltip_text(M("TP_LIGHTEFFECTS_FLARE_TOOLTIP"));
    threshold->set_tooltip_text(M("TP_LIGHTEFFECTS_THRESHOLD_TOOLTIP"));

    auto* glowRow = Gtk::manage(new FoldedSettings(*glow, {glowRadius}));
    auto* halationRow = Gtk::manage(new FoldedSettings(*halation, {halationSize, halationWarmth}));
    auto* flareRow = Gtk::manage(new FoldedSettings(*flare, {flareLength, flareAngle}));

    // The threshold belongs to all three, so it shows while any is open.
    auto* shared = Gtk::manage(new Gtk::Revealer());
    shared->set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    steep::motion::configureRevealer(*shared);
    shared->set_reveal_child(false);
    shared->add(*threshold);
    threshold->set_margin_start(FoldedSettings::INDENT);

    auto* summaryBox = getSummaryBox();
    for (FoldedSettings* row : {glowRow, halationRow, flareRow}) {
        row->setOnToggled([shared, glowRow, halationRow, flareRow](bool) {
            shared->set_reveal_child(glowRow->getExpanded() || halationRow->getExpanded() || flareRow->getExpanded());
        });
        summaryBox->pack_start(*row, Gtk::PACK_SHRINK);
    }
    summaryBox->pack_start(*shared, Gtk::PACK_SHRINK);
    summaryBox->show_all();
}

void LightEffects::read(const ProcParams* pp, const ParamsEdited* pedited)
{
    disableListener();

    if (pedited) {
        threshold->setEditedState(pedited->lightEffects.threshold ? Edited : UnEdited);
        glow->setEditedState(pedited->lightEffects.glow ? Edited : UnEdited);
        glowRadius->setEditedState(pedited->lightEffects.glowRadius ? Edited : UnEdited);
        halation->setEditedState(pedited->lightEffects.halation ? Edited : UnEdited);
        halationSize->setEditedState(pedited->lightEffects.halationSize ? Edited : UnEdited);
        halationWarmth->setEditedState(pedited->lightEffects.halationWarmth ? Edited : UnEdited);
        flare->setEditedState(pedited->lightEffects.flare ? Edited : UnEdited);
        flareLength->setEditedState(pedited->lightEffects.flareLength ? Edited : UnEdited);
        flareAngle->setEditedState(pedited->lightEffects.flareAngle ? Edited : UnEdited);
        set_inconsistent(multiImage && !pedited->lightEffects.enabled);
    }

    setEnabled(pp->lightEffects.enabled);
    threshold->setValue(pp->lightEffects.threshold);
    glow->setValue(pp->lightEffects.glow);
    glowRadius->setValue(pp->lightEffects.glowRadius);
    halation->setValue(pp->lightEffects.halation);
    halationSize->setValue(pp->lightEffects.halationSize);
    halationWarmth->setValue(pp->lightEffects.halationWarmth);
    flare->setValue(pp->lightEffects.flare);
    flareLength->setValue(pp->lightEffects.flareLength);
    flareAngle->setValue(pp->lightEffects.flareAngle);
    updateFilmLabHalation(pp->filmPresets);

    enableListener();
}

void LightEffects::updateFilmLabHalation(const FilmPresetsParams& film)
{
    // Keep in step with filmLabHalationActive() in rtengine/iplighteffects.cc.
    // Every stock carries some base halation, so only a fully trimmed slider
    // counts as off. A batch edit spans images that may disagree; leave it live.
    const bool active = !batchMode && film.enabled && film.strength > 0 && film.halation > -100;

    if (active == filmLabHalation) {
        return;
    }

    filmLabHalation = active;
    const Glib::ustring tip = M(active ? "TP_LIGHTEFFECTS_HALATION_FILMLAB_TOOLTIP" : "TP_LIGHTEFFECTS_HALATION_TOOLTIP");

    for (Adjuster* a : {halation, halationSize, halationWarmth}) {
        a->set_sensitive(!active);
    }

    halation->set_tooltip_text(tip);
    halationSize->set_tooltip_text(active ? tip : Glib::ustring());
    halationWarmth->set_tooltip_text(active ? tip : Glib::ustring());
}

void LightEffects::write(ProcParams* pp, ParamsEdited* pedited)
{
    pp->lightEffects.threshold = threshold->getValue();
    pp->lightEffects.glow = glow->getValue();
    pp->lightEffects.glowRadius = glowRadius->getValue();
    pp->lightEffects.halation = halation->getValue();
    pp->lightEffects.halationSize = halationSize->getValue();
    pp->lightEffects.halationWarmth = halationWarmth->getValue();
    pp->lightEffects.flare = flare->getValue();
    pp->lightEffects.flareLength = flareLength->getValue();
    pp->lightEffects.flareAngle = flareAngle->getValue();
    pp->lightEffects.enabled = getEnabled();

    if (pedited) {
        pedited->lightEffects.threshold = threshold->getEditedState();
        pedited->lightEffects.glow = glow->getEditedState();
        pedited->lightEffects.glowRadius = glowRadius->getEditedState();
        pedited->lightEffects.halation = halation->getEditedState();
        pedited->lightEffects.halationSize = halationSize->getEditedState();
        pedited->lightEffects.halationWarmth = halationWarmth->getEditedState();
        pedited->lightEffects.flare = flare->getEditedState();
        pedited->lightEffects.flareLength = flareLength->getEditedState();
        pedited->lightEffects.flareAngle = flareAngle->getEditedState();
        pedited->lightEffects.enabled = !get_inconsistent();
    }
}

void LightEffects::setDefaults(const ProcParams* defParams, const ParamsEdited* pedited)
{
    threshold->setDefault(defParams->lightEffects.threshold);
    glow->setDefault(defParams->lightEffects.glow);
    glowRadius->setDefault(defParams->lightEffects.glowRadius);
    halation->setDefault(defParams->lightEffects.halation);
    halationSize->setDefault(defParams->lightEffects.halationSize);
    halationWarmth->setDefault(defParams->lightEffects.halationWarmth);
    flare->setDefault(defParams->lightEffects.flare);
    flareLength->setDefault(defParams->lightEffects.flareLength);
    flareAngle->setDefault(defParams->lightEffects.flareAngle);

    if (pedited) {
        threshold->setDefaultEditedState(pedited->lightEffects.threshold ? Edited : UnEdited);
        glow->setDefaultEditedState(pedited->lightEffects.glow ? Edited : UnEdited);
        glowRadius->setDefaultEditedState(pedited->lightEffects.glowRadius ? Edited : UnEdited);
        halation->setDefaultEditedState(pedited->lightEffects.halation ? Edited : UnEdited);
        halationSize->setDefaultEditedState(pedited->lightEffects.halationSize ? Edited : UnEdited);
        halationWarmth->setDefaultEditedState(pedited->lightEffects.halationWarmth ? Edited : UnEdited);
        flare->setDefaultEditedState(pedited->lightEffects.flare ? Edited : UnEdited);
        flareLength->setDefaultEditedState(pedited->lightEffects.flareLength ? Edited : UnEdited);
        flareAngle->setDefaultEditedState(pedited->lightEffects.flareAngle ? Edited : UnEdited);
    } else {
        for (Adjuster* a : {threshold, glow, glowRadius, halation, halationSize,
                            halationWarmth, flare, flareLength, flareAngle}) {
            a->setDefaultEditedState(Irrelevant);
        }
    }
}

void LightEffects::adjusterChanged(Adjuster* a, double newval)
{
    autoEnable();

    if (!listener || !getEnabled()) {
        return;
    }

    if (a == threshold) {
        listener->panelChanged(EvThreshold, a->getTextValue());
    } else if (a == glow) {
        listener->panelChanged(EvGlow, a->getTextValue());
    } else if (a == glowRadius) {
        listener->panelChanged(EvGlowRadius, a->getTextValue());
    } else if (a == halation) {
        listener->panelChanged(EvHalation, a->getTextValue());
    } else if (a == halationSize) {
        listener->panelChanged(EvHalationSize, a->getTextValue());
    } else if (a == halationWarmth) {
        listener->panelChanged(EvHalationWarmth, a->getTextValue());
    } else if (a == flare) {
        listener->panelChanged(EvFlare, a->getTextValue());
    } else if (a == flareLength) {
        listener->panelChanged(EvFlareLength, a->getTextValue());
    } else if (a == flareAngle) {
        listener->panelChanged(EvFlareAngle, a->getTextValue());
    }
}

void LightEffects::enabledChanged()
{
    if (!listener) {
        return;
    }

    if (get_inconsistent()) {
        listener->panelChanged(EvEnabled, M("GENERAL_UNCHANGED"));
    } else if (getEnabled()) {
        listener->panelChanged(EvEnabled, M("GENERAL_ENABLED"));
    } else {
        listener->panelChanged(EvEnabled, M("GENERAL_DISABLED"));
    }
}

void LightEffects::setBatchMode(bool batchMode)
{
    ToolPanel::setBatchMode(batchMode);

    for (Adjuster* a : {threshold, glow, glowRadius, halation, halationSize,
                        halationWarmth, flare, flareLength, flareAngle}) {
        a->showEditedCB();
    }
}
