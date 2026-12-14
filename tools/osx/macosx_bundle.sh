#!/usr/bin/env bash

# Required variables, must be set in rtdata/CMakeLists.txt
# - PROJECT_NAME
# - PROJECT_VERSION (if without git)
# - PROJECT_SOURCE_DIR
# - CMAKE_BUILD_TYPE
# - PROC_BIT_DEPTH
# - GTK_PREFIX

# Formatting
fNormal="$(printf "\e[0m")"
fBold="$(printf "\e[1m")"
# Colors depend upon the user's terminal emulator color scheme - what is readable for you may be not readable for someone else.
fMagenta="$(printf "\e[1;35m")"
fRed="$(printf "\e[1;31m")"

function msg {
    printf "\\n${fBold}-- %s${fNormal}\\n" "${@}"
}

function msgError {
    printf "\\n${fBold}Error:${fNormal}\\n%s\\n" "${@}"
}

function GetDependencies {
    otool -L "$1" | awk 'NR >= 2 && $1 !~ /^(\/usr\/lib|\/System)\// { print $1 }'  2>&1
}

function ResolveDependency {
    local binary="$1"
    local dependency="$2"
    local relative_name=""
    local candidate=""
    local search_dir=""

    case "${dependency}" in
        @loader_path/*)
            candidate="$(dirname "${binary}")/${dependency#@loader_path/}"
            [[ -f "${candidate}" ]] && { printf "%s\n" "${candidate}"; return 0; }
            relative_name="${dependency#@loader_path/}"
            ;;
        @executable_path/*)
            candidate="${MACOS}/${dependency#@executable_path/}"
            [[ -f "${candidate}" ]] && { printf "%s\n" "${candidate}"; return 0; }
            relative_name="${dependency#@executable_path/}"
            ;;
        @rpath/*)
            relative_name="${dependency#@rpath/}"
            ;;
        *)
            [[ -f "${dependency}" ]] && { printf "%s\n" "${dependency}"; return 0; }
            relative_name="$(basename "${dependency}")"
            ;;
    esac

    relative_name="$(basename "${relative_name}")"
    for search_dir in "$(dirname "${binary}")" "${LOCAL_PREFIX}/lib" "${LOCAL_PREFIX}/opt/libomp/lib" "${GTK_PREFIX}/lib" /usr/local/lib /opt/homebrew/lib; do
        candidate="${search_dir}/${relative_name}"
        if [[ -f "${candidate}" ]]; then
            printf "%s\n" "${candidate}"
            return 0
        fi
    done

    for search_dir in "${LOCAL_PREFIX}/Cellar" /usr/local/Cellar /opt/homebrew/Cellar; do
        [[ -d "${search_dir}" ]] || continue
        candidate="$(find "${search_dir}" -path "*/lib/${relative_name}" -print -quit)"
        if [[ -f "${candidate}" ]]; then
            printf "%s\n" "${candidate}"
            return 0
        fi
    done

    return 1
}

function CheckLink {
    GetDependencies "$1" | while read -r; do
        local source=""
        local dest="${LIB}/$(basename "${REPLY}")"
        source="$(ResolveDependency "$1" "${REPLY}")" || {
            msgError "Required dependency ${REPLY} referenced by $1 was not found."
            exit 1
        }
        if [[ ! -f "${dest}" ]]; then
            ditto --arch "${arch}" "${source}" "${dest}" || exit 1
            CheckLink "${dest}" || exit 1
        fi
    done
}

function CopyDependencyByName {
    local dependency_name="$1"
    local dependency_source=""
    local search_dir

    for search_dir in "${LOCAL_PREFIX}/lib" /usr/local/lib /opt/homebrew/lib; do
        if [[ -f "${search_dir}/${dependency_name}" ]]; then
            dependency_source="${search_dir}/${dependency_name}"
            break
        fi
    done

    if [[ -z "${dependency_source}" ]]; then
        msgError "Required dependency ${dependency_name} was not found."
        exit 1
    fi

    ditto --arch "${arch}" "${dependency_source}" "${LIB}/${dependency_name}" || {
        msgError "Could not copy ${dependency_source} for architecture ${arch}."
        exit 1
    }
    CheckLink "${LIB}/${dependency_name}" || exit 1
}

function ModifyInstallNames {
    find -E "${CONTENTS}" -type f -regex '.*/(steep-cli|steep|.*\.(dylib|so))' | while read -r x; do
        msg "Modifying install names: ${x}"
        {
            # id
            if [[ ${x:(-6)} == ".dylib" ]] || [[ f${x:(-3)} == ".so" ]]; then
                install_name_tool -id /Applications/"${LIB}"/$(basename ${x}) ${x} 2>/dev/null
            fi
            GetDependencies "${x}" | while read -r y
            do
                install_name_tool -change ${y} /Applications/"${LIB}"/$(basename ${y}) ${x} 2>/dev/null
            done
        } | bash -v
    done
}

# Source check
if [[ ! -d $CMAKE_BUILD_TYPE ]]; then
    msgError "${PWD}/${CMAKE_BUILD_TYPE} folder does not exist. Please execute 'make install' first."
    exit 1
fi

# Update project version
if [[ -x $(which git) && -d $PROJECT_SOURCE_DIR/.git ]]; then
    ### This section is copied from tools/generateReleaseInfo
    # Get version description.
    # Depending on whether you checked out a branch (dev) or a tag (release),
    # "git describe" will return "5.0-gtk2-2-g12345678" or "5.0-gtk2", respectively.
    gitDescribe="$(git describe --tags --always)"

    # Apple requires a numeric version of the form n.n.n
    # https://goo.gl/eWDQv6

    # Get number of commits since tagging. This is what gitDescribe uses.
    # Works when checking out branch, tag or commit.
    gitCommitsSinceTag="$(git rev-list --count HEAD --not $(git tag --merged HEAD))"

    # Create numeric version.
    # This version is nonsense, either don't use it at all or use it only where you have no other choice, e.g. Inno Setup's VersionInfoVersion.
    # Strip everything after hyphen, e.g. "5.0-gtk2" -> "5.0", "5.1-rc1" -> "5.1" (ergo BS).
    if [[ -z $gitCommitsSinceTag ]]; then
        gitVersionNumericBS="0.0.0"
    else
        gitVersionNumericBS="${gitDescribe%%-*}" # Remove everything after first hyphen.
        gitVersionNumericBS="${gitVersionNumericBS}.${gitCommitsSinceTag}" # Remove everything until after first hyphen: 5.0
    fi
    ### Copy end.

    PROJECT_FULL_VERSION="$gitDescribe"
    PROJECT_VERSION="$gitVersionNumericBS"
fi

#In: CMAKE_OSX_DEPLOYMENT_TARGET=11.3
#Out: 11.3
CMAKE_OSX_DEPLOYMENT_TARGET="$(cmake .. -L -N | grep CMAKE_OSX_DEPLOYMENT_TARGET)"; CMAKE_OSX_DEPLOYMENT_TARGET="${CMAKE_OSX_DEPLOYMENT_TARGET#*=}"

#In: CMAKE_OSX_ARCHITECTURES=x86_64
#Out: x86_64
CMAKE_OSX_ARCHITECTURES="$(cmake .. -L -N | grep CMAKE_OSX_ARCHITECTURES)"; CMAKE_OSX_ARCHITECTURES="${CMAKE_OSX_ARCHITECTURES#*=}"

MINIMUM_SYSTEM_VERSION="$(otool -l "${CMAKE_BUILD_TYPE}"/MacOS/steep | grep -A2 'LC_VERSION_MIN_MACOSX' | awk '$1 ~ /version/ { printf $2 }')"
if [[ -z $MINIMUM_SYSTEM_VERSION ]]; then
    MINIMUM_SYSTEM_VERSION=${CMAKE_OSX_DEPLOYMENT_TARGET}
fi

arch=${CMAKE_OSX_ARCHITECTURES}

cat <<__EOS__
PROJECT_NAME:           ${PROJECT_NAME}
PROJECT_VERSION:        ${PROJECT_VERSION}
PROJECT_SOURCE_DIR:     ${PROJECT_SOURCE_DIR}
CMAKE_BUILD_TYPE:       ${CMAKE_BUILD_TYPE}
PROC_BIT_DEPTH:         ${PROC_BIT_DEPTH}
MINIMUM_SYSTEM_VERSION: ${MINIMUM_SYSTEM_VERSION}
GTK_PREFIX:             ${GTK_PREFIX}
PWD:                    ${PWD}
__EOS__

minimum_macos_version=${MINIMUM_SYSTEM_VERSION}

# Retrieve cached values from cmake

#In: LOCAL_PREFIX:STRING=/opt
#Out: /opt
LOCAL_PREFIX="$(cmake .. -L -N | grep LOCAL_PREFIX)"; LOCAL_PREFIX="${LOCAL_PREFIX#*=}"

#In: OSX_UNIVERSAL_URL=file:/// etc.
#Out: file:/// etc.
UNIVERSAL_URL="$(cmake .. -L -N | grep OSX_UNIVERSAL_URL)"; UNIVERSAL_URL="${UNIVERSAL_URL#*=}"
if [[ -n $UNIVERSAL_URL ]]; then
    echo "Universal app is ON. The URL is ${UNIVERSAL_URL}"
fi

#In: pkgcfg_lib_EXPAT_expat:FILEPATH=/opt/local/lib/libexpat.dylib
#Out: /opt/local/lib/libexpat.dylib
EXPATLIB="$(cmake .. -LA -N | grep pkgcfg_lib_EXPAT_expat)"; pkgcfg_lib_EXPAT_expat="${pkgcfg_lib_EXPAT_expat#*=}"

#In: CODESIGNID:STRING=Developer ID Application: Doctor Who (1234567890)
#Out: Developer ID Application: Doctor Who (1234567890)
CODESIGNID="$(cmake .. -L -N | grep CODESIGNID)"; CODESIGNID="${CODESIGNID#*=}"

#In: NOTARY:STRING="--apple-id drwho@bbc.com --password abcd-efgh-hijk-lmno --team-id ABCDE12345"
#Out: --apple-id drwho@bbc.com --password abcd-efgh-hijk-lmno --team-id ABCDE12345
NOTARY="$(cmake .. -L -N | grep NOTARY)"; NOTARY="${NOTARY#*=}"

# In: FANCY_DMG:BOOL=ON
# Out: ON
FANCY_DMG="$(cmake .. -L -N | grep FANCY_DMG)"; FANCY_DMG="${FANCY_DMG#*=}"
if [[ -n $FANCY_DMG ]]; then
    echo "Fancy .dmg build is ON."
fi

# In: OSX_NIGHTLY:BOOL=ON
# Out: ON
OSX_NIGHTLY="$(cmake .. -L -N | grep OSX_NIGHTLY)"; NIGHTLY="${OSX_NIGHTLY#*=}"
if [[ $NIGHTLY == "ON" ]]; then
    echo "Nightly/generically-named zip is ON."
fi

# In: OSX_CONTINUOUS:BOOL=ON
# Out: ON
OSX_CONTINUOUS="$(cmake .. -L -N | grep OSX_CONTINUOUS)"; CONTINUOUS="${OSX_CONTINUOUS#*=}"
if [[ $CONTINUOUS == "ON" ]]; then
    NIGHTLY="${OSX_CONTINUOUS#*=}"
    echo "Continuous/generically-named zip is ON."
fi

APP="${PROJECT_NAME}.app"
CONTENTS="${APP}/Contents"
RESOURCES="${CONTENTS}/Resources"
MACOS="${CONTENTS}/MacOS"
LIB="${CONTENTS}/Frameworks"
ETC="${RESOURCES}/etc"
EXECUTABLE="${MACOS}/steep"
GDK_PREFIX="${LOCAL_PREFIX}/"

msg "Removing old files:"
rm -rf "${APP}" *.dmg *.zip *.app

msg "Creating bundle container:"
install -d "${RESOURCES}"
install -d "${MACOS}"
install -d "${LIB}"
install -d "${ETC}"

msg "Copying binary executable files."
ditto "${CMAKE_BUILD_TYPE}/MacOS" "${MACOS}"

msg "Copying Resources directory."
#cp AboutThisBuild.txt "${RESOURCES}"
ditto "${CMAKE_BUILD_TYPE}/Resources" "${RESOURCES}"

echo "\n--------\n" >> "${RESOURCES}/AboutThisBuild.txt"
echo "Bundle system: $(sysctl -n machdep.cpu.brand_string)" >> "${RESOURCES}/AboutThisBuild.txt"
echo "Bundle OS:     $(sw_vers -productName) $(sw_vers -productVersion) $(sw_vers -buildVersion) $(uname -mrs)" >> "${RESOURCES}/AboutThisBuild.txt"
echo "Bundle date:   $(date -Ru) UTC" >> "${RESOURCES}/AboutThisBuild.txt"
echo "Bundle epoch:  $(date +%s)" >> "${RESOURCES}/AboutThisBuild.txt"
echo "Bundle UUID:   $(uuidgen|tr 'A-Z' 'a-z')" >> "${RESOURCES}/AboutThisBuild.txt"

# Copy the Lensfun database into the app bundle
mkdir -p "${RESOURCES}/share/lensfun"
lensfunversion=$(pkg-config --modversion lensfun | cut -f3 -d'.')
if [ $lensfunversion = 95 ]
then
    ditto ${LOCAL_PREFIX}/share/lensfun/version_2/* "${RESOURCES}/share/lensfun"
    # Copy liblensfun to Frameworks
    ditto ${LOCAL_PREFIX}/lib/liblensfun.2.dylib "${CONTENTS}/Frameworks/liblensfun.2.dylib"

else
    ditto ${LOCAL_PREFIX}/share/lensfun/version_1/* "${RESOURCES}/share/lensfun"
    # Copy liblensfun to Frameworks
    ditto ${LOCAL_PREFIX}/lib/liblensfun.1.dylib "${CONTENTS}/Frameworks/liblensfun.1.dylib"
fi

msg "Copying dependencies from ${GTK_PREFIX}."
CheckLink "${EXECUTABLE}" 2>&1 || exit 1
CheckLink "${EXECUTABLE}-cli" 2>&1 || exit 1

# Keep an explicit ONNX Runtime pass so both executables' exact versioned
# runtime names are guaranteed to be present for the bundled AI tools.
msg "Copying ONNX Runtime dependencies."
onnx_runtime_names="$(
    {
        otool -L "${EXECUTABLE}"
        otool -L "${EXECUTABLE}-cli"
    } | awk '$1 ~ /libonnxruntime.*\.dylib$/ {
        name = $1
        sub(/^.*\//, "", name)
        print name
    }' | sort -u
)"
for onnx_runtime_name in ${onnx_runtime_names}; do
    [[ -n "${onnx_runtime_name}" ]] && CopyDependencyByName "${onnx_runtime_name}"
done

# Copy libpng16 to the app bundle
cp ${LOCAL_PREFIX}/lib/libpng16.16.dylib "${CONTENTS}/Frameworks/libpng16.16.dylib"

# Copy libjxl_cms to the app bundle
cp ${LOCAL_PREFIX}/lib/libjxl_cms.*.dylib "${CONTENTS}/Frameworks"

# Copy graphite to Frameworks
cp ${LOCAL_PREFIX}/lib/libgraphite2.3.dylib "${CONTENTS}/Frameworks"

# Copy libtiff 6 into the app bundle
cp ${LOCAL_PREFIX}/lib/libtiff.6.dylib "${CONTENTS}/Frameworks/libtiff.6.dylib"

# Prepare GTK+3 installation
msg "Copying configuration files from ${GTK_PREFIX}:"
cp -RL {"${GDK_PREFIX}/lib","${LIB}"}/gdk-pixbuf-2.0
msg "Copying library modules from ${GTK_PREFIX}:"
cp -RL {"${GDK_PREFIX}/lib","${LIB}"}/gdk-pixbuf-2.0
ditto --arch "${arch}" {"${GTK_PREFIX}/lib","${LIB}"}/gtk-3.0
msg "Removing static libraries and cache files:"
find -E "${LIB}" -type f -regex '.*\.(a|la|cache)$' | while read -r; do rm "${REPLY}"; done

# Make Frameworks folder flat
msg "Flattening the Frameworks folder"
cp -RL "${LIB}"/gdk-pixbuf-2.0/2*/loaders/* "${LIB}"
cp "${LIB}"/gtk-3.0/3*/immodules/*.{dylib,so} "${LIB}" >/dev/null 2>&1
rm -r "${LIB}"/gtk-3.0
rm -r "${LIB}"/gdk-pixbuf-2.0

# GTK+3 themes
msg "Copy GTK+3 theme and icon resources:"
ditto {"${LOCAL_PREFIX}","${RESOURCES}"}/share/themes/Mac/gtk-3.0/gtk-keys.css
ditto {"${LOCAL_PREFIX}","${RESOURCES}"}/share/themes/Default/gtk-3.0/gtk-keys.css

# Adwaita icons
msg "Copy Adwaita icons"
mkdir -p ${RESOURCES}/share/icons/Adwaita
cp -RL ${LOCAL_PREFIX}/share/icons/Adwaita/* "${RESOURCES}"/share/icons/Adwaita/
"${LOCAL_PREFIX}/bin/gtk-update-icon-cache" "${RESOURCES}/share/icons/Adwaita" || "${LOCAL_PREFIX}/bin/gtk-update-icon-cache-3.0" "${RESOURCES}/share/icons/Adwaita"
cp -RL "${LOCAL_PREFIX}/share/icons/hicolor" "${RESOURCES}/share/icons/hicolor"

# Update app icon theme cache (ensures custom icons like page-* are found)
if [[ -d "${RESOURCES}/share/icons/rawtherapee" ]]; then
    msg "Update icon theme cache"
    "${LOCAL_PREFIX}/bin/gtk-update-icon-cache" -f "${RESOURCES}/share/icons/rawtherapee" 2>/dev/null || \
    "${LOCAL_PREFIX}/bin/gtk-update-icon-cache-3.0" -f "${RESOURCES}/share/icons/rawtherapee" 2>/dev/null || true
fi

# fix libfreetype install name
for lib in "${LIB}"/*; do
    install_name_tool -change libfreetype.6.dylib "${LIB}"/libfreetype.6.dylib "${lib}" 2>/dev/null
done

# Prepare GTK3 pixbuf loaders & immodules
msg "Build GTK3 databases:"
mkdir -p "${RESOURCES}"/share/gtk-3.0
mkdir -p "${ETC}"/gtk-3.0
# Change a relative path for the SVG pixbufloader
install_name_tool -delete_rpath @loader_path/../lib "${LIB}"/libpixbufloader_svg.so
install_name_tool -change @rpath/librsvg-2.2.dylib "${LOCAL_PREFIX}"/lib/librsvg-2.2.dylib  "${LIB}"/libpixbufloader_svg.so
# codesign Frameworks
sudo codesign --sign "${CODESIGNID}" --force "${LIB}"/*
# Build databases
"${LOCAL_PREFIX}"/bin/gdk-pixbuf-query-loaders "${LIB}"/libpixbufloader*[^dylib] > "${ETC}"/gtk-3.0/gdk-pixbuf.loaders
"${LOCAL_PREFIX}"/bin/gtk-query-immodules-3.0 "${LIB}"/im-* > "${ETC}"/gtk-3.0/gtk.immodules || "${LOCAL_PREFIX}"/bin/gtk-query-immodules "${LIB}"/im-* > "${ETC}"/gtk-3.0/gtk.immodules
sed -i.bak -e "s|${PWD}/${APP}/Contents/|/Applications/${APP}/Contents/|" "${ETC}"/gtk-3.0/gdk-pixbuf.loaders "${ETC}/gtk-3.0/gtk.immodules"
sed -i.bak -e "s|${LOCAL_PREFIX}/share/|/Applications/${APP}/Contents/Resources/share/|" "${ETC}"/gtk-3.0/gtk.immodules
sed -i.bak -e "s|${LOCAL_PREFIX}/|/Applications/${APP}/Contents/Frameworks/|" "${ETC}"/gtk-3.0/gtk.immodules
rm "${ETC}"/*/*.bak
# Remove a relative path for the SVG pixbufloader
install_name_tool -change @rpath/librsvg-2.2.dylib /Applications/${APP}/Contents/Frameworks/librsvg-2.2.dylib "${LIB}"/libpixbufloader_svg.so
# Modify the libpixbufloader_svg librsvg install_name
install_name_tool -change "${PWD}"/"${LIB}"/librsvg-2.2.dylib /Applications/"${LIB}"/librsvg-2.2.dylib "${LIB}"/libpixbufloader_svg.so

# Install names
ModifyInstallNames 2>/dev/null

# Mime directory
msg "Copying shared files from ${GTK_PREFIX}:"
ditto {"${LOCAL_PREFIX}","${RESOURCES}"}/share/mime

msg "Installing required application bundle files:"
PROJECT_SOURCE_DATA_DIR="${PROJECT_SOURCE_DIR}/tools/osx"
ditto "${PROJECT_SOURCE_DIR}/rtdata/fonts" "${ETC}/fonts"

# App bundle resources
ditto "${PROJECT_SOURCE_DATA_DIR}/"{rawtherapee,profile}.icns "${RESOURCES}"

update-mime-database -V  "${RESOURCES}/share/mime"
cp -RL "${LOCAL_PREFIX}/share/locale" "${RESOURCES}/share/locale"

msg "Build glib database:"
mkdir -p ${RESOURCES}/share/glib-2.0
cp -LR {"${LOCAL_PREFIX}","${RESOURCES}"}/share/glib-2.0/schemas
"${LOCAL_PREFIX}/bin/glib-compile-schemas" "${RESOURCES}/share/glib-2.0/schemas"

# Append an LC_RPATH
msg "Registering @rpath into the main executable."
install_name_tool -add_rpath /Applications/"${LIB}" "${EXECUTABLE}" 2>/dev/null

ModifyInstallNames 2>/dev/null

# fix @rpath in Frameworks
msg "Registering @rpath in Frameworks folder."
for frameworklibs in "${LIB}"/*{dylib,so,cli}; do
    install_name_tool -delete_rpath ${LOCAL_PREFIX}/lib "${frameworklibs}" 2>/dev/null
    install_name_tool -add_rpath /Applications/"${LIB}" "${frameworklibs}" 2>/dev/null
done
install_name_tool -delete_rpath ${APP}/Contents/Frameworks "${EXECUTABLE}"-cli 2>/dev/null
install_name_tool -add_rpath /Applications/"${LIB}" "${EXECUTABLE}"-cli 2>/dev/null

# A Homebrew FFTW built with GCC may import libgomp. Use the same
# OpenMP runtime as the editor. Other FFTW builds need no rewriting.
fftw_omp="${LIB}/libfftw3f_omp.3.dylib"
if [[ -f "${fftw_omp}" ]] && otool -L "${fftw_omp}" | grep -Fq "/Applications/${LIB}/libgomp.1.dylib"; then
    install_name_tool -change "/Applications/${LIB}/libgomp.1.dylib" "/Applications/${LIB}/libomp.dylib" "${fftw_omp}" || exit 1
fi

# Merge the app with the other architecture to create the Universal app.
if [[ -n $UNIVERSAL_URL ]]; then
    msg "Getting Universal countercomponent."
    curl -L ${UNIVERSAL_URL} -o univ.zip
    msg "Extracting app."
    unzip univ.zip -d univapp
    hdiutil attach -mountpoint ./univmount univapp/*folder/*dmg
    if [[ $arch = "arm64" ]]; then
        cp -R ${APP} ${APP}-arm64
        minimum_arm64_version=$(f=$(cat ${APP}-arm64/Contents/Resources/AboutThisBuild.txt | grep mmacosx-version); echo "${f#*min=}" | cut -d ' ' -f1)
        cp -R univmount/${APP} ${APP}-x86_64
        minimum_x86_64_version=$(f=$(cat ${APP}-x86_64/Contents/Resources/AboutThisBuild.txt | grep mmacosx-version); echo "${f#*min=}" | cut -d ' ' -f1)
        echo "\n\n=====================================\n\n" >> ${APP}/Contents/Resources/AboutThisBuild.txt
        cat ${APP}-x86_64/Contents/Resources/AboutThisBuild.txt >> ${APP}/Contents/Resources/AboutThisBuild.txt
    else
        cp -R ${APP} ${APP}-x86_64
        minimum_x86_64_version=$(f=$(cat ${APP}-x86_64/Contents/Resources/AboutThisBuild.txt | grep mmacosx-version); echo "${f#*min=}" | cut -d ' ' -f1)
        cp -R univmount/${APP} ${APP}-arm64
        minimum_arm64_version=$(f=$(cat ${APP}-arm64/Contents/Resources/AboutThisBuild.txt | grep mmacosx-version); echo "${f#*min=}" | cut -d ' ' -f1)
        echo "\n\n=====================================\n\n" >> ${APP}/Contents/Resources/AboutThisBuild.txt
        cat ${APP}-arm64/Contents/Resources/AboutThisBuild.txt >> ${APP}/Contents/Resources/AboutThisBuild.txt
    fi
    cmake -DPROJECT_SOURCE_DATA_DIR=${PROJECT_SOURCE_DATA_DIR} -DCONTENTS=${CONTENTS} -Dversion=${PROJECT_FULL_VERSION} -DshortVersion=${PROJECT_VERSION} -Dminimum_arm64_version=${minimum_arm64_version} -Dminimum_x86_64_version=${minimum_x86_64_version} -Darch=${arch} -P ${PROJECT_SOURCE_DATA_DIR}/info-plist.cmake
    plutil -convert xml1 ${APP}/Contents/Info.plist
    hdiutil unmount ./univmount
    rm -r univapp
    # Create the fat main binary and move it into the new bundle
    lipo -create -output steep ${APP}-arm64/Contents/MacOS/steep ${APP}-x86_64/Contents/MacOS/steep
    lipo -create -output steep-cli ${APP}-arm64/Contents/MacOS/steep-cli ${APP}-x86_64/Contents/MacOS/steep-cli
    mv steep ${APP}/Contents/MacOS
    # Create all the fat dependencies and move them into the bundle
    for lib in ${APP}-arm64/Contents/Frameworks/* ; do
        lipo -create -output $(basename $lib) ${APP}-arm64/Contents/Frameworks/$(basename $lib) ${APP}-x86_64/Contents/Frameworks/$(basename $lib)
    done
    sudo mv *so *dylib ${APP}/Contents/Frameworks
    sudo mv *-cli ${APP}/Contents/MacOS
    rm -r ${APP}-arm64
    rm -r ${APP}-x86_64
else
    minimum_arm64_version=$(f=$(cat ${APP}/Contents/Resources/AboutThisBuild.txt | grep mmacosx-version); echo "${f#*min=}" | cut -d ' ' -f1)
    minimum_x86_64_version=${minimum_arm64_version}
        cmake -DPROJECT_SOURCE_DATA_DIR=${PROJECT_SOURCE_DATA_DIR} -DCONTENTS=${CONTENTS} -Dversion=${PROJECT_FULL_VERSION} -DshortVersion=${PROJECT_VERSION} -Dminimum_arm64_version=${minimum_arm64_version} -Dminimum_x86_64_version=${minimum_x86_64_version} -Darch=${arch} -P ${PROJECT_SOURCE_DATA_DIR}/info-plist.cmake
fi

# Codesign the app
if [[ -n $CODESIGNID ]]; then
    msg "Codesigning Application."
    iconv -f UTF-8 -t ASCII "${PROJECT_SOURCE_DATA_DIR}"/rt.entitlements > "${CMAKE_BUILD_TYPE}"/rt.entitlements
    plutil -convert xml1 "${CMAKE_BUILD_TYPE}"/rt.entitlements
    for frame in ${APP}/Contents/Frameworks/* ; do
        echo $frame
        codesign --preserve-metadata=identifier --digest-algorithm=sha1,sha256 --force --timestamp --strict -v -s "${CODESIGNID}" -i com.steep.Steep -o runtime --entitlements "${CMAKE_BUILD_TYPE}"/rt.entitlements $frame
    done
    for resource in ${APP}/Contents/Resources/* ; do
        echo $resource
        if [ ! -d $resource ]; then
            codesign --preserve-metadata=identifier --digest-algorithm=sha1,sha256 --force --timestamp --strict -v -s "${CODESIGNID}" -i com.steep.Steep -o runtime --entitlements "${CMAKE_BUILD_TYPE}"/rt.entitlements $resource
        else
            for subresource in ${APP}/Contents/Resources/$(basename $resource)/* ; do
                if [ ! -d $subresource ]; then
                    codesign --preserve-metadata=identifier --digest-algorithm=sha1,sha256 --force --timestamp --strict -v -s "${CODESIGNID}" -i com.steep.Steep -o runtime --entitlements "${CMAKE_BUILD_TYPE}"/rt.entitlements $subresource
                fi
            done
        fi
    done
    codesign --preserve-metadata=identifier --digest-algorithm=sha1,sha256 --force --timestamp --strict -v -s "${CODESIGNID}" -i com.steep.Steep -o runtime --entitlements "${CMAKE_BUILD_TYPE}"/rt.entitlements "${APP}"/Contents/MacOS/steep-cli
    codesign --preserve-metadata=identifier --digest-algorithm=sha1,sha256 --force --timestamp --strict -v -s "${CODESIGNID}" -i com.steep.Steep -o runtime --entitlements "${CMAKE_BUILD_TYPE}"/rt.entitlements "${APP}"/Contents/MacOS/steep
    codesign --preserve-metadata=identifier --digest-algorithm=sha1,sha256 --force --timestamp --strict -v -s "${CODESIGNID}" -i com.steep.Steep -o runtime --entitlements "${CMAKE_BUILD_TYPE}"/rt.entitlements "${APP}"
    spctl -a -vvvv "${APP}"
fi

# Notarize the app
if [[ -n $NOTARY ]]; then
    msg "Notarizing the application:"
    ditto -c -k --sequesterRsrc --keepParent "${APP}" "${APP}.zip"
    echo "Uploading..."
    sudo xcrun notarytool submit "${APP}.zip" ${NOTARY} --wait
    sudo xcrun stapler staple "${APP}"
fi

function CreateDmg {
    local srcDir="$(mktemp -dt $$.XXXXXXXXXXXX)"

    msg "Preparing disk image sources at ${srcDir}:"
    cp -R "${APP}" "${srcDir}"
    ln -s /Applications "${srcDir}"

    # Web bookmarks
    function CreateWebloc {
        defaults write "${srcDir}/$1" URL "$2"
        mv "${srcDir}/$1".{plist,webloc}
    }
    CreateWebloc       'Website' 'https://github.com/cheetohsum/Steep'
    CreateWebloc 'Documentation' 'https://rawpedia.rawtherapee.com/'
    CreateWebloc         'Forum' 'https://discuss.pixls.us/c/software/rawtherapee'
    CreateWebloc    'Report Bug' 'https://github.com/cheetohsum/Steep/issues/new'

    # Disk image name
    if [[ -n $UNIVERSAL_URL ]]; then
        arch="Universal"
    fi
    dmg_name="${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}"
    lower_build_type="$(tr '[:upper:]' '[:lower:]' <<< "$CMAKE_BUILD_TYPE")"
    if [[ $lower_build_type != release ]]; then
        dmg_name="${dmg_name}_${lower_build_type}"
    fi

    msg "Creating disk image:"
    if [[ $FANCY_DMG == "ON" ]]; then
        echo "Building Fancy .dmg"
        touch message
        MESSAGE="$(cat message)"
        local dmg_bkgd="${PWD}/rtdmg-bkgd.png"
        local dmg_font="/System/Library/Fonts/Menlo.ttc"
        magick ${PROJECT_SOURCE_DATA_DIR}/rtdmg-bkgd.png -pointsize 80 -font "${dmg_font}" -fill Black -draw "text 14,1307 '${PROJECT_FULL_VERSION}'" -fill Salmon -draw "text 10,1300 '${PROJECT_FULL_VERSION}'" "${dmg_bkgd}"
        magick "${dmg_bkgd}" -pointsize 90 -fill Black -gravity center -font "${dmg_font}" -draw "text 5,120 \"$MESSAGE\"" -fill Red -gravity center -font "${dmg_font}" -draw "text 1,124 \"$MESSAGE\"" "${dmg_bkgd}"
        create-dmg \
        --background "${dmg_bkgd}" \
        --volname ${PROJECT_NAME}_${PROJECT_FULL_VERSION} \
        --volicon ${PROJECT_SOURCE_DATA_DIR}/rtdmg.icns \
        --window-pos 72 72 \
        --window-size 1000 692 \
        --text-size 16 \
        --icon-size 80 \
        --icon ${APP} 250 238 \
        --icon Applications 700 238 \
        --icon Website.webloc 300 487 \
        --icon Forum.webloc 420 487 \
        --icon Report\ Bug.webloc 540 487 \
        --icon Documentation.webloc 680 487 \
        --no-internet-enable \
        --eula ${PROJECT_SOURCE_DATA_DIR}/../../LICENSE \
        --hdiutil-verbose \
        --hide-extension Website.webloc \
        --hide-extension Report\ Bug.webloc \
        --hide-extension Forum.webloc \
        --hide-extension Documentation.webloc \
        --filesystem APFS \
        ${dmg_name}.dmg ${srcDir}
    else
        hdiutil create -format UDBZ -fs HFS+ -srcdir "${srcDir}" -volname "${PROJECT_NAME}_${PROJECT_FULL_VERSION}" "${dmg_name}.dmg"
    fi

    # Sign disk image
    if [[ -n $CODESIGNID ]]; then
        msg "Signing disk image"
        codesign  --digest-algorithm=sha1,sha256 --force -v -s "${CODESIGNID}" --timestamp "${dmg_name}.dmg"
    fi

    # Notarize the dmg
    if ! test -z "$NOTARY"; then
        msg "Notarizing the dmg:"
        zip "${dmg_name}.dmg.zip" "${dmg_name}.dmg"
        echo "Uploading..."
        sudo xcrun notarytool submit "${dmg_name}.dmg.zip" ${NOTARY} --wait
    fi

    # Zip disk image for redistribution
    msg "Zipping disk image for redistribution:"
    mkdir "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}_folder"
    cp "${dmg_name}.dmg" "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}_folder/" || { echo "ERROR: DMG '${dmg_name}.dmg' not found — create-dmg likely failed."; exit 1; }
    cp "${PROJECT_NAME}.app/Contents/MacOS/steep-cli" "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}_folder/"
    codesign -s "${CODESIGNID}" -i com.steep.steep-cli -f "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}_folder/steep-cli"
    zip -r "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}.zip" "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}_folder/"
    if [[ $NIGHTLY == "ON" ]]; then
        cp "${PROJECT_NAME}_macOS_${MINIMUM_SYSTEM_VERSION}_${arch}_${PROJECT_FULL_VERSION}.zip" "${PROJECT_NAME}_macOS_${arch}_latest.zip"
    fi
    if [[ $CONTINUOUS == "ON" ]]; then
        BRANCH=$(git branch --show-current)
        if test -z "${BRANCH}"; then
            BRANCH=$(git rev-parse --short HEAD)
        fi
        # A Git branch may contain slashes, but this is a filename.
        BRANCH="$(printf '%s' "$BRANCH" | tr -c 'A-Za-z0-9._-' '-')"
        mv "${PROJECT_NAME}_macOS_${arch}_latest.zip" "${PROJECT_NAME}_${BRANCH}_macOS_${arch}_${CMAKE_BUILD_TYPE}.zip"
    fi
}

CreateDmg
msg "Finishing build:"
# Clean up items
rm *app.zip
rm *dmg.zip
rm univ.zip
echo "Script complete."
