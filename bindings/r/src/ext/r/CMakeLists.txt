cmake_minimum_required(VERSION 3.21)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/rumi/rumi.h")

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION" RUMI_VERSION_FULL)
string(STRIP "${RUMI_VERSION_FULL}" RUMI_VERSION_FULL)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" RUMI_VERSION_NUMERIC
    "${RUMI_VERSION_FULL}")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/include/rumi/rumi.h"
    RUMI_API_VERSION_LINE REGEX "^#define RUMI_API_VERSION [0-9]+$")
if(NOT RUMI_API_VERSION_LINE)
    message(FATAL_ERROR "rumi.h has no numeric RUMI_API_VERSION")
endif()
string(REGEX REPLACE ".*RUMI_API_VERSION ([0-9]+).*" "\\1"
    RUMI_API_VERSION "${RUMI_API_VERSION_LINE}")

project(rumi
    VERSION     ${RUMI_VERSION_NUMERIC}
    DESCRIPTION "Stateless raster storage for AI4EO"
    LANGUAGES   CXX C
)

option(RUMI_BUILD_SHARED_LIB  "Build standalone librumi for direct link"          OFF)
option(RUMI_BUILD_STATIC_LIB  "Build static librumi for embedding"                 OFF)
option(RUMI_BUILD_TESTS       "Build the C++ component tests"                     OFF)
option(RUMI_BUILD_FUZZERS     "Build libFuzzer harnesses (requires Clang)"         OFF)
option(RUMI_BUILD_GPU         "Build GPU decoding support"                         OFF)
option(RUMI_WERROR            "Treat warnings in rumi C++ as errors"              OFF)

# geozl supplies OpenZL transitively from the repository root.
set(RUMI_GEOZL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../extern/geozl"
    CACHE PATH "Path to the geozl submodule source")
set(RUMI_KARU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../extern/karu"
    CACHE PATH "Path to the internal karu transport source")

# Examples: -DRUMI_SANITIZE=thread or -DRUMI_SANITIZE=address,undefined.
set(RUMI_SANITIZE "" CACHE STRING "Sanitizer to compile and link with")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_CXX_STANDARD              23)
set(CMAKE_CXX_STANDARD_REQUIRED     ON)
set(CMAKE_CXX_EXTENSIONS            OFF)

# geozl and OpenZL require C; rumi itself is C++.
set(CMAKE_C_STANDARD                11)
set(CMAKE_C_STANDARD_REQUIRED       ON)
set(CMAKE_C_EXTENSIONS              OFF)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Export compile_commands.json for editor tooling.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Export only RUMI_API symbols. Vendored codec symbols remain private.
set(CMAKE_CXX_VISIBILITY_PRESET     hidden)
set(CMAKE_C_VISIBILITY_PRESET       hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

include(GNUInstallDirs)

# GeoZL and OpenZL run inside every read and write, so a sanitized build
# instruments them too, and undefined behavior fails the run.
if(RUMI_SANITIZE)
    add_compile_options(-fsanitize=${RUMI_SANITIZE} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${RUMI_SANITIZE})
    if(RUMI_SANITIZE MATCHES "undefined")
        add_compile_options(-fno-sanitize-recover=undefined)
    endif()
endif()

# Link geozl and OpenZL statically into rumi without exporting their APIs.
set(BUILD_SHARED_LIBS OFF)
set(GEOZL_BUILD_KERNELS_SHARED OFF CACHE BOOL "" FORCE)   # the cffi kernels lib is a Python concern
set(GEOZL_BUILD_GPU ${RUMI_BUILD_GPU} CACHE BOOL "" FORCE)
# rumi reads on CUDA and Metal, so leave out the other runtimes and their programs.
set(GEOZL_GPU_VULKAN OFF CACHE BOOL "" FORCE)
set(GEOZL_GPU_HIP OFF CACHE BOOL "" FORCE)
add_subdirectory(${RUMI_GEOZL_DIR}/core ${CMAKE_CURRENT_BINARY_DIR}/geozl EXCLUDE_FROM_ALL)
target_compile_definitions(geozl PUBLIC GEOZL_STATIC)
if(APPLE AND RUMI_BUILD_GPU)
    # Both Python packages load their own GeoZL copy. Objective-C class names
    # are process-global even when the library symbols are hidden.
    target_compile_definitions(geozl PRIVATE
        "$<$<COMPILE_LANGUAGE:OBJC>:GeozlMetalProgram=RumiGeozlMetalProgram>"
        "$<$<COMPILE_LANGUAGE:OBJC>:GeozlMetalBatch=RumiGeozlMetalBatch>"
        "$<$<COMPILE_LANGUAGE:OBJC>:GeozlMetalMemory=RumiGeozlMetalMemory>")
endif()

# Karu is an internal source dependency. It owns local and remote transport,
# but its symbols and headers are not installed as part of Rumi.
set(KARU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(KARU_WERROR ${RUMI_WERROR} CACHE BOOL "" FORCE)
set(KARU_SANITIZE "${RUMI_SANITIZE}" CACHE STRING "" FORCE)
add_subdirectory(${RUMI_KARU_DIR} ${CMAKE_CURRENT_BINARY_DIR}/karu EXCLUDE_FROM_ALL)
if(WIN32 AND CURL_USE_STATIC_LIBS)
    target_compile_definitions(karu PRIVATE CURL_STATICLIB)
endif()

set(RUMI_SOURCES
    src/parser.cpp
    src/error.cpp
    src/builder.cpp
    src/geokeys.cpp
    src/geozl.cpp
    src/write.cpp
    src/plan.cpp
    src/source.cpp
    src/read.cpp
    src/gpu.cpp
    src/pattern.cpp
    src/trailer.cpp
    src/capi.cpp
    src/dlpack.cpp
)

# Internal compile and link settings shared by rumi targets.
add_library(rumi_config INTERFACE)
target_include_directories(rumi_config INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(rumi_config INTERFACE
    geozl::geozl
    karu::internal
)
target_compile_definitions(rumi_config INTERFACE
    RUMI_VERSION_STRING="${RUMI_VERSION_FULL}"
    RUMI_BUILD_GPU=$<BOOL:${RUMI_BUILD_GPU}>
)
# Warning flags for rumi sources only.
target_compile_options(rumi_config INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic -Wformat=2>
    $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/W4 /permissive->
)
if(RUMI_WERROR)
    target_compile_options(rumi_config INTERFACE
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Werror>
        $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/WX>
    )
endif()

set(RUMI_LIBRARY_CHECKS
    _GLIBCXX_ASSERTIONS
    _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE)

# Sanitizers must be enabled for both compilation and linking.
if(RUMI_SANITIZE)
    target_compile_options(rumi_config INTERFACE
        -fsanitize=${RUMI_SANITIZE} -fno-omit-frame-pointer -g)
    target_link_options(rumi_config INTERFACE
        -fsanitize=${RUMI_SANITIZE})
endif()

if(RUMI_BUILD_SHARED_LIB AND RUMI_BUILD_STATIC_LIB)
    message(FATAL_ERROR "choose either RUMI_BUILD_SHARED_LIB or RUMI_BUILD_STATIC_LIB")
endif()

if(RUMI_BUILD_SHARED_LIB OR RUMI_BUILD_STATIC_LIB)
    if(RUMI_BUILD_SHARED_LIB)
        set(RUMI_LIB_TYPE SHARED)
    else()
        set(RUMI_LIB_TYPE STATIC)
    endif()
    add_library(rumi ${RUMI_LIB_TYPE} ${RUMI_SOURCES})
    add_library(rumi::rumi ALIAS rumi)
    target_link_libraries(rumi PUBLIC rumi_config)
    if(RUMI_BUILD_SHARED_LIB)
        target_compile_definitions(rumi PRIVATE RUMI_BUILD)
        # Static dependencies are implementation details of the C API. Hiding
        # their symbols avoids collisions when a host loads its own copy.
        if(APPLE)
            target_link_options(rumi PRIVATE "LINKER:-exported_symbol,_rumi_*")
        elseif(UNIX)
            target_link_options(rumi PRIVATE
                "LINKER:--exclude-libs,ALL"
                "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/rumi.map")
            set_property(TARGET rumi APPEND PROPERTY
                LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/rumi.map")
        endif()
        # GeoZL brings OpenZL, which compiles itself with -g even in Release.
        # Keep that debug info out of the shipped library.
        if(NOT MSVC)
            target_link_options(rumi PRIVATE $<$<CONFIG:Release,MinSizeRel>:LINKER:-S>)
        endif()
        set_target_properties(rumi PROPERTIES
            VERSION   ${PROJECT_VERSION}
            SOVERSION ${RUMI_API_VERSION}
        )
    else()
        target_compile_definitions(rumi PUBLIC RUMI_STATIC)
    endif()

    if(RUMI_BUILD_SHARED_LIB)
        install(TARGETS rumi
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
        # Install the C ABI and its generated dtype and DLPack dependencies.
        install(FILES
            include/rumi/rumi.h
            include/rumi/rumi_dtypes.def
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/rumi
        )
        install(FILES include/dlpack/dlpack.h
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/dlpack
        )
    endif()
endif()

# Component tests compile internal sources directly.
if(RUMI_BUILD_TESTS)
    enable_testing()
    # R and Julia bind the C ABI, so keep the installed header consumable by a
    # real C11 compiler rather than testing it only from C++ and CFFI.
    add_library(rumi_c_header_check OBJECT tests/test_c_header.c)
    target_include_directories(rumi_c_header_check PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(rumi_c_header_check PRIVATE
        $<$<COMPILE_LANG_AND_ID:C,GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
        $<$<COMPILE_LANG_AND_ID:C,MSVC>:/W4>)
    if(RUMI_WERROR)
        target_compile_options(rumi_c_header_check PRIVATE
            $<$<COMPILE_LANG_AND_ID:C,GNU,Clang,AppleClang>:-Werror>
            $<$<COMPILE_LANG_AND_ID:C,MSVC>:/WX>)
    endif()

    add_executable(rumi_tests tests/test_core.cpp ${RUMI_SOURCES})
    add_dependencies(rumi_tests rumi_c_header_check)
    target_link_libraries(rumi_tests PRIVATE rumi_config)
    target_compile_definitions(rumi_tests PRIVATE RUMI_STATIC
                               ${RUMI_LIBRARY_CHECKS})
    if(RUMI_SANITIZE STREQUAL "thread")
        # TSAN cannot run the post-fork thread-creation test.
        target_compile_definitions(rumi_tests PRIVATE RUMI_TSAN)
    endif()
    add_test(NAME core COMMAND rumi_tests)
endif()

if(RUMI_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "RUMI_BUILD_FUZZERS requires Clang/libFuzzer")
    endif()
    foreach(surface IN ITEMS header info pattern read)
        add_executable(rumi_${surface}_fuzzer
            ${CMAKE_CURRENT_SOURCE_DIR}/../fuzz/${surface}_fuzzer.cpp
            ${RUMI_SOURCES})
        target_link_libraries(rumi_${surface}_fuzzer PRIVATE rumi_config)
        target_compile_definitions(rumi_${surface}_fuzzer PRIVATE RUMI_STATIC
                                   ${RUMI_LIBRARY_CHECKS})
        target_compile_options(rumi_${surface}_fuzzer PRIVATE
            -fsanitize=fuzzer-no-link)
        target_link_options(rumi_${surface}_fuzzer PRIVATE -fsanitize=fuzzer)
    endforeach()
endif()

message(STATUS "")
message(STATUS "rumi ${RUMI_VERSION_FULL}")
message(STATUS "  C API version:   ${RUMI_API_VERSION}")
message(STATUS "  geozl:          ${RUMI_GEOZL_DIR}")
message(STATUS "  OpenZL:         via geozl")
message(STATUS "  karu:           ${RUMI_KARU_DIR} (internal)")
message(STATUS "  Standalone lib: ${RUMI_BUILD_SHARED_LIB}")
message(STATUS "  Static lib:     ${RUMI_BUILD_STATIC_LIB}")
message(STATUS "  Tests:          ${RUMI_BUILD_TESTS}")
message(STATUS "  Fuzzers:        ${RUMI_BUILD_FUZZERS}")
message(STATUS "  GPU:            ${RUMI_BUILD_GPU}")
message(STATUS "  Warnings error: ${RUMI_WERROR}")
message(STATUS "  Sanitize:       ${RUMI_SANITIZE}")
message(STATUS "")
