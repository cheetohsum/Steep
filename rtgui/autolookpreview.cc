// SPDX-License-Identifier: GPL-3.0-or-later
#include "autolookpreview.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>

#include <glibmm/fileutils.h>
#include <glibmm/main.h>

#include "autoedit.h"
#include "backgroundtasks.h"
#include "cachemanager.h"
#include "options.h"
#include "thumbnail.h"
#include "rtengine/exportfile.h"
#include "rtengine/iimage.h"

namespace steep {
namespace autolook {
namespace {

using Params = rtengine::procparams::ProcParams;
using Clock = std::chrono::steady_clock;

struct Tile {
    enum Status { Working, Ready, Existing, Failed };
    Status status = Working;
    std::string md5;
    Clock::time_point seen = Clock::now();
    std::shared_ptr<Params> params;
    Glib::RefPtr<Gdk::Pixbuf> image;
};

// Only the GTK thread touches the cache. Jobs own a thumbnail reference
// during processing, never for the lifetime of a folder or a cached tile.
struct Session {
    int mode = Off;
    bool painting = false;
    Glib::ustring hovering;
    std::map<std::string, std::shared_ptr<Tile>> tiles;
    sigc::signal<void> changed;
    sigc::signal<void, const Glib::ustring&> tileFinished;
};

Session& session()
{
    static Session s;
    return s;
}

bool profileExists(const Glib::ustring& path, const std::string& md5)
{
    const auto& ext = App::PARAM_FILE_EXTENSION;
    return Glib::file_test(path + ext, Glib::FILE_TEST_EXISTS)
        || Glib::file_test(CacheManager::getInstance()->getCacheFileName("profiles", path, ext, md5),
                           Glib::FILE_TEST_EXISTS);
}

std::shared_ptr<Tile> request(Thumbnail& photo, int height, bool opening)
{
    auto& s = session();
    const auto path = photo.getFileName();
    auto it = s.tiles.find(path.raw());
    if (it != s.tiles.end()) {
        if (it->second->md5 == photo.getMD5()) {
            it->second->seen = Clock::now();
            return it->second;
        }
        s.tiles.erase(it);
    }

    // At most one speculative render. On completion the next visible tile
    // can start, so scrolling never queues up a folder of off-screen jobs.
    if (!opening && s.painting) return {};
    if (s.tiles.size() >= 128) {
        const auto cutoff = Clock::now() - std::chrono::seconds(3);
        for (auto i = s.tiles.begin(); i != s.tiles.end();) {
            if (i->second->seen < cutoff && i->second->status != Tile::Working) {
                i = s.tiles.erase(i);
            } else {
                ++i;
            }
        }
    }

    auto tile = std::make_shared<Tile>();
    tile->md5 = photo.getMD5();
    s.tiles.emplace(path.raw(), tile);
    if (!opening) s.painting = true;
    const auto selected = static_cast<SteepAutoEditMode>(s.mode);
    const auto look = steepAutoLook();
    photo.increaseRef();
    std::shared_ptr<Thumbnail> held(&photo, [](Thumbnail* t) { t->decreaseRef(); });
    // A weak ticket invalidates late work on a mode change, reset or edit.
    std::weak_ptr<Tile> ticket = tile;
    const auto md5 = tile->md5;
    runBackground([held, path, md5, selected, look, height, opening, ticket]() {
        auto status = Tile::Failed;
        std::shared_ptr<Params> recipe;
        Glib::RefPtr<Gdk::Pixbuf> pixels;
        try {
            if (profileExists(path, md5)) {
                status = Tile::Existing;
            } else if (!ticket.expired()) {
                Thumbnail::BaseHold hold(held.get());
                recipe = std::make_shared<Params>();
                const auto source = held->getProcParamsCopy();
                const auto features = buildSteepAutoEditParamsFeatures(*held, selected, source, *recipe, look);
                if (features.valid && !ticket.expired()) {
                    status = Tile::Ready;
                    // Keep the tile usable if the editor switches away
                    // before the opening request can commit.
                    {
                        double scale = 1.0;
                        std::unique_ptr<rtengine::IImage8> image(
                            held->processFullThumbImage(*recipe, height, scale, false));
                        if (image && image->getData() && image->getWidth() > 0 && image->getHeight() > 0) {
                            const int w = image->getWidth(), h = image->getHeight();
                            pixels = Gdk::Pixbuf::create_from_data(image->getData(), Gdk::COLORSPACE_RGB,
                                false, 8, w, h, w*3)->copy();
                        }
                    }
                }
            }
        } catch (...) {
            status = Tile::Failed;
        }
        Glib::signal_idle().connect_once([ticket, opening, status, recipe, pixels, path]() {
            auto& s = session();
            if (!opening) s.painting = false;
            if (auto current = ticket.lock()) {
                current->status = status;
                if (status == Tile::Ready) {
                    current->params = recipe;
                    current->image = pixels;
                }
            }
            // Even an expired ticket frees the speculative slot. Let the
            // current viewport choose the next job after a scroll or reset.
            if (s.mode != Off) s.tileFinished.emit(path);
        });
    }, Lane::IO);
    return tile;
}

} // namespace

int mode() { return session().mode; }
sigc::signal<void>& changed() { return session().changed; }
sigc::signal<void, const Glib::ustring&>& tileFinished() { return session().tileFinished; }

void select(int mode)
{
    auto& s = session();
    if (mode < Off || mode > int(SteepAutoEditMode::GradedFilm)) return;
    s.mode = mode;
    s.hovering.clear();
    s.tiles.clear();
    s.changed.emit();
}

void settingsChanged()
{
    if (mode() != Off) select(mode());
}

void hover(const Glib::ustring& filename)
{
    auto& s = session();
    if (s.mode == Off || filename == s.hovering) return;
    s.hovering = filename;
    s.changed.emit();
}

void forget(Thumbnail* photo)
{
    if (photo) session().tiles.erase(photo->getFileName().raw());
}

Glib::RefPtr<Gdk::Pixbuf> preview(Thumbnail* photo, int height)
{
    if (!photo || mode() == Off) return {};
    if (photo->hasProcParams()) {
        forget(photo);
        return {};
    }
    if (session().hovering == photo->getFileName()) return {};
    // The editor asks for a cached placeholder only, never a blocking render.
    if (height <= 0) {
        const auto& tiles = session().tiles;
        const auto it = tiles.find(photo->getFileName().raw());
        if (it == tiles.end() || it->second->md5 != photo->getMD5()) return {};
        return it->second->image;
    }
    const auto tile = request(*photo, std::max(128, std::min(height, 384)), false);
    return tile ? tile->image : Glib::RefPtr<Gdk::Pixbuf>();
}

OpenResult applyOnOpen(Thumbnail& photo)
{
    if (mode() == Off || photo.hasProcParams()) return OpenResult::Ready;
    const auto tile = request(photo, 192, true);
    if (tile->status == Tile::Working) return OpenResult::Pending;
    const auto path = photo.getFileName();
    const auto sidecar = path + App::PARAM_FILE_EXTENSION;
    auto* cache = CacheManager::getInstance();
    // Include invalid/old PP3 files and files created since the preview.
    if (profileExists(path, tile->md5)) {
        if (Glib::file_test(sidecar, Glib::FILE_TEST_EXISTS)) {
            cache->noteCacheFileWritten(sidecar);
            photo.reloadProcParamsFromDisk();
        }
        forget(&photo);
        return OpenResult::Ready;
    }
    if (!tile->params || tile->status != Tile::Ready) {
        forget(&photo);
        return OpenResult::Failed;
    }

    auto& pp = *tile->params;
    pp.rank = photo.getRank();
    pp.colorlabel = photo.getColorLabel();
    pp.pickLabel = photo.getPick();
    pp.inTrash = photo.getTrashed();
    // Never replace or number a sidecar. Only this editor-open path can
    // publish a profile, even if multiple windows request the same image.
    const auto saved = writeExport(sidecar.raw(), ExportPolicy::Create, [&](const std::string& temp) {
        return pp.save(temp, "", true) == 0;
    });
    forget(&photo);
    if (saved.empty() && !Glib::file_test(sidecar, Glib::FILE_TEST_EXISTS)) return OpenResult::Failed;
    cache->noteCacheFileWritten(sidecar);
    photo.reloadProcParamsFromDisk();
    return photo.hasProcParams() ? OpenResult::Ready : OpenResult::Failed;
}

} // namespace autolook
} // namespace steep
