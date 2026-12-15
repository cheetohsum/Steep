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
#include <iomanip>
#include <utility>

#include "aidenoise.h"

#include "guiutils.h"
#include "motion.h"
#include "rtscalable.h"

#include "rtengine/aidenoise.h"
#include "rtengine/procparams.h"
#include "rtengine/rtengine.h"

using namespace rtengine;
using namespace rtengine::procparams;

namespace
{

// Keep GtkProgressBar's accessible value and draw its fraction as a compact ring.
class DenoiseProgressRing final : public Gtk::ProgressBar
{
public:
    DenoiseProgressRing()
    {
        set_show_text(false);
        set_size_request(size_, size_);
        set_halign(Gtk::ALIGN_END);
        set_valign(Gtk::ALIGN_CENTER);
        get_accessible()->set_name(M("TP_AIDENOISE_STATUS_PROCESSING"));
    }

private:
    const int size_ = RTScalable::scalePixelSize(18);

    void get_preferred_width_vfunc(int& minimum, int& natural) const override
    {
        minimum = natural = size_;
    }

    void get_preferred_width_for_height_vfunc(int, int& minimum, int& natural) const override
    {
        get_preferred_width_vfunc(minimum, natural);
    }

    bool on_draw(const Cairo::RefPtr<Cairo::Context>& cr) override
    {
        const double x = get_allocated_width() / 2.0;
        const double y = get_allocated_height() / 2.0;
        const double radius = 0.8 * std::min(x, y);
        if (radius <= 0.0) {
            return true;
        }

        const auto style = get_style_context();
        const auto fg = style->get_color(get_state_flags());
        cr->save();
        cr->set_line_width(radius * 0.30);
        cr->set_source_rgba(fg.get_red(), fg.get_green(), fg.get_blue(), 0.25);
        cr->arc(x, y, radius, 0.0, 2.0 * G_PI);
        cr->stroke();
        const double fraction = get_fraction();
        if (fraction > 0.0) {
            Gdk::RGBA accent;
            if (!style->lookup_color("steep_accent", accent)) {
                accent = fg;
            }
            cr->set_source_rgba(accent.get_red(), accent.get_green(), accent.get_blue(), accent.get_alpha());
            cr->set_line_cap(Cairo::LINE_CAP_ROUND);
            cr->arc(x, y, radius, -G_PI_2, -G_PI_2 + 2.0 * G_PI * fraction);
            cr->stroke();
        }
        cr->restore();
        return true;
    }
};

}

const Glib::ustring AIDenoise::TOOL_NAME = "aidenoise";

AIDenoise::AIDenoise () : FoldableToolPanel(this, TOOL_NAME, M("TP_AIDENOISE_LABEL"), true, true),
    contentExpanded_(false),
    ipc_(nullptr)
{

    isoConditioning = Gtk::manage (new Adjuster (M("TP_AIDENOISE_ISO_CONDITIONING"), 0, 100, 1, 50));
    blend = Gtk::manage (new Adjuster (M("TP_AIDENOISE_BLEND"), 0, 100, 1, 100));

    useGpu = Gtk::manage (new Gtk::CheckButton (M("TP_AIDENOISE_USE_GPU")));

    cancelBtn = Gtk::manage (new Gtk::Button (M("TP_AIDENOISE_CANCEL")));
    cancelBtn->set_sensitive(false);

    statusLabel = Gtk::manage (new Gtk::Label (M("TP_AIDENOISE_STATUS_READY")));
    statusLabel->set_xalign(1.0f);
    statusLabel->set_ellipsize(Pango::ELLIPSIZE_END);
    progress_ = Gtk::manage(new DenoiseProgressRing());
    statusStack_ = Gtk::manage(new Gtk::Stack());
    statusStack_->set_homogeneous(false);
    statusStack_->set_transition_type(Gtk::STACK_TRANSITION_TYPE_NONE);
    statusStack_->add(*statusLabel, "status");
    statusStack_->add(*progress_, "running");

    // Checkbox (no label) triggers AI Denoise when ticked, sets blend=0 when unticked
    activateCheck_ = Gtk::manage(new Gtk::CheckButton());
    activateCheck_->signal_toggled().connect([this]() {
        if (blockActivate_) return;
        if (activateCheck_->get_active()) {
            // Restore blend and run denoise
            blend->setValue(savedBlend_);
            onDenoiseClicked();
        } else {
            // Save current blend and zero it out
            savedBlend_ = blend->getValue();
            blend->setValue(0);
            if (listener && getEnabled()) {
                listener->panelChanged(EvAIDNBlend,
                    Glib::ustring::format(std::setw(2), std::fixed,
                        std::setprecision(1), 0.0));
            }
        }
    });
    activateCheck_->set_tooltip_text(M("TP_AIDENOISE_ACTIVATE_TOOLTIP"));

    // The shared section header toggles the settings panel
    sectionHeader_ = Gtk::manage(new SectionHeader(M("TP_AIDENOISE_SECTION")));
    sectionHeader_->set_tooltip_text(M("TP_AIDENOISE_SECTION_TOOLTIP"));
    sectionHeader_->setOnToggled([this](bool) { toggleContent(); });

    // Header row: checkbox + header + status
    auto* headerRow = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    headerRow->pack_start(*activateCheck_, Gtk::PACK_SHRINK);
    headerRow->pack_start(*sectionHeader_, Gtk::PACK_SHRINK);
    headerRow->pack_end(*statusStack_, Gtk::PACK_EXPAND_WIDGET);
    getSummaryBox()->pack_start(*headerRow, Gtk::PACK_SHRINK);

    // Collapsible content box
    toolContent_ = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 0));

    toolContent_->pack_start(*isoConditioning, Gtk::PACK_SHRINK);
    toolContent_->pack_start(*blend, Gtk::PACK_SHRINK);
    toolContent_->pack_start(*useGpu, Gtk::PACK_SHRINK);
    toolContent_->pack_start(*cancelBtn, Gtk::PACK_SHRINK);
    toolContent_->show_all();

    // Animated revealer for smooth expand/collapse
    revealer_ = Gtk::manage(new Gtk::Revealer());
    revealer_->set_transition_type(Gtk::REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    steep::motion::configureRevealer(*revealer_);
    revealer_->set_reveal_child(false);
    revealer_->add(*toolContent_);
    revealer_->show();
    getSummaryBox()->pack_start(*revealer_, Gtk::PACK_SHRINK);
    getSummaryBox()->show_all();

    isoConditioning->setAdjusterListener (this);
    blend->setAdjusterListener (this);

    cancelBtn->signal_clicked().connect(sigc::mem_fun(*this, &AIDenoise::onCancelClicked));

    // Register callback so the status label updates when detection finishes
    auto& aidm = rtengine::AIDenoiseManager::getInstance();
    aidm.setDetectDoneCallback([this](bool success) {
        Glib::signal_idle().connect_once([this, success]() {
            const bool fromClick = detectFromClick_;
            detectFromClick_ = false;
            // A synchronous check already continued in onDenoiseClicked.
            // Its queued callback must not replace the active ring or a failure.
            if (fromClick || activeRequest_) {
                return;
            }
            if (success) {
                updateStatus(M("TP_AIDENOISE_STATUS_READY"));
                // A click that ran the check carries on by itself.
                if (activateCheck_->get_active() && !imagePath_.empty()) {
                    onDenoiseClicked();
                }
            } else {
                updateStatus(M("TP_AIDENOISE_STATUS_NOT_AVAILABLE"));
            }
        });
    });

    // Show initial status based on current detection state
    if (aidm.isAvailable()) {
        statusLabel->set_text(M("TP_AIDENOISE_STATUS_READY"));
    } else if (aidm.isDetecting()) {
        statusLabel->set_text(M("TP_AIDENOISE_STATUS_LOADING"));
    } else {
        statusLabel->set_text(M("TP_AIDENOISE_STATUS_READY"));
    }

    show_all();
}

void AIDenoise::toggleContent()
{
    contentExpanded_ = !contentExpanded_;
    sectionHeader_->setExpanded(contentExpanded_);
    revealer_->set_reveal_child(contentExpanded_);
}

void AIDenoise::read (const ProcParams* pp, const ParamsEdited* pedited)
{

    disableListener ();

    if (pedited) {
        isoConditioning->setEditedState (pedited->aiDenoise.isoConditioning ? Edited : UnEdited);
        blend->setEditedState           (pedited->aiDenoise.blend ? Edited : UnEdited);
        useGpu->set_inconsistent        (!pedited->aiDenoise.useGpu);
        set_inconsistent                (multiImage && !pedited->aiDenoise.enabled);
    }

    setEnabled(pp->aiDenoise.enabled);

    isoConditioning->setValue (pp->aiDenoise.isoConditioning);
    blend->setValue (pp->aiDenoise.blend);
    useGpu->set_active (pp->aiDenoise.useGpu);

    // Sync checkbox: active only when enabled AND blend > 0
    blockActivate_ = true;
    activateCheck_->set_active(pp->aiDenoise.enabled && pp->aiDenoise.blend > 0);
    if (pp->aiDenoise.blend > 0) {
        savedBlend_ = pp->aiDenoise.blend;
    }
    blockActivate_ = false;

    enableListener ();
}

void AIDenoise::write (ProcParams* pp, ParamsEdited* pedited)
{

    pp->aiDenoise.enabled          = getEnabled();
    pp->aiDenoise.isoConditioning  = isoConditioning->getValue ();
    pp->aiDenoise.blend            = blend->getValue ();
    pp->aiDenoise.useGpu           = useGpu->get_active ();

    if (pedited) {
        pedited->aiDenoise.enabled          = !get_inconsistent();
        pedited->aiDenoise.isoConditioning  = isoConditioning->getEditedState ();
        pedited->aiDenoise.blend            = blend->getEditedState ();
        pedited->aiDenoise.useGpu           = !useGpu->get_inconsistent();
    }
}

void AIDenoise::setDefaults (const ProcParams* defParams, const ParamsEdited* pedited)
{

    isoConditioning->setDefault (defParams->aiDenoise.isoConditioning);
    blend->setDefault (defParams->aiDenoise.blend);

    if (pedited) {
        isoConditioning->setDefaultEditedState (pedited->aiDenoise.isoConditioning ? Edited : UnEdited);
        blend->setDefaultEditedState (pedited->aiDenoise.blend ? Edited : UnEdited);
    } else {
        isoConditioning->setDefaultEditedState (Irrelevant);
        blend->setDefaultEditedState (Irrelevant);
    }
}

void AIDenoise::adjusterChanged(Adjuster* a, double newval)
{
    autoEnable();
    if (listener && getEnabled()) {
        if (a == blend) {
            listener->panelChanged (EvAIDNBlend, Glib::ustring::format (std::setw(2), std::fixed, std::setprecision(1), a->getValue()));
        } else if (a == isoConditioning && !activeRequest_) {
            updateStatus(M("TP_AIDENOISE_STATUS_SETTINGS_CHANGED"));
        }
    }
}

void AIDenoise::enabledChanged ()
{
    if (listener) {
        if (get_inconsistent()) {
            listener->panelChanged (EvAIDNEnabled, M("GENERAL_UNCHANGED"));
        } else if (getEnabled()) {
            listener->panelChanged (EvAIDNEnabled, M("GENERAL_ENABLED"));
        } else {
            listener->panelChanged (EvAIDNEnabled, M("GENERAL_DISABLED"));
        }
    }
}

void AIDenoise::setBatchMode (bool batchMode)
{

    ToolPanel::setBatchMode (batchMode);
    isoConditioning->showEditedCB ();
    blend->showEditedCB ();
}

void AIDenoise::trimValues (rtengine::procparams::ProcParams* pp)
{

    isoConditioning->trimValue(pp->aiDenoise.isoConditioning);
    blend->trimValue(pp->aiDenoise.blend);
}

void AIDenoise::setImagePath (const Glib::ustring& path)
{
    imagePath_ = path;
}

void AIDenoise::setImProcCoordinator (rtengine::StagedImageProcessor* ipc)
{
    ipc_ = ipc;
}

void AIDenoise::onDenoiseClicked ()
{
    if (activeRequest_) {
        return;
    }

    // Auto-enable the tool when user clicks Denoise
    if (!getEnabled()) {
        setEnabled(true);
        enabledChanged();
    }

    auto& aidm = rtengine::AIDenoiseManager::getInstance();

    if (aidm.isDetecting()) {
        updateStatus(M("TP_AIDENOISE_STATUS_LOADING"));
        return;
    }

    if (!aidm.isAvailable()) {
        // detect() is now a quick file check that returns at once: go on with
        // this click instead of making the user press Denoise twice.
        detectFromClick_ = true;
        aidm.detect();
        if (!aidm.isAvailable()) {
            updateStatus(M("TP_AIDENOISE_STATUS_NOT_AVAILABLE"));
            return;
        }
    }

    if (imagePath_.empty()) {
        updateStatus(M("TP_AIDENOISE_STATUS_NOIMAGE"));
        return;
    }

    progress_->set_fraction(0.0);
    statusStack_->set_visible_child("running");
    cancelBtn->set_sensitive(true);

    if (!ipc_) {
        updateStatus(M("TP_AIDENOISE_STATUS_NOPROCESSOR"));
        cancelBtn->set_sensitive(false);
        return;
    }

    std::unique_ptr<rtengine::Imagefloat> inputImage =
        ipc_->createDemosaicedImage();
    if (!inputImage) {
        updateStatus(M("TP_AIDENOISE_STATUS_PREPAREFAILED"));
        cancelBtn->set_sensitive(false);
        return;
    }

    // Read current params from the UI
    rtengine::procparams::AIDenoiseParams params;
    params.enabled = getEnabled();
    params.isoConditioning = isoConditioning->getValue();
    params.blend = blend->getValue();
    params.useGpu = useGpu->get_active();

    // Get actual ISO from image metadata
    int actualIso = 0;
    if (ipc_) {
        const auto* md = ipc_->getInitialImage()->getMetaData();
        if (md) {
            actualIso = md->getISOSpeed();
        }
    }
    fprintf(stderr, "AI Denoise: actual ISO from EXIF = %d\n", actualIso);

    activeRequest_ = std::make_shared<const Glib::ustring>(imagePath_);
    const std::weak_ptr<const Glib::ustring> request = activeRequest_;
    aidm.startDenoising(
        imagePath_,
        params,
        std::move(inputImage),
        // The engine reports completed tile batches on a 0..100 scale.
        [this, request, lastStep = 0](double progress) mutable {
            if (request.expired() || !std::isfinite(progress)) {
                return;
            }
            // A large RAW can produce thousands of updates for an 18 px ring.
            const double fraction = std::max(0.0, std::min(1.0, progress / 100.0));
            const int step = static_cast<int>(fraction * 100.0);
            if (step <= lastStep) {
                return;
            }
            lastStep = step;
            Glib::signal_idle().connect_once([this, request, fraction]() {
                if (!request.expired()) {
                    progress_->set_fraction(fraction);
                    progress_->queue_draw();
                }
            });
        },
        [this, request](bool success, const Glib::ustring& message) {
            Glib::signal_idle().connect_once([this, request, success, message]() {
                // Cancellation, a retry or closing the panel retires the token.
                const auto imagePath = request.lock();
                if (!imagePath) {
                    return;
                }
                activeRequest_.reset();
                cancelBtn->set_sensitive(false);
                if (success) {
                    updateStatus(M("TP_AIDENOISE_STATUS_COMPLETE"));
                    if (imagePath_ == *imagePath && listener && getEnabled()) {
                        listener->panelChanged(EvAIDNBlend,
                            Glib::ustring::format(std::setw(2), std::fixed,
                                std::setprecision(1), blend->getValue()));
                    }
                } else {
                    // Extract a clean error message from stderr output
                    Glib::ustring cleanMsg = message;
                    // Look for known error patterns
                    if (message.find("Unsupported Bayer pattern") != Glib::ustring::npos) {
                        cleanMsg = "Unsupported sensor (X-Trans). Only Bayer sensors are supported.";
                    } else if (message.find("CUDA") != Glib::ustring::npos
                               || message.find("out of memory") != Glib::ustring::npos) {
                        cleanMsg = "GPU out of memory. Try disabling 'Use GPU'.";
                    } else if (message.find("model") != Glib::ustring::npos
                               && message.find("not found") != Glib::ustring::npos) {
                        cleanMsg = M("TP_AIDENOISE_STATUS_NOT_AVAILABLE");
                    } else {
                        // Extract last meaningful line from stderr
                        auto pos = message.rfind("Error during processing:");
                        if (pos != Glib::ustring::npos) {
                            cleanMsg = message.substr(pos);
                        } else {
                            // Truncate to something reasonable
                            if (cleanMsg.size() > 120) {
                                cleanMsg = cleanMsg.substr(cleanMsg.size() - 120);
                            }
                        }
                    }
                    updateStatus(cleanMsg);
                }
            });
        },
        actualIso
    );
}

void AIDenoise::onCancelClicked ()
{
    activeRequest_.reset();
    rtengine::AIDenoiseManager::getInstance().cancel();
    updateStatus(M("TP_AIDENOISE_STATUS_CANCELLED"));
    cancelBtn->set_sensitive(false);
}

void AIDenoise::updateStatus (const Glib::ustring& text)
{
    statusLabel->set_text(text);
    statusLabel->set_tooltip_text(text);
    statusStack_->set_visible_child("status");
}
