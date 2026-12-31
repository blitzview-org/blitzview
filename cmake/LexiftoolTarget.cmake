# Defines the interface target `bv_lexiftool`, which BlitzView links against
# for its direct use of the lexiftool C API.
#
# lexiftool is exiftool (the Perl tool) running as an in-process C library:
# no Perl interpreter, no child process per file, no -stay_open pipe
# protocol. It exposes metadata reading/writing and embedded-thumbnail
# extraction through a small C header (lexiftool.h).
#
# Release zips are published as GitHub release assets of
# blitzview-org/lexiftool, named lexiftool-capi-{linux,macos,windows}-<version>.zip.
# Each zip holds one top-level folder named like the zip, containing:
#   include/lexiftool.h
#   lib/liblexiftool.a            (macOS: a universal x86_64+arm64 archive;
#                                  Windows: the MinGW static archive)
#   lib/pkgconfig/lexiftool.pc
#   LICENSE, LICENSE-THIRD-PARTY, licenses/   (shipped by the deploy scripts)
# plus the shared library (.so/.dylib, or lexiftool.dll + import libraries
# on Windows), which BlitzView does not use.
#
# Two ways to configure this target:
#
#   1. LEXIFTOOL_ROOT (cache variable) pointing at that folder of an
#      unpacked release zip, or a local embedded build with the same
#      include/ + lib/ layout. Used for portable builds and for dev builds
#      that have no system package. The static archive is linked by its
#      full path, not -llexiftool: a liblexiftool.so sits right next to it
#      in the same lib/ directory, and a plain -l flag would prefer that
#      shared library over the static one we actually want.
#
#   2. Otherwise, pkg-config looks for a system-installed lexiftool
#      (lexiftool.pc) and links it as an imported target. This is the
#      normal path once distributions start packaging lexiftool.
#
# The portable builds (winbuild/, linuxbuild/, macbuild/) take path 1: the
# Makefile (or macbuild/build.sh) runs docker/fetch-lexiftool.sh, which
# downloads the release selected in docker/lexiftool.env, flattens the zip's
# top-level folder into downloads/lexiftool-capi-<platform>/ and the build
# scripts pass that directory as LEXIFTOOL_ROOT.

add_library(bv_lexiftool INTERFACE)

if(LEXIFTOOL_ROOT)
    set(_bv_lexiftool_header "${LEXIFTOOL_ROOT}/include/lexiftool.h")
    set(_bv_lexiftool_lib "${LEXIFTOOL_ROOT}/lib/liblexiftool.a")

    if(NOT EXISTS "${_bv_lexiftool_header}" OR NOT EXISTS "${_bv_lexiftool_lib}")
        message(FATAL_ERROR
            "LEXIFTOOL_ROOT is set to '${LEXIFTOOL_ROOT}' but it does not "
            "contain include/lexiftool.h and lib/liblexiftool.a. Point it at "
            "an unpacked lexiftool-capi-*.zip release "
            "(github.com/blitzview-org/lexiftool releases) or a local "
            "embedded build with that layout.")
    endif()

    target_include_directories(bv_lexiftool INTERFACE "${LEXIFTOOL_ROOT}/include")
    target_link_libraries(bv_lexiftool INTERFACE "${_bv_lexiftool_lib}")

    if(NOT WIN32)
        target_link_libraries(bv_lexiftool INTERFACE m pthread)
    endif()

    if(WIN32)
        # Required by lexiftool.h to select the static-linkage declarations
        # on Windows (MinGW cross build, see toolchain-mingw.cmake / winbuild/):
        # without it LEXIFTOOL_API expands to __declspec(dllimport) and the
        # link against the archive fails with unresolved __imp_lexiftool_*
        # symbols. An INTERFACE compile definition is enough -- it reaches
        # every translation unit of a target that links bv_lexiftool, so
        # the header always sees it before inclusion.
        target_compile_definitions(bv_lexiftool INTERFACE LEXIFTOOL_STATIC)
    endif()

    # APPLE: the archive in the macos release zip is already a universal
    # (x86_64+arm64) static library, nothing extra needed here.
else()
    find_package(PkgConfig)
    set(_bv_lexiftool_found FALSE)
    if(PkgConfig_FOUND)
        pkg_check_modules(LEXIFTOOL IMPORTED_TARGET lexiftool)
        if(LEXIFTOOL_FOUND)
            set(_bv_lexiftool_found TRUE)
            target_link_libraries(bv_lexiftool INTERFACE PkgConfig::LEXIFTOOL)
        endif()
    endif()

    if(NOT _bv_lexiftool_found)
        message(FATAL_ERROR
            "Could not find the lexiftool C API. Either:\n"
            "  1. Set -DLEXIFTOOL_ROOT=<dir> to an unpacked "
            "lexiftool-capi-*.zip release (github.com/blitzview-org/lexiftool "
            "releases) or a local embedded build, containing include/lexiftool.h "
            "and lib/liblexiftool.a; or\n"
            "  2. Install a system lexiftool package providing a pkg-config "
            "module named 'lexiftool' (lexiftool.pc).")
    endif()
endif()
