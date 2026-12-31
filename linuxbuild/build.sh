#!/bin/sh
# Runs INSIDE the container, with the project bind-mounted at /project.
# Builds BlitzView natively against the aqt-installed Qt 6.8.3.
#
# Qt 6.8 Linux bundles FFmpeg 7.x .so files (libavcodec.so.61 etc.) in its
# lib/ directory, but provides no headers. We use upstream FFmpeg 7.1.1 headers
# from /opt/ffmpeg/include and Qt's bundled .so files for linking — exactly
# the same strategy as the Windows build.
set -eu

. /usr/src/deps.env

# gcc-toolset-12 provides a newer GCC (12.x) and libstdc++ than AlmaLinux 8's
# default GCC 8.5.0. The enable script puts the toolset's bin/ first on PATH.
. /opt/rh/gcc-toolset-12/enable

PROJECT=${PROJECT:-/project}
BUILD_DIR=${BUILD_DIR:-$PROJECT/build/linux}
BUILD_TYPE=${BUILD_TYPE:-Release}

QT_PREFIX="/opt/qt/$QT_VERSION/gcc_64"

# The lexiftool C API, fetched on the host by docker/fetch-lexiftool.sh
# (Makefile target lexiftool-linux) from the release selected in
# docker/lexiftool.env. Linked statically (lib/liblexiftool.a, built against
# glibc 2.28 like everything else here), so nothing of it lands in app/lib.
LEXIFTOOL_ROOT=${LEXIFTOOL_ROOT:-$PROJECT/downloads/lexiftool-capi-linux}
[ -f "$LEXIFTOOL_ROOT/lib/liblexiftool.a" ] || {
    echo "ERROR: no lexiftool C API at $LEXIFTOOL_ROOT -- run 'make lexiftool-linux' (docker/fetch-lexiftool.sh)" >&2
    exit 1
}

# exiflite, the same way (Makefile target exiflite-linux,
# docker/fetch-exiflite.sh, docker/exiflite.env). Linked statically
# (lib/libexiflite.a, plain C99 + libc), so nothing of it lands in app/lib.
# Its one dependency, zlib, is the system's libz.so.1 (zlib-devel in the
# image; deploy.sh's is_bundlable() leaves it to the target system).
EXIFLITE_ROOT=${EXIFLITE_ROOT:-$PROJECT/downloads/exiflite-linux}
[ -f "$EXIFLITE_ROOT/lib/libexiflite.a" ] || {
    echo "ERROR: no exiflite at $EXIFLITE_ROOT -- run 'make exiflite-linux' (docker/fetch-exiflite.sh)" >&2
    exit 1
}

# ---------------------------------------------------------------------------
# Configure.
#
# BuildInfo.h is generated on the HOST (by the Makefile) into
# build/linux/generated/, which is exactly the configure output dir the
# container sees at /project/build/linux/generated/. CMake uses the file
# verbatim (BV_USE_PREGENERATED_BUILDINFO).
#
# FFMPEG_INCLUDE_DIR: upstream FFmpeg 7.x headers (from deps.sh).
# FFMPEG_LIB_DIR: Qt's bundled FFmpeg .so files — the ONLY copy in the package.
# ---------------------------------------------------------------------------
mkdir -p "$BUILD_DIR"

echo "--- configuring ($BUILD_TYPE, Ninja):"
cmake \
    -S "$PROJECT" \
    -B "$BUILD_DIR" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_PREFIX_PATH="$QT_PREFIX" \
    -DFFMPEG_INCLUDE_DIR="/opt/ffmpeg/include" \
    -DFFMPEG_LIB_DIR="$QT_PREFIX/lib" \
    -DLEXIFTOOL_ROOT="$LEXIFTOOL_ROOT" \
    -DEXIFLITE_ROOT="$EXIFLITE_ROOT" \
    -DBV_USE_PREGENERATED_BUILDINFO=ON

# ---------------------------------------------------------------------------
# Build.
# ---------------------------------------------------------------------------
echo "--- building:"
cmake --build "$BUILD_DIR" --parallel

# ---------------------------------------------------------------------------
# Structural self-check: show linked FFmpeg libraries.
# Must be Qt's FFmpeg (.so.61), not the system's (.so.59).
# ---------------------------------------------------------------------------
EXE="$BUILD_DIR/blitzview"
test -f "$EXE"
echo "--- linked FFmpeg libraries:"
ldd "$EXE" | grep -E 'libav|libsw' || true
echo "--- linked Qt libraries:"
ldd "$EXE" | grep Qt || true

# lexiftool is linked statically: a liblexiftool.so here would mean the link
# picked the shared library that sits next to the archive in the zip.
if ldd "$EXE" | grep -q lexiftool; then
    echo "ERROR: blitzview links liblexiftool.so -- lexiftool must be linked statically" >&2
    exit 1
fi
echo "--- lexiftool: linked statically ($(sed -n 2p "$LEXIFTOOL_ROOT/.release" 2>/dev/null || echo "$LEXIFTOOL_ROOT"))"

# exiflite likewise: a libexiflite.so here would mean the link picked the
# shared library next to the archive.
if ldd "$EXE" | grep -q exiflite; then
    echo "ERROR: blitzview links libexiflite.so -- exiflite must be linked statically" >&2
    exit 1
fi
echo "--- exiflite: linked statically ($(sed -n 2p "$EXIFLITE_ROOT/.release" 2>/dev/null || echo "$EXIFLITE_ROOT"))"

echo "BUILD OK: $EXE"
