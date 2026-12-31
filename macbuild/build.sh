#!/bin/sh
# Runs NATIVELY on a macOS host (no container -- unlike winbuild/linuxbuild,
# there is no Linux-hosted cross-compiler for macOS).
#
# Builds a universal2 (x86_64 + arm64) BlitzView.app against the
# aqtinstall-provided Qt "macos" kit, which already ships as a universal
# binary itself -- one Qt download covers both CPU architectures.
#
# Qt bundles FFmpeg 7.x .dylib files in its lib/ directory but no headers,
# exactly like the Linux/Windows builds; fetch-ffmpeg-headers.sh gets the
# matching upstream headers.
set -eu

PROJECT=${PROJECT:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}
BUILD_DIR=${BUILD_DIR:-$PROJECT/build/macos}
BUILD_TYPE=${BUILD_TYPE:-Release}
QT_MACOS_PREFIX=${QT_MACOS_PREFIX:?"set QT_MACOS_PREFIX to the aqtinstall Qt macOS prefix (e.g. \$HOME/Qt/6.8.3/macos)"}
FFMPEG_INCLUDE_DIR=${FFMPEG_INCLUDE_DIR:-$BUILD_DIR/ffmpeg-include}
LEXIFTOOL_ROOT=${LEXIFTOOL_ROOT:-$PROJECT/downloads/lexiftool-capi-macos}
EXIFLITE_ROOT=${EXIFLITE_ROOT:-$PROJECT/downloads/exiflite-macos}

mkdir -p "$BUILD_DIR"

"$PROJECT/macbuild/fetch-ffmpeg-headers.sh" "$FFMPEG_INCLUDE_DIR"

# ---------------------------------------------------------------------------
# lexiftool C API -- the metadata library, linked statically. Same release
# choice as the Linux/Windows builds (docker/lexiftool.env), fetched by the
# same script; the macOS zip's lib/liblexiftool.a is already a universal
# (x86_64 + arm64) archive, so it links straight into the universal2 app.
# Downloads only when the resolved release differs from what is unpacked there.
# ---------------------------------------------------------------------------
sh "$PROJECT/docker/fetch-lexiftool.sh" macos "$LEXIFTOOL_ROOT"

echo "--- lexiftool static archive architectures:"
lipo -archs "$LEXIFTOOL_ROOT/lib/liblexiftool.a"
case " $(lipo -archs "$LEXIFTOOL_ROOT/lib/liblexiftool.a") " in
    *' x86_64 '*) case " $(lipo -archs "$LEXIFTOOL_ROOT/lib/liblexiftool.a") " in *' arm64 '*) : ;; *) echo "ERROR: liblexiftool.a lacks the arm64 slice" >&2; exit 1 ;; esac ;;
    *) echo "ERROR: liblexiftool.a lacks the x86_64 slice" >&2; exit 1 ;;
esac

# ---------------------------------------------------------------------------
# exiflite -- the fast metadata reader, linked statically, the same way
# (docker/exiflite.env, docker/fetch-exiflite.sh); its macOS zip's
# lib/libexiflite.a is a universal (x86_64 + arm64) archive too.
# ---------------------------------------------------------------------------
sh "$PROJECT/docker/fetch-exiflite.sh" macos "$EXIFLITE_ROOT"

echo "--- exiflite static archive architectures:"
lipo -archs "$EXIFLITE_ROOT/lib/libexiflite.a"
case " $(lipo -archs "$EXIFLITE_ROOT/lib/libexiflite.a") " in
    *' x86_64 '*) case " $(lipo -archs "$EXIFLITE_ROOT/lib/libexiflite.a") " in *' arm64 '*) : ;; *) echo "ERROR: libexiflite.a lacks the arm64 slice" >&2; exit 1 ;; esac ;;
    *) echo "ERROR: libexiflite.a lacks the x86_64 slice" >&2; exit 1 ;;
esac

# ---------------------------------------------------------------------------
# kimageformats — the image format plugins Qt does not ship (XCF, PSD, TGA,
# QOI, DDS, HDR, PCX, ...). Same pinned version as the Linux/Windows builder
# image, read from the same file so it is maintained in one place.
#
# Installed INTO the Qt prefix, so macdeployqt picks the plugins up with Qt's
# own ones -- the same arrangement as the other two platforms.
#
# The CMAKE_DISABLE_FIND_PACKAGE_* denials matter MORE here than in the
# container: a GitHub runner may well have libavif/OpenEXR/LibRaw from
# Homebrew lying around, those are single-architecture, and linking one would
# break the universal2 build. Denying them keeps the output independent of
# whatever the runner happens to have installed. Keep in sync with
# docker/deps.sh.
# ---------------------------------------------------------------------------
. "$PROJECT/docker/deps.env"

KF_SRC_DIR="$BUILD_DIR/kf-src"
KF_HOST_PREFIX="$BUILD_DIR/kf-host"

# Skipped when the plugins are already in the prefix. In CI the Qt prefix is a
# restored cache keyed on docker/deps.env -- the same file KF_VERSION lives in,
# so a version bump invalidates that cache and rebuilds these along with Qt,
# while an unchanged pin costs nothing on every later run.
if [ ! -f "$QT_MACOS_PREFIX/plugins/imageformats/kimg_xcf.dylib" ]; then
    echo "--- building kimageformats $KF_VERSION (universal2):"
    mkdir -p "$KF_SRC_DIR"
    (
        cd "$KF_SRC_DIR"
        curl -L -o ecm-src.tar.xz "$ECM_SRC_URL"
        shasum -a 256 -c - <<EOF
$ECM_SRC_SHA256  ecm-src.tar.xz
EOF
        curl -L -o kimageformats-src.tar.xz "$KIMAGEFORMATS_SRC_URL"
        shasum -a 256 -c - <<EOF
$KIMAGEFORMATS_SRC_SHA256  kimageformats-src.tar.xz
EOF
        tar xJf ecm-src.tar.xz
        tar xJf kimageformats-src.tar.xz
    )

    # ECM is pure CMake modules; its doc targets need Sphinx and fail without it.
    cmake -S "$KF_SRC_DIR/extra-cmake-modules-$KF_VERSION" -B "$BUILD_DIR/b-ecm" \
        -G Ninja -Wno-dev \
        -DCMAKE_INSTALL_PREFIX="$KF_HOST_PREFIX" \
        -DBUILD_TESTING=OFF \
        -DBUILD_HTML_DOCS=OFF -DBUILD_MAN_DOCS=OFF -DBUILD_QTHELP_DOCS=OFF
    cmake --build "$BUILD_DIR/b-ecm" --target install

    cmake -S "$KF_SRC_DIR/kimageformats-$KF_VERSION" -B "$BUILD_DIR/b-kif" \
        -G Ninja -Wno-dev \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="x86_64;arm64" \
        -DCMAKE_INSTALL_PREFIX="$QT_MACOS_PREFIX" \
        -DCMAKE_PREFIX_PATH="$QT_MACOS_PREFIX;$KF_HOST_PREFIX" \
        -DBUILD_TESTING=OFF \
        -DKIMAGEFORMATS_DDS=ON \
        -DKIMAGEFORMATS_JXL=OFF \
        -DKIMAGEFORMATS_JXR=OFF \
        -DKIMAGEFORMATS_HEIF=OFF \
        -DCMAKE_DISABLE_FIND_PACKAGE_libavif=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_OpenEXR=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_LibRaw=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_KF6Archive=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_OpenJPEG=ON
    cmake --build "$BUILD_DIR/b-kif" --parallel
    cmake --install "$BUILD_DIR/b-kif"

    # ECM's plugin install dir differs per platform; normalise to where Qt
    # looks. Same fix as in docker/deps.sh.
    if [ -d "$QT_MACOS_PREFIX/lib/plugins/imageformats" ]; then
        mkdir -p "$QT_MACOS_PREFIX/plugins/imageformats"
        mv "$QT_MACOS_PREFIX/lib/plugins/imageformats/"kimg_* \
           "$QT_MACOS_PREFIX/plugins/imageformats/"
        rm -rf "$QT_MACOS_PREFIX/lib/plugins"
    fi
fi

echo "--- kimageformats plugins in the Qt prefix:"
ls "$QT_MACOS_PREFIX/plugins/imageformats/" | grep '^kimg_' || {
    echo "ERROR: kimageformats build produced no plugins" >&2
    exit 1
}

# Every plugin must be universal2 and free of non-Qt dependencies -- a
# single-architecture plugin would make the package fail on the other CPU.
for plug in "$QT_MACOS_PREFIX/plugins/imageformats/"kimg_*; do
    archs=$(lipo -archs "$plug")
    case " $archs " in
        *' x86_64 '*) case " $archs " in *' arm64 '*) : ;; *) false ;; esac ;;
        *) false ;;
    esac || { echo "ERROR: $plug is not universal2 ($archs)" >&2; exit 1; }
    if otool -L "$plug" | grep -qE 'libavif|libheif|libjxl|libraw|OpenEXR|Imath|libopenjp2|KF6Archive'; then
        echo "ERROR: $plug pulled in an optional codec dependency:" >&2
        otool -L "$plug" >&2
        exit 1
    fi
done

# ---------------------------------------------------------------------------
# Configure. CMAKE_OSX_ARCHITECTURES builds both slices in one pass; Xcode's
# command line tools carry both x86_64 and arm64 SDK support regardless of
# which architecture the runner itself is.
#
# BuildInfo.h uses the normal native GenerateBuildInfo CMake target (see
# CMakeLists.txt) -- unlike the Windows/Linux containers, git is available
# here directly, so there is no host-pregeneration step to do.
# ---------------------------------------------------------------------------
echo "--- configuring ($BUILD_TYPE, Ninja, universal2):"
cmake \
    -S "$PROJECT" \
    -B "$BUILD_DIR" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_OSX_ARCHITECTURES="x86_64;arm64" \
    -DCMAKE_PREFIX_PATH="$QT_MACOS_PREFIX" \
    -DFFMPEG_INCLUDE_DIR="$FFMPEG_INCLUDE_DIR" \
    -DFFMPEG_LIB_DIR="$QT_MACOS_PREFIX/lib" \
    -DLEXIFTOOL_ROOT="$LEXIFTOOL_ROOT" \
    -DEXIFLITE_ROOT="$EXIFLITE_ROOT"

echo "--- building:"
cmake --build "$BUILD_DIR" --parallel

# ---------------------------------------------------------------------------
# Structural self-check: prove the executable is a universal2 binary and show
# what it links. The FFmpeg entries here must be Qt's bundled .dylib names --
# if a second FFmpeg ever sneaks in, this is where it shows up.
# ---------------------------------------------------------------------------
APP="$BUILD_DIR/BlitzView.app"
EXE="$APP/Contents/MacOS/BlitzView"
test -f "$EXE"

echo "--- architectures:"
lipo -archs "$EXE"
case " $(lipo -archs "$EXE") " in
    *' x86_64 '*) case " $(lipo -archs "$EXE") " in *' arm64 '*) : ;; *) echo "ERROR: missing arm64 slice" >&2; exit 1 ;; esac ;;
    *) echo "ERROR: missing x86_64 slice" >&2; exit 1 ;;
esac

echo "--- linked FFmpeg libraries:"
otool -L "$EXE" | grep -E 'libav|libsw' || true
echo "--- linked Qt frameworks:"
otool -L "$EXE" | grep -i Qt || true

# lexiftool is linked statically: a liblexiftool dylib here would mean the
# link picked the dylib that sits next to the archive in the zip.
if otool -L "$EXE" | grep -q lexiftool; then
    echo "ERROR: BlitzView links liblexiftool.dylib -- lexiftool must be linked statically" >&2
    exit 1
fi
echo "--- lexiftool: linked statically ($(sed -n 2p "$LEXIFTOOL_ROOT/.release" 2>/dev/null || echo "$LEXIFTOOL_ROOT"))"

# exiflite likewise (a libexiflite dylib here = the dylib next to the archive).
if otool -L "$EXE" | grep -q exiflite; then
    echo "ERROR: BlitzView links libexiflite.dylib -- exiflite must be linked statically" >&2
    exit 1
fi
echo "--- exiflite: linked statically ($(sed -n 2p "$EXIFLITE_ROOT/.release" 2>/dev/null || echo "$EXIFLITE_ROOT"))"

echo "BUILD OK: $APP"
