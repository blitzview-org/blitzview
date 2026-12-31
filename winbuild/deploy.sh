#!/bin/sh
# Runs INSIDE the container, after build.sh. Turns the bare blitzview.exe into
# a directory that can actually run: Qt DLLs, platform/imageformat/multimedia
# plugins, and the FFmpeg DLLs.
#
# windeployqt is a Windows executable that runs under Wine — it is the real
# Windows tool here (that is why QT_HOST_PATH points to the Linux Qt for
# cross-compilation, but deployment needs the actual Windows DLL inspection).
set -eu

. /usr/src/deps.env

PROJECT=${PROJECT:-/project}
BUILD_DIR=${BUILD_DIR:-$PROJECT/build/windows}
# The portable layout: BlitzView.exe (launcher) at the top, everything else
# tucked into app/.
PORTABLE_DIR=${PORTABLE_DIR:-$BUILD_DIR/BlitzView}
DEPLOY_DIR=$PORTABLE_DIR/app
# The unpacked lexiftool C API zip (see build.sh); its license texts ship.
LEXIFTOOL_ROOT=${LEXIFTOOL_ROOT:-$PROJECT/downloads/lexiftool-capi-windows}
# The unpacked exiflite zip (see build.sh); its license texts ship.
EXIFLITE_ROOT=${EXIFLITE_ROOT:-$PROJECT/downloads/exiflite-windows}

QT_PREFIX_WIN="/opt/qt/$QT_VERSION/mingw_64"
MINGW_RUNTIME="/opt/mingw/x86_64-w64-mingw32/lib"

# Wine must find the Qt and MinGW runtime DLLs when running windeployqt.exe.
# Qt's bin/ is here too, so windeployqt can load the Qt libraries it inspects.
WINEPATH="$QT_PREFIX_WIN/bin;$MINGW_RUNTIME"
export WINEPATH

rm -rf "$PORTABLE_DIR"
mkdir -p "$DEPLOY_DIR"
cp "$BUILD_DIR/blitzview.exe" "$DEPLOY_DIR/"
# Renamed on copy — see the case-insensitivity note in CMakeLists.txt.
cp "$BUILD_DIR/blitzview-launcher.exe" "$PORTABLE_DIR/BlitzView.exe"

# Run windeployqt under Wine — it inspects the PE executable and copies
# the Qt DLLs, plugins, and platform files it needs.
wine "$QT_PREFIX_WIN/bin/windeployqt.exe" \
    --release \
    --no-translations \
    --no-system-d3d-compiler \
    --no-opengl-sw \
    "$DEPLOY_DIR/blitzview.exe"

# MinGW runtime DLLs. These come from the cross-compiler, not Qt, so
# windeployqt does not know about them: the AmanoTeam toolchain names its
# libstdc++ "libstdc++.dll" (not "libstdc++-6.dll") and uses libgcc_s_seh.dll
# for SEH unwinding. blitzview.exe imports both directly.
for dll in libgcc_s_seh.dll libstdc++.dll libwinpthread.dll; do
    [ -f "$MINGW_RUNTIME/$dll" ] || continue
    [ -f "$DEPLOY_DIR/$dll" ] || cp "$MINGW_RUNTIME/$dll" "$DEPLOY_DIR/"
done

# windeployqt resolves Qt's own dependencies. BlitzView additionally imports
# the FFmpeg DLLs directly (video thumbnails), and depending on the Qt version
# windeployqt does not always follow those. Copy whatever is missing — this is
# the same single set of DLLs Qt Multimedia uses, never a second copy.
for dll in "$QT_PREFIX_WIN/bin/avcodec"-*.dll \
           "$QT_PREFIX_WIN/bin/avformat"-*.dll \
           "$QT_PREFIX_WIN/bin/avutil"-*.dll \
           "$QT_PREFIX_WIN/bin/swscale"-*.dll \
           "$QT_PREFIX_WIN/bin/swresample"-*.dll; do
    [ -f "$dll" ] || continue
    [ -f "$DEPLOY_DIR/$(basename "$dll")" ] || cp "$dll" "$DEPLOY_DIR/"
done

# kimageformats plugins (XCF, PSD, TGA, QOI, ...). windeployqt does pick these
# up in practice, because the builder image installs them into the same
# imageformats directory it deploys from -- but that is incidental, not a
# documented guarantee, and a package silently missing them reads fewer formats
# than the Linux one. Copy whatever is not already there and fail loudly if
# there is nothing to copy, which is what actually catches a builder image
# built without kimageformats.
KIMG_SRC="$QT_PREFIX_WIN/plugins/imageformats"
mkdir -p "$DEPLOY_DIR/imageformats"
kimg_count=0
for dll in "$KIMG_SRC"/kimg_*.dll; do
    [ -f "$dll" ] || continue
    cp "$dll" "$DEPLOY_DIR/imageformats/"
    kimg_count=$((kimg_count + 1))
done
[ "$kimg_count" -gt 0 ] || {
    echo "ERROR: no kimg_*.dll in $KIMG_SRC -- the builder image did not build" >&2
    echo "       kimageformats, see docker/deps.sh" >&2
    exit 1
}
echo "--- kimageformats plugins bundled: $kimg_count"

# ---------------------------------------------------------------------------
# License texts — ship the component licenses plus a platform-specific README
# with the source-offer / upstream links. ONLY the components that exist on
# Windows are copied: the X11/xcb/xkbcommon family (libX11, libxkbcommon,
# xcb-util) is bundled solely by the Linux xcb platform plugin and is not
# present here.
# ---------------------------------------------------------------------------
#
# Shipping a binary WITHOUT these texts violates the GPL/LGPL, so a missing
# directory is a hard build failure -- never a silent skip.
#
# The README is a template: the component versions are substituted from what
# is actually bundled, so the source offer can never point at the wrong
# upstream tarball after a Qt bump.
echo "--- copying licenses:"
mkdir -p "$PORTABLE_DIR/licenses"

QT_SERIES=$(echo "$QT_VERSION" | cut -d. -f1,2)
FFMPEG_LIBS=$(ls "$DEPLOY_DIR"/av*.dll "$DEPLOY_DIR"/sw*.dll 2>/dev/null |
              xargs -n1 basename | sed 's/\.dll$//; s/-/ /' | sort | tr '\n' ',' | sed 's/,$//; s/,/, /g')
[ -n "$FFMPEG_LIBS" ] || { echo "ERROR: no bundled FFmpeg DLLs found" >&2; exit 1; }

# The lexiftool identity, from the stamp docker/fetch-lexiftool.sh wrote next
# to the unpacked zip (its second line is the asset name).
LEXIFTOOL_VERSION=$(sed -n '2s/^lexiftool-capi-[a-z]*-\(.*\)\.zip$/\1/p' "$LEXIFTOOL_ROOT/.release" 2>/dev/null || true)
[ -n "$LEXIFTOOL_VERSION" ] || { echo "ERROR: cannot read the lexiftool version from $LEXIFTOOL_ROOT/.release" >&2; exit 1; }
# The exiflite identity, the same way (docker/fetch-exiflite.sh's stamp).
EXIFLITE_VERSION=$(sed -n '2s/^exiflite-[a-z]*-\(.*\)\.zip$/\1/p' "$EXIFLITE_ROOT/.release" 2>/dev/null || true)
[ -n "$EXIFLITE_VERSION" ] || { echo "ERROR: cannot read the exiflite version from $EXIFLITE_ROOT/.release" >&2; exit 1; }
sed -e "s/@QT_VERSION@/$QT_VERSION/g" \
    -e "s/@QT_SERIES@/$QT_SERIES/g" \
    -e "s/@FFMPEG_LIBS@/$FFMPEG_LIBS/g" \
    -e "s/@KF_VERSION@/$KF_VERSION/g" \
    -e "s/@LEXIFTOOL_VERSION@/$LEXIFTOOL_VERSION/g" \
    -e "s/@EXIFLITE_VERSION@/$EXIFLITE_VERSION/g" \
    "$PROJECT/licenses/README-windows.txt.in" > "$PORTABLE_DIR/licenses/README.txt"
if grep -q '@[A-Z_]*@' "$PORTABLE_DIR/licenses/README.txt"; then
    echo "ERROR: unsubstituted placeholder in licenses/README.txt" >&2
    grep -n '@[A-Z_]*@' "$PORTABLE_DIR/licenses/README.txt" >&2
    exit 1
fi

# No ICU here: the MinGW Qt build does not bundle it (unlike the Linux one).
for sub in BlitzView Qt FFmpeg kimageformats mingw-runtime; do
    if [ ! -d "$PROJECT/licenses/$sub" ]; then
        echo "ERROR: licenses/$sub is missing -- the package must not ship without it" >&2
        exit 1
    fi
    cp -r "$PROJECT/licenses/$sub" "$PORTABLE_DIR/licenses/"
done

# lexiftool -- linked statically into the executable, so its license texts
# ship like every other component's. They are copied from the fetched release
# zip itself (LICENSE: Artistic License / GPL-1.0-or-later, as Perl;
# LICENSE-THIRD-PARTY and licenses/: ExifTool's and the embedded Lua, PCRE2,
# zlib, Brotli, XZ, bzip2 and zstd notices) rather than from a checked-in
# copy, so they always describe the lexiftool build actually linked.
for f in LICENSE LICENSE-THIRD-PARTY; do
    [ -s "$LEXIFTOOL_ROOT/$f" ] || {
        echo "ERROR: $LEXIFTOOL_ROOT/$f is missing -- the package must not ship without it" >&2
        exit 1
    }
done
[ -d "$LEXIFTOOL_ROOT/licenses" ] || {
    echo "ERROR: $LEXIFTOOL_ROOT/licenses/ is missing -- the package must not ship without it" >&2
    exit 1
}
mkdir -p "$PORTABLE_DIR/licenses/lexiftool"
cp "$LEXIFTOOL_ROOT/LICENSE" "$LEXIFTOOL_ROOT/LICENSE-THIRD-PARTY" "$PORTABLE_DIR/licenses/lexiftool/"
cp -r "$LEXIFTOOL_ROOT/licenses" "$PORTABLE_DIR/licenses/lexiftool/licenses"

# exiflite -- linked statically as well; its LICENSE (Artistic License /
# GPL-1.0-or-later, as Perl, with ExifTool's copyright notice) and
# LICENSE-THIRD-PARTY (zlib's notice; exiflite needs zlib) come from the
# fetched release zip, like lexiftool's.
for f in LICENSE LICENSE-THIRD-PARTY; do
    [ -s "$EXIFLITE_ROOT/$f" ] || {
        echo "ERROR: $EXIFLITE_ROOT/$f is missing -- the package must not ship without it" >&2
        exit 1
    }
done
mkdir -p "$PORTABLE_DIR/licenses/exiflite"
cp "$EXIFLITE_ROOT/LICENSE" "$EXIFLITE_ROOT/LICENSE-THIRD-PARTY" "$PORTABLE_DIR/licenses/exiflite/"
find "$PORTABLE_DIR/licenses" -type f | sort

# ---------------------------------------------------------------------------
# Self-check: every DLL the executable imports must be present next to it or
# be a Windows system DLL. This is what catches a missing deployment before
# a user does.
# ---------------------------------------------------------------------------
missing=0
for dep in $(x86_64-w64-mingw32-objdump -p "$DEPLOY_DIR/blitzview.exe" \
             | sed -n 's/^\s*DLL Name: //p'); do
    case "$dep" in
        KERNEL32.dll|msvcrt.dll|SHELL32.dll|USER32.dll|GDI32.dll|ADVAPI32.dll|\
        ole32.dll|OLEAUT32.dll|WS2_32.dll|dbghelp.dll|VERSION.dll|COMDLG32.dll)
            continue ;;   # shipped with Windows
    esac
    if [ ! -f "$DEPLOY_DIR/$dep" ]; then
        echo "MISSING: $dep"
        missing=$((missing + 1))
    fi
done
[ "$missing" -eq 0 ] || { echo "deployment incomplete"; exit 1; }

# The launcher is linked -static, so it must import nothing but system DLLs.
# If that ever regresses it would need the DLLs it exists to hide.
for dep in $(x86_64-w64-mingw32-objdump -p "$PORTABLE_DIR/BlitzView.exe" \
             | sed -n 's/^\s*DLL Name: //p'); do
    case "$dep" in
        KERNEL32.dll|msvcrt.dll|SHELL32.dll|SHLWAPI.dll|USER32.dll|ADVAPI32.dll)
            continue ;;
    esac
    echo "launcher unexpectedly imports $dep — it must be self-contained"
    exit 1
done

echo "--- portable package: $PORTABLE_DIR"
du -sh "$PORTABLE_DIR"
ls "$PORTABLE_DIR"
echo "PORTABLE OK"
