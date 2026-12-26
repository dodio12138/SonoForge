cmake_minimum_required(VERSION 3.21)

project(SonoForge
    VERSION 0.1.0
    DESCRIPTION "SonoForge (声铸): AI-Assisted Parametric Sound Synthesis"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(SONOFORGE_BUILD_TESTS "Build unit / regression tests" ON)
option(SONOFORGE_BUILD_CLI "Build the sonoforge command line tool" ON)
option(SONOFORGE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
# Faust back-end (experimental in V0.1): compiles dsp/faust/*.dsp at build
# time into additional `sf.faust.*` node types. Requires the `faust` compiler.
option(SONOFORGE_WITH_FAUST "Compile Faust DSP nodes (requires faust)" OFF)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

# ---- warnings -----------------------------------------------------------------
add_library(sonoforge_warnings INTERFACE)
if(MSVC)
    target_compile_options(sonoforge_warnings INTERFACE /W4 /permissive-)
    if(SONOFORGE_WARNINGS_AS_ERRORS)
        target_compile_options(sonoforge_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(sonoforge_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                                                        -Wno-sign-conversion)
    if(SONOFORGE_WARNINGS_AS_ERRORS)
        target_compile_options(sonoforge_warnings INTERFACE -Werror)
    endif()
endif()

# ---- Faust ------------------------------------------------------------------------
set(SONOFORGE_WITH_FAUST_VALUE 0)
if(SONOFORGE_WITH_FAUST)
    # Also look in the local source-build prefix used in docs/dependencies.md.
    find_program(FAUST_EXECUTABLE faust HINTS "$ENV{HOME}/.local/opt/faust/bin")
    if(NOT FAUST_EXECUTABLE)
        message(FATAL_ERROR "SONOFORGE_WITH_FAUST=ON but the 'faust' compiler was not found "
                            "(see docs/dependencies.md, or pass -DFAUST_EXECUTABLE=/path/to/faust)")
    endif()
    execute_process(COMMAND "${FAUST_EXECUTABLE}" --version OUTPUT_VARIABLE _faust_version
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    message(STATUS "Faust: ${FAUST_EXECUTABLE}")
    set(SONOFORGE_WITH_FAUST_VALUE 1)
    include(SonoForgeFaust)
endif()

# ---- engine library ---------------------------------------------------------------
configure_file(engine/include/sonoforge/version.hpp.in
               "${PROJECT_BINARY_DIR}/generated/include/sonoforge/version.hpp" @ONLY)

add_library(sonoforge_engine
    engine/src/io/json.cpp
    engine/src/io/diagnostics.cpp
    engine/src/io/wav_writer.cpp
    engine/src/graph/registry.cpp
    engine/src/graph/project.cpp
    engine/src/graph/validator.cpp
    engine/src/runtime/execution_plan.cpp
    engine/src/runtime/renderer.cpp
    engine/src/runtime/realtime.cpp
    dsp/native/builtin_nodes.cpp
    dsp/native/impact_exciter.cpp
    dsp/native/modal_resonator.cpp
    dsp/native/sources.cpp
    dsp/native/envelope.cpp
    dsp/native/svf_filter.cpp
    dsp/native/utility_nodes.cpp
    dsp/native/mechanisms.cpp
    dsp/native/room.cpp
    dsp/native/analysis_nodes.cpp
    dsp/native/stereo_width.cpp
    dsp/native/graphic_eq.cpp
    dsp/native/physics_impact.cpp
    dsp/native/physics_friction.cpp
    dsp/native/space.cpp
    dsp/native/physics_liquid.cpp
    dsp/native/physics_aero.cpp
    dsp/native/physics_blast.cpp
    dsp/native/physics_engine.cpp
    dsp/native/textures.cpp
    dsp/native/recorder.cpp)
add_library(SonoForge::engine ALIAS sonoforge_engine)
target_include_directories(sonoforge_engine
    PUBLIC
        "${PROJECT_SOURCE_DIR}/engine/include"
        "${PROJECT_BINARY_DIR}/generated/include"
    PRIVATE
        "${PROJECT_SOURCE_DIR}/dsp/native")
target_compile_features(sonoforge_engine PUBLIC cxx_std_20)
target_link_libraries(sonoforge_engine PRIVATE sonoforge_warnings)
set_target_properties(sonoforge_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)  # for GDExtension later

if(SONOFORGE_WITH_FAUST)
    sonoforge_add_faust_nodes(sonoforge_engine NODES
        "impact:dsp/faust/impact_exciter.dsp:sf.faust.impact:1"
        "modal8:dsp/faust/modal_resonator.dsp:sf.faust.modal8:1"
        "noise:dsp/faust/noise.dsp:sf.faust.noise:1"
        "resonlp:dsp/faust/filters.dsp:sf.faust.resonlp:1")
endif()

# ---- CLI ------------------------------------------------------------------------------
if(SONOFORGE_BUILD_CLI)
    add_executable(sonoforge tools/cli/main.cpp)
    target_link_libraries(sonoforge PRIVATE SonoForge::engine sonoforge_warnings)
    if(EMSCRIPTEN)
        # The same program for the browser: tools/web/engine_worker.js calls its main()
        # with files in memory (see tools/web/build.py).
        target_link_options(sonoforge PRIVATE -sMODULARIZE=1 -sEXPORT_NAME=SonoForgeEngine -sINVOKE_RUN=0
            -sEXPORTED_RUNTIME_METHODS=callMain,FS -sFORCE_FILESYSTEM=1 -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1MB
            -sENVIRONMENT=worker,node -fwasm-exceptions)
    endif()
endif()
if(EMSCRIPTEN)
    target_compile_options(sonoforge_engine PUBLIC -fwasm-exceptions)
endif()

# ---- tests ------------------------------------------------------------------------------
if(SONOFORGE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
