# Defines the interface target `bv_exiflite`, which BlitzView links against
# for its fast metadata path (ExifThumbExtractor, the video XMP scan in
# FfmpegThumbExtractor).
#
# exiflite is a small, read-only metadata reader in plain C that reports a
# fixed set of tags (capture time, user tags, orientation, image size,
# embedded thumbnail) under ExifTool's names with ExifTool's values, and says
# per tag whether that answer is exact. Where it is not, BlitzView reads the
# file through lexiftool (cmake/LexiftoolTarget.cmake).
#
# Release zips are published as GitHub release assets of
# blitzview-org/exiflite, named exiflite-{linux,macos,windows}-<version>.zip.
# Each zip holds one top-level folder named like the zip, containing:
#   include/exiflite.h
#   lib/libexiflite.a             (macOS: a universal x86_64+arm64 archive;
#                                  Windows: the MinGW-w64 static archive)
#   lib/libz.a, include/zlib.h    (Windows only: zlib for MinGW-w64, msvcrt)
#   lib/pkgconfig/exiflite.pc, lib/cmake/exiflite/
#   LICENSE, LICENSE-THIRD-PARTY  (shipped by the deploy scripts)
# plus the shared library (.so/.dylib, or exiflite.dll + MSVC libraries on
# Windows) and the exiflite command-line tool, which BlitzView does not use.
#
# Two ways to configure this target:
#
#   1. EXIFLITE_ROOT (cache variable) pointing at that folder of an unpacked
#      release zip, or a local build with the same include/ + lib/ layout.
#      Used for portable builds and for dev builds that have no system
#      package. The static archive is linked by its full path, not
#      -lexiflite: a libexiflite.so (or the Windows import libraries) sits
#      right next to it in the same lib/ directory, and a plain -l flag would
#      prefer that shared library over the static one we actually want.
#
#   2. Otherwise, pkg-config looks for a system-installed exiflite
#      (exiflite.pc) and links it as an imported target.
#
# zlib: exiflite inflates the compressed parts of Google HDR+ maker notes,
# so its static archive needs zlib after it on the link line (-lexiflite
# -lz, exiflite.pc's Libs.private). The shared library carries that
# dependency itself. Path 1 therefore adds zlib explicitly: on Linux and
# macOS the system's (find_package(ZLIB); libz.so.1 / the SDK's libz), on
# Windows the static lib/libz.a the zip ships for MinGW-w64 (the cross
# toolchain's sysroot has no zlib, and a static zlib adds no DLL). Path 2
# adds it only when pkg-config resolved a static archive.
#
# The portable builds (winbuild/, linuxbuild/, macbuild/) take path 1: the
# Makefile (or macbuild/build.sh) runs docker/fetch-exiflite.sh, which
# downloads the release selected in docker/exiflite.env, flattens the zip's
# top-level folder into downloads/exiflite-<platform>/ and the build scripts
# pass that directory as EXIFLITE_ROOT.

add_library(bv_exiflite INTERFACE)

if(EXIFLITE_ROOT)
    set(_bv_exiflite_header "${EXIFLITE_ROOT}/include/exiflite.h")
    set(_bv_exiflite_lib "${EXIFLITE_ROOT}/lib/libexiflite.a")

    if(NOT EXISTS "${_bv_exiflite_header}" OR NOT EXISTS "${_bv_exiflite_lib}")
        message(FATAL_ERROR
            "EXIFLITE_ROOT is set to '${EXIFLITE_ROOT}' but it does not "
            "contain include/exiflite.h and lib/libexiflite.a. Point it at "
            "an unpacked exiflite-*.zip release "
            "(github.com/blitzview-org/exiflite releases) or a local build "
            "with that layout.")
    endif()

    target_include_directories(bv_exiflite INTERFACE "${EXIFLITE_ROOT}/include")
    target_link_libraries(bv_exiflite INTERFACE "${_bv_exiflite_lib}")

    # zlib after the archive (INTERFACE link items keep their order).
    if(WIN32 AND EXISTS "${EXIFLITE_ROOT}/lib/libz.a")
        target_link_libraries(bv_exiflite INTERFACE "${EXIFLITE_ROOT}/lib/libz.a")
    else()
        find_package(ZLIB)
        if(NOT ZLIB_FOUND)
            message(FATAL_ERROR
                "exiflite's static library (EXIFLITE_ROOT) needs zlib, but "
                "none was found. Install zlib's development files (e.g. "
                "zlib-devel / zlib1g-dev), or point ZLIB_ROOT at a zlib.")
        endif()
        target_link_libraries(bv_exiflite INTERFACE ZLIB::ZLIB)
    endif()

    if(WIN32)
        # Required by exiflite.h to select the static-linkage declarations
        # on Windows (MinGW cross build): without it EXIFLITE_API expands to
        # __declspec(dllimport) and the link against the archive fails with
        # unresolved __imp_exiflite_* symbols. An INTERFACE compile
        # definition reaches every translation unit of a target that links
        # bv_exiflite, so the header always sees it before inclusion.
        target_compile_definitions(bv_exiflite INTERFACE EXIFLITE_STATIC)
    endif()

    # APPLE: the archive in the macos release zip is already a universal
    # (x86_64+arm64) static library, nothing extra needed here.
else()
    find_package(PkgConfig)
    set(_bv_exiflite_found FALSE)
    if(PkgConfig_FOUND)
        pkg_check_modules(EXIFLITE IMPORTED_TARGET exiflite)
        if(EXIFLITE_FOUND)
            set(_bv_exiflite_found TRUE)
            target_link_libraries(bv_exiflite INTERFACE PkgConfig::EXIFLITE)
            # The imported target carries the plain (shared) link flags.
            # Where only a static libexiflite.a is installed, -lexiflite
            # resolves to it and Libs.private (-lz) is missing: add zlib.
            set(_bv_exiflite_libs ${EXIFLITE_LINK_LIBRARIES})
            list(FILTER _bv_exiflite_libs INCLUDE REGEX "exiflite[^/]*\\.a$")
            if(_bv_exiflite_libs)
                find_package(ZLIB REQUIRED)
                target_link_libraries(bv_exiflite INTERFACE ZLIB::ZLIB)
            endif()
        endif()
    endif()

    if(NOT _bv_exiflite_found)
        message(FATAL_ERROR
            "Could not find the exiflite library. Either:\n"
            "  1. Set -DEXIFLITE_ROOT=<dir> to an unpacked exiflite-*.zip "
            "release (github.com/blitzview-org/exiflite releases) or a local "
            "build, containing include/exiflite.h and lib/libexiflite.a; or\n"
            "  2. Install a system exiflite package providing a pkg-config "
            "module named 'exiflite' (exiflite.pc).")
    endif()
endif()
