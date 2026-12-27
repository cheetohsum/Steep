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
#include <atomic>
#include <map>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>

#include "profilestore.h"
#include "profilefolders.h"

#include "dynamicprofile.h"
#include "procparams.h"

#include "rtgui/options.h"
#include "rtgui/multilangmgr.h"

using namespace rtengine;
using namespace rtengine::procparams;

ProfileStore::ProfileStore () : storeState (STORESTATE_NOTINITIALIZED), internalDefaultProfile (nullptr), internalDefaultEntry (nullptr), internalDynamicEntry (nullptr), loadAll (true)
{
    internalDefaultProfile = new AutoPartialProfile();
    internalDefaultProfile->set (true);
}

ProfileStore* ProfileStore::getInstance()
{
    static ProfileStore instance;
    return &instance;
}


bool ProfileStore::init (bool loadAll)
{
    if (storeState == STORESTATE_DELETED) {
        return false;
    }

    this->loadAll = loadAll;

    if ((storeState == STORESTATE_NOTINITIALIZED || storeState == STORESTATE_DIRTY) && loadAll) {
        storeState = STORESTATE_BEINGINITIALIZED;
        _parseProfiles ();
        std::stable_partition(entries.begin(), entries.end(), [](const ProfileStoreEntry *e) { return e->type == PSET_FOLDER; });
        storeState = STORESTATE_INITIALIZED;
    }

    return storeState == STORESTATE_INITIALIZED;
}

ProfileStore::~ProfileStore ()
{
    if (storeState == STORESTATE_NOTINITIALIZED) {
        return;
    }

    // This lock prevent object's suppression while scanning the directories
    storeState = STORESTATE_DELETED;

    {
        MyMutex::MyLock lock (parseMutex);

        clearProfileList ();
        partProfiles.clear ();
        clearFileList();
        delete internalDefaultProfile;
        delete internalDefaultEntry;
        delete internalDynamicEntry;
    }
}

/*
 * Public method to parse the profiles' directories
 * Since there's a race condition in the multithreaded environment on this object,
 * parseProfiles may need to ask for initialization of this object, and then will
 * ask a mutex lock on it, has it been initialized by this call or not
 *
 * This method will scan the directory tree again and update the profile list. When finished,
 * the listeners will be called in order to update with the new list
 */
void ProfileStore::parseProfilesOnce ()
{

    for (auto listener : listeners) {
        listener->storeCurrentValue();
    }

    init (true);  // safe even if already initialized

    for (auto listener : listeners) {
        listener->updateProfileList();
        listener->restoreValue();
    }
}

void ProfileStore::parseProfiles ()
{

    storeState = STORESTATE_DIRTY;
    parseProfilesOnce ();
}

struct ProfileStore::ProfileBatch {
    struct Loaded {
        std::unique_ptr<AutoPartialProfile> profile;
        int result = 1;
    };

    rtengine::detail::ProfileFolders scan{App::PARAM_FILE_EXTENSION};
    std::vector<Loaded> loaded;

    void preload();
};

void ProfileStore::ProfileBatch::preload()
{
    const auto& files = scan.files;
    loaded.resize(files.size());
    std::atomic<size_t> next(0);
    const auto work = [&]() {
        for (size_t k = next++; k < files.size(); k = next++) {
            loaded[k].profile = std::make_unique<AutoPartialProfile>();
            loaded[k].result = loaded[k].profile->load(files[k]);
        }
    };

    const unsigned int hardware = std::thread::hardware_concurrency();
    const size_t helpers = std::min<size_t>(files.size() / 16, std::max(1u, std::min(8u, hardware / 2)) - 1);
    std::vector<std::thread> threads;

    for (size_t t = 0; t < helpers; ++t) {
        threads.emplace_back(work);
    }

    work();

    for (auto& thread : threads) {
        thread.join();
    }
}

void ProfileStore::_parseProfiles ()
{
    // clear loaded profiles
    generation_.fetch_add(1, std::memory_order_acq_rel);
    folders.clear();
    clearFileList();
    clearProfileList ();

    folders.push_back ("<<< ROOT >>>"); // Fake path, so parentFolderId == 0 will be used to attach a ProfileStoreEntry to the root container, not sub-menu

    auto& options = App::get().mut_options();
    Glib::ustring p1 = options.getUserProfilePath();
    Glib::ustring p2 = options.getGlobalProfilePath();
    bool displayLevel0 = options.useBundledProfiles && !p1.empty() && !p2.empty() && p1 != p2;

    ProfileBatch batch;
    if (!p1.empty()) {
        batch.scan.collect(p1);
    }
    if (p1.empty() || displayLevel0) {
        batch.scan.collect(p2);
    }
    batch.preload();

    if (!p1.empty()) {
        parseDir(batch, p1, "${U}", "${U}", 0, 0, displayLevel0);
    }
    if (p1.empty() || displayLevel0) {
        parseDir(batch, p2, "${G}", "${G}", 0, 0, displayLevel0);
    }

    // Keep personal profiles ahead of bundled profiles at the root. Both
    // folders have the same parent, so a plain label sort puts "Bundled"
    // first even though the user profile tree is parsed first.
    const auto rootFolderPriority = [this] (const ProfileStoreEntry* entry) {
        if (entry->parentFolderId == 0 && entry->type == PSET_FOLDER) {
            const auto& path = folders.at(entry->folderId);

            if (path == "${U}") {
                return 0;
            }
            if (path == "${G}") {
                return 1;
            }
        }

        return 2;
    };

    std::sort(entries.begin(), entries.end(), [&rootFolderPriority] (const ProfileStoreEntry* a, const ProfileStoreEntry* b) {
        if (a->parentFolderId != b->parentFolderId) {
            return a->parentFolderId < b->parentFolderId;
        }

        const int aPriority = rootFolderPriority(a);
        const int bPriority = rootFolderPriority(b);
        return aPriority == bPriority ? a->label < b->label : aPriority < bPriority;
    });

    // entries and partProfiles are empty, but the entry and profiles already exist (they have survived to clearFileList and clearProfileList)
    if (!internalDefaultEntry) {
        internalDefaultEntry = new ProfileStoreEntry (Glib::ustring ("(") + M ("PROFILEPANEL_PINTERNAL") + Glib::ustring (")"), PSET_FILE, 0, 0);
    }

    entries.push_back (internalDefaultEntry);
    partProfiles[internalDefaultEntry] = internalDefaultProfile;

    if (!internalDynamicEntry) {
        internalDynamicEntry = new ProfileStoreEntry (Glib::ustring ("(") + M ("PROFILEPANEL_PDYNAMIC") + Glib::ustring (")"), PSET_FILE, 0, 0);
        // do not add it to the entries. This is here only for the preferences dialog
    }

    // Check if the default profiles has been found.
    if (findEntryFromFullPathU (options.defProfRaw) == nullptr) {
        options.setDefProfRawMissing (true);

        if (settings->verbose) {
            printf ("WARNING: Default profile \"%s\" for raw images not found!\n", options.defProfRaw.c_str());
        }
    }

    if (findEntryFromFullPathU (options.defProfImg) == nullptr) {
        options.setDefProfImgMissing (true);

        if (settings->verbose) {
            printf ("WARNING: Default profile \"%s\" for standard images not found!\n", options.defProfImg.c_str());
        }
    }
}

bool ProfileStore::parseDir(ProfileBatch& batch, const Glib::ustring& realPath, const Glib::ustring& virtualPath,
                            Glib::ustring currDir, unsigned parentId, unsigned level, bool displayLevel0)
{
    const auto* listing = batch.scan.read(realPath, level);
    if (!listing) {
        return false;
    }

    const auto folder = static_cast<unsigned>(folders.size());
    folders.push_back(virtualPath);
    if (level > 0 || displayLevel0) {
        if (currDir == "${U}") {
            currDir = M ("PROFILEPANEL_MYPROFILES");
        } else if (currDir == "${G}") {
            currDir = M ("PROFILEPANEL_GLOBALPROFILES");
        }
        entries.push_back(new ProfileStoreEntry(currDir, PSET_FOLDER, parentId, folder));
    }

    bool fileFound = false;
    for (const auto& item : *listing) {
        if (item.directory) {
            const auto child = Glib::build_filename(virtualPath, item.name);
            if (parseDir(batch, item.path, child, item.name, folder, level + 1, false)) {
                fileFound = true;
            }
            continue;
        }

        if (settings->verbose) {
            printf("Processing file %s...", item.path.c_str());
        }

        // A changed directory, a deep tree, or another root containing
        // the same path may not have a preloaded profile available.
        ProfileBatch::Loaded file;
        if (item.slot < batch.loaded.size()) {
            file = std::move(batch.loaded[item.slot]);
        }
        if (!file.profile) {
            file.profile = std::make_unique<AutoPartialProfile>();
            file.result = file.profile->load(item.path);
        }

        if (!file.result && file.profile->pparams->ppVersion >= 220) {
            fileFound = true;
            if (settings->verbose) {
                printf("OK\n");
            }
            const auto name = item.name.substr(0, item.name.find_last_of('.'));
            auto* entry = new ProfileStoreEntry(name, PSET_FILE, folder, 0);
            entries.push_back(entry);
            partProfiles[entry] = file.profile.release();
        } else if (settings->verbose) {
            printf("failed!\n");
        }
    }

    if (!fileFound && (level > 0 || displayLevel0)) {
        folders.pop_back();
        delete entries.back();
        entries.pop_back();
    }
    return fileFound;
}

int ProfileStore::findFolderId (const Glib::ustring &path) const
{
    // initialization must have been done when calling this
    for (size_t i = 0; i < folders.size(); ++i) {
        if (folders[i] == path) {
            return i;
        }
    }

    return -1;
}

/** @brief Return the ProfileStoreEntry object that match the given file and path
  *
  * @param fullPath  Path of the file; the filename may end by the standard extension,
  *                  but have to begin with a virtual location ( ${G} or ${U} )
  *                  Will return null on invalid path or if the entry can't be found
  */
const ProfileStoreEntry* ProfileStore::findEntryFromFullPathU (Glib::ustring path)
{
    if (path.empty()) {
        return nullptr;
    }

    if (storeState == STORESTATE_NOTINITIALIZED) {
        parseProfilesOnce();
    }

    if (path == DEFPROFILE_INTERNAL || path == DEFPROFILE_DYNAMIC) {
        return internalDefaultEntry;
    }

    // consistently apply casefold() to make sure dot position is correct
    const Glib::ustring casefolded_path = path.casefold();
    const Glib::ustring::size_type lastdot_pos = casefolded_path.find_last_of ('.');

    if (
        lastdot_pos != Glib::ustring::npos
        && lastdot_pos <= casefolded_path.size() - 4
        && !casefolded_path.compare (lastdot_pos, 4, App::PARAM_FILE_EXTENSION)
    ) {
        // removing the extension
        // now use dot position without casefold()
        path = path.substr (0, path.find_last_of ('.'));
    }

    // dir separator may come from options file and may be \ or /, we convert them to G_DIR_SEPARATOR_S
    if (path.size() > 4 && (path[4] == '/' || path[4] == '\\')) {
        path = path.substr (0, 4) + G_DIR_SEPARATOR_S + path.substr (5);
    }

    // removing the filename
    Glib::ustring fName = Glib::path_get_basename (path);

    if (!fName.empty()) {
        path = path.substr (0, path.length() - fName.length());
    } else {
        // path is malformed, returning NULL;
        return nullptr;
    }

    path = Glib::path_get_dirname (path);

    // 1. find the path in the folder list
    int parentFolderId = findFolderId (path);

    if (parentFolderId == -1) {
        return nullptr;
    }

    // 2. find the entry that match the given filename and parentFolderId
    if (parentFolderId >= 0) {
        for (auto entry : entries) {
            if (entry->parentFolderId == parentFolderId  &&  entry->label == fName) {
                return entry;
            }
        }
    }

    return nullptr;
}

/** Protected version of findEntryFromFullPathU */
const ProfileStoreEntry* ProfileStore::findEntryFromFullPath (Glib::ustring path)
{
    MyMutex::MyLock lock (parseMutex);
    return findEntryFromFullPathU (path);
}

const PartialProfile* ProfileStore::getProfile (Glib::ustring path)
{

    if (storeState == STORESTATE_NOTINITIALIZED) {
        parseProfilesOnce();
    }

    const ProfileStoreEntry *pse = findEntryFromFullPath (path);

    if (!pse) {
        return nullptr;
    }

    return getProfile (pse);
}

const PartialProfile* ProfileStore::getProfile (const ProfileStoreEntry* entry)
{

    if (storeState == STORESTATE_NOTINITIALIZED) {
        parseProfilesOnce();
    }

    MyMutex::MyLock lock (parseMutex);

    if (entry == internalDefaultEntry) {
        return internalDefaultProfile;
    }

    std::map<const ProfileStoreEntry*, rtengine::procparams::AutoPartialProfile*>::iterator iter = partProfiles.find (entry);

    if (iter != partProfiles.end()) {
        return iter->second;
    } else {
        // This shouldn't happen!
#ifndef NDEBUG
        printf ("WARNING! Profile not found!\n");
#endif
        return nullptr;
    }
}

/** @brief Get a pointer to the profile's vector list
 *
 * This method grants you unique access to the vector list through Mutex locking.
 * When you're done with the file list, you MUST call the releaseFileList method to release the lock.
 */
const std::vector<const ProfileStoreEntry*>* ProfileStore::getFileList ()
{

    if (storeState == STORESTATE_NOTINITIALIZED) {
        parseProfilesOnce();
    }

    parseMutex.lock();

    return &entries;
}

void ProfileStore::releaseFileList()
{
    parseMutex.unlock();
}

/*
 * Send back a pointer to the default procparams for raw or standard images.
 * If the profile doesn't already exist in the profile list,
 * it will add it with default internal values, so this method never fails
 */
const ProcParams* ProfileStore::getDefaultProcParams (bool isRaw)
{

    //Note: the mutex is locked in getProfile, called below
    //      eventual initialization is done there too

    const auto& options = App::get().options();
    const PartialProfile* pProf = getProfile (isRaw ? options.defProfRaw : options.defProfImg);

    if (!pProf) {
        pProf = internalDefaultProfile;
    }

    return pProf->pparams;
}

/*
 * Send back a pointer to the default partial profile for raw or standard images.
 * If it doesn't already exist in the profile list, it will add it with default internal values,
 * so this method will never fails
 */
const PartialProfile* ProfileStore::getDefaultPartialProfile (bool isRaw)
{

    //Note: the mutex is locked in getProfile, called below
    //      eventual initialization is done there too

    const auto& options = App::get().options();
    const PartialProfile* pProf = getProfile (isRaw ? options.defProfRaw : options.defProfImg);

    if (!pProf) {
        pProf = internalDefaultProfile;
    }

    return pProf;
}

const Glib::ustring ProfileStore::getPathFromId (int folderId) const
{
    // initialization must have been done when calling this
    return folders.at (folderId);
}


void ProfileStore::clearFileList()
{
    for (auto entry : entries) {
        if (entry != internalDefaultEntry) {
            delete entry;
        }
    }

    entries.clear();
}

void ProfileStore::clearProfileList()
{
    for (auto partProfile : partProfiles) {
        if (partProfile.second != internalDefaultProfile) {
            delete partProfile.second;
        }
    }

    partProfiles.clear();
}

void ProfileStore::addListener (ProfileStoreListener *listener)
{
    listeners.push_back (listener);
}

void ProfileStore::removeListener (ProfileStoreListener *listener)
{
    listeners.remove (listener);
}

void ProfileStore::dumpFolderList()
{
    printf ("Folder list:\n------------\n");

    for (unsigned int i = 0; i < folders.size(); i++) {
        printf (" #%3ud - %s\n", i, folders.at (i).c_str());
    }

    printf ("\n");
}

PartialProfile *ProfileStore::loadDynamicProfile (const FramesMetaData *im, const Glib::ustring& filename)
{
    if (storeState == STORESTATE_NOTINITIALIZED) {
        parseProfilesOnce();
    }

    PartialProfile *ret = new PartialProfile (true, true);

    if (!rulesLoaded) {
        loadRules();
    }

    for (auto rule : dynamicRules) {
        if (rule.matches (im, filename)) {
            if (settings->verbose) {
                printf ("found matching profile %s\n", rule.profilepath.c_str());
            }

            const PartialProfile *p = getProfile (rule.profilepath);

            if (p != nullptr) {
                p->applyTo (ret->pparams);
            } else {
                printf ("ERROR loading matching profile from: %s\n", rule.profilepath.c_str());
            }
        }
    }

    return ret;
}

ProfileStoreEntry::ProfileStoreEntry() : type (PSET_FOLDER), parentFolderId (0), folderId (0) {}

ProfileStoreEntry::ProfileStoreEntry (Glib::ustring label, PSEType type, unsigned short parentFolder, unsigned short folder) : label (label), type (type), parentFolderId (parentFolder), folderId (folder) {}

void ProfileStoreEntry::setValues (Glib::ustring label, PSEType type, unsigned short parentFolder, unsigned short folder)
{
    this->label = label;
    this->type = type;
    parentFolderId = parentFolder;
    folderId = folder;
}

