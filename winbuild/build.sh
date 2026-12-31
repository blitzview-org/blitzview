#!/bin/sh
# Runs INSIDE the container, with the project bind-mounted at /project.
#
# Cross-compiles BlitzView for Windows using a Linux-hosted MinGW compiler.
# The compiler runs natively on Linux — no Wine overhead per compile step.
# Wine is only used for Qt host tools (moc, uic, rcc) via CMake's
# CMAKE_CROSSCOMPILING_EMULATOR mechanism.
set -eu

. /usr/src/deps.env

PROJECT=${PROJECT:-/project}
BUILD_DIR=${BUILD_DIR:-$PROJECT/build/windows}
BUILD_TYPE=${BUILD_TYPE:-Release}

QT_PREFIX_WIN="/opt/qt/$QT_VERSION/mingw_64"
QT_PREFIX_HOST="/opt/qt/$QT_VERSION/gcc_64"

# The lexiftool C API, fetched on the host by docker/fetch-lexiftool.sh
# (Makefile target lexiftool-windows) from the release selected in
# docker/lexiftool.env. Linked statically: lib/liblexiftool.a is the MinGW
# archive, and cmake/LexiftoolTarget.cmake adds the LEXIFTOOL_STATIC define
# its header needs. The zip's lexiftool.dll / lexiftool.lib are for MSVC
# users and are not shipped.
LEXIFTOOL_ROOT=${LEXIFTOOL_ROOT:-$PROJECT/downloads/lexiftool-capi-windows}
[ -f "$LEXIFTOOL_ROOT/lib/liblexiftool.a" ] || {
    echo "ERROR: no lexiftool C API at $LEXIFTOOL_ROOT -- run 'make lexiftool-windows' (docker/fetch-lexiftool.sh)" >&2
    exit 1
}

# exiflite, the same way (Makefile target exiflite-windows,
# docker/fetch-exiflite.sh, docker/exiflite.env). lib/libexiflite.a is the
# MinGW-w64 static archive; cmake/ExifliteTarget.cmake adds EXIFLITE_STATIC
# and links the zip's lib/libz.a (zlib for MinGW-w64, which exiflite needs)
# statically too, so neither adds a DLL.
# The zip's exiflite.dll / exiflite.lib / exiflite_dll.lib are for MSVC users
# and are not shipped.
EXIFLITE_ROOT=${EXIFLITE_ROOT:-$PROJECT/downloads/exiflite-windows}
[ -f "$EXIFLITE_ROOT/lib/libexiflite.a" ] || {
    echo "ERROR: no exiflite at $EXIFLITE_ROOT -- run 'make exiflite-windows' (docker/fetch-exiflite.sh)" >&2
    exit 1
}

# ---------------------------------------------------------------------------
# Configure. FFMPEG_ROOT points at the headers from deps.sh plus the import
# libraries generated from Qt's own FFmpeg DLLs by importlibs.sh.
#
# BuildInfo.h is generated on the HOST (by the Makefile) into
# build/windows/generated/, which is exactly the configure output dir the
# container sees at /project/build/windows/generated/. CMake picks that file
# up verbatim (BV_USE_PREGENERATED_BUILDINFO); the builder image deliberately
# has no git, so no commit/date plumbing flows through here anymore.
# ---------------------------------------------------------------------------
mkdir -p "$BUILD_DIR"

echo "--- configuring ($BUILD_TYPE, Ninja, MinGW cross):"
cmake \
    -S "$PROJECT" \
    -B "$BUILD_DIR" \
    -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$PROJECT/cmake/toolchain-mingw.cmake" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_PREFIX_PATH="$QT_PREFIX_WIN" \
    -DQT_HOST_PATH="$QT_PREFIX_HOST" \
    -DFFMPEG_INCLUDE_DIR="/opt/ffmpeg/include" \
    -DFFMPEG_LIB_DIR="/opt/ffmpeg/lib" \
    -DLEXIFTOOL_ROOT="$LEXIFTOOL_ROOT" \
    -DEXIFLITE_ROOT="$EXIFLITE_ROOT" \
    -DBV_USE_PREGENERATED_BUILDINFO=ON

# ---------------------------------------------------------------------------
# Build.
# ---------------------------------------------------------------------------
echo "--- building:"
cmake --build "$BUILD_DIR" --parallel

# ---------------------------------------------------------------------------
# Structural self-check: prove we produced a PE executable and show what it
# imports. The FFmpeg DLL names here must be Qt's versioned ones — if a second
# FFmpeg ever sneaks in, this is where it shows up.
# ---------------------------------------------------------------------------
EXE="$BUILD_DIR/blitzview.exe"
test -f "$EXE"
echo "--- imported DLLs:"
x86_64-w64-mingw32-objdump -p "$EXE" | grep 'DLL Name' | sort

# lexiftool is linked statically: a lexiftool.dll import here would mean the
# link picked the import library (liblexiftool.dll.a) instead of the archive.
if x86_64-w64-mingw32-objdump -p "$EXE" | grep -qi 'DLL Name: lexiftool'; then
    echo "ERROR: blitzview.exe imports lexiftool.dll -- lexiftool must be linked statically" >&2
    exit 1
fi
echo "--- lexiftool: linked statically ($(sed -n 2p "$LEXIFTOOL_ROOT/.release" 2>/dev/null || echo "$LEXIFTOOL_ROOT"))"

# exiflite likewise: an exiflite.dll import would mean the DLL's import
# library was linked instead of the archive.
if x86_64-w64-mingw32-objdump -p "$EXE" | grep -qi 'DLL Name: exiflite'; then
    echo "ERROR: blitzview.exe imports exiflite.dll -- exiflite must be linked statically" >&2
    exit 1
fi
if x86_64-w64-mingw32-objdump -p "$EXE" | grep -qi 'DLL Name: zlib'; then
    echo "ERROR: blitzview.exe imports a zlib DLL -- exiflite's zlib must be linked statically" >&2
    exit 1
fi
echo "--- exiflite: linked statically ($(sed -n 2p "$EXIFLITE_ROOT/.release" 2>/dev/null || echo "$EXIFLITE_ROOT"))"

echo "BUILD OK: $EXE"
