cmake_minimum_required(VERSION 3.21)

project(geozl
    DESCRIPTION "Geospatial codec extensions for OpenZL"
    LANGUAGES   C
)

option(GEOZL_BUILD_FULL           "Build the library that links OpenZL, off builds only the kernels" ON)
option(GEOZL_BUILD_KERNELS_SHARED "Build the pure C kernels shared library for Python" ON)
option(GEOZL_USE_SYSTEM_OPENZL    "Link an installed OpenZL instead of the submodule" OFF)
option(GEOZL_SANITIZE             "Build with ASan and UBSan, for tests and fuzzing" OFF)
option(GEOZL_WERROR               "Turn geozl warnings into errors, for CI" OFF)
option(GEOZL_BUILD_FUZZERS        "Build the libFuzzer harnesses, needs clang and FULL" OFF)
option(GEOZL_BUILD_WASM           "Build the wasm64 JavaScript module" OFF)
option(GEOZL_WASM32               "Build that module for wasm32, with OpenZL patched" OFF)
option(GEOZL_BUILD_GPU            "Build the internal Metal, CUDA, HIP or Vulkan runtime" OFF)
# Vulkan is opt-in on macOS for MoltenVK. Emscripten uses WebGPU.
if(APPLE OR EMSCRIPTEN)
    option(GEOZL_GPU_VULKAN       "Add the Vulkan runtime to the GPU build" OFF)
else()
    option(GEOZL_GPU_VULKAN       "Add the Vulkan runtime to the GPU build" ON)
endif()
# AMD ships ROCm for x86-64 Linux.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    option(GEOZL_GPU_HIP          "Add the HIP runtime to the GPU build" ON)
else()
    option(GEOZL_GPU_HIP          "Add the HIP runtime to the GPU build" OFF)
endif()
set(GEOZL_OPENZL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../extern/openzl"
    CACHE PATH "Path to the OpenZL submodule source")

if(GEOZL_BUILD_WASM AND NOT EMSCRIPTEN)
    message(FATAL_ERROR "GEOZL_BUILD_WASM requires an Emscripten toolchain")
endif()
if(GEOZL_BUILD_WASM AND NOT GEOZL_BUILD_FULL)
    message(FATAL_ERROR "GEOZL_BUILD_WASM requires GEOZL_BUILD_FULL=ON")
endif()
# WebAssembly builds need the WebGPU backend.
if(GEOZL_BUILD_WASM)
    set(GEOZL_BUILD_GPU ON)
endif()
if(GEOZL_BUILD_GPU AND NOT GEOZL_BUILD_FULL)
    message(FATAL_ERROR "GEOZL_BUILD_GPU requires GEOZL_BUILD_FULL=ON")
endif()
if(GEOZL_BUILD_FUZZERS AND NOT GEOZL_BUILD_FULL)
    message(FATAL_ERROR "GEOZL_BUILD_FUZZERS requires GEOZL_BUILD_FULL=ON")
endif()

# Freeze geozl's linkage before OpenZL touches BUILD_SHARED_LIBS. A standalone
# build is shared; a parent that explicitly sets OFF gets a static library.
# OpenZL may restore an initially undefined value as an empty cache entry, so
# empty still means the standalone default. Use a fresh build tree to change it.
if(GEOZL_BUILD_WASM)
    set(GEOZL_LIB_TYPE STATIC CACHE INTERNAL "geozl library type" FORCE)
elseif(NOT DEFINED GEOZL_LIB_TYPE)
    if(DEFINED BUILD_SHARED_LIBS
       AND NOT BUILD_SHARED_LIBS STREQUAL ""
       AND NOT BUILD_SHARED_LIBS)
        set(GEOZL_LIB_TYPE STATIC CACHE INTERNAL "geozl library type")
    else()
        set(GEOZL_LIB_TYPE SHARED CACHE INTERNAL "geozl library type")
    endif()
endif()
message(STATUS "geozl linkage: ${GEOZL_LIB_TYPE}")

# A parent project owns its build type. The bundled zstd still fills an empty one.
if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_C_STANDARD                11)
set(CMAKE_C_STANDARD_REQUIRED       ON)
set(CMAKE_C_EXTENSIONS              OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS   ON)

# Hide everything but GEOZL_API so vendored OpenZL stays off the symbol table.
set(CMAKE_C_VISIBILITY_PRESET       hidden)
set(CMAKE_CXX_VISIBILITY_PRESET     hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

# OpenZL requires 64-bit pointers. Its flags are scoped to its subdirectory,
# so apply the same ABI to GeoZL and the final module here. For wasm32
# GEOZL_OPENZL_DIR has to be a copy with tools/wasm/openzl-32bit.patch, which
# `make wasm` writes.
if(EMSCRIPTEN)
    add_link_options(-sWASM_BIGINT=1)
    if(GEOZL_WASM32)
        set(GEOZL_WASM_NAME geozl32)
        set(GEOZL_WASM_MEMORY 4GB)
    else()
        set(GEOZL_WASM_NAME geozl)
        set(GEOZL_WASM_MEMORY 16GB)
        add_compile_options(-sMEMORY64=1)
        add_link_options(-sMEMORY64=1)
    endif()
endif()

# gcc leaves float-cast-overflow out of undefined, see the Makefile.
if(GEOZL_SANITIZE)
    add_compile_options(-fsanitize=address,undefined,float-cast-overflow
                        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined,float-cast-overflow)
endif()

# Coverage instrumentation has to reach the library and OpenZL, not just the
# harness, or libFuzzer has no signal to steer on and mutates blind. Set here,
# before add_subdirectory(openzl), because the decoders are only reachable once
# OpenZL has parsed the frame around them. The harness itself links
# -fsanitize=fuzzer below, which is what brings in libFuzzer's main.
if(GEOZL_BUILD_FUZZERS)
    add_compile_options(-fsanitize=fuzzer-no-link)
    add_link_options(-fsanitize=fuzzer-no-link)
endif()

# A frame is written on one machine and read on another, so the decoder has to
# reconstruct the same bits everywhere. Contraction breaks that: a compiler with
# FMA available folds w*w - offset into one instruction that rounds once instead
# of twice, and whether it does depends on the target and the compiler version.
# On arm64 it always does. Fallin and Burtscher hit the same thing between CPU
# and GPU builds of LC and reached for the same switch (arXiv:2407.15037).
# clang-cl ignores -ffp-contract=off with a warning and keeps contracting, so it
# gets the flag through /clang:, and /W4 because its -Wall means -Weverything.
if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(GEOZL_FP /clang:-ffp-contract=off)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(GEOZL_FP -ffp-contract=off)
endif()

# Applied to the geozl targets only, so vendored OpenZL keeps its own warnings.
if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(GEOZL_WARN /W4)
    if(GEOZL_WERROR)
        list(APPEND GEOZL_WARN /WX)
    endif()
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(GEOZL_WARN -Wall -Wextra -Wformat=2 -Wshadow -Wstrict-prototypes
        -Wmissing-prototypes -Wvla -Wundef -Wwrite-strings
        -Wimplicit-fallthrough -Wpointer-arith -Wredundant-decls)
    if(GEOZL_WERROR)
        list(APPEND GEOZL_WARN -Werror)
    endif()
endif()

include(GNUInstallDirs)
find_library(GEOZL_LIBM m)   # the wp_static trainer and the quantizers use libm

# clang-cl turns __builtin_cpu_supports into a call into compiler-rt, which the
# MSVC linker does not bring in on its own.
if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
    execute_process(
        COMMAND ${CMAKE_C_COMPILER} /clang:--rtlib=compiler-rt /clang:-print-libgcc-file-name
        OUTPUT_VARIABLE GEOZL_CLANG_RT OUTPUT_STRIP_TRAILING_WHITESPACE)
    file(TO_CMAKE_PATH "${GEOZL_CLANG_RT}" GEOZL_CLANG_RT)
    if(NOT EXISTS "${GEOZL_CLANG_RT}")
        message(FATAL_ERROR "clang-cl has no compiler-rt builtins at ${GEOZL_CLANG_RT}")
    endif()
endif()

# A codec is discovered by its bindings, encoder and decoder independently. Each
# binding has its kernel beside it.
file(GLOB GEOZL_BINDINGS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS
    src/codecs/*/encode_*_binding.c src/codecs/*/decode_*_binding.c)
string(REPLACE _binding.c _kernel.c GEOZL_KERNELS "${GEOZL_BINDINGS}")
list(APPEND GEOZL_BINDINGS src/codecs/lanes/pivco_lanes.c)
# The rest of the kernels library, which the glob above cannot find because none
# of it is a codec. It is here so a Python caller reaches it without OpenZL: the
# rules of a chain, the coefficient blob's serializer, the wp_static trainer, the
# grids that the quantizers cut, the noise fit the sqrt quantizer needs, and the
# report of which vector paths this build carries.
list(APPEND GEOZL_KERNELS
    src/api/chain.c
    src/api/coeffs.c
    src/api/products.c
    src/api/quant.c
    src/codecs/wp_static/train_wp_static.c
    src/codecs/quant_linear/quant_linear_spec.c
    src/codecs/quant_log/quant_log_spec.c
    src/codecs/quant_sqrt/quant_sqrt_spec.c
    src/codecs/quant_sqrt/quant_sqrt_fit.c
    src/common/simd.c
    src/common/version.c)
# A codec of many files, its two kernels are only the way in.
file(GLOB GEOZL_WAVELET_PARTS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
    CONFIGURE_DEPENDS src/codecs/wavelet/decode/*.c src/codecs/wavelet/encode/*.c)
list(APPEND GEOZL_KERNELS src/codecs/wavelet/groups.c
    src/codecs/wavelet/layout.c ${GEOZL_WAVELET_PARTS})
# Decoders of retired codecs, which GeoZL 1.0 deletes.
list(APPEND GEOZL_BINDINGS src/legacy/legacy.c)
list(APPEND GEOZL_KERNELS src/legacy/planar_zigzag.c src/legacy/med_zigzag.c)

# The R package vendors VERSION beside core/ too.
set(GEOZL_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION")
if(NOT EXISTS "${GEOZL_VERSION_FILE}")
    message(FATAL_ERROR "geozl reads its version from ${GEOZL_VERSION_FILE}")
endif()
file(STRINGS "${GEOZL_VERSION_FILE}" GEOZL_VERSION LIMIT_COUNT 1)
string(STRIP "${GEOZL_VERSION}" GEOZL_VERSION)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${GEOZL_VERSION_FILE}")
set_source_files_properties(src/common/version.c PROPERTIES
    COMPILE_DEFINITIONS "GEOZL_VERSION_STRING=\"${GEOZL_VERSION}\"")

if(GEOZL_BUILD_FULL)
    if(GEOZL_USE_SYSTEM_OPENZL)
        # OpenZL's exported targets name these two without finding them.
        find_package(zstd CONFIG REQUIRED)
        find_package(lz4 CONFIG REQUIRED)
        find_package(openzl CONFIG REQUIRED)
        set(GEOZL_OPENZL_TARGET OpenZL::openzl)
    else()
        enable_language(CXX)
        set(CMAKE_CXX_STANDARD          17)
        set(CMAKE_CXX_STANDARD_REQUIRED ON)
        foreach(off TESTS BENCHMARKS CLI EXAMPLES TOOLS PYTHON_EXT CUSTOM_PARSERS CPP)
            set(OPENZL_BUILD_${off} OFF CACHE BOOL "" FORCE)
        endforeach()
        set(OPENZL_ALLOW_INTROSPECTION OFF CACHE BOOL "" FORCE)
        set(OPENZL_INSTALL             OFF CACHE BOOL "" FORCE)
        set(OPENZL_BUILD_SHARED_LIBS   OFF CACHE BOOL "" FORCE)
        # zstd and LZ4 headers mark their API default visibility themselves, which
        # beats the preset above and would export them from libgeozl.
        add_compile_definitions(ZSTDLIB_VISIBLE= ZSTDERRORLIB_VISIBLE=
                                ZDICTLIB_VISIBLE= LZ4LIB_VISIBILITY=
                                LZ4FLIB_VISIBILITY=)
        add_subdirectory(${GEOZL_OPENZL_DIR}
                         ${CMAKE_CURRENT_BINARY_DIR}/openzl EXCLUDE_FROM_ALL)
        set(GEOZL_OPENZL_TARGET openzl)
    endif()

    add_library(geozl ${GEOZL_LIB_TYPE}
        ${GEOZL_BINDINGS}
        ${GEOZL_KERNELS}
        src/api/2d.c
        src/api/chain_graph.c
        src/api/dctx_pool.c
        src/api/encoder_registry.c
        src/api/decoder_registry.c)
    add_library(geozl::geozl ALIAS geozl)

    # OpenZL is PUBLIC, a C consumer runs the graph itself. src is private for the
    # relative includes between folders.
    target_include_directories(geozl
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(geozl PUBLIC ${GEOZL_OPENZL_TARGET})
    # planar_zigzag_lanes calls PivCo's kernels, which OpenZL does not install.
    if(GEOZL_USE_SYSTEM_OPENZL)
        target_include_directories(geozl PRIVATE ${GEOZL_OPENZL_DIR}/src)
    endif()
    target_compile_definitions(geozl PRIVATE GEOZL_BUILD)
    # PUBLIC because a consumer of the static library must not ask for dllimport.
    if(GEOZL_LIB_TYPE STREQUAL "STATIC")
        target_compile_definitions(geozl PUBLIC GEOZL_STATIC)
    endif()
    target_compile_options(geozl PRIVATE ${GEOZL_WARN} ${GEOZL_FP})
    # OpenZL compiles itself with -g even in Release. Keep that debug info out of
    # the shipped library; RelWithDebInfo builds keep it.
    if(GEOZL_LIB_TYPE STREQUAL "SHARED"
       AND NOT CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        target_link_options(geozl PRIVATE $<$<CONFIG:Release,MinSizeRel>:LINKER:-S>)
    endif()
    if(GEOZL_BUILD_GPU)
        find_package(Threads REQUIRED)
        # A codec that opens on a GPU keeps the host side of it in its gpu folder.
        file(GLOB GEOZL_CODEC_GPU RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
            CONFIGURE_DEPENDS src/codecs/*/gpu/*.c)
        target_sources(geozl PRIVATE
            src/api/gpu_decode.c
            src/api/gpu_dlpack.c
            src/api/gpu_sycl.c
            ${GEOZL_CODEC_GPU}
            src/runtime/codec.c
            src/runtime/runtime.c
            src/runtime/staging_arena.c)
        target_link_libraries(geozl PRIVATE Threads::Threads)
        # Ship PTX, HIP and Metal source and SPIR-V in the library. Slang is not
        # needed to build or run it.
        # Keep WGSL in JavaScript so pages load it only for GPU decoding.
        if(EMSCRIPTEN)
            set(GEOZL_GPU_MODULE_KINDS wgsl)
            set(GEOZL_GPU_MODULES_JS ${CMAKE_CURRENT_BINARY_DIR}/wasm/geozl_wgsl.js)
        elseif(APPLE)
            set(GEOZL_GPU_MODULE_KINDS metal)
        else()
            set(GEOZL_GPU_MODULE_KINDS ptx)
        endif()
        if(GEOZL_GPU_VULKAN)
            list(APPEND GEOZL_GPU_MODULE_KINDS spv)
        endif()
        if(GEOZL_GPU_HIP)
            list(APPEND GEOZL_GPU_MODULE_KINDS hip)
        endif()
        set(GEOZL_GPU_MODULE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/modules)
        set(GEOZL_GPU_MODULES_C ${CMAKE_CURRENT_BINARY_DIR}/gpu_modules.c)
        set(GEOZL_GPU_MODULE_FILES "")
        foreach(kind IN LISTS GEOZL_GPU_MODULE_KINDS)
            file(GLOB files CONFIGURE_DEPENDS ${GEOZL_GPU_MODULE_DIR}/*.${kind})
            list(APPEND GEOZL_GPU_MODULE_FILES ${files})
        endforeach()
        string(REPLACE ";" "," GEOZL_GPU_MODULE_LIST "${GEOZL_GPU_MODULE_KINDS}")
        add_custom_command(
            OUTPUT ${GEOZL_GPU_MODULES_C} ${GEOZL_GPU_MODULES_JS}
            COMMAND ${CMAKE_COMMAND} -DMODULE_DIR=${GEOZL_GPU_MODULE_DIR}
                    -DEXTENSIONS=${GEOZL_GPU_MODULE_LIST}
                    -DOUTPUT=${GEOZL_GPU_MODULES_C}
                    -DJS_OUTPUT=${GEOZL_GPU_MODULES_JS}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/embed_modules.cmake
            DEPENDS ${GEOZL_GPU_MODULE_FILES}
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/embed_modules.cmake
            VERBATIM)
        target_sources(geozl PRIVATE ${GEOZL_GPU_MODULES_C})
        if(EMSCRIPTEN)
            target_sources(geozl PRIVATE src/runtime/runtime_webgpu.c)
            target_compile_definitions(geozl PRIVATE GEOZL_GPU_WEBGPU)
            set(GEOZL_WEBGPU_JS ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/runtime_webgpu.js)
            target_link_options(geozl INTERFACE "SHELL:--js-library ${GEOZL_WEBGPU_JS}")
            set_property(TARGET geozl PROPERTY INTERFACE_LINK_DEPENDS ${GEOZL_WEBGPU_JS})
        elseif(APPLE)
            enable_language(OBJC)
            target_sources(geozl PRIVATE src/runtime/runtime_metal.m)
            target_compile_definitions(geozl PRIVATE GEOZL_GPU_METAL)
            target_compile_options(geozl PRIVATE
                $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>
                $<$<COMPILE_LANGUAGE:OBJC>:-fvisibility=hidden>)
            target_link_libraries(geozl PRIVATE
                "-framework Metal" "-framework Foundation")
        else()
            target_sources(geozl PRIVATE src/runtime/runtime_cuda.c)
            target_compile_definitions(geozl PRIVATE GEOZL_GPU_CUDA)
            target_link_libraries(geozl PRIVATE ${CMAKE_DL_LIBS})
        endif()
        if(GEOZL_GPU_VULKAN)
            target_sources(geozl PRIVATE src/runtime/runtime_vulkan.c)
            target_compile_definitions(geozl PRIVATE GEOZL_GPU_VULKAN)
            target_link_libraries(geozl PRIVATE ${CMAKE_DL_LIBS})
        endif()
        if(GEOZL_GPU_HIP)
            target_sources(geozl PRIVATE src/runtime/runtime_hip.c)
            target_compile_definitions(geozl PRIVATE GEOZL_GPU_HIP)
            target_link_libraries(geozl PRIVATE ${CMAKE_DL_LIBS})
        endif()
    else()
        target_sources(geozl PRIVATE src/api/gpu_unavailable.c)
    endif()
    if(GEOZL_LIBM)
        target_link_libraries(geozl PRIVATE ${GEOZL_LIBM})
    endif()
    if(GEOZL_CLANG_RT)
        target_link_libraries(geozl PRIVATE ${GEOZL_CLANG_RT})
    endif()

    if(GEOZL_BUILD_WASM)
        add_executable(geozl_wasm_module
            ${CMAKE_CURRENT_SOURCE_DIR}/../tools/wasm/geozl_wasm.c)
        target_link_libraries(geozl_wasm_module PRIVATE geozl)
        target_compile_options(geozl_wasm_module PRIVATE -O3)
        target_link_options(geozl_wasm_module PRIVATE
            -O3
            --no-entry
            -sWASM=1
            -sALLOW_MEMORY_GROWTH=1
            -sINITIAL_MEMORY=32MB
            -sMAXIMUM_MEMORY=${GEOZL_WASM_MEMORY}
            -sSTACK_SIZE=4MB
            -sMODULARIZE=1
            -sEXPORT_ES6=1
            -sEXPORT_NAME=geozlModule
            -sEXPORTED_FUNCTIONS=
            -sEXPORTED_RUNTIME_METHODS=HEAPU8,HEAPU32,HEAPU64,UTF8ToString,geozlWebgpu
            -sENVIRONMENT=web,worker,node)
        set_target_properties(geozl_wasm_module PROPERTIES
            OUTPUT_NAME "${GEOZL_WASM_NAME}"
            SUFFIX ".js"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/wasm")
        # The output directory is the npm package, so it also carries the
        # README and the licences of what the module links.
        add_custom_target(geozl_wasm ALL
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                    ${CMAKE_CURRENT_SOURCE_DIR}/../tools/wasm/js
                    $<TARGET_FILE_DIR:geozl_wasm_module>
            COMMAND ${CMAKE_COMMAND} -E copy
                    ${CMAKE_CURRENT_SOURCE_DIR}/../tools/wasm/README.md
                    ${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE
                    ${CMAKE_CURRENT_SOURCE_DIR}/../NOTICE
                    $<TARGET_FILE_DIR:geozl_wasm_module>
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                    ${CMAKE_CURRENT_SOURCE_DIR}/../licenses
                    $<TARGET_FILE_DIR:geozl_wasm_module>/licenses
            DEPENDS geozl_wasm_module)

        install(FILES
            ${CMAKE_CURRENT_BINARY_DIR}/wasm/${GEOZL_WASM_NAME}.js
            ${CMAKE_CURRENT_BINARY_DIR}/wasm/${GEOZL_WASM_NAME}.wasm
            ${CMAKE_CURRENT_BINARY_DIR}/wasm/geozl_wgsl.js
            ${CMAKE_CURRENT_SOURCE_DIR}/../tools/wasm/js/geozl_api.js
            ${CMAKE_CURRENT_SOURCE_DIR}/../tools/wasm/js/geozl_api.d.ts
            ${CMAKE_CURRENT_SOURCE_DIR}/../tools/wasm/js/package.json
            DESTINATION wasm
            OPTIONAL)
    endif()

    install(TARGETS geozl ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
                          LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/geozl DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    # geozl.h includes OpenZL's headers. One found on the system brings its own.
    if(GEOZL_OPENZL_TARGET STREQUAL "openzl")
        install(DIRECTORY ${GEOZL_OPENZL_DIR}/include/openzl
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()

    # libFuzzer harnesses over whole frames. Need clang, and GEOZL_SANITIZE=ON
    # so ASan and UBSan see the decoders. The instrumentation itself is set
    # globally above, this only pulls in libFuzzer's main.
    if(GEOZL_BUILD_FUZZERS)
        foreach(fz decode binding roundtrip)
            add_executable(geozl_${fz}_fuzzer
                ${CMAKE_CURRENT_SOURCE_DIR}/../fuzz/${fz}_fuzzer.c)
            target_link_libraries(geozl_${fz}_fuzzer PRIVATE geozl)
            # roundtrip asserts bounds, so its arithmetic is the library's.
            target_compile_options(geozl_${fz}_fuzzer PRIVATE ${GEOZL_WARN} ${GEOZL_FP})
            target_link_options(geozl_${fz}_fuzzer PRIVATE -fsanitize=fuzzer)
            if(GEOZL_LIBM)
                target_link_libraries(geozl_${fz}_fuzzer PRIVATE ${GEOZL_LIBM})
            endif()
        endforeach()

        # A mutator hardly ever produces a frame that still parses, so the
        # decode fuzzer spends its budget in the OpenZL frame reader and rarely
        # reaches a quantizer at all. These drive the codecs directly and assert
        # the bound on the way back out. Kernels only, no OpenZL.
        foreach(fz quant_linear quant_log quant_sqrt pfor coeffs)
            add_executable(geozl_${fz}_fuzzer
                ${CMAKE_CURRENT_SOURCE_DIR}/../fuzz/${fz}_fuzzer.c
                ${GEOZL_KERNELS})
            target_include_directories(geozl_${fz}_fuzzer PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_SOURCE_DIR}/src)
            # Without GEOZL_FP the kernels here contract where the library does
            # not, and the fuzzer asserts a bound about arithmetic nobody ships.
            target_compile_options(geozl_${fz}_fuzzer PRIVATE ${GEOZL_WARN} ${GEOZL_FP})
            target_link_options(geozl_${fz}_fuzzer PRIVATE -fsanitize=fuzzer)
            if(GEOZL_LIBM)
                target_link_libraries(geozl_${fz}_fuzzer PRIVATE ${GEOZL_LIBM})
            endif()
        endforeach()

        # Fuzz the host planners that validate frames before GPU kernels read them.
        find_package(Threads REQUIRED)
        foreach(fz gpu_plan wavelet_plan)
            add_executable(geozl_${fz}_fuzzer
                ${CMAKE_CURRENT_SOURCE_DIR}/../fuzz/${fz}_fuzzer.c
                src/codecs/pfor/gpu/pfor_plan.c
                src/codecs/pfor/gpu/pfor_plan_parallel.c
                src/codecs/lanes/gpu/pivco_plan.c
                src/codecs/lanes/gpu/pivco_plan_parallel.c
                src/codecs/planar_zigzag_pfor/gpu/band_plan.c
                src/codecs/wavelet/gpu/wavelet_frame.c
                src/codecs/wavelet/gpu/wavelet_plan.c
                ${GEOZL_KERNELS})
            target_include_directories(geozl_${fz}_fuzzer PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_SOURCE_DIR}/src
                ${GEOZL_OPENZL_DIR}/src)
            target_compile_options(geozl_${fz}_fuzzer PRIVATE ${GEOZL_WARN} ${GEOZL_FP})
            target_link_options(geozl_${fz}_fuzzer PRIVATE -fsanitize=fuzzer)
            target_link_libraries(geozl_${fz}_fuzzer PRIVATE
                ${GEOZL_OPENZL_TARGET} Threads::Threads)
            if(GEOZL_LIBM)
                target_link_libraries(geozl_${fz}_fuzzer PRIVATE ${GEOZL_LIBM})
            endif()
        endforeach()
    endif()
endif()

# The R source package carries notices under inst/ instead of beside core/.
# Its package installer handles those files; a repository CMake install
# installs them with the native libraries and public headers.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../NOTICE"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../licenses")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE"
        "${CMAKE_CURRENT_SOURCE_DIR}/../NOTICE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/geozl")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../licenses/"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/geozl")
endif()

if(GEOZL_BUILD_KERNELS_SHARED)
    add_library(geozl_kernels SHARED ${GEOZL_KERNELS})
    # The kernel headers carry no export attribute, so a Windows DLL needs every
    # symbol exported to match what default visibility gives elsewhere.
    set_target_properties(geozl_kernels PROPERTIES C_VISIBILITY_PRESET default
                          WINDOWS_EXPORT_ALL_SYMBOLS ON)
    target_compile_definitions(geozl_kernels PRIVATE GEOZL_BUILD)
    # include/ too: the kernels take their parameter blocks from geozl/, which is
    # public because the node builders over them are.
    target_include_directories(geozl_kernels PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(geozl_kernels PRIVATE ${GEOZL_WARN} ${GEOZL_FP})
    if(GEOZL_LIBM)
        target_link_libraries(geozl_kernels PRIVATE ${GEOZL_LIBM})
    endif()
    if(GEOZL_CLANG_RT)
        target_link_libraries(geozl_kernels PRIVATE ${GEOZL_CLANG_RT})
    endif()
    install(TARGETS geozl_kernels LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()
