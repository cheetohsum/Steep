/*
 *  This file is part of RawTherapee.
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
 *  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "cachemanager.h"
#include "selectsindex.h"
#include "multilangmgr.h"
#include "thumbnail.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <mutex>
#include <sstream>
#include <iomanip>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <utility>
#include "rtengine/colortemp.h"
#include "rtengine/image8.h"
#include "rtengine/imagedata.h"
#include "rtengine/procparams.h"
#include "rtengine/rtthumbnail.h"
#include <glib/gstdio.h>
#include <glibmm/checksum.h>
#include <glibmm/fileutils.h>
#include <glibmm/keyfile.h>
#include <glibmm/timezone.h>

#include "rtengine/dynamicprofile.h"
#include "rtengine/metadata.h"
#include "rtengine/myfile.h"
#include "rtengine/profilestore.h"
#include "rtengine/settings.h"
#include "rtengine/utils.h"
#include "guiutils.h"
#include "batchqueue.h"
#include "extprog.h"
#include "md5helper.h"
#include "pathutils.h"
#include "rawloadactivity.h"
#include "paramsedited.h"
#include "ppversion.h"
#include "procparamchangers.h"
#include "version.h"

#ifdef _WIN32
#include "rtengine/leanwindows.h"
#include <shellapi.h>
#elif defined(__APPLE__)
#include <glibmm/spawn.h>
#else
#include <giomm/appinfo.h>
#include <giomm/file.h>
#endif

namespace {

using ThumbnailBenchClock = std::chrono::steady_clock;

bool thumbnailBenchEnabled()
{
    static const bool enabled = g_getenv("RT_THUMBNAIL_BENCH") != nullptr;
    return enabled;
}

long long thumbnailBenchMs(ThumbnailBenchClock::time_point start, ThumbnailBenchClock::time_point end)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
}

bool isRawOriginalExtension(const std::string& extension)
{
    static constexpr const char* rawExtensions[] = {
        "3fr", "arw", "arq", "cr2", "cr3", "crf", "crw", "dcr", "dng",
        "fff", "iiq", "kdc", "mef", "mos", "mrw", "nef", "nrw", "orf",
        "ori", "pef", "raf", "raw", "rw2", "rwl", "rwz", "sr2", "srf",
        "srw", "x3f"
    };

    for (const char* rawExtension : rawExtensions) {
        if (extension == rawExtension) {
            return true;
        }
    }

    return false;
}

// True when the two parameter sets would render a different picture. Only
// fields that cannot change the image (flags, versions, metadata, output
// resizing) are ignored; a hand-kept whitelist of "visual" tools went stale
// every time a tool was added (Film Lab, grain, Double Exposure, ...).
bool renderedLookDiffers(const rtengine::procparams::ProcParams& current, const rtengine::procparams::ProcParams& next)
{
    if (current == next) {
        return false;
    }

    rtengine::procparams::ProcParams probe = next;
    probe.rank = current.rank;
    probe.colorlabel = current.colorlabel;
    probe.inTrash = current.inTrash;
    probe.pickLabel = current.pickLabel;
    probe.appVersion = current.appVersion;
    probe.ppVersion = current.ppVersion;
    probe.metadata = current.metadata;
    probe.resize = current.resize;
    probe.prsharpening = current.prsharpening;
    return current != probe;
}

// Digest of a profile file restricted to what changes the picture: the
// [Version], [General] (rank/label/trash/pick), [MetaData], [Exif] and [IPTC]
// groups are skipped, so culling never invalidates a persisted render.
// Empty when the file cannot be read.
std::string lookDigest(const Glib::ustring& path)
{
    std::string contents;

    try {
        contents = Glib::file_get_contents(path);
    } catch (const Glib::Exception&) {
        return {};
    }

    static const std::array<const char*, 5> ignoredGroups = {
        "[Version]", "[General]", "[MetaData]", "[Exif]", "[IPTC]"
    };

    std::string filtered;
    filtered.reserve(contents.size());
    bool skipping = false;
    std::size_t pos = 0;

    while (pos < contents.size()) {
        std::size_t end = contents.find('\n', pos);
        if (end == std::string::npos) {
            end = contents.size();
        }

        std::string line = contents.substr(pos, end - pos);
        pos = end + 1;

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        if (!line.empty() && line.front() == '[') {
            skipping = std::find(ignoredGroups.begin(), ignoredGroups.end(), line) != ignoredGroups.end();
        }

        if (!skipping) {
            filtered += line;
            filtered += '\n';
        }
    }

    return Glib::Checksum::compute_checksum(Glib::Checksum::CHECKSUM_MD5, filtered);
}

// Long edge of a persisted editor render: sharp enough for any thumbnail
// size and HiDPI, small enough to stay ~150-250 KB as JPEG.
constexpr int kEditorRenderLongEdge = 1280;

// Empty when the file cannot be read.
std::string sidecarDigest(const Glib::ustring& path)
{
    try {
        const std::string contents = Glib::file_get_contents(path);
        return Glib::Checksum::compute_checksum(Glib::Checksum::CHECKSUM_MD5, contents);
    } catch (const Glib::Exception&) {
        return {};
    }
}

Glib::ustring findPairedJpegPreview(const Glib::ustring& rawPath)
{
    static constexpr const char* jpegExtensions[] = {
        ".jpg", ".JPG", ".jpeg", ".JPEG"
    };

    const Glib::ustring base = removeExtension(rawPath);

    for (const char* jpegExtension : jpegExtensions) {
        const Glib::ustring candidate = base + jpegExtension;

        if (candidate != rawPath && Glib::file_test(candidate, Glib::FILE_TEST_IS_REGULAR)) {
            return candidate;
        }
    }

    return {};
}

void lowerThumbnailMetadataThreadPriority()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

int populateCacheInfoFromMetadata(
    const Glib::ustring& fname,
    CacheImageData& cfs,
    rtengine::FramesMetaData& idata)
{
    int deg = 0;
    cfs.timeValid = false;
    cfs.exifValid = false;
    cfs.exifAbsentKnown = false;

    if (idata.getDateTimeAsTS() > 0) {
        cfs.year         = 1900 + idata.getDateTime().tm_year;
        cfs.month        = idata.getDateTime().tm_mon + 1;
        cfs.day          = idata.getDateTime().tm_mday;
        cfs.hour         = idata.getDateTime().tm_hour;
        cfs.min          = idata.getDateTime().tm_min;
        cfs.sec          = idata.getDateTime().tm_sec;
        cfs.timeValid    = true;
    }

    if (idata.hasExif()) {
        cfs.shutter      = idata.getShutterSpeed ();
        cfs.fnumber      = idata.getFNumber ();
        cfs.focalLen     = idata.getFocalLen ();
        cfs.focalLen35mm = idata.getFocalLen35mm ();
        cfs.focusDist    = idata.getFocusDist ();
        cfs.iso          = idata.getISOSpeed ();
        cfs.expcomp      = idata.expcompToString (idata.getExpComp(), false); // do not mask Zero expcomp
        cfs.isHDR        = idata.getHDR ();
        cfs.isPixelShift = idata.getPixelShift ();
        cfs.frameCount   = idata.getFrameCount ();
        cfs.sampleFormat = idata.getSampleFormat ();
        cfs.lens         = idata.getLens();
        cfs.camMake      = idata.getMake();
        cfs.camModel     = idata.getModel();
        cfs.rating       = idata.getRating();
        cfs.colorLabel   = idata.getColorLabel();
        cfs.exifValid    = true;
        cfs.exifAbsentKnown = false;

        if (idata.getOrientation() == "Rotate 90 CW") {
            deg = 90;
        } else if (idata.getOrientation() == "Rotate 180") {
            deg = 180;
        } else if (idata.getOrientation() == "Rotate 270 CW") {
            deg = 270;
        }
    } else {
        cfs.lens     = "Unknown";
        cfs.camMake  = "Unknown";
        cfs.camModel = "Unknown";
        cfs.exifAbsentKnown = true;
    }
    cfs.updateCameraName();

    std::string::size_type idx;
    idx = fname.rfind('.');

    if(idx != std::string::npos) {
        cfs.filetype = fname.substr(idx + 1);
    } else {
        cfs.filetype = "";
    }
    cfs.updateFiletypeUpper();

    idata.getDimensions(cfs.width, cfs.height);

    return deg;
}

bool CPBDump(
    const Glib::ustring& commFName,
    const Glib::ustring& imageFName,
    const Glib::ustring& profileFName,
    const Glib::ustring& defaultPParams,
    const CacheImageData* cfs,
    bool flagMode
)
{
    const std::unique_ptr<Glib::KeyFile> kf(new Glib::KeyFile);

    if (!kf) {
        return false;
    }

    // open the file in write mode
    const std::unique_ptr<FILE, int (*)(FILE *)> f(g_fopen(commFName.c_str(), "wt"), &std::fclose);

    if (!f) {
        printf ("CPBDump(\"%s\") >>> Error: unable to open file with write access!\n", commFName.c_str());
        return false;
    }

    const auto& options = App::get().options();
    try {
        kf->set_string ("RT General", "CachePath", options.cacheBaseDir);
        kf->set_string ("RT General", "AppVersion", RTVERSION);
        kf->set_integer ("RT General", "ProcParamsVersion", PPVERSION);
        kf->set_string ("RT General", "ImageFileName", imageFName);
        kf->set_string ("RT General", "OutputProfileFileName", profileFName);
        kf->set_string ("RT General", "DefaultProcParams", defaultPParams);
        kf->set_boolean ("RT General", "FlaggingMode", flagMode);

        kf->set_integer ("Common Data", "FrameCount", cfs->frameCount);
        kf->set_integer ("Common Data", "SampleFormat", cfs->sampleFormat);
        kf->set_boolean ("Common Data", "IsHDR", cfs->isHDR);
        kf->set_boolean ("Common Data", "IsPixelShift", cfs->isPixelShift);
        kf->set_double ("Common Data", "FNumber", cfs->fnumber);
        kf->set_double ("Common Data", "Shutter", cfs->shutter);
        kf->set_double ("Common Data", "FocalLength", cfs->focalLen);
        kf->set_integer ("Common Data", "ISO", cfs->iso);
        kf->set_string ("Common Data", "Lens", cfs->lens);
        kf->set_string ("Common Data", "Make", cfs->camMake);
        kf->set_string ("Common Data", "Model", cfs->camModel);

    } catch (const Glib::KeyFileError&) {
    }

    try {
        fprintf (f.get(), "%s", kf->to_data().c_str());
    } catch (const Glib::KeyFileError&) {
    }

    return true;
}

/**
 * Gets the rank and color from the image metadata, if they exist.
 *
 * @param cfs The cached image data.
 * @param fname The image's file name.
 * @param rank Where the rank will be stored. If there is no rank in the
 * metadata, the value will not be changed.
 * @param color Where the color will be stored. If there is no color in the
 * metadata, the value will not be changed.
 * @param hasRankPtr Pointer to boolean that stores if the rank is in the
 * metadata. May be null.
 * @param hasColorPtr Pointer to boolean that stores if the color is in the
 * metadata. May be null.
 */
void getRankAndColorFromMetadata(
    const CacheImageData &cfs,
    const Glib::ustring &fname,
    int &rank,
    int &color,
    bool *hasRankPtr,
    bool *hasColorPtr)
{
    const auto setHasMetadataFlags = [=](bool has_rank, bool has_color) {
        if (hasRankPtr) {
            *hasRankPtr = has_rank;
        }
        if (hasColorPtr) {
            *hasColorPtr = has_color;
        }
    };

    if (cfs.exifValid) {
        rank = rtengine::LIM(cfs.getRating(), 0, 5);
        color = rtengine::LIM(cfs.getColorLabel(), 0, 5);
        setHasMetadataFlags(true, true);
        return;
    }
    if (cfs.exifAbsentKnown) {
        setHasMetadataFlags(false, false);
        return;
    }
    const std::unique_ptr<const rtengine::FramesMetaData> md(rtengine::FramesMetaData::fromFile(fname));
    if (md && md->hasExif()) {
        rank = rtengine::LIM(md->getRating(), 0, 5);
        bool has_color = false;
        const auto color_label = md->getColorLabel();
        if (color_label >= 1 && color_label <= 5) {
            color = color_label;
            has_color = true;
        }
        setHasMetadataFlags(true, has_color);
        return;
    }
    setHasMetadataFlags(false, false);
}

/**
 * Gets the rank from the image metadata, if it exists.
 *
 * @param cfs The cached image data.
 * @param fname The image's file name.
 * @param rank Where the rank will be stored. If there is no rank in the
 * metadata, the value will not be changed.
 * @returns If the rank is in the metadata.
 */
bool getRankFromMetadata(
    const CacheImageData &cfs, const Glib::ustring &fname, int &rank)
{
    bool has_rank = false;
    int color;
    getRankAndColorFromMetadata(cfs, fname, rank, color, &has_rank, nullptr);
    return has_rank;
}

/**
 * Gets the rank from the XMP.
 *
 * @param xmp The XMP data.
 * @param rank Where the rank will be stored. If there is no rank in the XMP,
 * the value will not be changed.
 * @returns If the rank is in the XMP.
 */
bool getRankFromXmp(const Exiv2::XmpData &xmp, int &rank)
{
    auto pos = xmp.findKey(Exiv2::XmpKey("Xmp.xmp.Rating"));
    if (pos != xmp.end()) {
        int r = rtengine::to_long(pos);
        rank = rtengine::LIM(r, 0, 5);
        return true;
    }
    return false;
}

/**
 * Gets the rank from the XMP or image metadata.
 *
 * The priority is to load from the XMP. The XMP will only be used if the
 * option's thumbnail rank/color mode is set to XMP. If no rank is retrieved
 * from the XMP, an attempt to get the rank from the metadata will be made.
 *
 * @param options Options.
 * @param xmp The XMP data.
 * @param cfs The cached image data.
 * @param fname The image's file name.
 * @param rank Where the rank will be stored. If there is no rank retrieved from
 * the XMP and there is no rank in the metadata, the value will not be changed.
 * @returns If a rank was retrieved.
 */
bool getRankFromXmpOrMetadata(
    const Options &options,
    const Exiv2::XmpData &xmp,
    const CacheImageData &cfs,
    const Glib::ustring &fname,
    int &rank)
{
    bool got_rank_from_xmp = false;
    if (options.thumbnailRankColorMode == Options::ThumbnailPropertyMode::XMP) {
        try {
            got_rank_from_xmp = getRankFromXmp(xmp, rank);
        } catch (std::exception &exc) {
            std::cerr << "ERROR loading rank from "
                      << rtengine::Exiv2Metadata::xmpSidecarPath(fname)
                      << ": " << exc.what() << std::endl;
        }
    }
    return got_rank_from_xmp || getRankFromMetadata(cfs, fname, rank);
}

/**
 * Gets the color label from the XMP.
 *
 * @param xmp The XMP data.
 * @param color Where the color will be stored. If there is no color in the XMP,
 * the value will not be changed.
 * @returns If the color is in the XMP.
 */
bool getColorFromXmp(const Exiv2::XmpData &xmp, int &color)
{
    auto pos = xmp.findKey(Exiv2::XmpKey("Xmp.xmp.Label"));
    if (pos != xmp.end()) {
        color = rtengine::FramesData::xmp_label2color(pos->toString());
        return true;
    }
    return false;
}

/**
 * Gets the color label from the XMP.
 *
 * The XMP will only be used if the option's thumbnail rank/color mode is set to
 * XMP.
 *
 * @param options Options.
 * @param xmp The XMP data.
 * @param fname The image's file name.
 * @param color Where the color will be stored. If there is no color in the XMP,
 * the value will not be changed.
 * @returns If the color is in the XMP.
 */
bool getColorFromXmpOrNone(
    const Options &options,
    const Exiv2::XmpData &xmp,
    const Glib::ustring &fname,
    int &color)
{
    if (options.thumbnailRankColorMode == Options::ThumbnailPropertyMode::XMP) {
        try {
            return getColorFromXmp(xmp, color);
        } catch (std::exception &exc) {
            std::cerr << "ERROR loading color label from "
                      << rtengine::Exiv2Metadata::xmpSidecarPath(fname)
                      << ": " << exc.what() << std::endl;
        }
    }
    return false;
}

} // namespace

using namespace rtengine::procparams;

Thumbnail::Thumbnail(CacheManager* cm, const Glib::ustring& fname, CacheImageData* cf, const Glib::ustring& cacheBaseName) :
    fname(fname),
    cfs(*cf),
    cacheBaseName_(cacheBaseName),
    cachemgr(cm),
    ref(1),
    enqueueNumber(0),
    tpp(nullptr),
    pparams(new ProcParams),
    pparamsValid(false),
    imageLoading(false),
    lastImg(nullptr),
    lastW(0),
    lastH(0),
    lastScale(0),
    initial_(false)
{

    loadProcParams (false);

    initCachedThumbnailSize ();

    if (cfs.rankOld >= 0) {
        // rank and inTrash were found in cache (old style), move them over to pparams or xmp sidecar

        // try to load the last saved parameters from the cache or from the paramfile file
        createProcParamsForUpdate(false, false); // this can execute customprofilebuilder to generate param file

        // TODO? should we call notifylisterners_procParamsChanged here?

        setRank(cfs.rankOld);
        setTrashed(cfs.inTrashOld);
    }

    loadProperties();

    delete tpp;
    tpp = nullptr;
}

void Thumbnail::initCachedThumbnailSize()
{
    const auto& options = App::get().options();
    tw = options.maxThumbnailWidth;
    th = options.maxThumbnailHeight;
    imgRatio = -1.f;

    // Prefer the cached base thumbnail's own size: it already carries the
    // camera orientation, so the predicted cell matches the delivered pixels
    // and the grid does not re-flow when they arrive.
    const bool haveThumbSize = cfs.thumbWidth > 0 && cfs.thumbHeight > 0;
    const int baseW = haveThumbSize ? cfs.thumbWidth : cfs.width;
    const int baseH = haveThumbSize ? cfs.thumbHeight : cfs.height;

    if (baseW <= 0 || baseH <= 0) {
        layoutSize_.publish(tw, th);
        return;
    }

    const auto& pparams = getProcParamsU();
    if (pparams.coarse.rotate == 90 || pparams.coarse.rotate == 270) {
        imgRatio = static_cast<float>(baseH) / static_cast<float>(baseW);
    } else {
        imgRatio = static_cast<float>(baseW) / static_cast<float>(baseH);
    }

    tw = std::max(static_cast<int>(imgRatio * static_cast<float>(th)), 1);
    layoutSize_.publish(tw, th, imgRatio);
}

Thumbnail::Thumbnail(CacheManager* cm, const Glib::ustring& fname, const std::string& md5, const std::string &xmpSidecarMd5, const Glib::ustring& cacheBaseName) :
    fname(fname),
    cacheBaseName_(cacheBaseName),
    cachemgr(cm),
    ref(1),
    enqueueNumber(0),
    tpp(nullptr),
    pparams(new ProcParams),
    pparamsValid(false),
    imageLoading(false),
    lastImg(nullptr),
    lastW(0),
    lastH(0),
    lastScale(0.0),
    initial_(true)
{


    cfs.md5 = md5;
    cfs.xmpSidecarMd5 = xmpSidecarMd5;
    loadProcParams (false);
    _generateThumbnailImage ();
    cfs.recentlySaved = false;

    initial_ = false;

    loadProperties();

    delete tpp;
    tpp = nullptr;
}

Glib::ustring Thumbnail::xmpSidecarPath(const Glib::ustring &imagePath)
{
    return rtengine::Exiv2Metadata::xmpSidecarPath(imagePath);
}

void Thumbnail::_generateThumbnailImage()
{
    const bool bench = thumbnailBenchEnabled();
    const auto benchStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
    long long imageProbeMs = 0;
    long long quickRawMs = 0;
    long long fullRawMs = 0;
    long long infoMs = 0;
    long long saveMs = 0;
    bool quick = false;
    std::future<std::unique_ptr<rtengine::FramesMetaData>> rawMetadataFuture;
    bool rawMetadataFutureStarted = false;

    auto startRawMetadataFuture = [&]() {
        if (rawMetadataFutureStarted) {
            return;
        }

        rawMetadataFutureStarted = true;
        const Glib::ustring metadataFname = fname;
        rawMetadataFuture = std::async(
            std::launch::async,
            [metadataFname]() {
                lowerThumbnailMetadataThreadPriority();
                return std::unique_ptr<rtengine::FramesMetaData>(rtengine::FramesMetaData::fromFile(metadataFname));
            });
    };

    auto applyRawInfoFromFuture = [&]() {
        if (!rawMetadataFutureStarted) {
            return infoFromImage(fname);
        }

        auto idata = rawMetadataFuture.get();
        rawMetadataFutureStarted = false;
        return idata ? populateCacheInfoFromMetadata(fname, cfs, *idata) : 0;
    };

    //  delete everything loaded into memory
    delete tpp;
    tpp = nullptr;
    delete[] lastImg;
    lastImg = nullptr;
    const auto& options = App::get().options();
    tw = options.maxThumbnailWidth;
    th = options.maxThumbnailHeight;
    imgRatio = -1.;

    // generate thumbnail image
    const std::string ext = getExtension(fname).lowercase().raw();

    if (ext.empty()) {
        return;
    }

    cfs.supported = false;
    cfs.exifValid = false;
    cfs.timeValid = false;

    // This loads formats supported by imagio (jpg, png, jxl, and tiff).
    // Known RAW originals can skip this guaranteed-fail probe and go straight
    // to the RAW embedded-preview loader.
    if (!isRawOriginalExtension(ext)) {
        const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
        tpp = rtengine::Thumbnail::loadFromImage(fname, tw, th, -1, pparams->wb.equal, pparams->wb.observer);
        if (bench) {
            imageProbeMs = thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
        }
    }

    if (tpp) {
        cfs.format = FT_Custom;
        const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
        infoFromImage(fname);
        if (bench) {
            infoMs += thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
        }
    }

    if (!tpp) {
        // RAW works like this:
        //  1. if we are here it's because we aren't in the cache so load the JPG
        //     image out of the RAW. Mark as "quick".
        //  2. if we don't find that then just grab the real image.
        rtengine::eSensorType sensorType = rtengine::ST_NONE;

        const bool seekPenalty = rtengine::fileIncursSeekPenalty(fname.c_str());

        if (isRawOriginalExtension(ext)) {
            // On a spinning disk, read the head (header, EXIF, maker notes)
            // in one sequential run before the metadata parser and LibRaw's
            // identify fault it in piecemeal from two threads.
            if (seekPenalty) {
                rtengine::prefetchFileHead(fname.c_str(), 1024 * 1024);
            }
            startRawMetadataFuture();
        }

        if (initial_ && options.internalThumbIfUntouched) {
            quick = true;
            const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
            tpp = rtengine::Thumbnail::loadQuickFromRaw(fname, sensorType, tw, th, 1, TRUE);
            if (bench) {
                quickRawMs = thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
            }
        }

        if (!tpp && quick) {
            const Glib::ustring pairedJpegPreview = findPairedJpegPreview(fname);

            if (!pairedJpegPreview.empty()) {
                const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
                tpp = rtengine::Thumbnail::loadFromImage(pairedJpegPreview, tw, th, -1, pparams->wb.equal, pparams->wb.observer);
                if (bench) {
                    quickRawMs += thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
                }
            }
        }

        if (!tpp) {
            quick = false;
            const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
            // A full decode touches the whole file; through the mapping that
            // is page-fault clusters interleaved with every other reader on
            // the spindle. One chunked sequential pass first is far cheaper.
            // Upgrades stream one file at a time (another may decode
            // meanwhile) and step aside while the editor loads a RAW.
            if (seekPenalty) {
                static std::mutex upgradeReadMutex;
                std::lock_guard<std::mutex> lock(upgradeReadMutex);
                const auto foregroundBusy = []() { return !isRawLoadForegroundQuietForMs(0); };

                for (int attempt = 0; attempt < 100 && !rtengine::prefetchFile(fname.c_str(), foregroundBusy); ++attempt) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
            tpp = rtengine::Thumbnail::loadFromRaw(fname, sensorType, tw, th, 1, pparams->wb.equal, pparams->wb.observer, TRUE, &(pparams->raw));
            if (bench) {
                fullRawMs = thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
            }
        }

        cfs.sensortype = sensorType;

        if (tpp) {
            cfs.format = FT_Raw;
            cfs.thumbImgType = quick ? CacheImageData::QUICK_THUMBNAIL : CacheImageData::FULL_THUMBNAIL;
            const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
            applyRawInfoFromFuture();
            if (bench) {
                infoMs += thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
            }

            // Embedded RAW previews can report the embedded JPEG dimensions
            // through Exiv2; the editor placeholder needs the full RAW size.
            if (tpp->full_width > 0 && tpp->full_height > 0) {
                cfs.width = tpp->full_width;
                cfs.height = tpp->full_height;
            }
        }
    }

    if (!tpp && rawMetadataFutureStarted) {
        rawMetadataFuture.get();
        rawMetadataFutureStarted = false;
    }

    if (tpp) {
        tpp->getAutoWBMultipliers(cfs.redAWBMul, cfs.greenAWBMul, cfs.blueAWBMul);

        {
            int baseW = 0;
            int baseH = 0;
            double baseScale = 0.0;
            tpp->getDimensions(baseW, baseH, baseScale);

            if (baseW > 0 && baseH > 0) {
                cfs.thumbWidth = baseW;
                cfs.thumbHeight = baseH;
            }
        }

        const Glib::ustring cacheDataName = getCacheFileName("data", ".txt");
        const auto stageStart = bench ? ThumbnailBenchClock::now() : ThumbnailBenchClock::time_point{};
        cachemgr->noteCacheFileWritten(cacheDataName);
        _saveThumbnail(false);
        cfs.supported = true;

        cfs.save(cacheDataName, tpp);
        cachemgr->noteCacheFileWritten(cacheDataName);
        if (bench) {
            saveMs = thumbnailBenchMs(stageStart, ThumbnailBenchClock::now());
        }

        invalidateExifDateTimeStrings();
    }

    layoutSize_.publish(tw, th, imgRatio);

    if (bench) {
        std::fprintf(
            stdout,
            "RT_THUMBNAIL_BENCH total_ms=%lld image_ms=%lld quickraw_ms=%lld fullraw_ms=%lld info_ms=%lld save_ms=%lld raw=%d quick=%d supported=%d ext=%s file=\"%s\"\n",
            thumbnailBenchMs(benchStart, ThumbnailBenchClock::now()),
            imageProbeMs,
            quickRawMs,
            fullRawMs,
            infoMs,
            saveMs,
            static_cast<int>(cfs.format == FT_Raw),
            static_cast<int>(quick),
            static_cast<int>(tpp != nullptr),
            ext.c_str(),
            fname.c_str());
        std::fflush(stdout);
    }
}

bool Thumbnail::isSupported () const
{
    return cfs.supported;
}

const ProcParams& Thumbnail::getProcParams ()
{
    MyMutex::MyLock lock(mutex);
    return getProcParamsU();
}

ProcParams Thumbnail::getProcParamsCopy ()
{
    MyMutex::MyLock lock(mutex);
    // The return value is copy-constructed inside this scope, i.e. while the
    // lock is still held — safe against concurrent setProcParams.
    return getProcParamsU();
}

// Unprotected version of getProcParams, when
const ProcParams& Thumbnail::getProcParamsU ()
{
    if (pparamsValid) {
        return *pparams;
    } else {
        ProfileStore* const store = ProfileStore::getInstance();
        const ProcParams* const defaults = store->getDefaultProcParams (getType() == FT_Raw);
        const unsigned generation = store->getGeneration();

        if (defaults && defaults == defaultsSource_ && generation == defaultsGeneration_) {
            return *pparams;
        }

        *pparams = *defaults;
        defaultsSource_ = defaults;
        defaultsGeneration_ = generation;

        if (pparams->wb.method == "Camera") {
            double ct;
            getCamWB (ct, pparams->wb.green, pparams->wb.observer);
            pparams->wb.temperature = ct;
        } else if (pparams->wb.method == "autold") {
            double ct;
            getAutoWB (ct, pparams->wb.green, pparams->wb.equal, pparams->wb.observer, pparams->wb.tempBias);
            pparams->wb.temperature = ct;
        }
    }

    return *pparams; // there is no valid pp to return, but we have to return something
}

/** @brief  Create default params on demand and returns a new updatable object
 *
 *  The loaded profile may be partial, but it return a complete ProcParams (i.e. without ParamsEdited)
 *
 *  @param returnParams Ask to return a pointer to a ProcParams object if true
 *  @param force True if the profile has to be re-generated even if it already exists
 *  @param flaggingMode True if the ProcParams will be created because the file browser is being flagging an image
 *                      (rank, to trash, color labels). This parameter is passed to the CPB.
 *
 *  @return Return a pointer to a ProcPamas structure to be updated if returnParams is true and if everything went fine, NULL otherwise.
 */
rtengine::procparams::ProcParams* Thumbnail::createProcParamsForUpdate(bool returnParams, bool force, bool flaggingMode, bool persist, bool* ranProfileBuilder)
{
    // Already loaded, including pending in-memory edits. Avoid resolving
    // the default profile on disk and constructing a second default profile
    // just to overwrite it with a copy of this one.
    if (!force && hasProcParams()) {
        if (ranProfileBuilder) {
            *ranProfileBuilder = false;
        }
        if (!returnParams) {
            return nullptr;
        }
        MyMutex::MyLock lock(mutex);
        return new ProcParams(getProcParamsU());
    }

    ProcParams* ldprof = nullptr;

    const auto& options = App::get().options();
    Glib::ustring defProf = getType() == FT_Raw ? options.defProfRaw : options.defProfImg;

    const CacheImageData* cfs = getCacheImageData();
    Glib::ustring defaultPparamsPath = options.findProfilePath(defProf);
    const bool create = (!hasProcParams() || force);
    const bool run_cpb = !options.CPBPath.empty() && !defaultPparamsPath.empty() && cfs && cfs->exifValid && create;

    if (ranProfileBuilder) {
        *ranProfileBuilder = run_cpb;
    }

    if (!persist && create && !run_cpb) {
        // Opening an untouched file is not an edit. Build the same starting
        // parameters the persisting path would have saved and reloaded, but
        // keep them in memory. An open only returns the profile; a flag
        // change below installs it for the pending background save.
        // (A custom profile builder still needs the on-disk round trip.)
        std::unique_ptr<ProcParams> created;

        if (defProf == DEFPROFILE_DYNAMIC) {
            if (cfs && cfs->exifValid) {
                const std::unique_ptr<const rtengine::FramesMetaData> imageMetaData(rtengine::FramesMetaData::fromFile(fname));
                PartialProfile* pp = imageMetaData
                    ? ProfileStore::getInstance()->loadDynamicProfile(imageMetaData.get(), fname)
                    : nullptr;

                if (pp) {
                    created.reset(new ProcParams(*pp->pparams));
                    pp->deleteInstance();
                    delete pp;
                }
            }
        } else {
            const PartialProfile* const p = ProfileStore::getInstance()->getProfile(defProf);

            if (p && p->pparams) {
                created.reset(new ProcParams(*p->pparams));
            }
        }

        if (flaggingMode && !returnParams && created) {
            // The browser queues persistence after setting the flag. Publish
            // the starting profile here instead of writing and reading an
            // intermediate PP3 on the UI thread for every selected photo.
            MyMutex::MyLock lock(mutex);
            if (!pparamsValid) {
                *pparams = *created;
                defaultsSource_ = nullptr;
                ++paramsRevision_;
                pendingParamsFlush_ = true;
                pparamsValid = true;
            }
        }
        return returnParams ? created.release() : nullptr;
    }

    const Glib::ustring outFName =
        (options.paramsLoadLocation == PLL_Input && options.saveParamsFile) ?
        fname + App::PARAM_FILE_EXTENSION :
        getCacheFileName("profiles", App::PARAM_FILE_EXTENSION);

    if (!run_cpb) {
        if (defProf == DEFPROFILE_DYNAMIC && create && cfs && cfs->exifValid) {
            const auto pp_deleter =
                [](PartialProfile* pp)
                {
                    pp->deleteInstance();
                    delete pp;
                };
            const std::unique_ptr<const rtengine::FramesMetaData> imageMetaData(rtengine::FramesMetaData::fromFile(fname));
            const std::unique_ptr<PartialProfile, decltype(pp_deleter)> pp(
                imageMetaData
                    ? ProfileStore::getInstance()->loadDynamicProfile(imageMetaData.get(), fname)
                    : nullptr,
                pp_deleter
            );
            cachemgr->noteCacheFileWritten(outFName);
            if (pp && !pp->pparams->save(outFName)) {
                cachemgr->noteCacheFileWritten(outFName);
                loadProcParams();
            }
        } else if (create && defProf != DEFPROFILE_DYNAMIC) {
            const PartialProfile* const p = ProfileStore::getInstance()->getProfile(defProf);
            cachemgr->noteCacheFileWritten(outFName);
            if (p && !p->pparams->save(outFName)) {
                cachemgr->noteCacheFileWritten(outFName);
                loadProcParams();
            }
        }
    } else {
        // First generate the communication file, with general values and EXIF metadata
        static int index = 0; // Will act as unique identifier during the session
        Glib::ustring tmpFileName( Glib::build_filename(options.cacheBaseDir, Glib::ustring::compose("CPB_temp_%1.txt", index++)) );

        CPBDump(tmpFileName, fname, outFName,
                defaultPparamsPath == DEFPROFILE_INTERNAL ? DEFPROFILE_INTERNAL : Glib::build_filename(defaultPparamsPath, Glib::path_get_basename(defProf) + App::PARAM_FILE_EXTENSION), cfs, flaggingMode);

        // For the filename etc. do NOT use streams, since they are not UTF8 safe
        Glib::ustring cmdLine = options.CPBPath + Glib::ustring(" \"") + tmpFileName + Glib::ustring("\"");

        if (rtengine::settings->verbose) {
            printf("Custom profile builder's command line: %s\n", Glib::ustring(cmdLine).c_str());
        }

        bool success = ExtProgStore::spawnCommandSync (cmdLine);

        // Now they SHOULD be there (and potentially "partial"), so try to load them and store it as a full procparam
        if (success) {
            cachemgr->noteCacheFileWritten(outFName);
            loadProcParams();
        }

        g_remove (tmpFileName.c_str ());
    }

    if (returnParams && hasProcParams()) {
        ldprof = new ProcParams ();
        *ldprof = getProcParams ();
    }

    return ldprof;
}

void Thumbnail::notifylisterners_procParamsChanged(int whoChangedIt)
{
    for (size_t i = 0; i < listeners.size(); i++) {
        listeners[i]->procParamsChanged (this, whoChangedIt, false);
    }
}

/*
 * Load the procparams from the cache or from the sidecar file (priority set in
 * the Preferences).
 *
 * The result is a complete ProcParams with default values merged with the values
 * from the loaded ProcParams (sidecar or cache file).
*/
void Thumbnail::loadProcParams(bool resetToDefaults)
{
    MyMutex::MyLock lock(mutex);

    pparamsValid = false;
    defaultsSource_ = nullptr;
    if (resetToDefaults) {
        pparams->setDefaults();
    }

    auto loadProfile = [this](const Glib::ustring& profileName, bool requireModernVersion) -> bool {
        bool fileExistsKnown = false;
        const bool presenceKnown = cachemgr->getKnownFilePresence(profileName, fileExistsKnown);
        if (presenceKnown && !fileExistsKnown) {
            return false;
        }

        const int ppres = pparams->load(profileName, nullptr, presenceKnown && fileExistsKnown);
        return !ppres && (!requireModernVersion || pparams->ppVersion >= 220);
    };

    auto loadCacheProfile = [this, &loadProfile]() -> bool {
        return loadProfile(getCacheFileName("profiles", App::PARAM_FILE_EXTENSION), false);
    };

    if (App::get().options().paramsLoadLocation == PLL_Input) {
        // try to load it from params file next to the image file
        pparamsValid = loadProfile(fname + App::PARAM_FILE_EXTENSION, true);

        // if no success, try to load the cached version of the procparams
        if (!pparamsValid) {
            pparamsValid = loadCacheProfile();
        }
    } else {
        // try to load it from cache
        pparamsValid = loadCacheProfile();

        // if no success, try to load it from params file next to the image file
        if (!pparamsValid) {
            pparamsValid = loadProfile(fname + App::PARAM_FILE_EXTENSION, true);
        }
    }
}

Glib::ustring Thumbnail::profileFileOfRecord () const
{
    // Mirrors loadProcParams: the file the params on disk are read from.
    const auto& options = App::get().options();
    const Glib::ustring sidecar = fname + App::PARAM_FILE_EXTENSION;
    const Glib::ustring cached = getCacheFileName("profiles", App::PARAM_FILE_EXTENSION);

    if (options.paramsLoadLocation == PLL_Input) {
        return Glib::file_test(sidecar, Glib::FILE_TEST_EXISTS) ? sidecar : cached;
    }

    return Glib::file_test(cached, Glib::FILE_TEST_EXISTS) ? cached : sidecar;
}

bool Thumbnail::trySetEditorRender (const Glib::RefPtr<Gdk::Pixbuf>& render, const ProcParams& params, int fullW, int fullH, bool& paramsOnDisk)
{
    paramsOnDisk = false;

    if (!render || fullW <= 0 || fullH <= 0 || !mutex.trylock()) {
        return false;
    }

    struct UnlockGuard {
        MyMutex& mutex;
        ~UnlockGuard() { mutex.unlock(); }
    } guard{mutex};

    editorRender_ = render;
    editorRenderParams_.reset(new ProcParams(params));
    editorRenderFullW_ = fullW;
    editorRenderFullH_ = fullH;
    paramsOnDisk = !pendingParamsFlush_;
    return true;
}

void Thumbnail::persistEditorRender ()
{
    Glib::RefPtr<Gdk::Pixbuf> render;
    int fullW = 0;
    int fullH = 0;

    {
        MyMutex::MyLock lock(mutex);

        if (!editorRender_ || !editorRenderParams_ || !pparamsValid) {
            return;
        }

        // The key is the look on disk, so the params must be flushed and be
        // the ones the render was made with; a stale render is dropped.
        if (renderedLookDiffers(*editorRenderParams_, *pparams)) {
            editorRender_.reset();
            editorRenderParams_.reset();
            return;
        }

        if (pendingParamsFlush_) {
            return;
        }

        render = editorRender_;
        fullW = editorRenderFullW_;
        fullH = editorRenderFullH_;
    }

    const std::string digest = lookDigest(profileFileOfRecord());

    if (digest.empty()) {
        return;
    }

    const Glib::ustring jpgName = getCacheFileName("renders", ".jpg");
    const Glib::ustring keyName = getCacheFileName("renders", ".key");
    const Glib::ustring tmpName = jpgName + ".tmp";

    // Key last: a reader that finds a key always finds the matching image.
    g_remove(keyName.c_str());

    try {
        render->save(tmpName, "jpeg", {"quality"}, {"88"});
        g_remove(jpgName.c_str());

        if (g_rename(tmpName.c_str(), jpgName.c_str()) != 0) {
            g_remove(tmpName.c_str());
            return;
        }

        Glib::file_set_contents(keyName, Glib::ustring::compose("%1\n%2 %3\n", digest, fullW, fullH));
    } catch (const Glib::Exception&) {
        g_remove(tmpName.c_str());
        return;
    }

    MyMutex::MyLock lock(mutex);

    if (editorRender_ == render) {
        editorRender_.reset();
        editorRenderParams_.reset();
    }
}

Glib::RefPtr<Gdk::Pixbuf> Thumbnail::loadPersistedRenderPixbufLocked (const ProcParams& pp, int& fullW, int& fullH)
{
    fullW = fullH = 0;

    if (!pparamsValid || renderedLookDiffers(*pparams, pp)) {
        return {};
    }

    std::string key;

    try {
        key = Glib::file_get_contents(getCacheFileName("renders", ".key"));
    } catch (const Glib::Exception&) {
        return {};
    }

    std::istringstream keyStream(key);
    std::string digest;

    if (!(keyStream >> digest >> fullW >> fullH) || fullW <= 0 || fullH <= 0
            || digest != lookDigest(profileFileOfRecord())) {
        return {};
    }

    Glib::RefPtr<Gdk::Pixbuf> render;

    try {
        render = Gdk::Pixbuf::create_from_file(getCacheFileName("renders", ".jpg"));
    } catch (const Glib::Exception&) {
        return {};
    }

    if (!render || render->get_has_alpha() || render->get_n_channels() != 3 || render->get_height() <= 0) {
        return {};
    }

    return render;
}

double Thumbnail::editorScaleLocked(const Glib::RefPtr<Gdk::Pixbuf>& pixbuf, double fallback) const
{
    if (!pixbuf || pixbuf->get_width() <= 0 || pixbuf->get_height() <= 0 || cfs.width <= 0 || cfs.height <= 0) {
        return fallback > 0.0 ? fallback : 1.0;
    }

    // Use the orientation already associated with the rendered thumbnail.
    // Materializing default settings here can trigger a white-balance lookup.
    const bool swap = pparams->coarse.rotate == 90 || pparams->coarse.rotate == 270;
    return std::max(static_cast<double>(swap ? cfs.height : cfs.width) / pixbuf->get_width(),
                    static_cast<double>(swap ? cfs.width : cfs.height) / pixbuf->get_height());
}

double Thumbnail::tryEditorScale(const Glib::RefPtr<Gdk::Pixbuf>& pixbuf, double fallback)
{
    if (!mutex.trylock()) {
        return fallback > 0.0 ? fallback : 1.0;
    }
    std::lock_guard<MyMutex> lock(mutex, std::adopt_lock);
    return editorScaleLocked(pixbuf, fallback);
}

Glib::RefPtr<Gdk::Pixbuf> Thumbnail::loadEditorPreview(
    double& scale, int fallbackHeight, const std::function<bool()>& stillWanted)
{
    // A single worker services the latest selection. Don't let an obsolete
    // request wait behind a slow RAW thumbnail and hold up its successor.
    while (!mutex.trylock()) {
        if (!stillWanted()) return {};
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::lock_guard<MyMutex> lock(mutex, std::adopt_lock);
    if (!stillWanted()) return {};

    scale = 1.0;
    int fullW = 0;
    int fullH = 0;
    const auto render = loadPersistedRenderPixbufLocked(*pparams, fullW, fullH);
    if (render) {
        scale = std::max(static_cast<double>(fullW) / render->get_width(),
                         static_cast<double>(fullH) / render->get_height());
        return render;
    }
    if (fallbackHeight <= 0 || !stillWanted()) return {};

    // The render key and JPEG were already checked above. Only try the
    // browser cache/base now. Never put a large editor image in a tile slot.
    auto tile = loadCachedPreviewLocked(fallbackHeight, scale, false);
    scale = editorScaleLocked(tile, scale);
    return tile;
}

rtengine::IImage8* Thumbnail::loadPersistedRenderLocked (const ProcParams& pp, int h, double& scale)
{
    if (h <= 0) {
        return nullptr;
    }

    int fullW = 0;
    int fullH = 0;
    const Glib::RefPtr<Gdk::Pixbuf> render = loadPersistedRenderPixbufLocked(pp, fullW, fullH);

    if (!render) {
        return nullptr;
    }

    const int outH = std::min(h, render->get_height());
    const int outW = std::max(1, static_cast<int>(std::lround(static_cast<double>(render->get_width()) * outH / render->get_height())));
    const auto scaled = outW == render->get_width() && outH == render->get_height()
        ? render
        : render->scale_simple(outW, outH, Gdk::INTERP_TILES);

    if (!scaled) {
        return nullptr;
    }

    auto* image = new rtengine::Image8(outW, outH);
    // Without a declared format Image8::setScanline copies nothing, and the
    // image keeps whatever the allocator left: the noise thumbnails.
    image->setSampleFormat(rtengine::IIOSF_UNSIGNED_CHAR);
    image->setSampleArrangement(rtengine::IIOSA_CHUNKY);
    const guint8* const src = scaled->get_pixels();
    const int stride = scaled->get_rowstride();

    for (int y = 0; y < outH; ++y) {
        image->setScanline(y, src + static_cast<std::size_t>(y) * stride, 8, 3);
    }

    scale = static_cast<double>(outH) / fullH;

    // Same crop presentation as rtengine::Thumbnail::processImage.
    if (pp.crop.enabled) {
        unsigned char* data = image->data;
        std::size_t ix = 0;

        for (int i = 0; i < outH; ++i) {
            for (int j = 0; j < outW; ++j, ix += 3) {
                if (i < pp.crop.y * scale || i > (pp.crop.y + pp.crop.h) * scale
                        || j < pp.crop.x * scale || j > (pp.crop.x + pp.crop.w) * scale) {
                    data[ix] /= 3;
                    data[ix + 1] /= 3;
                    data[ix + 2] /= 3;
                }
            }
        }
    }

    // lastW/lastH are unrotated (see getFinalSize).
    const bool quarterTurn = pp.coarse.rotate == 90 || pp.coarse.rotate == 270;
    lastW = quarterTurn ? outH : outW;
    lastH = quarterTurn ? outW : outH;
    lastScale = 1.0 / scale;

    return image;
}

bool Thumbnail::reloadProcParamsFromDisk ()
{
    const std::string digest = sidecarDigest(fname + App::PARAM_FILE_EXTENSION);

    if (digest.empty()) {
        return false;
    }

    ProcParams previous;
    bool previousValid = false;

    {
        MyMutex::MyLock lock(mutex);

        // Our own async flush also lands here; if RAM has moved on since,
        // the file is older than what we hold.
        if (pendingParamsFlush_) {
            return false;
        }

        // The file is exactly what we last wrote: our own save, not an
        // external edit. (A save -> load round trip is not bit-exact, so
        // comparing params instead would re-trigger on every save.)
        if (digest == ownSidecarDigest_) {
            return false;
        }

        previous = *pparams;
        previousValid = pparamsValid;
    }

    loadProcParams(true);

    bool changed = false;

    {
        MyMutex::MyLock lock(mutex);

        if (!pparamsValid) {
            *pparams = previous;
            pparamsValid = previousValid;
            defaultsSource_ = nullptr;
            return false;
        }

        changed = !previousValid || *pparams != previous;
        ownSidecarDigest_ = digest;

        if (changed) {
            cfs.recentlySaved = false;
            cachedPixbuf_.reset();
        }
    }

    if (changed) {
        loadProperties();
        notifylisterners_procParamsChanged(FILEBROWSER);
    }

    return changed;
}

void Thumbnail::clearProcParams (int whoClearedIt)
{

    /*  Clarification on current "clear profile" functionality:
        a. if rank/colorlabel/inTrash are NOT set,
        the "clear profile" will delete the pp3 file (as before).

        b. if any of the rank/colorlabel/inTrash ARE set,
        the "clear profile" will lead to execution of ProcParams::setDefaults
        (the CPB is NOT called) to set the params values and will preserve
        rank/colorlabel/inTrash in the param file. */

    {
        MyMutex::MyLock lock(mutex);

        cfs.recentlySaved = false;
        pparamsValid = false;
        cachedPixbuf_.reset();

        //TODO: run though customprofilebuilder?
        // probably not as this is the only option to set param values to default

        // reset the params to defaults
        pparams->setDefaults();
        defaultsSource_ = nullptr;

        // preserve rank, colorlabel and inTrash across clear
        updateProcParamsProperties(true);

        // params could get validated by updateProcParamsProperties
        if (pparamsValid) {
            updateCache();
        } else {
            profileErrors_ = 0;
            // Nothing valid remains to persist.
            pendingParamsFlush_ = false;

            // remove param file from cache
            Glib::ustring fname_ = getCacheFileName ("profiles", App::PARAM_FILE_EXTENSION);
            g_remove (fname_.c_str ());
            cachemgr->invalidateMD5(fname_);

            // remove param file located next to the file
            fname_ = fname + App::PARAM_FILE_EXTENSION;
            g_remove (fname_.c_str ());
            cachemgr->invalidateMD5(fname_);

            fname_ = removeExtension(fname) + App::PARAM_FILE_EXTENSION;
            g_remove (fname_.c_str ());
            cachemgr->invalidateMD5(fname_);

            // With processed RAW previews the full thumbnail simply re-renders
            // through the default profile; dropping back to the embedded preview
            // would only get upgraded again (another RAW decode) moments later.
            if (cfs.format == FT_Raw && App::get().options().internalThumbIfUntouched && !App::get().options().processedRawPreviews
                    && cfs.thumbImgType != CacheImageData::QUICK_THUMBNAIL) {
                // regenerate thumbnail, ie load the quick thumb again. For the rare formats not supporting quick thumbs this will
                // be a bit slow as a new full thumbnail will be generated unnecessarily, but currently there is no way to pre-check
                // if the format supports quick thumbs.
                initial_ = true;
                _generateThumbnailImage();
                initial_ = false;
            }
        }

    } // end of mutex lock

    for (size_t i = 0; i < listeners.size(); i++) {
        listeners[i]->procParamsChanged (this, whoClearedIt, false);
    }
}

bool Thumbnail::hasProcParams () const
{

    return pparamsValid;
}

void Thumbnail::setProcParams (const ProcParams& pp, ParamsEdited* pe, int whoChangedIt, bool updateCacheNow, bool resetToDefault)
{
    bool needsReprocessing = false;
    bool upgradeHint = false;

    {
        MyMutex::MyLock lock(mutex);

        // Compared under the lock: worker threads read and replace *pparams.
        const bool blackLevelChanged =
            pparams->raw.bayersensor.black0 != pp.raw.bayersensor.black0
            || pparams->raw.bayersensor.black1 != pp.raw.bayersensor.black1
            || pparams->raw.bayersensor.black2 != pp.raw.bayersensor.black2
            || pparams->raw.bayersensor.black3 != pp.raw.bayersensor.black3
            || pparams->raw.xtranssensor.blackred != pp.raw.xtranssensor.blackred
            || pparams->raw.xtranssensor.blackgreen != pp.raw.xtranssensor.blackgreen
            || pparams->raw.xtranssensor.blackblue != pp.raw.xtranssensor.blackblue;
        needsReprocessing =
               resetToDefault
            || whoChangedIt == FILEBROWSER
            || whoChangedIt == BATCHEDITOR
            || renderedLookDiffers(*pparams, pp);
        upgradeHint = blackLevelChanged;

        // The editor placeholder was rendered from the old look. The editor
        // keeps it current itself (live frames); any other writer must drop
        // it, or the next open flashes the pre-paste/pre-reset picture.
        if (needsReprocessing && whoChangedIt != EDITOR) {
            cachedPixbuf_.reset();
        }

        if (*pparams != pp) {
            cfs.recentlySaved = false;
        } else if (pparamsValid && !updateCacheNow) {
            // nothing to do
            return;
        }

        if (pe) {
            pe->combine(*pparams, pp, true);
        } else {
            *pparams = pp;
        }
        defaultsSource_ = nullptr;

        pparamsValid = true;

        // do not update rank, colorlabel and inTrash
        updateProcParamsProperties(true);

        ++paramsRevision_;
        if (updateCacheNow) {
            updateCache();
        } else {
            // RAM moved ahead of the sidecar/cache; remember that a flush is
            // still owed so the save paths cannot mistake "params match" for
            // "disk is current".
            pendingParamsFlush_ = true;
        }
    } // end of mutex lock

    if (needsReprocessing) {
        for (size_t i = 0; i < listeners.size(); i++) {
            listeners[i]->procParamsChanged (this, whoChangedIt, upgradeHint);
        }
    }
}

bool Thumbnail::procParamsMatch (const rtengine::procparams::ProcParams& pp)
{
    MyMutex::MyLock lock(mutex);

    return pparamsValid && *pparams == pp;
}

void Thumbnail::flushProcParamsToDisk ()
{
    MyMutex::MyLock lock(mutex);
    updateCache();
}

bool Thumbnail::hasUnsavedParams ()
{
    MyMutex::MyLock lock(mutex);

    return pendingParamsFlush_;
}

bool Thumbnail::isRecentlySaved () const
{

    return cfs.recentlySaved;
}

void Thumbnail::imageDeveloped ()
{

    cfs.recentlySaved = true;
    const Glib::ustring cacheDataName = getCacheFileName ("data", ".txt");
    cachemgr->noteCacheFileWritten(cacheDataName);
    cfs.save (cacheDataName);
    cachemgr->noteCacheFileWritten(cacheDataName);

    if (App::get().options().saveParamsCache) {
        const Glib::ustring profileName = getCacheFileName ("profiles", App::PARAM_FILE_EXTENSION);
        cachemgr->noteCacheFileWritten(profileName);
        pparams->save (profileName);
        cachemgr->noteCacheFileWritten(profileName);
    }
}

void Thumbnail::imageEnqueued ()
{

    enqueueNumber++;
}

void Thumbnail::imageRemovedFromQueue ()
{

    enqueueNumber--;
}

bool Thumbnail::isEnqueued () const
{

    return enqueueNumber > 0;
}

bool Thumbnail::isPixelShift () const
{
    return cfs.isPixelShift;
}
bool Thumbnail::isHDR () const
{
    return cfs.isHDR;
}

void Thumbnail::increaseRef ()
{
    MyMutex::MyLock lock(refMutex_);
    ++ref;
}

void Thumbnail::decreaseRef ()
{
    {
        MyMutex::MyLock lock(refMutex_);

        if ( ref == 0 ) {
            return;
        }

        if (ref > 1) {
            --ref;
            return;
        }
    }
    // Keep our last reference while acquiring the cache lock. Never hold
    // refMutex_ across that acquisition: getEntry locks in the other order.
    cachemgr->closeThumbnail (this);
}

int Thumbnail::decreaseRefCacheMgr ()
{
    MyMutex::MyLock lock(refMutex_);

    if ( ref == 0 ) {
        return 0;
    }

    return --ref;
}

void Thumbnail::getThumbnailSize(int &w, int &h, const rtengine::procparams::ProcParams *pparams)
{
    if (!pparams) {
        layoutSize_.fit(w, h, App::get().options().maxThumbnailWidth);
        return;
    }

    MyMutex::MyLock lock(mutex);

    int tw_ = tw;
    int th_ = th;

    float imgRatio_ = imgRatio;

    if (pparams) {
        int ppCoarse = pparams->coarse.rotate;

        if (ppCoarse >= 180) {
            ppCoarse -= 180;
        }

        int thisCoarse = this->pparams->coarse.rotate;

        if (thisCoarse >= 180) {
            thisCoarse -= 180;
        }

        if (thisCoarse != ppCoarse) {
            // different orientation -> swapping width & height
            std::swap(th_, tw_);
            if (imgRatio_ >= 0.0001f) {
                imgRatio_ = 1.f / imgRatio_;
            }
        }
    }

    if (imgRatio_ > 0.) {
        w = imgRatio_ * static_cast<float>(h);
    } else {
        w = tw_ * h / th_;
    }

    const auto& options = App::get().options();
    if (w > options.maxThumbnailWidth) {
        const float s = static_cast<float>(options.maxThumbnailWidth) / w;
        w = options.maxThumbnailWidth;
        h = std::max<int>(h * s, 1);
    }
}

void Thumbnail::getFinalSize (const rtengine::procparams::ProcParams& pparams, int& w, int& h)
{
    MyMutex::MyLock lock(mutex);

    // WARNING: When downscaled, the ratio have loosed a lot of precision, so we can't get back the exact initial dimensions
    double fw = lastW * lastScale;
    double fh = lastH * lastScale;

    if (pparams.coarse.rotate == 90 || pparams.coarse.rotate == 270) {
        fh = lastW * lastScale;
        fw = lastH * lastScale;
    }

    if (!pparams.resize.enabled) {
        w = fw;
        h = fh;
    } else {
        w = (int)(fw + 0.5);
        h = (int)(fh + 0.5);
    }
}

void Thumbnail::getOriginalSize (int& w, int& h) const
{
    w = tw;
    h = th;
}

rtengine::IImage8* Thumbnail::processThumbImageLocked (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool cachePixbuf, bool allowPersistedRender)
{
    // Wherever a processed thumbnail is shown, the editor's own render of the
    // same look is preferred: it carries every tool, and it is cheaper to read
    // than the base image is to process. The embedded-preview path is left
    // exactly as the user configured it.
    if (allowPersistedRender && cfs.thumbImgType != CacheImageData::QUICK_THUMBNAIL) {
        if (rtengine::IImage8* persisted = loadPersistedRenderLocked(pparams, h, scale)) {
            if (cachePixbuf && persisted->getData()) {
                const int pixW = persisted->getWidth();
                const int pixH = persisted->getHeight();
                cachedPixbuf_ = Gdk::Pixbuf::create_from_data(
                    persisted->getData(), Gdk::COLORSPACE_RGB, false, 8, pixW, pixH, pixW * 3)->copy();
                cachedPixbufScale_ = 1.0 / scale;
            }

            return persisted;
        }
    }

    if (!tpp) {
        _loadThumbnail();

        if (!tpp) {
            return nullptr;
        }
    }

    rtengine::IImage8* image = nullptr;

    if ( cfs.thumbImgType == CacheImageData::QUICK_THUMBNAIL ) {
        // RAW internal thumbnail, no profile yet: just do some rotation etc.
        image = tpp->quickProcessImage (pparams, h, rtengine::TI_Nearest);
    } else {
        // Full thumbnail: apply profile
        image = tpp->processImage (pparams, static_cast<rtengine::eSensorType>(cfs.sensortype), h, rtengine::TI_Bilinear, &cfs, scale );
    }

    tpp->getDimensions(lastW, lastH, lastScale);

    // Cache a Pixbuf copy for instant editor preview on image switch.
    if (cachePixbuf && image) {
        int pixW = image->getWidth(), pixH = image->getHeight();
        if (pixW > 0 && pixH > 0 && image->getData()) {
            auto pb = Gdk::Pixbuf::create_from_data(
                image->getData(), Gdk::COLORSPACE_RGB, false, 8, pixW, pixH, pixW * 3);
            cachedPixbuf_ = pb->copy();
            cachedPixbufScale_ = tw > 0 ? static_cast<double>(tw) / pixW : scale;
        }
    }

    releaseLoadedBase_();
    return image;
}

Glib::RefPtr<Gdk::Pixbuf> Thumbnail::tryLoadCachedPreviewPixbuf(int h, double& scale)
{
    MyMutex::MyLock lock(mutex);

    return loadCachedPreviewLocked(h, scale, true);
}

Glib::RefPtr<Gdk::Pixbuf> Thumbnail::loadCachedPreviewLocked(int h, double& scale, bool usePersisted)
{
    if (cachedPixbuf_) {
        scale = cachedPixbufScale_;
        return cachedPixbuf_;
    }

    if (usePersisted && cfs.thumbImgType != CacheImageData::QUICK_THUMBNAIL) {
        double renderScale = 1.0;
        std::unique_ptr<rtengine::IImage8> persisted(loadPersistedRenderLocked(getProcParamsU(), h, renderScale));

        if (persisted && persisted->getData()) {
            const int pixW = persisted->getWidth();
            const int pixH = persisted->getHeight();
            cachedPixbuf_ = Gdk::Pixbuf::create_from_data(
                persisted->getData(), Gdk::COLORSPACE_RGB, false, 8, pixW, pixH, pixW * 3)->copy();
            cachedPixbufScale_ = 1.0 / renderScale;
            scale = cachedPixbufScale_;
            return cachedPixbuf_;
        }
    }

    if (!tpp) {
        _loadThumbnail(false);

        if (!tpp) {
            scale = 1.0;
            return {};
        }
    }

    rtengine::IImage8* image = nullptr;

    if (cfs.thumbImgType == CacheImageData::QUICK_THUMBNAIL) {
        image = tpp->quickProcessImage(getProcParamsU(), h, rtengine::TI_Nearest);
    } else {
        image = tpp->processImage(getProcParamsU(), static_cast<rtengine::eSensorType>(cfs.sensortype), h, rtengine::TI_Bilinear, &cfs, scale);
    }

    tpp->getDimensions(lastW, lastH, lastScale);
    releaseLoadedBase_();

    if (!image) {
        scale = 1.0;
        return {};
    }

    const int pixW = image->getWidth();
    const int pixH = image->getHeight();
    if (pixW > 0 && pixH > 0 && image->getData()) {
        auto pb = Gdk::Pixbuf::create_from_data(
            image->getData(), Gdk::COLORSPACE_RGB, false, 8, pixW, pixH, pixW * 3);
        cachedPixbuf_ = pb->copy();
        cachedPixbufScale_ = tw > 0 ? static_cast<double>(tw) / pixW : scale;
        scale = cachedPixbufScale_;
    }

    delete image;
    return cachedPixbuf_;
}

rtengine::IImage8* Thumbnail::processThumbImage (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool cachePixbuf)
{
    MyMutex::MyLock lock(mutex);
    return processThumbImageLocked(pparams, h, scale, cachePixbuf);
}

rtengine::IImage8* Thumbnail::processThumbImage (int h, double& scale, rtengine::procparams::CropParams* crop, bool cachePixbuf)
{
    MyMutex::MyLock lock(mutex);
    const auto& pparams = getProcParamsU();
    if (crop) {
        *crop = pparams.crop;
    }
    return processThumbImageLocked(pparams, h, scale, cachePixbuf);
}

rtengine::IImage8* Thumbnail::processFullThumbImage(
    const rtengine::procparams::ProcParams& pparams,
    int h,
    double& scale,
    bool cachePixbuf)
{
    MyMutex::MyLock lock(mutex);

    // Auto analysis must not depend on whether the browser happened to finish
    // upgrading an embedded RAW preview before the command was invoked.
    if (cfs.thumbImgType == CacheImageData::QUICK_THUMBNAIL) {
        return upgradeThumbImageLocked(pparams, h, scale, true, cachePixbuf);
    }

    return processThumbImageLocked(pparams, h, scale, cachePixbuf, /*allowPersistedRender=*/false);
}

std::vector<rtengine::IImage8*> Thumbnail::processFullThumbBatch(
    const std::vector<rtengine::procparams::ProcParams>& frames,
    int h,
    std::function<bool()> cancelled)
{
    std::vector<rtengine::IImage8*> images;
    images.reserve(frames.size());

    // processFullThumbImage per frame reads the base thumbnail back from the
    // cache for every frame, and for an embedded-preview entry develops the
    // RAW again each time. Here the base is obtained once and taken out of
    // the entry, so the frames render without holding the entry's mutex and
    // the browser and editor are not kept waiting for the whole set.
    std::unique_ptr<rtengine::Thumbnail> base;
    CacheImageData data;
    {
        MyMutex::MyLock lock(mutex);

        // The strip may have changed while we waited for a thumbnail job.
        // Check before loading a base or developing an embedded RAW.
        if (cancelled && cancelled()) {
            return images;
        }

        if (cfs.thumbImgType == CacheImageData::QUICK_THUMBNAIL) {
            _generateThumbnailImage();
        } else if (!tpp) {
            _loadThumbnail();
        }

        if (!tpp) {
            return images;
        }

        base.reset(tpp);
        tpp = nullptr;
        data = cfs;
    }

    for (const auto& frame : frames) {
        if (cancelled && cancelled()) {
            break;
        }

        double scale = 1.0;
        images.push_back(base->processImage(
            frame, static_cast<rtengine::eSensorType>(data.sensortype), h,
            rtengine::TI_Bilinear, &data, scale));
    }

    return images;
}

std::unique_ptr<rtengine::Imagefloat> Thumbnail::processAnalysisImage(
    const rtengine::procparams::ProcParams& params, int height)
{
    MyMutex::MyLock lock(mutex);
    if (cfs.thumbImgType == CacheImageData::QUICK_THUMBNAIL) {
        _generateThumbnailImage();
    } else if (!tpp) {
        _loadThumbnail(false);
    }
    if (!tpp) {
        return {};
    }
    double scale = 1.0;
    rtengine::Imagefloat* analysis = nullptr;
    std::unique_ptr<rtengine::IImage8> preview(tpp->processImage(
        params, static_cast<rtengine::eSensorType>(cfs.sensortype), height,
        rtengine::TI_Bilinear, &cfs, scale, false, false, &analysis));
    releaseLoadedBase_();
    return std::unique_ptr<rtengine::Imagefloat>(analysis);
}

std::unique_ptr<rtengine::Imagefloat> Thumbnail::processCachedAnalysisImage(
    const rtengine::procparams::ProcParams& params, int height)
{
    CacheImageData data;
    {
        if (!mutex.trylock()) return {};
        struct Unlock { MyMutex& mutex; ~Unlock() { mutex.unlock(); } } unlock{mutex};
        if (cfs.thumbImgType != CacheImageData::FULL_THUMBNAIL) return {};
        data = cfs;
    }
    // Read a private cache copy: recommendation work never upgrades a RAW or
    // monopolizes the thumbnail object used by the filmstrip and editor.
    rtengine::Thumbnail thumbnail;
    thumbnail.isRaw = data.format == static_cast<int>(FT_Raw);
    if (!thumbnail.readData(getCacheFileName("data", ".txt"))
        || !thumbnail.readImageFile(getCacheFileName("images", ".rtti"))) return {};
    thumbnail.readEmbProfile(getCacheFileName("embprofiles", ".icc"));
    thumbnail.init();
    float ratio = 1;
    const int width = thumbnail.getImageWidth(params, height, ratio);
    if (width > 384) height = std::max(8, height * 384 / width);
    double scale = 1;
    rtengine::Imagefloat* analysis = nullptr;
    std::unique_ptr<rtengine::IImage8> preview(thumbnail.processImage(params,
        static_cast<rtengine::eSensorType>(data.sensortype), height,
        rtengine::TI_Bilinear, &data, scale, false, false, &analysis));
    return std::unique_ptr<rtengine::Imagefloat>(analysis);
}

rtengine::IImage8* Thumbnail::upgradeThumbImageLocked (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool forceUpgrade, bool cachePixbuf)
{
    if ( cfs.thumbImgType != CacheImageData::QUICK_THUMBNAIL && !forceUpgrade ) {
        return nullptr;
    }

    _generateThumbnailImage();

    if (!tpp) {
        return nullptr;
    }

    // The base image still has to be generated once (it flips the entry out
    // of QUICK; skipping it makes the browser re-request the upgrade on every
    // draw), but what is shown is the editor's render when it matches. Forced
    // upgrades are for analysis, which wants the real pipeline output.
    if (!forceUpgrade) {
        if (rtengine::IImage8* persisted = loadPersistedRenderLocked(pparams, h, scale)) {
            if (cachePixbuf && persisted->getData()) {
                const int pixW = persisted->getWidth();
                const int pixH = persisted->getHeight();
                cachedPixbuf_ = Gdk::Pixbuf::create_from_data(
                    persisted->getData(), Gdk::COLORSPACE_RGB, false, 8, pixW, pixH, pixW * 3)->copy();
                cachedPixbufScale_ = 1.0 / scale;
            }

            releaseLoadedBase_();
            return persisted;
        }
    }

    // rtengine::IImage8* image = tpp->processImage (pparams, h, rtengine::TI_Bilinear, cfs.getCamera(), cfs.focalLen, cfs.focalLen35mm, cfs.focusDist, cfs.shutter, cfs.fnumber, cfs.iso, cfs.expcomp,  scale );
    rtengine::IImage8* image = tpp->processImage (pparams, static_cast<rtengine::eSensorType>(cfs.sensortype), h, rtengine::TI_Bilinear, &cfs, scale );
    tpp->getDimensions(lastW, lastH, lastScale);

    if (cachePixbuf && image) {
        int pixW = image->getWidth(), pixH = image->getHeight();
        if (pixW > 0 && pixH > 0 && image->getData()) {
            auto pb = Gdk::Pixbuf::create_from_data(
                image->getData(), Gdk::COLORSPACE_RGB, false, 8, pixW, pixH, pixW * 3);
            cachedPixbuf_ = pb->copy();
            cachedPixbufScale_ = tw > 0 ? static_cast<double>(tw) / pixW : scale;
        }
    }

    releaseLoadedBase_();
    return image;
}

rtengine::IImage8* Thumbnail::upgradeThumbImage (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool forceUpgrade, bool cachePixbuf)
{
    MyMutex::MyLock lock(mutex);
    return upgradeThumbImageLocked(pparams, h, scale, forceUpgrade, cachePixbuf);
}

rtengine::IImage8* Thumbnail::upgradeThumbImage (int h, double& scale, bool forceUpgrade, rtengine::procparams::CropParams* crop, bool cachePixbuf)
{
    MyMutex::MyLock lock(mutex);
    const auto& pparams = getProcParamsU();
    if (crop) {
        *crop = pparams.crop;
    }
    return upgradeThumbImageLocked(pparams, h, scale, forceUpgrade, cachePixbuf);
}

void Thumbnail::generateExifDateTimeStrings () const
{
    if (exifDateTimeStringsValid_) {
        return;
    }

    exifDateTimeStringsValid_ = true;

    const auto& options = App::get().options();
    if (cfs.timeValid) {
        std::string dateFormat = options.dateFormat;
        std::ostringstream ostr;
        bool spec = false;

        for (size_t i = 0; i < dateFormat.size(); i++)
            if (spec && dateFormat[i] == 'y') {
                ostr << cfs.year;
                spec = false;
            } else if (spec && dateFormat[i] == 'm') {
                ostr << (int)cfs.month;
                spec = false;
            } else if (spec && dateFormat[i] == 'd') {
                ostr << (int)cfs.day;
                spec = false;
            } else if (dateFormat[i] == '%') {
                spec = true;
            } else {
                ostr << (char)dateFormat[i];
                spec = false;
            }

        ostr << " " << (int)cfs.hour;
        ostr << ":" << std::setw(2) << std::setfill('0') << (int)cfs.min;
        ostr << ":" << std::setw(2) << std::setfill('0') << (int)cfs.sec;

        dateTimeString = ostr.str ();
        dateTime = Glib::DateTime::create_local(cfs.year, cfs.month, cfs.day,
                                                cfs.hour, cfs.min, cfs.sec);
    }

    if (!dateTime.gobj() || !cfs.timeValid) {
        dateTimeString = "";
        dateTime = Glib::DateTime::create_now_utc(0);
    }

    if (!cfs.exifValid) {
        exifString = "";
        return;
    }

    exifString = Glib::ustring::compose ("f/%1 %2s %3%4 %5mm", Glib::ustring(rtengine::FramesData::apertureToString(cfs.fnumber)), Glib::ustring(rtengine::FramesData::shutterToString(cfs.shutter)), M("QINFO_ISO"), cfs.iso, Glib::ustring::format(std::setw(3), std::fixed, std::setprecision(2), cfs.focalLen));

    if (options.fbShowExpComp && cfs.expcomp != "0.00" && !cfs.expcomp.empty()) { // don't show exposure compensation if it is 0.00EV;old cache files do not have ExpComp, so value will not be displayed.
        exifString = Glib::ustring::compose ("%1 %2EV", exifString, cfs.expcomp);    // append exposure compensation to exifString
    }
}

void Thumbnail::invalidateExifDateTimeStrings () const
{
    exifDateTimeStringsValid_ = false;
}

const Glib::ustring& Thumbnail::getExifString () const
{
    generateExifDateTimeStrings();
    return exifString;
}

const Glib::ustring& Thumbnail::getDateTimeString () const
{
    generateExifDateTimeStrings();
    return dateTimeString;
}

const Glib::DateTime& Thumbnail::getDateTime () const
{
    generateExifDateTimeStrings();
    return dateTime;
}

void Thumbnail::getAutoWB (double& temp, double& green, double equal, rtengine::StandardObserver observer, double tempBias)
{
    if (cfs.redAWBMul != -1.0) {
        rtengine::ColorTemp ct(cfs.redAWBMul, cfs.greenAWBMul, cfs.blueAWBMul, equal, observer);
        temp = ct.getTemp();
        green = ct.getGreen();
    } else {
        temp = green = -1.0;
    }
}


ThFileType Thumbnail::getType () const
{

    return (ThFileType) cfs.format;
}

int Thumbnail::infoFromImage (const Glib::ustring& fname)
{
    return infoFromImage(fname, cfs);
}

int Thumbnail::infoFromImage(const Glib::ustring &fname, CacheImageData &cfs)
{
    std::unique_ptr<rtengine::FramesMetaData> idata(rtengine::FramesMetaData::fromFile (fname));

    if (!idata) {
        return 0;
    }

    return populateCacheInfoFromMetadata(fname, cfs, *idata);
}

/*
 * Read all thumbnail's data from the cache; build and save them if doesn't exist - NON PROTECTED
 * This includes:
 *  - image's bitmap (*.rtti)
 *  - auto exposure's histogram (full thumbnail only)
 *  - embedded profile (full thumbnail only)
 *  - LiveThumbData section of the data file
 */
void Thumbnail::releaseLoadedBase_()
{
    // Caller holds mutex. Under a BaseHold the loaded cache stays for the
    // next render of the same photo.
    if (baseHoldDepth_ == 0) {
        delete tpp;
        tpp = nullptr;
    }
}

Thumbnail::BaseHold::BaseHold(Thumbnail* thumbnail) : thumbnail_(thumbnail)
{
    if (thumbnail_) {
        MyMutex::MyLock lock(thumbnail_->mutex);
        ++thumbnail_->baseHoldDepth_;
    }
}

Thumbnail::BaseHold::~BaseHold()
{
    if (thumbnail_) {
        MyMutex::MyLock lock(thumbnail_->mutex);
        if (--thumbnail_->baseHoldDepth_ == 0) {
            delete thumbnail_->tpp;
            thumbnail_->tpp = nullptr;
        }
    }
}

void Thumbnail::_loadThumbnail(bool firstTrial)
{

    tw = -1;
    th = App::get().options().maxThumbnailHeight;
    delete tpp;
    tpp = new rtengine::Thumbnail ();
    tpp->isRaw = (cfs.format == (int) FT_Raw);

    // load supplementary data
    bool succ = tpp->readData(getCacheFileName ("data", ".txt"));

    if (succ) {
        tpp->getAutoWBMultipliers(cfs.redAWBMul, cfs.greenAWBMul, cfs.blueAWBMul);
    }

    // thumbnail image
    if (succ) {
        const Glib::ustring imageCacheName = getCacheFileName("images", ".rtti");
        bool imageCachePresent = false;
        const bool imageCachePresenceKnown = cachemgr->getKnownFilePresence(imageCacheName, imageCachePresent);
        succ = (!imageCachePresenceKnown || imageCachePresent)
            && tpp->readImageFile(imageCacheName);
    }

    if (!succ && firstTrial) {
        _generateThumbnailImage ();

        if (cfs.supported) {
            _loadThumbnail (false);
        }

        if (!tpp) {
            return;
        }
    } else if (!succ) {
        delete tpp;
        tpp = nullptr;
        return;
    }

    if ( cfs.thumbImgType == CacheImageData::FULL_THUMBNAIL ) {
        // load embedded profile
        const Glib::ustring embProfileName = getCacheFileName("embprofiles", ".icc");
        bool embProfilePresent = false;
        const bool embProfilePresenceKnown = cachemgr->getKnownFilePresence(embProfileName, embProfilePresent);
        if (!embProfilePresenceKnown || embProfilePresent) {
            tpp->readEmbProfile(embProfileName);
        }

        tpp->init ();
    }

    if (!initial_) {
        tw = tpp->getImageWidth (getProcParamsU(), th, imgRatio);    // this might return 0 if image was just building
    }
    layoutSize_.publish(tw, th, imgRatio);
}

/*
 * Save thumbnail's data to the cache - NON PROTECTED
 * This includes:
 *  - image's bitmap (*.rtti)
 *  - auto exposure's histogram (full thumbnail only)
 *  - embedded profile (full thumbnail only)
 *  - LiveThumbData section of the data file
 */
void Thumbnail::_saveThumbnail (bool saveLiveThumbData)
{

    if (!tpp) {
        return;
    }

    const Glib::ustring imageCacheName = getCacheFileName ("images", ".rtti");
    cachemgr->noteCacheFileWritten(imageCacheName);
    g_remove (imageCacheName.c_str ());

    // save thumbnail image
    tpp->writeImageFile (imageCacheName);
    cachemgr->noteCacheFileWritten(imageCacheName);

    // save embedded profile
    const Glib::ustring embProfileName = getCacheFileName ("embprofiles", ".icc");
    cachemgr->noteCacheFileWritten(embProfileName);
    tpp->writeEmbProfile (embProfileName);
    cachemgr->noteCacheFileWritten(embProfileName);

    if (saveLiveThumbData) {
        // save supplementary data
        const Glib::ustring cacheDataName = getCacheFileName ("data", ".txt");
        cachemgr->noteCacheFileWritten(cacheDataName);
        tpp->writeData (cacheDataName);
        cachemgr->noteCacheFileWritten(cacheDataName);
    }
}

/*
 * Save thumbnail's data to the cache - MUTEX PROTECTED
 * This includes:
 *  - image's bitmap (*.rtti)
 *  - auto exposure's histogram (full thumbnail only)
 *  - embedded profile (full thumbnail only)
 *  - LiveThumbData section of the data file
 */
void Thumbnail::saveThumbnail ()
{
    MyMutex::MyLock lock(mutex);
    _saveThumbnail();
}

/*
 * Update the cached files
 *  - updatePParams==true (default)        : write the procparams file (sidecar or cache, depending on the options)
 *  - updateCacheImageData==true (default) : write the CacheImageData values in the cache folder,
 *                                           i.e. some General, DateTime, ExifInfo, File info and ExtraRawInfo,
 */
void Thumbnail::updateCache (bool updatePParams, bool updateCacheImageData)
{
    updateProcParamsProperties();

    if (updatePParams && pparamsValid) {
        const auto& options = App::get().options();
        const Glib::ustring fileProfileName = options.saveParamsFile ? fname + App::PARAM_FILE_EXTENSION : "";
        const Glib::ustring cacheProfileName = options.saveParamsCache ? getCacheFileName ("profiles", App::PARAM_FILE_EXTENSION) : "";
        if (!fileProfileName.empty()) {
            cachemgr->noteCacheFileWritten(fileProfileName);
        }
        if (!cacheProfileName.empty()) {
            cachemgr->noteCacheFileWritten(cacheProfileName);
        }
        const int failures = pparams->save (
            fileProfileName,
            cacheProfileName,
            true
        );
        if (!fileProfileName.empty()) {
            cachemgr->noteCacheFileWritten(fileProfileName);

            if (!(failures & 1)) {
                ownSidecarDigest_ = sidecarDigest(fileProfileName);
                sidecarRevision_ = paramsRevision_;
            }
        }
        if (!cacheProfileName.empty()) {
            cachemgr->noteCacheFileWritten(cacheProfileName);
            if (!(failures & 2)) {
                cacheRevision_ = paramsRevision_;
            }
        }
        // The thumbnail lock spans serialization and publication. A later edit
        // advances the revision and marks it pending under the same lock.
        profileErrors_ = failures;
        pendingParamsFlush_ = failures || (!fileProfileName.empty() && sidecarRevision_ != paramsRevision_)
            || (!cacheProfileName.empty() && cacheRevision_ != paramsRevision_);
    }

    if (updateCacheImageData) {
        // Mirror the flag on the writer, not while cfs.save may be reading it.
        if (properties.pick.edited) {
            cfs.pickLabel = properties.pick;
        }
        const Glib::ustring cacheDataName = getCacheFileName ("data", ".txt");
        cachemgr->noteCacheFileWritten(cacheDataName);
        cfs.save (cacheDataName);
        cachemgr->noteCacheFileWritten(cacheDataName);

        // Write-through to the global selects index so cross-folder discovery
        // stays complete without rescanning.
        SelectsIndex::getInstance().note(fname, getRank(), getPick(), getColorLabel());
    }

    if (updatePParams && pparamsValid) {
        saveMetadata();
    }

    saveXMPSidecarProperties();

}

Thumbnail::~Thumbnail ()
{
    mutex.lock();

    delete [] lastImg;
    delete tpp;
    mutex.unlock();
}

Glib::ustring Thumbnail::getCacheFileName (const Glib::ustring& subdir, const Glib::ustring& fext) const
{
    return cachemgr->getCacheFileNameForBase (subdir, cacheBaseName_, fext);
}

void Thumbnail::setFileName (const Glib::ustring &fn)
{

    fname = fn;
    cfs.md5 = ::getMD5 (fname);
    cacheBaseName_ = Glib::path_get_basename(fname) + "." + cfs.md5;
}

int Thumbnail::getRank() const
{
    return properties.rank;
}

void Thumbnail::setRank(int rank)
{
    properties.rank = rank;
}

int Thumbnail::getColorLabel() const
{
    return properties.color;
}

void Thumbnail::setColorLabel(int colorlabel)
{
    properties.color = colorlabel;
}

bool Thumbnail::getTrashed() const
{
    return properties.trashed;
}

void Thumbnail::setTrashed(bool trashed)
{
    properties.trashed = trashed;
}

int Thumbnail::getPick() const
{
    return properties.pick;
}

void Thumbnail::setPick(int pick)
{
    properties.pick = pick;
}

void Thumbnail::addThumbnailListener (ThumbnailListener* tnl)
{

    increaseRef();
    listeners.push_back (tnl);
}

void Thumbnail::removeThumbnailListener (ThumbnailListener* tnl)
{

    std::vector<ThumbnailListener*>::iterator f = std::find (listeners.begin(), listeners.end(), tnl);

    if (f != listeners.end()) {
        listeners.erase (f);
        decreaseRef();
    }
}

bool Thumbnail::removeThumbnailListenerNoRelease (ThumbnailListener* tnl)
{
    std::vector<ThumbnailListener*>::iterator f = std::find (listeners.begin(), listeners.end(), tnl);

    if (f == listeners.end()) {
        return false;
    }

    listeners.erase(f);
    return true;
}

// Calculates the standard filename for the automatically named batch result
// and opens it in OS default viewer
// destination: 1=Batch conf. file; 2=batch out dir; 3=RAW dir
// Return: Success?
bool Thumbnail::openDefaultViewer(int destination)
{

#ifdef _WIN32
    Glib::ustring openFName;

    const auto& options = App::get().options();
    if (destination == 1) {
        openFName = Glib::ustring::compose ("%1.%2", BatchQueue::calcAutoFileNameBase(fname), options.saveFormatBatch.format);

        if (Glib::file_test (openFName, Glib::FILE_TEST_EXISTS)) {
            wchar_t *wfilename = (wchar_t*)g_utf8_to_utf16 (openFName.c_str(), -1, NULL, NULL, NULL);
            ShellExecuteW(NULL, L"open", wfilename, NULL, NULL, SW_SHOWMAXIMIZED );
            g_free(wfilename);
        } else {
            printf("%s not found\n", openFName.data());
            return false;
        }
    } else {
        openFName = destination == 3 ? fname
                    : Glib::ustring::compose ("%1.%2", BatchQueue::calcAutoFileNameBase(fname), options.saveFormatBatch.format);

        printf("Opening %s\n", openFName.c_str());

        if (Glib::file_test (openFName, Glib::FILE_TEST_EXISTS)) {
            // Output file exists, so open explorer and select output file
            wchar_t* org = (wchar_t*)g_utf8_to_utf16 (Glib::ustring::compose("/select,\"%1\"", openFName).c_str(), -1, NULL, NULL, NULL);
            wchar_t* par = new wchar_t[wcslen(org) + 1];
            wcscpy(par, org);

            // In this case the / disturbs
            wchar_t* p = par + 1; // skip the first backslash

            while (*p != 0) {
                if (*p == L'/') {
                    *p = L'\\';
                }

                p++;
            }

            ShellExecuteW(NULL, L"open", L"explorer.exe", par, NULL, SW_SHOWNORMAL );

            delete[] par;
            g_free(org);
        } else if (Glib::file_test (Glib::path_get_dirname(openFName), Glib::FILE_TEST_EXISTS)) {
            // Out file does not exist, but directory
            wchar_t *wfilename = (wchar_t*)g_utf8_to_utf16 (Glib::path_get_dirname(openFName).c_str(), -1, NULL, NULL, NULL);
            ShellExecuteW(NULL, L"explore", wfilename, NULL, NULL, SW_SHOWNORMAL );
            g_free(wfilename);
        } else {
            printf("File and dir not found\n");
            return false;
        }
    }

    return true;

#else
    const auto& options = App::get().options();
    const Glib::ustring path = destination == 3 ? fname
        : Glib::ustring::compose("%1.%2", BatchQueue::calcAutoFileNameBase(fname), options.saveFormatBatch.format);
    const bool fileExists = Glib::file_test(path, Glib::FILE_TEST_IS_REGULAR);
    const auto folder = Glib::path_get_dirname(path);
    if (destination == 1 ? !fileExists : !Glib::file_test(folder, Glib::FILE_TEST_IS_DIR)) {
        return false;
    }

    try {
#ifdef __APPLE__
        // A separate argv preserves spaces and punctuation in filenames.
        std::vector<std::string> args{"/usr/bin/open"};
        if (destination != 1 && fileExists) {
            args.emplace_back("-R");
        }
        args.emplace_back("--");
        args.emplace_back(fileExists ? path.raw() : folder);
        Glib::spawn_async("", args);
#else
        // GIO chooses the file manager or MIME handler for the desktop.
        const auto target = Gio::File::create_for_path(destination == 1 ? path.raw() : folder);
        Gio::AppInfo::launch_default_for_uri_async(target->get_uri());
#endif
        return true;
    } catch (const Glib::Error& error) {
        if (options.rtSettings.verbose) {
            std::fprintf(stderr, "Could not open %s: %s\n", path.c_str(), error.what().c_str());
        }
        return false;
    }
#endif

}

bool Thumbnail::imageLoad(bool loading)
{
    MyMutex::MyLock lock(mutex);
    bool previous = imageLoading;

    if( loading && !previous ) {
        imageLoading = true;
        return true;
    } else if( !loading ) {
        imageLoading = false;
    }

    return false;
}

void Thumbnail::getCamWB(double& temp, double& green, rtengine::StandardObserver observer) const
{
    if (tpp) {
        tpp->getCamWB  (temp, green, observer);
    } else {
        temp = green = -1.0;
    }
}

void Thumbnail::loadProperties()
{
    properties = Properties();

    const auto& options = App::get().options();
    bool needMetadataRank = true;
    bool needMetadataColor = true;

    // update rank and color from procparams or xmp sidecar
    // load trash from procparams
    if (pparamsValid) {
        if (options.thumbnailRankColorMode == Options::ThumbnailPropertyMode::PROCPARAMS) {
            if (pparams->rank >= 0) {
                properties.rank.value = pparams->rank;
                needMetadataRank = false;
            }
        }

        properties.trashed.value = pparams->inTrash;
        properties.color.value = pparams->colorlabel;
        properties.pick.value = pparams->pickLabel;
        needMetadataColor = false;
    } else {
        // No procparams (yet) — the pick flag still round-trips through the
        // cache image data written by setPick()/updateCache().
        properties.pick.value = cfs.pickLabel;
    }

    const bool sidecarPresenceKnown =
        rtengine::settings->metadata_xmp_sync != rtengine::Settings::MetadataXmpSync::NONE;
    const bool shouldLoadXmpSidecar =
        options.thumbnailRankColorMode == Options::ThumbnailPropertyMode::XMP
        && (!sidecarPresenceKnown || !cfs.xmpSidecarMd5.empty());

    if (shouldLoadXmpSidecar) {
        try {
            auto xmp = rtengine::Exiv2Metadata::getXmpSidecar(fname);
            int rank = 0, color = 0;
            if (getRankFromXmp(xmp, rank)) {
                properties.rank.value = rank;
                needMetadataRank = false;
            }
            if (getColorFromXmp(xmp, color)) {
                properties.color.value = color;
                needMetadataColor = false;
            }
        } catch (std::exception &exc) {
            std::cerr << "ERROR loading thumbnail properties data from "
                      << rtengine::Exiv2Metadata::xmpSidecarPath(fname)
                      << ": " << exc.what() << std::endl;
        }
    }

    if (needMetadataRank || needMetadataColor) {
        int metadataRank = properties.rank.value;
        int metadataColor = properties.color.value;
        getRankAndColorFromMetadata(
            cfs, fname, metadataRank, metadataColor, nullptr, nullptr);
        if (needMetadataRank) {
            properties.rank.value = metadataRank;
        }
        if (needMetadataColor) {
            properties.color.value = metadataColor;
        }
    }
}

void Thumbnail::updateProcParamsProperties(bool forceUpdate)
{
    if (!(properties.edited() || forceUpdate)) {
        return;
    }

    // The fields below are written into *pparams; it no longer holds a pure
    // materialized default.
    defaultsSource_ = nullptr;

    if ((properties.trashed.edited || forceUpdate) && properties.trashed != pparams->inTrash) {
        pparams->inTrash = properties.trashed;
        pparamsValid = true;
    }

    if ((properties.pick.edited || forceUpdate) && properties.pick != pparams->pickLabel) {
        pparams->pickLabel = properties.pick;
        pparamsValid = true;
    }

    const rtengine::MemoizingSupplier<Exiv2::XmpData> getXmpSidecar([this]() {
        return rtengine::Exiv2Metadata::getXmpSidecar(fname);
    });

    const auto& options = App::get().options();

    // save procparams rank and color also when options.thumbnailRankColorMode == Options::ThumbnailPropertyMode::XMP
    // so they'll be kept in sync
    // Rank can be -1 to prioritize the rank in the metadata. If the metadata
    // rank doesn't exist, it is interpreted as 0.
    const int rank = properties.rank.value.load();
    const bool explicitClear = properties.rank.edited && rank == 0 && pparams->rank < 0;
    if (explicitClear || ((properties.rank.edited || forceUpdate) &&
        rtengine::LIM(rank, 0, 5) != rtengine::LIM(pparams->rank, 0, 5))) {
        pparams->rank = rank;
        if (!forceUpdate) {
            pparamsValid = true;
        }
        else if (!pparamsValid && forceUpdate) {
            // When force-updating, the processing parameters' rank needs not be
            // used if the embedded rank is the same.
            int initial_rank = 0;
            bool has_initial_rank = getRankFromXmpOrMetadata(
                options, getXmpSidecar(), cfs, fname, initial_rank);
            if (!has_initial_rank || properties.rank != initial_rank) {
                pparamsValid = true;
            }
        }
    }

    if ((properties.color.edited || forceUpdate) && properties.color != pparams->colorlabel) {
        pparams->colorlabel = properties.color;
        if (!forceUpdate) {
            pparamsValid = true;
        }
        else if (!pparamsValid && forceUpdate) {
            // When force-updating, the processing parameters' color label needs
            // not be used if the embedded color label is the same.
            int initial_color = 0;
            bool has_initial_color = getColorFromXmpOrNone(
                options, getXmpSidecar(), fname, initial_color);
            if (!has_initial_color || properties.color != initial_color) {
                pparamsValid = true;
            }
        }
    }
}

void Thumbnail::saveXMPSidecarProperties()
{
    if (!properties.edited()) {
        return;
    }

    if (App::get().options().thumbnailRankColorMode != Options::ThumbnailPropertyMode::XMP) {
        return;
    }

    auto fn = rtengine::Exiv2Metadata::xmpSidecarPath(fname);
    try {
        auto xmp = rtengine::Exiv2Metadata::getXmpSidecar(fname);
        if (properties.rank.edited) {
            xmp["Xmp.xmp.Rating"] = std::to_string(properties.rank);
        }
        if (properties.color.edited) {
            xmp["Xmp.xmp.Label"] = rtengine::FramesData::xmp_color2label(properties.color);
        }

        rtengine::Exiv2Metadata meta;
        meta.xmpData() = std::move(xmp);
        meta.saveToXmp(fn);
    } catch (std::exception &exc) {
        std::cerr << "ERROR saving thumbnail properties data to " << fn
                  << ": " << exc.what() << std::endl;
    }
}

void Thumbnail::saveMetadata()
{
    const auto& options = App::get().options();
    if (options.rtSettings.metadata_xmp_sync != rtengine::Settings::MetadataXmpSync::READ_WRITE) {
        return;
    }

    if (pparams->metadata.exif.empty() && pparams->metadata.iptc.empty()) {
        return;
    }

    auto fn = rtengine::Exiv2Metadata::xmpSidecarPath(fname);
    try {
        auto xmp = rtengine::Exiv2Metadata::getXmpSidecar(fname);
        rtengine::Exiv2Metadata meta;
        meta.xmpData() = std::move(xmp);
        meta.setExif(pparams->metadata.exif);
        meta.setIptc(pparams->metadata.iptc);
        meta.saveToXmp(fn);
        if (options.rtSettings.verbose) {
            std::cout << "saved edited metadata for " << fname << " to "
                      << fn << std::endl;
        }
    } catch (std::exception &exc) {
        std::cerr << "ERROR saving metadata for " << fname << " to " << fn
                  << ": " << exc.what() << std::endl;
    }
}
void Thumbnail::getSpotWB(int x, int y, int rect, double& temp, double& green)
{
    if (tpp) {
        tpp->getSpotWB (getProcParams(), x, y, rect, temp, green);
    } else {
        temp = green = -1.0;
    }
}

bool Thumbnail::applyAutoExp (rtengine::procparams::ProcParams& pparams)
{
    // Match the engine gate before locking or loading a cached thumbnail.
    if (!pparams.toneCurve.autoexp) {
        return false;
    }
    MyMutex::MyLock lock(mutex);
    const bool loadedForAutoExposure = !tpp;
    if (loadedForAutoExposure) {
        _loadThumbnail();
    }

    bool metered = false;
    if (tpp) {
        metered = tpp->applyAutoExp (pparams);
    }

    if (loadedForAutoExposure) {
        releaseLoadedBase_();
    }

    return metered;
}

const CacheImageData* Thumbnail::getCacheImageData() const
{
    return &cfs;
}

std::string Thumbnail::getMD5() const
{
    return cfs.md5;
}

bool Thumbnail::isQuick() const
{
    return cfs.thumbImgType == CacheImageData::QUICK_THUMBNAIL;
}

bool Thumbnail::isPParamsValid() const
{
    return pparamsValid;
}
