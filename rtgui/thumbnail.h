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

#include <functional>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <glibmm/ustring.h>
#include <glibmm/datetime.h>
#include <gdkmm/pixbuf.h>

#include "cacheimagedata.h"
#include "threadutils.h"
#include "thumbnaillistener.h"
#include "thumbnailsizesnapshot.h"

namespace rtengine
{
class Thumbnail;
class Imagefloat;

namespace procparams
{

class ProcParams;

}

}
class CacheManager;

struct ParamsEdited;

class Thumbnail
{

    MyMutex         mutex;
    // Lifetime bookkeeping must not wait for decode/processing or disk IO.
    MyMutex         refMutex_;

    Glib::ustring   fname;              // file name corresponding to the thumbnail
    CacheImageData  cfs;                // cache entry corresponding to the thumbnail
    Glib::ustring   cacheBaseName_;     // basename.md5 used for cache files
    CacheManager*   cachemgr;           // parent
    int             ref;                // variable for reference counting
    int             enqueueNumber;      // the number of instances in the batch queue corresponding to this thumbnail

    // if the thumbnail is in processed mode, this class holds its data:
    rtengine::Thumbnail* tpp;
    // > 0 while a BaseHold is alive: renders keep tpp instead of freeing it.
    int baseHoldDepth_ = 0;
    void releaseLoadedBase_();
    int             tw, th;             // dimensions of timgdata (it stores tpp->width and tpp->height in processed mode for simplicity)
    float           imgRatio;           // hack to avoid rounding error
    ThumbnailSizeSnapshot layoutSize_;
//  double          scale;              // portion of the sizes of the processed thumbnail image and the full scale image

    const std::unique_ptr<rtengine::procparams::ProcParams>      pparams;
    // Browser filters and flagging check validity without waiting for a
    // thumbnail render. The parameters themselves still need mutex.
    std::atomic<bool> pparamsValid;
    // RAM params are ahead of the sidecar/cache on disk. Set by
    // setProcParams(..., updateCacheNow=false), cleared by a successful profile update
    // write. The editor syncs edited params into the thumbnail RAM-only after
    // every render, so "params match" alone must never be read as "disk is
    // up to date".
    std::atomic<int> profileErrors_{0};
    unsigned long long paramsRevision_ = 0, sidecarRevision_ = 0, cacheRevision_ = 0;
    bool            pendingParamsFlush_ = false;
    // For unedited files getProcParamsU() materializes the default profile
    // into *pparams. That full ProcParams copy (+ WB lookup) used to run on
    // every call — several times per file during a folder load. Remember what
    // was materialized; any other write to *pparams must clear the source.
    const rtengine::procparams::ProcParams* defaultsSource_ = nullptr;
    unsigned        defaultsGeneration_ = 0;
    // Content digest of the sidecar as we last wrote it, so the directory
    // monitor can tell our own writes (and sync tools re-touching the same
    // bytes) from a real edit by another program.
    std::string     ownSidecarDigest_;
    bool            imageLoading;

    // these are the data of the result image of the last getthumbnailimage  call (for caching purposes)
    unsigned char*  lastImg;            // pointer to the processed and scaled base ImageIO image
    int             lastW;              // non rotated width of the cached ImageIO image
    int             lastH;              // non rotated height of the cached ImageIO image
    double          lastScale;          // scale of the cached ImageIO image

    // exif & date/time strings
    mutable Glib::ustring   exifString;
    mutable Glib::ustring   dateTimeString;
    mutable Glib::DateTime  dateTime;
    mutable bool            exifDateTimeStringsValid_ = false;

    // Cached low-res pixbuf for instant editor preview on image switch
    Glib::RefPtr<Gdk::Pixbuf> cachedPixbuf_;
    double cachedPixbufScale_ = 1.0;

    // The editor's own full-frame render, waiting to be written to the
    // "renders" cache once the params it was made with are on disk. It is
    // the only thumbnail source that carries every tool (local adjustments,
    // AI masks, object removal, light effects, ...).
    Glib::RefPtr<Gdk::Pixbuf> editorRender_;
    std::unique_ptr<rtengine::procparams::ProcParams> editorRenderParams_;
    int             editorRenderFullW_ = 0;
    int             editorRenderFullH_ = 0;

    // Loads the persisted editor render when it was made from exactly the
    // look on disk and `pp` is that look; nullptr otherwise. Mutex held.
    rtengine::IImage8* loadPersistedRenderLocked (const rtengine::procparams::ProcParams& pp, int h, double& scale);
    Glib::RefPtr<Gdk::Pixbuf> loadPersistedRenderPixbufLocked (const rtengine::procparams::ProcParams& pp, int& fullW, int& fullH);
    Glib::RefPtr<Gdk::Pixbuf> loadCachedPreviewLocked(int h, double& scale, bool usePersisted);
    double editorScaleLocked(const Glib::RefPtr<Gdk::Pixbuf>& pixbuf, double fallback) const;
    Glib::ustring   profileFileOfRecord () const;

    bool            initial_;

    // Properties holds values and edited states for rank, color and trashed
    struct Properties {
        template <class T> struct Property {
            // GTK updates the displayed flag while the serial writer may
            // still be reading it. Do not wait on the disk/render mutex.
            std::atomic<T> value;
            std::atomic<bool> edited;
            Property(T v): value(v), edited(false) {}
            Property& operator=(const Property& other)
            {
                value = other.value.load();
                edited = other.edited.load();
                return *this;
            }
            Property& operator=(T v)
            {
                value = v;
                edited = true;
                return *this;
            }
            operator T() const { return value; }
        };
        Property<int> rank;
        Property<int> color;
        Property<bool> trashed;
        Property<int> pick;

        explicit Properties(int r=0, int c=0, bool t=false, int p=0):
            rank(r), color(c), trashed(t), pick(p) {}
        bool edited() const { return rank.edited || color.edited || trashed.edited || pick.edited; }
    };
    Properties properties;

    // vector of listeners
    std::vector<ThumbnailListener*> listeners;

    void            _loadThumbnail (bool firstTrial = true);
    void            _saveThumbnail (bool saveLiveThumbData = true);
    void            _generateThumbnailImage ();
    void            initCachedThumbnailSize ();
    rtengine::IImage8* processThumbImageLocked (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool cachePixbuf, bool allowPersistedRender = true);
    rtengine::IImage8* upgradeThumbImageLocked (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool forceUpgrade, bool cachePixbuf);
    int             infoFromImage (const Glib::ustring& fname);
    void            generateExifDateTimeStrings () const;
    void            invalidateExifDateTimeStrings () const;

    Glib::ustring    getCacheFileName (const Glib::ustring& subdir, const Glib::ustring& fext) const;

    void saveMetadata();
    void loadProperties();
    void updateProcParamsProperties(bool forceUpdate = false);
    void saveXMPSidecarProperties();

public:
    // Keeps the photo's cached thumbnail data loaded across several renders
    // (Auto Edit's analysis, metering, checks), which each read it from disk
    // and decompressed it again. Released when the last hold ends.
    class BaseHold
    {
    public:
        explicit BaseHold(Thumbnail* thumbnail);
        ~BaseHold();
        BaseHold(const BaseHold&) = delete;
        BaseHold& operator=(const BaseHold&) = delete;
    private:
        Thumbnail* thumbnail_;
    };

public:
    Thumbnail (CacheManager* cm, const Glib::ustring& fname, CacheImageData* cf, const Glib::ustring& cacheBaseName);
    Thumbnail (CacheManager* cm, const Glib::ustring& fname, const std::string& md5, const std::string &xmpSidecarMd5, const Glib::ustring& cacheBaseName);
    ~Thumbnail ();

    static int infoFromImage(const Glib::ustring &fname, CacheImageData &cfs);
    static Glib::ustring xmpSidecarPath(const Glib::ustring &imagePath);

    bool              hasProcParams () const;
    const rtengine::procparams::ProcParams& getProcParams ();
    const rtengine::procparams::ProcParams& getProcParamsU ();  // Unprotected version

    // Copy taken while the params mutex is held. Worker threads MUST use this
    // instead of copying getProcParams(): that lock releases before the copy
    // constructor runs, racing GUI-thread setProcParams (heap corruption).
    rtengine::procparams::ProcParams getProcParamsCopy ();

    // Use this to create params on demand for update ; if flaggingMode=true, the procparams is created for a file being flagged (inTrash, rank, colorLabel)
    // persist=false on open returns defaults without marking an untouched file edited.
    // In flagging mode the same defaults become the live profile for the caller's
    // queued write. A custom profile builder always requires an on-disk round trip.
    /** @param ranProfileBuilder if given, set to true only when a custom
      * profile builder actually ran — i.e. when the processing parameters
      * may have changed. Flagging callers use it to avoid re-rendering the
      * thumbnail for a metadata-only change. */
    rtengine::procparams::ProcParams* createProcParamsForUpdate (bool returnParams, bool force, bool flaggingMode = false, bool persist = true, bool* ranProfileBuilder = nullptr);

    void              setProcParams (const rtengine::procparams::ProcParams& pp, ParamsEdited* pe = nullptr, int whoChangedIt = -1, bool updateCacheNow = true, bool resetToDefault = false);
    // Completes a setProcParams(..., updateCacheNow=false) from a worker
    // thread: takes the params mutex and writes sidecar/cache/XMP. Lets the
    // GUI thread hand the (possibly slow) disk I/O to a background thread.
    int profileErrors() const { return profileErrors_.load(); }
    void              flushProcParamsToDisk ();
    // True while the RAM params carry changes the sidecar/cache have not
    // seen yet (a RAM-only setProcParams without a later updateCache).
    bool              hasUnsavedParams ();
    // True when `pp` is already what this thumbnail holds on disk, so writing
    // the sidecar / cache entry / XMP again would be pure I/O for no change.
    bool              procParamsMatch (const rtengine::procparams::ProcParams& pp);
    void              clearProcParams (int whoClearedIt = -1);
    void              loadProcParams (bool resetToDefaults = true);

    // GUI thread, cheap: remembers the editor's settled render of `params`
    // (full-frame, final orientation; fullW/fullH = full image size). Never
    // waits: returns false while a worker holds the thumbnail (a RAW decode
    // can take hundreds of ms). paramsOnDisk reports !hasUnsavedParams().
    bool              trySetEditorRender (const Glib::RefPtr<Gdk::Pixbuf>& render, const rtengine::procparams::ProcParams& params, int fullW, int fullH, bool& paramsOnDisk);
    // Worker thread (JPEG encode + file I/O): writes the remembered render to
    // the cache if its params are what is on disk right now; no-op otherwise.
    void              persistEditorRender ();
    // Worker thread: the persisted editor render at its stored size (up to
    // 1280 px) as a sharp switch placeholder, when it still matches the look
    // on disk. scale = full-size pixels per pixbuf pixel. Not cached in RAM.
    // A positive fallback height allows a browser tile on a cache miss.
    // stillWanted reads only the request's atomics, including under the lock.
    Glib::RefPtr<Gdk::Pixbuf> loadEditorPreview(double& scale, int fallbackHeight,
                                               const std::function<bool()>& stillWanted);
    double tryEditorScale(const Glib::RefPtr<Gdk::Pixbuf>& pixbuf, double fallback);
    // GUI thread. Re-reads the sidecar after it changed on disk (another
    // program, another instance) and notifies listeners when the result
    // differs. Never overrides RAM edits that are still owed a flush, and
    // keeps the current params when the file is unreadable (half-written).
    bool              reloadProcParamsFromDisk ();

    void              notifylisterners_procParamsChanged(int whoChangedIt);

    bool              isQuick() const;
    bool              isPParamsValid() const;
    bool              isRecentlySaved () const;
    void              imageDeveloped ();
    void              imageEnqueued ();
    void              imageRemovedFromQueue ();
    bool              isEnqueued () const;
    bool              isPixelShift () const;
    bool              isHDR () const;

//        unsigned char*  getThumbnailImage (int &w, int &h, int fixwh=1); // fixwh = 0: fix w and calculate h, =1: fix h and calculate w
    rtengine::IImage8* processThumbImage    (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool cachePixbuf = false);
    rtengine::IImage8* processThumbImage    (int h, double& scale, rtengine::procparams::CropParams* crop = nullptr, bool cachePixbuf = false);
    rtengine::IImage8* processFullThumbImage(const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool cachePixbuf = false);
    /// Several looks of the same photo, fully processed, from one load of the
    /// base thumbnail. One image per entry of `frames`, in order (null where a
    /// render failed); the vector is cut short where `cancelled` returned
    /// true. The caller owns the images.
    std::vector<rtengine::IImage8*> processFullThumbBatch(const std::vector<rtengine::procparams::ProcParams>& frames, int h, std::function<bool()> cancelled = {});
    std::unique_ptr<rtengine::Imagefloat> processAnalysisImage(const rtengine::procparams::ProcParams& pparams, int h);
    std::unique_ptr<rtengine::Imagefloat> processCachedAnalysisImage(const rtengine::procparams::ProcParams& pparams, int h);
    Glib::RefPtr<Gdk::Pixbuf> getCachedPixbuf(double& scale) {
        MyMutex::MyLock lock(mutex);
        scale = cachedPixbufScale_;
        return cachedPixbuf_;
    }
    Glib::RefPtr<Gdk::Pixbuf> tryLoadCachedPreviewPixbuf(int h, double& scale);
    void setCachedPixbuf(Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale, bool copyPixbuf = true) {
        MyMutex::MyLock lock(mutex);
        cachedPixbuf_ = pixbuf
            ? (copyPixbuf ? pixbuf->copy() : pixbuf)
            : Glib::RefPtr<Gdk::Pixbuf>();
        cachedPixbufScale_ = scale > 0.0 ? scale : 1.0;
    }
    bool trySetCachedPixbuf(Glib::RefPtr<Gdk::Pixbuf> pixbuf, double scale, bool copyPixbuf = true) {
        if (!mutex.trylock()) {
            return false;
        }

        struct UnlockGuard {
            MyMutex& mutex;
            ~UnlockGuard() { mutex.unlock(); }
        } guard{mutex};

        cachedPixbuf_ = pixbuf
            ? (copyPixbuf ? pixbuf->copy() : pixbuf)
            : Glib::RefPtr<Gdk::Pixbuf>();
        cachedPixbufScale_ = scale > 0.0 ? scale : 1.0;
        return true;
    }
    Glib::RefPtr<Gdk::Pixbuf> tryGetCachedPixbuf(double& scale, bool* lockBusy = nullptr) {
        if (lockBusy) {
            *lockBusy = false;
        }

        if (!mutex.trylock()) {
            if (lockBusy) {
                *lockBusy = true;
            }
            scale = 1.0;
            return {};
        }

        struct UnlockGuard {
            MyMutex& mutex;
            ~UnlockGuard() { mutex.unlock(); }
        } guard{mutex};

        scale = cachedPixbufScale_;
        return cachedPixbuf_;
    }
    rtengine::IImage8* upgradeThumbImage    (const rtengine::procparams::ProcParams& pparams, int h, double& scale, bool forceUpgrade, bool cachePixbuf = false);
    rtengine::IImage8* upgradeThumbImage    (int h, double& scale, bool forceUpgrade, rtengine::procparams::CropParams* crop = nullptr, bool cachePixbuf = false);
    void            getThumbnailSize        (int &w, int &h, const rtengine::procparams::ProcParams *pparams = nullptr);
    void            getFinalSize            (const rtengine::procparams::ProcParams& pparams, int& w, int& h);
    void            getOriginalSize         (int& w, int& h) const;

    const Glib::ustring&  getExifString () const;
    const Glib::ustring&  getDateTimeString () const;
    const Glib::DateTime& getDateTime () const;
    void                  getCamWB  (double& temp, double& green, rtengine::StandardObserver observer) const;
    void                  getAutoWB (double& temp, double& green, double equal, rtengine::StandardObserver observer, double tempBias);
    void                  getSpotWB (int x, int y, int rect, double& temp, double& green);
    bool                  applyAutoExp (rtengine::procparams::ProcParams& pparams);

    ThFileType      getType () const;
    const Glib::ustring& getFileName () const
    {
        return fname;
    }
    void            setFileName (const Glib::ustring &fn);

    bool            isSupported () const;

    const CacheImageData* getCacheImageData() const;
    std::string     getMD5   () const;

    int             getRank  () const;
    void            setRank  (int rank);

    int             getColorLabel  () const;
    void            setColorLabel  (int colorlabel);

    bool            getTrashed () const;
    void            setTrashed (bool trashed);

    int             getPick () const;
    void            setPick (int pick);

    void            addThumbnailListener (ThumbnailListener* tnl);
    void            removeThumbnailListener (ThumbnailListener* tnl);
    bool            removeThumbnailListenerNoRelease (ThumbnailListener* tnl);

    void            increaseRef ();
    void            decreaseRef ();
    int             decreaseRefCacheMgr (); ///< Special version used by the CacheManager

    void            updateCache (bool updatePParams = true, bool updateCacheImageData = true);
    void            saveThumbnail ();

    bool            openDefaultViewer(int destination);
    bool            imageLoad(bool loading);
};
