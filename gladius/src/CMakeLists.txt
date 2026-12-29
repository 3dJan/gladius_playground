set(BINARY ${CMAKE_PROJECT_NAME})

set(GLADIUS_TARGET_IS_X86 FALSE)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|x86|x64|AMD64|amd64|i[3-6]86)$")
    set(GLADIUS_TARGET_IS_X86 TRUE)
endif()

file(GLOB SOURCES LIST_DIRECTORIES true *.h *.cpp)

# This standalone browser diagnostic has Emscripten-only dependencies and is
# built as its own target below. It must never become part of the production
# executable, because it defines its own main loop and ImGui demo UI.
list(FILTER SOURCES EXCLUDE REGEX ".*/webgpu_demo\\.cpp$")

if(NOT GLADIUS_ENABLE_OPENCL)
    # These translation units are the legacy OpenCL host pipeline.  They must not
    # enter a pure-WebGPU target: including them and relying on section garbage
    # collection still compiles OpenCL code and can pull its loader symbols into
    # static-library consumers.
    list(FILTER SOURCES EXCLUDE REGEX ".*/CLProgram\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ComputeContext\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/DualContouringGpuSampling\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/HierarchicalDualContouring\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ProgramBase\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/CliWriter\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/SvgWriter\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/GpuKernelAccessGuard\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/HierarchicalDCProgram\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/MeshPreparationProgram\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/OpenClEventRegistry\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/SlicerProgram\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/GLImageBuffer\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ImageStackOCL\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ImageStackOCLBuffer\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/MeshVoxelGridManager\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/RenderProgram\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ResourceContext\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/DualContouringSamplingProgram\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/DualContouringPrototype\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/CliReader\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ToOCLVisitor\\.cpp$")
endif()

if(NOT GLADIUS_ENABLE_OPENVDB)
    list(FILTER SOURCES EXCLUDE REGEX ".*/VdbResource\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/MeshResourceVdb\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/BeamLatticeVoxelAcceleration\\.cpp$")
endif()

list(APPEND SOURCES
    io/3mf/ShellMaterialOrdering.h
    io/3mf/ShellMaterialOrdering.cpp
    io/3mf/ShellThicknessPartition.h
    io/3mf/ShellThicknessPartition.cpp
)
if(GLADIUS_ENABLE_OPENCL AND GLADIUS_ENABLE_OPENVDB)
    list(APPEND SOURCES
        io/3mf/OpenVdbShellGenerator.h
        io/3mf/OpenVdbShellGenerator.cpp
    )
endif()

if(APPLE AND GLADIUS_ENABLE_WEBGPU)
    list(APPEND SOURCES
        ui/WebGpuSurfaceMac.h
        ui/WebGpuSurfaceMac.mm
    )
endif()

# MCP sources are intentionally NOT part of the core targets (gladius, gladius_lib)
# They will be added to the dedicated gladiusmcp target below
file(GLOB MCP_SOURCES LIST_DIRECTORIES true mcp/*.h mcp/*.cpp)
# Add MCP tools sources
file(GLOB MCP_TOOLS_SOURCES LIST_DIRECTORIES true mcp/tools/*.h mcp/tools/*.cpp)

if (MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/mcp/tools/ParameterManagementTool.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/mcp/tools/ResourceManagementTool.cpp
        PROPERTIES JOB_POOL_COMPILE gladius_msvc_heavy_compile_pool)
endif()



add_library(${BINARY}_lib STATIC ${SOURCES})
# MCP-enabled variant of the core library so Application.cpp and others are built with MCP code
add_library(${BINARY}_lib_mcp STATIC ${SOURCES})
target_compile_definitions(${BINARY}_lib_mcp PUBLIC GLADIUS_ENABLE_MCP)


if (MSVC)
    add_executable(${BINARY} WIN32 ${SOURCES} )
    set_property(TARGET ${BINARY} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    set_property(TARGET ${BINARY}_lib PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
else()
    add_executable(${BINARY} ${SOURCES} )
endif()

# Disable PCH for Objective-C++ files on macOS to avoid compilation errors
if(APPLE AND GLADIUS_ENABLE_WEBGPU)
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/ui/WebGpuSurfaceMac.mm
        PROPERTIES SKIP_PRECOMPILE_HEADERS TRUE)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    # The browser executable is the real Gladius application, not the standalone
    # WebGPU bootstrap.  Emit Emscripten's HTML launcher beside its JS/Wasm/data
    # files and package the assets resolved through the normal application paths.
    set_target_properties(${BINARY}
        PROPERTIES
            SUFFIX ".html"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/web")
    # Enable C++ exception handling at compile-time; without this the
    # try/catch blocks in our code are compiled away and any throw
    # becomes an uncaught exception.
    target_compile_options(${BINARY} PRIVATE -fexceptions)
    set_property(TARGET ${BINARY} APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_SOURCE_DIR}/web/shell.html")
    target_link_options(${BINARY} PRIVATE
        "--shell-file=${CMAKE_SOURCE_DIR}/web/shell.html"
        "--embed-file=${CMAKE_CURRENT_BINARY_DIR}/misc@misc"
        "-sALLOW_MEMORY_GROWTH=1"
        "-sASSERTIONS=2"
        "-sENVIRONMENT=web"
        "-sFORCE_FILESYSTEM=1"
        # The HTML shell and the clipboard bridge copy data into WASM memory by hand
        # (API keys from the credential form, PNG bytes from the clipboard), so the
        # allocator and the heap view have to be reachable from JavaScript.
        "-sEXPORTED_FUNCTIONS=_main,_malloc,_free"
        "-sEXPORTED_RUNTIME_METHODS=HEAPU8"
        "-sNO_EXIT_RUNTIME=1"
        "-sSINGLE_FILE=1"
        # The Emscripten default is only 64 KiB, which is insufficient for loading some valid 3MFs.
        "-sSTACK_SIZE=1048576"
        # Allow C++ exceptions (e.g. thrown by the WebGPU context
        # initialiser) to be caught on the browser target.  Without
        # this, any throw causes the runtime to abort with
        # "exception catching is not enabled".
        "-sNO_DISABLE_EXCEPTION_CATCHING=1"
        )
    # Copy lib3mf shared objects next to the HTML so the browser can fetch them.
    # -sSINGLE_FILE embeds the main wasm but not dlopen-loaded side modules.
    get_target_property(_lib3mf_loc_release lib3mf::lib3mf IMPORTED_LOCATION_RELEASE)
    get_target_property(_lib3mf_loc         lib3mf::lib3mf IMPORTED_LOCATION)
    set(_lib3mf_resolved "${_lib3mf_loc_release}")
    if(NOT _lib3mf_resolved)
        set(_lib3mf_resolved "${_lib3mf_loc}")
    endif()
    if(_lib3mf_resolved)
        get_filename_component(_lib3mf_dir "${_lib3mf_resolved}" DIRECTORY)
        file(GLOB _lib3mf_so_files "${_lib3mf_dir}/lib3mf.so*")
        foreach(_so ${_lib3mf_so_files})
            get_filename_component(_so_name "${_so}" NAME)
            add_custom_command(TARGET ${BINARY} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_so}" "${CMAKE_BINARY_DIR}/web/${_so_name}"
                COMMENT "Copying ${_so_name} to web output"
                VERBATIM)
        endforeach()
    endif()

    # Patch the Emscripten-generated JS for canvas scissor clipping.
    include(${CMAKE_SOURCE_DIR}/cmake/patch_webgpu_js.cmake)
    add_custom_command(TARGET ${BINARY} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DHTML_FILE=$<TARGET_FILE:${BINARY}>
                -DPATCH_FUNCTION=patch_webgpu_js
                -P ${CMAKE_SOURCE_DIR}/cmake/patch_webgpu_js.cmake
        COMMENT "Patching WebGPU JS in $<TARGET_FILE_NAME:${BINARY}>"
        VERBATIM)
endif()

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/components/IconFontCppHeaders
    ${CMAKE_CURRENT_SOURCE_DIR}/components/psimpl/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/io
    ${CMAKE_CURRENT_SOURCE_DIR}/contour
    ${CMAKE_CURRENT_SOURCE_DIR}/nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/compute
    ${CMAKE_CURRENT_SOURCE_DIR}/slicer
)

set (INCLUDE_PATHS
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/io
    ${CMAKE_CURRENT_SOURCE_DIR}/contour
    ${CMAKE_CURRENT_SOURCE_DIR}/nodes
    ${CMAKE_CURRENT_SOURCE_DIR}/compute
    ${CMAKE_CURRENT_SOURCE_DIR}/slicer
    ${CMAKE_CURRENT_SOURCE_DIR}/tools
    ${CMAKE_CURRENT_SOURCE_DIR}/agent
    ${CMAKE_CURRENT_SOURCE_DIR}/design
    ${CMAKE_CURRENT_SOURCE_DIR}/components/IconFontCppHeaders
    ${CMAKE_CURRENT_SOURCE_DIR}/components
    ${OPENMESH_INCLUDE_DIRS}
    ${AdditionalIncludes}
)
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    list(GET CMAKE_FIND_ROOT_PATH 0 GLADIUS_VCPKG_ROOT)
    set(GLADIUS_WEBGPU_INCLUDE_DIR "${GLADIUS_VCPKG_ROOT}/include")
    if(NOT EXISTS "${GLADIUS_WEBGPU_INCLUDE_DIR}/webgpu/webgpu.h")
        message(FATAL_ERROR "Could not find the vcpkg WebGPU headers at ${GLADIUS_WEBGPU_INCLUDE_DIR}")
    endif()
endif()
target_include_directories(${BINARY}_lib PUBLIC ${INCLUDE_PATHS})
target_include_directories(${BINARY}_lib_mcp PUBLIC ${INCLUDE_PATHS})
target_include_directories(${BINARY} PUBLIC ${INCLUDE_PATHS})
if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    target_include_directories(${BINARY}_lib SYSTEM BEFORE PUBLIC ${GLADIUS_WEBGPU_INCLUDE_DIR})
    target_include_directories(${BINARY}_lib_mcp SYSTEM BEFORE PUBLIC ${GLADIUS_WEBGPU_INCLUDE_DIR})
    target_include_directories(${BINARY} SYSTEM BEFORE PUBLIC ${GLADIUS_WEBGPU_INCLUDE_DIR})
endif()

find_package(NLopt CONFIG REQUIRED)

# Core dependencies (shared by gladius and gladiusmcp)
set(DEPENDENCIES_CORE
    glfw
    fmt::fmt-header-only
    Eigen3::Eigen
    tinyfiledialogs::tinyfiledialogs
    sago::platform_folders
    ZLIB::ZLIB
    gladius::rc
    lodepng
    pugixml::pugixml
    ${OPENMESH_LIBRARIES}
    lib3mf::lib3mf
    unofficial::minizip::minizip
    imgui::imgui
    unofficial::imgui-node-editor::imgui-node-editor
    PkgConfig::Clipper2
    NLopt::nlopt
    muparser::muparser
    PkgConfig::libcoro
    nlohmann_json::nlohmann_json
)

if(NOT EMSCRIPTEN)
    list(APPEND DEPENDENCIES_CORE ${X11_LIBRARIES} Threads::Threads OpenMP::OpenMP_CXX CURL::libcurl)
endif()

if(GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "OPENGL")
    list(APPEND DEPENDENCIES_CORE
        ${OPENGL_LIBRARIES}
        glad::glad
    )
endif()

if(GLADIUS_ENABLE_OPENCL)
    list(APPEND DEPENDENCIES_CORE OpenCL::OpenCL)
endif()

if(GLADIUS_ENABLE_WEBGPU)
    list(APPEND DEPENDENCIES_CORE dawn::webgpu_dawn)
endif()

if(GLADIUS_ENABLE_OPENVDB)
    list(APPEND DEPENDENCIES_CORE OpenVDB::openvdb)
    if (WIN32)
        list(APPEND DEPENDENCIES_CORE blosc_shared)
    else()
        list(APPEND DEPENDENCIES_CORE blosc_static)
    endif()
endif()

# MCP-only dependencies
set(DEPENDENCIES_MCP
    httplib::httplib
)

if (ENABLE_TRACY)
    set(DEPENDENCIES_CORE ${DEPENDENCIES_CORE} Tracy::TracyClient)
endif()


target_link_libraries(${BINARY}_lib PUBLIC ${DEPENDENCIES_CORE})
target_link_libraries(${BINARY}_lib_mcp PUBLIC ${DEPENDENCIES_CORE})
target_link_libraries(${BINARY} PUBLIC ${BINARY}_lib)

foreach(target ${BINARY}_lib ${BINARY}_lib_mcp ${BINARY})
    target_compile_definitions(${target} PUBLIC GLADIUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    if(GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "OPENGL")
        target_compile_definitions(${target} PUBLIC GLADIUS_UI_BACKEND_OPENGL=1)
    else()
        target_compile_definitions(${target} PUBLIC GLADIUS_UI_BACKEND_WEBGPU=1)
    endif()
    if(GLADIUS_ENABLE_OPENCL)
        target_compile_definitions(${target} PUBLIC GLADIUS_ENABLE_OPENCL=1)
    endif()
    if(GLADIUS_ENABLE_WEBGPU)
        target_compile_definitions(${target} PUBLIC GLADIUS_ENABLE_WEBGPU=1)
    endif()
    if(GLADIUS_ENABLE_OPENVDB)
        target_compile_definitions(${target} PUBLIC GLADIUS_ENABLE_OPENVDB=1)
    endif()
endforeach()

# Precompiled headers: keep the Windows PCH deliberately lean. Large template-heavy
# dependencies such as OpenVDB/Boost/Eigen/ImGui can raise the baseline heap for every
# MSVC translation unit that uses the PCH. Linux/Clang keeps the broader PCH because it
# is not where we see C1060 heap exhaustion.
set(GLADIUS_CORE_PCH_HEADERS
    <algorithm>
    <array>
    <chrono>
    <cmath>
    <cstring>
    <filesystem>
    <fstream>
    <functional>
    <iostream>
    <limits>
    <map>
    <memory>
    <mutex>
    <optional>
    <set>
    <sstream>
    <stdexcept>
    <string>
    <unordered_map>
    <unordered_set>
    <utility>
    <variant>
    <vector>
    <fmt/format.h>
)

# <imgui.h> stays out of the PCH on purpose. It guards itself with `#pragma once` only,
# and that guard is keyed on the header's inode, unlike the `#ifndef` guards used by the
# other PCH headers. vcpkg reinstalls rewrite installed headers (new inode, same bytes), so
# a compile launcher can hand back a PCH whose pragma-once state points at the replaced
# file; Clang accepts it (see GLADIUS_PCH_COMPILE_OPTIONS below) and every translation unit
# that includes <imgui.h> then reparses it and fails with "redefinition of 'ImVec2'" and a
# flood of "redefinition of default argument". The other PCH headers are macro-guarded, so
# they survive that case; imgui.h is parsed per translation unit instead.
if (NOT MSVC)
    list(APPEND GLADIUS_CORE_PCH_HEADERS
        <Eigen/Core>)
endif()

set(GLADIUS_MCP_PCH_HEADERS
    ${GLADIUS_CORE_PCH_HEADERS}
    <nlohmann/json.hpp>
)

target_precompile_headers(${BINARY}_lib PRIVATE ${GLADIUS_CORE_PCH_HEADERS})
# _lib_mcp has GLADIUS_ENABLE_MCP defined so it gets its own PCH build
target_precompile_headers(${BINARY}_lib_mcp PRIVATE ${GLADIUS_CORE_PCH_HEADERS})
# Keep a target-local PCH for the executable. MSVC embeds the target's PDB path
# in the PCH, so reusing the static library PCH causes C2859 when the executable
# is compiled with its own /Fd path.
target_precompile_headers(${BINARY} PRIVATE ${GLADIUS_CORE_PCH_HEADERS})

# A PCH is only valid while its input headers are unchanged. vcpkg rewrites its
# headers on every reinstall, which bumps their mtime without changing bytes, so
# Clang's default mtime-based validation rejects an otherwise good PCH (and a
# compile launcher such as buildcache can hand back a PCH built before that
# reinstall). Comparing content instead of mtime keeps the PCH usable in both
# cases and lets every Clang-based platform share one cache.
# Consequence: a launcher-served PCH can be inode-stale without Clang noticing, so
# only headers with `#ifndef` include guards may go into the PCH - a header that
# relies on `#pragma once` alone would be reparsed. See the note above <imgui.h>.
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(GLADIUS_PCH_COMPILE_OPTIONS -fpch-validate-input-files-content)
else()
    set(GLADIUS_PCH_COMPILE_OPTIONS)
endif()
foreach(target ${BINARY}_lib ${BINARY}_lib_mcp ${BINARY})
    target_compile_options(${target} PRIVATE ${GLADIUS_PCH_COMPILE_OPTIONS})
endforeach()

# Enable AVX2 SIMD instructions only for x86 targets.
# PUBLIC so consumers (tests, etc.) see the same Eigen alignment as the library,
# avoiding ODR violations from mismatched struct layouts.
if (GLADIUS_TARGET_IS_X86 AND NOT WIN32 AND NOT EMSCRIPTEN)
    target_compile_options(${BINARY}_lib PUBLIC -mavx2 -mfma)
    target_compile_options(${BINARY}_lib_mcp PUBLIC -mavx2 -mfma)
    target_compile_options(${BINARY} PRIVATE -mavx2 -mfma)
endif()

# Emscripten compiles with -fno-exceptions by default; turn exceptions back
# on so the try/catch blocks around WebGPU initialisation actually work.
if(EMSCRIPTEN)
    target_compile_options(${BINARY}_lib PUBLIC -fexceptions)
    target_compile_options(${BINARY} PUBLIC -fexceptions)

    add_executable(imgui_webgpu_demo webgpu_demo.cpp)
    target_link_libraries(imgui_webgpu_demo PRIVATE
        glfw
        imgui::imgui
        dawn::webgpu_dawn
    )
    target_include_directories(imgui_webgpu_demo SYSTEM BEFORE PUBLIC ${GLADIUS_WEBGPU_INCLUDE_DIR})
    set_property(TARGET imgui_webgpu_demo APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_SOURCE_DIR}/web/shell.html")
    set_target_properties(imgui_webgpu_demo
        PROPERTIES
            SUFFIX ".html"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/web")
    target_compile_options(imgui_webgpu_demo PRIVATE -fexceptions)
    target_link_options(imgui_webgpu_demo PRIVATE
        "--shell-file=${CMAKE_SOURCE_DIR}/web/shell.html"
        "-sALLOW_MEMORY_GROWTH=1"
        "-sASSERTIONS=2"
        "-sENVIRONMENT=web"
        "-sNO_EXIT_RUNTIME=1"
        "-sSINGLE_FILE=1"
        "-sNO_DISABLE_EXCEPTION_CATCHING=1"
    )
    add_custom_command(TARGET imgui_webgpu_demo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DHTML_FILE=$<TARGET_FILE:imgui_webgpu_demo>
                -DPATCH_FUNCTION=patch_webgpu_js
                -P ${CMAKE_SOURCE_DIR}/cmake/patch_webgpu_js.cmake
        COMMENT "Patching WebGPU JS in $<TARGET_FILE_NAME:imgui_webgpu_demo>"
        VERBATIM)
endif()

if(NOT EMSCRIPTEN)
    install(TARGETS ${BINARY} RUNTIME DESTINATION ${INSTALL_PREFIX}/)
endif()

if(NOT EMSCRIPTEN)
    # gladiusmcp: gladius with MCP server support
    add_executable(gladiusmcp ${MCP_SOURCES} ${MCP_TOOLS_SOURCES} main.cpp)
    target_include_directories(gladiusmcp PUBLIC ${INCLUDE_PATHS}
        ${CMAKE_CURRENT_SOURCE_DIR}/io
        ${CMAKE_CURRENT_SOURCE_DIR}/ui
        ${CMAKE_CURRENT_SOURCE_DIR}/nodes
        ${CMAKE_CURRENT_SOURCE_DIR}/mcp
    )
    target_compile_definitions(gladiusmcp PRIVATE GLADIUS_ENABLE_MCP)
    if(ENABLE_UI_TESTING)
        target_compile_definitions(gladiusmcp PRIVATE ENABLE_UI_TESTING=1 IMGUI_ENABLE_TEST_ENGINE)
    endif()
    target_link_libraries(gladiusmcp PUBLIC ${BINARY}_lib_mcp ${DEPENDENCIES_MCP})
    add_dependencies(gladiusmcp ${BINARY}_lib_mcp)
    target_precompile_headers(gladiusmcp PRIVATE ${GLADIUS_MCP_PCH_HEADERS})
    target_compile_options(gladiusmcp PRIVATE ${GLADIUS_PCH_COMPILE_OPTIONS})
    if (NOT WIN32 AND GLADIUS_TARGET_IS_X86)
        target_compile_options(gladiusmcp PRIVATE -mavx2 -mfma)
    endif()
    install(PROGRAMS "$<TARGET_FILE:gladiusmcp>" DESTINATION ${INSTALL_PREFIX}/ OPTIONAL)
endif()

if(GLADIUS_ENABLE_WEBGPU AND WIN32 AND NOT EMSCRIPTEN)
    # Dawn's D3D12 backend (built with DAWN_USE_BUILT_DXC) dlopen's the DirectX
    # Shader Compiler DLLs at runtime. They are not link-time dependencies, so
    # vcpkg's app-local deployment never copies them next to the executables and
    # the WebGPU backend silently falls back to OpenCL without them.
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(GLADIUS_DXC_BIN_DIR "debug/bin")
    else()
        set(GLADIUS_DXC_BIN_DIR "bin")
    endif()
    set(GLADIUS_DXC_SEARCH_DIRS
        "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/${GLADIUS_DXC_BIN_DIR}"
        "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin"
    )
    foreach(dxc_name IN ITEMS dxil.dll dxcompiler.dll)
        set(GLADIUS_DXC_DLL "")
        foreach(dxc_dir IN LISTS GLADIUS_DXC_SEARCH_DIRS)
            if(EXISTS "${dxc_dir}/${dxc_name}")
                set(GLADIUS_DXC_DLL "${dxc_dir}/${dxc_name}")
                break()
            endif()
        endforeach()
        if(GLADIUS_DXC_DLL)
            foreach(dxc_target ${BINARY} gladiusmcp)
                add_custom_command(TARGET ${dxc_target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${GLADIUS_DXC_DLL}" "$<TARGET_FILE_DIR:${dxc_target}>/${dxc_name}"
                    COMMENT "Bundling ${dxc_name} next to ${dxc_target} (required by Dawn's D3D12 backend)"
                    VERBATIM)
            endforeach()
        else()
            message(WARNING
                "Dawn's D3D12 backend requires ${dxc_name} but it was not found under "
                "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}. The WebGPU backend will "
                "fail to initialize on Windows and fall back to OpenCL.")
        endif()
    endforeach()
endif()

if (ENABLE_UI_TESTING)
    target_compile_definitions(${BINARY}_lib PUBLIC ENABLE_UI_TESTING=1 IMGUI_ENABLE_TEST_ENGINE)
    target_compile_definitions(${BINARY}_lib_mcp PUBLIC ENABLE_UI_TESTING=1 IMGUI_ENABLE_TEST_ENGINE)
    target_compile_definitions(${BINARY} PUBLIC ENABLE_UI_TESTING=1 IMGUI_ENABLE_TEST_ENGINE)
endif()
