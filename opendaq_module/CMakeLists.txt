cmake_minimum_required(VERSION 3.24)
project(daqjam_usb_module VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(DAQJAM_BUILD_MODULE "Build the openDAQ module (needs an installed SDK)" ON)
option(DAQJAM_BUILD_TESTS  "Build the wire-protocol tests" ON)

if(MSVC)
    # openDAQ 3.40+ bundles a version of fmt whose base.h hard-fails with
    #   static_assert: 'Unicode support requires compiling with /utf-8'
    # openDAQ's own build sets this flag globally, so an in-tree module never
    # notices; an out-of-tree one has to set it itself. Applied globally rather
    # than per target because every target that includes an openDAQ header
    # pulls fmt in transitively.
    add_compile_options(/utf-8)
endif()

# --- The wire layer -----------------------------------------------------
#
# Deliberately free of openDAQ: it is the same code the device speaks, and
# keeping it independent means it can be tested (and ported) without the SDK.

add_library(daqjam_usb_wire STATIC
    src/usb_wire.cpp
)
target_include_directories(daqjam_usb_wire PUBLIC include)
set_target_properties(daqjam_usb_wire PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MSVC)
    target_compile_options(daqjam_usb_wire PRIVATE /W4)
else()
    target_compile_options(daqjam_usb_wire PRIVATE -Wall -Wextra)
endif()

# --- Tests --------------------------------------------------------------

if(DAQJAM_BUILD_TESTS)
    enable_testing()

    # The golden vectors come from the Python reference implementation, so a
    # divergence between the two shows up as a failing C++ test rather than as
    # two implementations that are each self-consistently wrong.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_custom_command(
            OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden_vectors.inc"
            COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_vectors.py"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_vectors.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/../usb_framing.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/../native_wire.py"
            COMMENT "Regenerating golden wire vectors from usb_framing.py"
            VERBATIM)
    else()
        message(STATUS "Python3 not found: using the checked-in golden vectors as-is")
    endif()

    add_executable(daqjam_usb_wire_tests
        tests/test_usb_wire.cpp
        src/serial_enumerator.cpp
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden_vectors.inc"
    )
    target_link_libraries(daqjam_usb_wire_tests PRIVATE daqjam_usb_wire)
    target_include_directories(daqjam_usb_wire_tests PRIVATE include)
    if(MSVC)
        # SetupAPI: serial port enumeration for device discovery.
        target_link_libraries(daqjam_usb_wire_tests PRIVATE setupapi)
    endif()
    target_include_directories(daqjam_usb_wire_tests PRIVATE tests)
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden_vectors.inc"
        PROPERTIES HEADER_FILE_ONLY ON)

    add_test(NAME usb_wire COMMAND daqjam_usb_wire_tests)
endif()

# --- The openDAQ module -------------------------------------------------

if(DAQJAM_BUILD_MODULE)
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    include(OpenDaqDeps)

    add_library(daqjam_usb_module SHARED
        src/module_dll.cpp
        src/daqjam_usb_module_impl.cpp
        src/daqjam_usb_device_impl.cpp
        src/daqjam_usb_channel_impl.cpp
        src/byte_link.cpp
        src/serial_enumerator.cpp
        src/sniffer_session.cpp
    )

    target_include_directories(daqjam_usb_module PRIVATE include)
    target_link_libraries(daqjam_usb_module PRIVATE daqjam_usb_wire daq::opendaq)

    # What openDAQ's own opendaq_set_module_properties() would set for an
    # in-tree module. Without OPENDAQ_MODULE_EXPORTS the export macros resolve
    # to __declspec(dllimport) and every entry point fails to compile;
    # OPENDAQ_TRACK_SHARED_LIB_OBJECT_COUNT is what declares the object counter
    # that DEFINE_MODULE_EXPORTS defines. (OPENDAQ_LINKS_OPENDAQ arrives via
    # daq::opendaq's interface definitions.)
    target_compile_definitions(daqjam_usb_module PRIVATE
        BUILDING_SHARED_LIBRARY
        OPENDAQ_TRACK_SHARED_LIB_OBJECT_COUNT
        OPENDAQ_MODULE_EXPORTS)

    # openDAQ discovers modules by the ".module<shared-suffix>" name ending.
    set_target_properties(daqjam_usb_module PROPERTIES
        PREFIX ""
        OUTPUT_NAME "daqjam_usb_module"
        SUFFIX ".module${CMAKE_SHARED_LIBRARY_SUFFIX}")

    if(MSVC)
        target_compile_options(daqjam_usb_module PRIVATE /bigobj /W3)
        # ws2_32 for the TCP link used to test without hardware,
        # setupapi for serial port enumeration during device discovery.
        target_link_libraries(daqjam_usb_module PRIVATE ws2_32 setupapi)
    endif()

    # Integration host: loads the module into a real Instance and reads the
    # published signals back through a StreamReader. Must be C++ rather than
    # the Python bindings, which on this machine are a different SDK version.
    if(DAQJAM_BUILD_TESTS)
        add_executable(daqjam_module_host tests/module_host.cpp)
        target_link_libraries(daqjam_module_host PRIVATE daq::opendaq)
        if(MSVC)
            target_compile_options(daqjam_module_host PRIVATE /bigobj)
        endif()
        add_dependencies(daqjam_module_host daqjam_usb_module)
    endif()

    # Drop the built module where the SDK's ModuleManager will find it.
    add_custom_command(TARGET daqjam_usb_module POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DAQJAM_MODULES_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:daqjam_usb_module>" "${DAQJAM_MODULES_DIR}"
        COMMENT "Installing module into ${DAQJAM_MODULES_DIR}"
        VERBATIM)
endif()
