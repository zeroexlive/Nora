cmake_minimum_required(VERSION 3.16)
project(Nora VERSION 0.2.0 DESCRIPTION "Physically based renderer with Metropolis light transport" LANGUAGES C)

option(NORA_BUILD_GUI "Build the interactive GUI (CUI window layer: X11/OpenGL on Linux, Win32, Cocoa)" ON)
option(NORA_BUILD_TESTS "Build the unit tests" ON)
option(NORA_WITH_OPENVDB "Use OpenVDB for density volumes when available" ON)
option(NORA_WITH_ALEMBIC "Use Alembic library when available" ON)
option(NORA_WITH_USD "Use OpenUSD library when available (USDC/USD + composition)" ON)
option(NORA_WITH_HYDRA "Build the HdNora Hydra render delegate when OpenUSD imaging is available" ON)
set(NORA_USD_INCLUDE_DIRS "" CACHE STRING "Manual OpenUSD include dirs (;-separated); overrides find_package(pxr)")
set(NORA_USD_LIBRARIES "" CACHE STRING "Manual OpenUSD libraries (;-separated); overrides find_package(pxr)")
option(NORA_WITH_OCIO "Use OpenColorIO when available" ON)
option(NORA_WITH_OPENEXR "Use OpenEXR for multi-layer/deep/Cryptomatte EXR when available" ON)
option(NORA_WITH_OIDN "Use Intel Open Image Denoise when available" ON)
option(NORA_WITH_EMBREE "Use Intel Embree for ray traversal when available" ON)
option(NORA_WITH_OSL "Also build the C++ shim for the real OpenShadingLanguage (liboslcomp/liboslexec)" OFF)
option(NORA_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(NORA_NATIVE_ARCH "Compile for the build machine CPU (-march=native, faster PT; disable for portable binaries)" ON)

if(MSVC)
    set(CMAKE_C_STANDARD 11)   # MSVC has no C99 switch; /std:c11 is a superset of what Nora uses
else()
    set(CMAKE_C_STANDARD 99)
endif()
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_EXTENSIONS OFF)
if(NORA_NATIVE_ARCH AND NOT MSVC)
    add_compile_options(-march=native -fno-math-errno -ffp-contract=fast)
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------- CUI (UI library, also ships stb)
include(FetchContent)
set(CUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
if(NOT NORA_BUILD_GUI)
    set(CUI_WITH_APP OFF CACHE BOOL "" FORCE)   # core only: no X11 / OpenGL needed
endif()
FetchContent_Declare(cui
    GIT_REPOSITORY https://github.com/yappologistic/CUI.git
    GIT_TAG v1.4.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(cui)
set(NORA_STB_DIR ${cui_SOURCE_DIR}/third_party)

find_package(Threads REQUIRED)

function(nora_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4996 /wd4100)
        if(NORA_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
        if(NORA_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# ---------------------------------------------------------------- OSL subset compiler
add_library(nora_osl STATIC
    src/osl/osl_front.c
    src/osl/osl_compile.c
    src/osl/osl_vm.c)
target_include_directories(nora_osl PUBLIC src/osl)
nora_warnings(nora_osl)
if(NOT MSVC)
    target_link_libraries(nora_osl PUBLIC m)
endif()

# ---------------------------------------------------------------- shader graph
add_library(nora_graph STATIC src/graph/graph.c src/graph/json.c)
target_include_directories(nora_graph PUBLIC src/graph)
nora_warnings(nora_graph)

# ---------------------------------------------------------------- core renderer
add_library(nora_core STATIC
    src/core/spectrum.c
    src/core/cmf_data.c
    src/core/image.c
    src/core/scene.c
    src/core/bsdf.c
    src/core/render.c
    src/core/cornell.c
    src/core/obj_import.c
    src/core/mesh_io.c
    src/core/materialx.c
    src/core/usd.c
    src/core/alembic.c
    src/core/cad.c
    src/core/nthread.c
    src/core/fsutil.c
    src/core/scenefile.c
    src/core/edit.c
    src/core/watch.c
    src/core/raster.c
    src/core/tilenet.c src/core/camanim.c
    third_party/obj/obj.c)
target_include_directories(nora_core PUBLIC src/core third_party/obj)
target_include_directories(nora_core PRIVATE ${NORA_STB_DIR})
target_link_libraries(nora_core PUBLIC nora_osl nora_graph Threads::Threads)
nora_warnings(nora_core)
set_source_files_properties(third_party/obj/obj.c PROPERTIES COMPILE_OPTIONS "$<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-sign-compare>")

if(NORA_WITH_OPENEXR)
    enable_language(CXX)
    find_package(OpenEXR QUIET)
    if(OpenEXR_FOUND)
        message(STATUS "Nora: OpenEXR found, enabling multi-layer/deep/Cryptomatte EXR")
        set(CMAKE_CXX_STANDARD 17)
        add_library(nora_exr STATIC src/core/exr_shim.cpp)
        target_link_libraries(nora_exr PUBLIC OpenEXR::OpenEXR)
        target_compile_definitions(nora_core PUBLIC NORA_WITH_OPENEXR=1)
        target_link_libraries(nora_core PUBLIC nora_exr)
    else()
        message(STATUS "Nora: OpenEXR not found, multi-layer/deep EXR unavailable")
    endif()
endif()

if(NORA_WITH_ALEMBIC)
    enable_language(CXX)
    find_package(Alembic QUIET)
    if(Alembic_FOUND)
        message(STATUS "Nora: Alembic found, enabling .abc import")
        set(CMAKE_CXX_STANDARD 17)
        add_library(nora_alembic STATIC src/core/alembic_shim.cpp)
        target_link_libraries(nora_alembic PUBLIC Alembic::Alembic)
        target_compile_definitions(nora_core PUBLIC NORA_WITH_ALEMBIC=1)
        target_link_libraries(nora_core PUBLIC nora_alembic)
    else()
        message(STATUS "Nora: Alembic not found, .abc import unavailable")
    endif()
endif()

option(NORA_WITH_CAD "STEP/IGES import via OpenCascade" ON)
if(NORA_WITH_CAD)
    enable_language(CXX)
    find_package(OpenCASCADE QUIET)
    if(OpenCASCADE_FOUND)
        message(STATUS "Nora: OpenCascade found, enabling STEP/IGES import")
        set(CMAKE_CXX_STANDARD 17)
        add_library(nora_cad STATIC src/core/cad_shim.cpp)
        target_include_directories(nora_cad PUBLIC ${OpenCASCADE_INCLUDE_DIR})
        target_link_libraries(nora_cad PUBLIC TKSTEP TKIGES TKMesh TKTopAlgo TKBRep TKGeomBase TKG3d TKG2d TKMath TKernel)
        target_compile_definitions(nora_core PUBLIC NORA_WITH_CAD=1)
        target_link_libraries(nora_core PUBLIC nora_cad)
    else()
        message(STATUS "Nora: OpenCascade not found, STEP/IGES unavailable")
    endif()
endif()

if(NORA_WITH_USD)
    enable_language(CXX)
    set(_nora_usd_found FALSE)
    if(NORA_USD_INCLUDE_DIRS AND NORA_USD_LIBRARIES)
        set(_nora_usd_found TRUE)
        message(STATUS "Nora: OpenUSD (manual) found, enabling USDC/USD import")
    else()
        # OpenUSD installs pxrConfig.cmake at the prefix root, which the
        # default find_package search does not check; hint the prefixes.
        find_package(pxr QUIET HINTS ${CMAKE_PREFIX_PATH})
        if(pxr_FOUND AND TARGET usd AND TARGET usdGeom AND TARGET usdShade)
            set(_nora_usd_found TRUE)
            set(NORA_USD_LIBRARIES usd usdGeom usdShade)
            message(STATUS "Nora: OpenUSD found, enabling USDC/USD import")
        endif()
    endif()
    if(_nora_usd_found)
        set(CMAKE_CXX_STANDARD 17)
        add_library(nora_usd STATIC src/core/usd_shim.cpp)
        if(NORA_USD_INCLUDE_DIRS)
            target_include_directories(nora_usd PUBLIC ${NORA_USD_INCLUDE_DIRS})
        endif()
        target_link_libraries(nora_usd PUBLIC ${NORA_USD_LIBRARIES})
        if(NOT MSVC)
            target_compile_options(nora_usd PRIVATE -Wno-deprecated)
        endif()
        target_compile_definitions(nora_core PUBLIC NORA_WITH_USD=1)
        target_link_libraries(nora_core PUBLIC nora_usd)
        if(NORA_WITH_HYDRA AND TARGET hd)
            message(STATUS "Nora: OpenUSD imaging found, building HdNora Hydra delegate")
            add_library(hdNora SHARED integrations/hydra/hdNora.cpp)
            target_include_directories(hdNora PRIVATE integrations/hydra src/core)
            target_link_libraries(hdNora PRIVATE hd nora_core)
            if(NOT MSVC)
                target_compile_options(hdNora PRIVATE -Wno-deprecated)
            endif()
            set_target_properties(hdNora PROPERTIES
                LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/hydra")
            configure_file(integrations/hydra/plugInfo.json
                "${CMAKE_BINARY_DIR}/hydra/plugInfo.json" COPYONLY)
            include(GNUInstallDirs)
            install(TARGETS hdNora LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/usd/hdNora)
            install(FILES integrations/hydra/plugInfo.json
                DESTINATION ${CMAKE_INSTALL_LIBDIR}/usd/hdNora)
        elseif(NORA_WITH_HYDRA)
            message(STATUS "Nora: OpenUSD imaging (hd) not found, HdNora delegate unavailable")
        endif()
    else()
        message(STATUS "Nora: OpenUSD not found, USDA subset import only")
    endif()
endif()

if(NORA_WITH_OCIO)
    enable_language(CXX)
    find_package(OpenColorIO QUIET HINTS /usr/share/cmake)
    if(OpenColorIO_FOUND AND TARGET OpenColorIO::OpenColorIO)
        # Some distro packages install the CMake config where its computed
        # import prefix is wrong ("/include"); repair nonexistent entries.
        get_target_property(_ocio_includes OpenColorIO::OpenColorIO INTERFACE_INCLUDE_DIRECTORIES)
        if(_ocio_includes)
            set(_ocio_fixed "")
            foreach(_dir IN LISTS _ocio_includes)
                if(EXISTS "${_dir}")
                    list(APPEND _ocio_fixed "${_dir}")
                endif()
            endforeach()
            find_path(_ocio_header_dir OpenColorIO/OpenColorIO.h)
            if(_ocio_header_dir)
                list(APPEND _ocio_fixed "${_ocio_header_dir}")
            endif()
            set_target_properties(OpenColorIO::OpenColorIO PROPERTIES
                INTERFACE_INCLUDE_DIRECTORIES "${_ocio_fixed}")
        endif()
    endif()
    if(OpenColorIO_FOUND)
        message(STATUS "Nora: OpenColorIO found, enabling OCIO transforms")
        set(CMAKE_CXX_STANDARD 17)
        add_library(nora_ocio STATIC src/core/ocio_shim.cpp)
        target_link_libraries(nora_ocio PUBLIC OpenColorIO::OpenColorIO)
        target_compile_definitions(nora_core PUBLIC NORA_WITH_OCIO=1)
        target_link_libraries(nora_core PUBLIC nora_ocio)
    else()
        message(STATUS "Nora: OpenColorIO not found, OCIO subset fallback")
    endif()
endif()

if(NORA_WITH_OIDN)
    find_package(OpenImageDenoise CONFIG QUIET)
    if(OpenImageDenoise_FOUND)
        message(STATUS "Nora: OpenImageDenoise ${OpenImageDenoise_VERSION} found, enabling OIDN denoising")
        target_compile_definitions(nora_core PUBLIC NORA_WITH_OIDN=1)
        target_link_libraries(nora_core PUBLIC OpenImageDenoise)
    else()
        message(STATUS "Nora: OpenImageDenoise not found, OIDN denoising unavailable")
    endif()
endif()

if(NORA_WITH_OPENVDB)
    enable_language(CXX)
    list(APPEND CMAKE_MODULE_PATH "/usr/lib/x86_64-linux-gnu/cmake/OpenVDB")
    set(_nora_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    find_package(OpenVDB QUIET)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_nora_suffixes})
    list(REMOVE_ITEM CMAKE_MODULE_PATH "/usr/lib/x86_64-linux-gnu/cmake/OpenVDB")
    if(OpenVDB_FOUND)
        message(STATUS "Nora: OpenVDB found, enabling density volume import")
        set(CMAKE_CXX_STANDARD 17)
        add_library(nora_vdb STATIC src/core/vdb_shim.cpp)
        target_link_libraries(nora_vdb PUBLIC OpenVDB::openvdb)
        target_compile_definitions(nora_core PUBLIC NORA_WITH_OPENVDB=1)
        target_link_libraries(nora_core PUBLIC nora_vdb)
    else()
        message(STATUS "Nora: OpenVDB not found, density volume import unavailable")
    endif()
endif()

if(NORA_WITH_EMBREE)
    find_package(embree 4 CONFIG QUIET)
    if(embree_FOUND)
        message(STATUS "Nora: Embree ${embree_VERSION} found, enabling the Embree traversal backend")
        target_compile_definitions(nora_core PUBLIC NORA_WITH_EMBREE=1)
        target_link_libraries(nora_core PUBLIC embree)
    else()
        message(STATUS "Nora: Embree not found, using the built-in BVH traversal")
    endif()
endif()

if(NORA_WITH_OSL)
    enable_language(CXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    add_library(nora_osl_real STATIC src/osl/real/osl_real.cpp)
    target_include_directories(nora_osl_real PUBLIC src/osl/real src/osl)
    find_package(OSL CONFIG QUIET)
    if(OSL_FOUND)
        message(STATUS "Nora: real OpenShadingLanguage ${OSL_VERSION} found, building the liboslexec backend")
        target_compile_definitions(nora_osl_real PRIVATE NORA_OSL_REAL_ENABLED=1)
        target_link_libraries(nora_osl_real PRIVATE OSL::oslcomp OSL::oslexec)
    else()
        message(STATUS "Nora: NORA_WITH_OSL=ON but OSL was not found (set OSL_DIR); building the shim in stub mode")
    endif()
    target_link_libraries(nora_core PUBLIC nora_osl_real)
    target_compile_definitions(nora_core PUBLIC NORA_WITH_OSL=1)
endif()

# ---------------------------------------------------------------- public C API
add_library(nora_api SHARED src/api/nora_api.c)
target_include_directories(nora_api PUBLIC include)
target_link_libraries(nora_api PRIVATE nora_core nora_graph)
nora_warnings(nora_api)

# ---------------------------------------------------------------- command line renderer
add_executable(nora-cli src/cli/main.c)
target_link_libraries(nora-cli PRIVATE nora_core nora_graph)
nora_warnings(nora-cli)

# ---------------------------------------------------------------- GUI
# The GUI logic is a library so it can also be exercised headless (software renderer) in tests.
add_library(nora_gui STATIC src/gui/gui.c)
target_include_directories(nora_gui PUBLIC src/gui)
target_link_libraries(nora_gui PUBLIC nora_core nora_graph cui::cui)
nora_warnings(nora_gui)

if(NORA_BUILD_GUI)
    add_executable(nora src/gui/main.c)
    target_link_libraries(nora PRIVATE nora_gui)
    cui_app_target(nora)
    nora_warnings(nora)
endif()

# ---------------------------------------------------------------- tests
if(NORA_BUILD_TESTS)
    enable_testing()
    add_executable(nora_tests tests/test_main.c tests/test_core.c tests/test_osl.c tests/test_graph.c tests/test_scene.c tests/test_hardening.c)
    target_link_libraries(nora_tests PRIVATE nora_core nora_graph)
    target_compile_definitions(nora_tests PRIVATE NORA_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    nora_warnings(nora_tests)
    foreach(suite spectrum bsdf bvh obj osl graph render env scenefile edit watch raster checkpoint hardening)
        add_test(NAME ${suite} COMMAND nora_tests ${suite})
    endforeach()

    add_executable(nora_imgcmp tests/imgcmp.c)
    if(NOT MSVC)
        target_link_libraries(nora_imgcmp PRIVATE m)
    endif()
    nora_warnings(nora_imgcmp)
    add_test(NAME cli_checkpoint COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:nora-cli> -DCMP=$<TARGET_FILE:nora_imgcmp>
             -DDIR=${CMAKE_CURRENT_BINARY_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/checkpoint_cli.cmake)
    add_test(NAME cli_scene_file COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:nora-cli> -DCMP=$<TARGET_FILE:nora_imgcmp>
             -DDIR=${CMAKE_CURRENT_BINARY_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_cli.cmake)

    add_executable(nora_gui_headless tests/test_gui_headless.c)
    target_link_libraries(nora_gui_headless PRIVATE nora_gui)
    target_compile_definitions(nora_gui_headless PRIVATE NORA_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    nora_warnings(nora_gui_headless)
    add_test(NAME gui_headless COMMAND nora_gui_headless ${CMAKE_CURRENT_BINARY_DIR}/gui_headless.png)

    # CLI smoke tests: a small Cornell box in both modes, MLT and PT, and an OBJ with OSL
    add_test(NAME cli_rgb_mlt COMMAND nora-cli cornell --mode rgb --spp 4 --width 64 --height 64 --bootstrap 4000 -q
             -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_rgb.png -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_rgb.exr)
    add_test(NAME cli_spectral_mlt COMMAND nora-cli cornell-glass --mode spectral --spp 4 --width 64 --height 64 --bootstrap 4000 -q
             -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_spectral.png -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_spectral.pfm)
    add_test(NAME cli_pt COMMAND nora-cli cornell --integrator pt --spp 2 --width 48 --height 48 -q -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_pt.png)
    add_test(NAME cli_obj_osl COMMAND nora-cli ${CMAKE_CURRENT_SOURCE_DIR}/scenes/shaderball.obj --integrator pt --spp 2 --width 48 --height 48 -q
             --shader ${CMAKE_CURRENT_SOURCE_DIR}/examples/shaders/checker.osl --material Floor -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_obj.png)
    add_test(NAME cli_graph COMMAND nora-cli cornell --integrator pt --spp 2 --width 48 --height 48 -q
             --graph ${CMAKE_CURRENT_SOURCE_DIR}/examples/graphs/copper.json --material White -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_graph.png)
    add_test(NAME cli_example_sobol COMMAND nora-cli cornell --integrator pt --sobol --adaptive --spp 16 --width 48 --height 48 -q
             -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_sobol.png)
    add_test(NAME cli_example_sky COMMAND nora-cli cornell-glass --integrator pt --sky 35,20,2 --spp 4 --width 48 --height 48 -q
             -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_sky.png)
    add_test(NAME cli_env_map COMMAND nora-cli cornell --integrator pt --spp 2 --width 48 --height 48 -q
             --env-map ${CMAKE_CURRENT_SOURCE_DIR}/scenes/grid.png --env-intensity 2 --env-rotation 30
             -o ${CMAKE_CURRENT_BINARY_DIR}/smoke_env_map.png)
endif()

install(TARGETS nora-cli RUNTIME DESTINATION bin)
if(NORA_BUILD_GUI)
    install(TARGETS nora RUNTIME DESTINATION bin)
endif()
