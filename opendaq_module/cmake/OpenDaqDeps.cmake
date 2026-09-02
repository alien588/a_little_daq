# Locate an installed openDAQ SDK and make find_package(openDAQ) work.
#
# Why this file exists: openDAQ's build tree exports an openDAQConfig.cmake
# that include()s an openDAQ.cmake which only exists in an *install* tree, so
# find_package against a build directory always fails. And an install tree
# bundles the headers and static libs of its dependencies (fmt, tsl-ordered-map,
# date, xxHash) without shipping their CMake packages, so openDAQConfig's
# find_dependency calls fail there too.
#
# So: install the SDK once,
#
#     cmake --install <opendaq-build-dir> --config Release --prefix <prefix>
#
# then point OPENDAQ_SDK_ROOT at <prefix>. This file declares the imported
# targets openDAQConfig expects, from the install tree's own bundled files.

if(NOT DEFINED OPENDAQ_SDK_ROOT OR OPENDAQ_SDK_ROOT STREQUAL "")
    message(FATAL_ERROR
        "OPENDAQ_SDK_ROOT is not set. Point it at an installed openDAQ SDK, e.g.\n"
        "  -DOPENDAQ_SDK_ROOT=C:/Projects/openDAQ/build/_sdk_install\n"
        "Create one with:\n"
        "  cmake --install <opendaq-build-dir> --config Release --prefix <prefix>")
endif()

if(NOT EXISTS "${OPENDAQ_SDK_ROOT}/lib/cmake/opendaq/openDAQConfig.cmake")
    message(FATAL_ERROR
        "No openDAQConfig.cmake under ${OPENDAQ_SDK_ROOT}/lib/cmake/opendaq.\n"
        "OPENDAQ_SDK_ROOT must be an INSTALLED SDK prefix, not a build directory.")
endif()

set(_daq_inc "${OPENDAQ_SDK_ROOT}/include")

# fmt: a real static library in the install tree.
if(NOT TARGET fmt::fmt)
    add_library(daqdep_fmt STATIC IMPORTED GLOBAL)
    set_target_properties(daqdep_fmt PROPERTIES
        IMPORTED_LOCATION "${OPENDAQ_SDK_ROOT}/lib/fmt.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${_daq_inc}")
    add_library(fmt::fmt ALIAS daqdep_fmt)
endif()

# fmt's header-only flavour, which openDAQ's exported targets also reference.
if(NOT TARGET fmt::fmt-header-only)
    add_library(daqdep_fmt_header_only INTERFACE IMPORTED GLOBAL)
    set_target_properties(daqdep_fmt_header_only PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_daq_inc}"
        INTERFACE_COMPILE_DEFINITIONS "FMT_HEADER_ONLY=1")
    add_library(fmt::fmt-header-only ALIAS daqdep_fmt_header_only)
endif()

# xxHash: also a real static library.
if(NOT TARGET xxHash::xxhash)
    add_library(daqdep_xxhash STATIC IMPORTED GLOBAL)
    set_target_properties(daqdep_xxhash PROPERTIES
        IMPORTED_LOCATION "${OPENDAQ_SDK_ROOT}/lib/xxhash.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${_daq_inc}")
    add_library(xxHash::xxhash ALIAS daqdep_xxhash)
endif()

# tsl-ordered-map and date are header-only as openDAQ consumes them.
foreach(_spec "tsl::ordered_map|daqdep_tsl" "date::date|daqdep_date")
    string(REPLACE "|" ";" _parts "${_spec}")
    list(GET _parts 0 _alias)
    list(GET _parts 1 _real)
    if(NOT TARGET ${_alias})
        add_library(${_real} INTERFACE IMPORTED GLOBAL)
        set_target_properties(${_real} PROPERTIES
            INTERFACE_INCLUDE_DIRECTORIES "${_daq_inc}")
        add_library(${_alias} ALIAS ${_real})
    endif()
endforeach()

# Tell find_dependency the packages are already satisfied.
set(fmt_FOUND TRUE)
set(xxHash_FOUND TRUE)
set(tsl-ordered-map_FOUND TRUE)
set(date_FOUND TRUE)

find_package(openDAQ REQUIRED
    PATHS "${OPENDAQ_SDK_ROOT}/lib/cmake/opendaq"
    NO_DEFAULT_PATH)

# openDAQ loads modules from a directory at runtime; report it so the caller
# knows where a built module has to land to be discovered.
set(DAQJAM_MODULES_DIR "${OPENDAQ_SDK_ROOT}/bin/modules"
    CACHE PATH "directory openDAQ scans for modules")
message(STATUS "openDAQ SDK:     ${OPENDAQ_SDK_ROOT}")
message(STATUS "module drop dir: ${DAQJAM_MODULES_DIR}")
