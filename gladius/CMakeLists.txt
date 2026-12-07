cmake_minimum_required(VERSION 3.12)

# Set policies to avoid warnings
if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)  # FindBoost module removal policy
endif()

if(POLICY CMP0177)
    cmake_policy(SET CMP0177 NEW)  # install() DESTINATION paths normalization
endif()

if(POLICY CMP0079)
    cmake_policy(SET CMP0079 NEW)  # target_link_libraries() on targets from other directories
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Options
option(GLADIUS_ENABLE_OPENCL "Build the OpenCL compute backend" ON)
option(GLADIUS_ENABLE_WEBGPU "Build the native Dawn/WebGPU compute backend" ON)
option(GLADIUS_ENABLE_OPENVDB "Build OpenVDB/NanoVDB support (VDB import/export, NanoVDB mesh SDF, voxel beam-lattice acceleration)" ON)
option(ENABLE_OPENCL_TESTS "Enable tests that require OpenCL" OFF)
option(ENABLE_UI_TESTING "Enable UI test automation via Dear ImGui Test Engine" OFF)
set(GLADIUS_UI_BACKEND "OPENGL" CACHE STRING "UI graphics backend (OPENGL or WEBGPU)")
set_property(CACHE GLADIUS_UI_BACKEND PROPERTY STRINGS OPENGL WEBGPU)
string(TOUPPER "${GLADIUS_UI_BACKEND}" GLADIUS_UI_BACKEND_NORMALIZED)

if(NOT GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "OPENGL" AND NOT GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "WEBGPU")
  message(FATAL_ERROR "GLADIUS_UI_BACKEND must be OPENGL or WEBGPU, got '${GLADIUS_UI_BACKEND}'.")
endif()

if(GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "WEBGPU" AND NOT GLADIUS_ENABLE_WEBGPU)
  message(FATAL_ERROR "GLADIUS_UI_BACKEND=WEBGPU requires GLADIUS_ENABLE_WEBGPU=ON.")
endif()

if(GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "WEBGPU")
  set(GLADIUS_VCPKG_IMGUI_RENDERER_FEATURE "wgpu-binding")
  set(GLADIUS_VCPKG_GLAD_DEPENDENCY "")
else()
  set(GLADIUS_VCPKG_IMGUI_RENDERER_FEATURE "opengl2-binding")
  set(GLADIUS_VCPKG_GLAD_DEPENDENCY "  \"glad\",")
endif()

if(EMSCRIPTEN)
  set(GLADIUS_VCPKG_IMGUI_EXTRA_FEATURES "")
elseif(WIN32)
  set(GLADIUS_VCPKG_IMGUI_EXTRA_FEATURES "win32-binding;test-engine")
else()
  set(GLADIUS_VCPKG_IMGUI_EXTRA_FEATURES "test-engine")
endif()

if(GLADIUS_VCPKG_IMGUI_EXTRA_FEATURES)
  string(REPLACE ";" "\",\n          \"" GLADIUS_VCPKG_IMGUI_FEATURE_LINES
    "${GLADIUS_VCPKG_IMGUI_RENDERER_FEATURE};${GLADIUS_VCPKG_IMGUI_EXTRA_FEATURES}")
else()
  set(GLADIUS_VCPKG_IMGUI_FEATURE_LINES "${GLADIUS_VCPKG_IMGUI_RENDERER_FEATURE}")
endif()

message(STATUS "Gladius UI backend: ${GLADIUS_UI_BACKEND_NORMALIZED}")

if(GLADIUS_ENABLE_OPENCL)
  set(GLADIUS_VCPKG_OPENCL_DEPENDENCY "      \"opencl\",")
else()
  set(GLADIUS_VCPKG_OPENCL_DEPENDENCY "")
endif()

if(GLADIUS_ENABLE_OPENVDB)
  # Append instead of concatenating onto an undefined variable: that produced a
  # leading empty list item, which vcpkg reports as "feature  was passed".
  list(APPEND VCPKG_MANIFEST_FEATURES "openvdb")
endif()

if(NOT GLADIUS_ENABLE_OPENCL AND NOT GLADIUS_ENABLE_WEBGPU)
  message(FATAL_ERROR "At least one Gladius compute backend must be enabled.")
endif()

# OpenCL-dependent tests cannot be compiled or linked without the OpenCL backend
# and its loader. Keep the test option useful for OpenCL-enabled builds, while
# making a WebGPU-only configuration self-consistent even when it inherits the
# default test setting or an older cache value.
if(NOT GLADIUS_ENABLE_OPENCL AND ENABLE_OPENCL_TESTS)
  message(STATUS "OpenCL backend disabled - forcing ENABLE_OPENCL_TESTS=OFF")
  set(ENABLE_OPENCL_TESTS OFF CACHE BOOL "Enable tests that require OpenCL" FORCE)
endif()

# Allow the environment variable GLADIUS_ENABLE_UI_TESTING to override the cmake option
if(DEFINED ENV{GLADIUS_ENABLE_UI_TESTING})
    set(ENABLE_UI_TESTING "$ENV{GLADIUS_ENABLE_UI_TESTING}" CACHE BOOL "Enable UI test automation via Dear ImGui Test Engine" FORCE)
endif()

if(ENABLE_UI_TESTING)
    message(STATUS "UI Testing and Automation is ENABLED")
endif()

set(CPACK_PACKAGE_VERSION_MAJOR "1")
set(CPACK_PACKAGE_VERSION_MINOR "2")
set(CPACK_PACKAGE_VERSION_PATCH "16")

# Set the version of the package in src/version.h
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h.in"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h"
)
# vcpkg.json
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json.in"
  "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json"
)

if (USE_CACHE)
find_program(buildcache_program buildcache)
if(buildcache_program)
  message("Using build cache " ${buildcache_program}) 
  set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "${buildcache_program}")
else()
  message("buildcache not found")
endif()
else()
  message("Not using build cache. You can enable it by setting USE_CACHE=ON")
endif() # USE_CACHE
message("CMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
message("VCPKG_ROOT=${VCPKG_ROOT}")
message("ENV{VCPKG_ROOT}=$ENV{VCPKG_ROOT}")

# Resolve the vcpkg toolchain: an explicit VCPKG_ROOT wins, otherwise fall back
# to the vcpkg submodule checked out at the repository root. A toolchain already
# provided by a preset is left untouched.
set(GLADIUS_VCPKG_ROOT "$ENV{VCPKG_ROOT}")
if(NOT GLADIUS_VCPKG_ROOT AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../vcpkg/scripts/buildsystems/vcpkg.cmake")
  set(GLADIUS_VCPKG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../vcpkg")
endif()
if(GLADIUS_VCPKG_ROOT AND NOT EXISTS "${CMAKE_TOOLCHAIN_FILE}")
  set(CMAKE_TOOLCHAIN_FILE "${GLADIUS_VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
endif()

message("CMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CMAKE_SOURCE_DIR}/components/cmrc)

set(_change_MSVC_flags FALSE)
if(WIN32)
  if(CMAKE_VERSION VERSION_LESS 3.15.0)
    set(_change_MSVC_flags TRUE)
  else()
    # Set MSVC runtime to MultiThreaded (/MT)
    cmake_policy(SET CMP0091 NEW)
    # Use the dynamic runtime (/MD) to match vcpkg-built third-party libraries
    # and avoid RuntimeLibrary mismatches during linking.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
  endif()
endif()

if(_change_MSVC_flags)
  # Modify compile flags to change MSVC runtime from /MD to /MT
  set(_re_match "([\\/\\-]M)D")
  set(_re_replace "\\1T")
  string(REGEX REPLACE ${_re_match} ${_re_replace}
    CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
  string(REGEX REPLACE ${_re_match} ${_re_replace}
    CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
  string(REGEX REPLACE ${_re_match} ${_re_replace}
    CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
  string(REGEX REPLACE ${_re_match} ${_re_replace}
    CMAKE_CXX_FLAGS_MINSIZEREL "${CMAKE_CXX_FLAGS_MINSIZEREL}")
  string(REGEX REPLACE ${_re_match} ${_re_replace}
    CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
endif()

project(gladius)

if(EMSCRIPTEN AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
  # Some Emscripten/vcpkg combinations do not append each manifest package's
  # share directory to CMAKE_PREFIX_PATH. Add those package prefixes explicitly
  # so the real target graph can resolve the installed config packages.
  set(_gladius_web_vcpkg_share "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share")
  file(GLOB _gladius_web_vcpkg_packages LIST_DIRECTORIES true "${_gladius_web_vcpkg_share}/*")
  list(APPEND CMAKE_PREFIX_PATH ${_gladius_web_vcpkg_packages})
  set(CMAKE_PREFIX_PATH "${CMAKE_PREFIX_PATH}" CACHE STRING "Package search paths" FORCE)
endif()

if(EMSCRIPTEN)
  set(GLADIUS_BROWSER ON CACHE BOOL "Build the Gladius browser target" FORCE)
  set(GLADIUS_ENABLE_OPENCL OFF CACHE BOOL "Build the OpenCL compute backend" FORCE)
  set(GLADIUS_ENABLE_WEBGPU ON CACHE BOOL "Build the browser WebGPU backend" FORCE)
  set(GLADIUS_ENABLE_OPENVDB OFF CACHE BOOL "Build OpenVDB/NanoVDB support" FORCE)
  set(GLADIUS_UI_BACKEND WEBGPU CACHE STRING "UI graphics backend" FORCE)
  set(ENABLE_UI_TESTING OFF CACHE BOOL "Enable UI test automation via Dear ImGui Test Engine" FORCE)
  set(ENABLE_TRACY ON CACHE BOOL "Enable Tracy profiling" FORCE)
endif()

# Include coverage support after project declaration so compiler info is available
include(cmake/Coverage.cmake)

# Scale build concurrency to the host (cores and physical memory) instead of a
# fixed job count that throttles big machines and overwhelms small ones.
include(cmake/ParallelBuild.cmake)
gladius_configure_build_parallelism()

# Ensure the 'install' target depends on building all targets first
# (so CPack does not try to install artifacts that were not built yet).
set(CMAKE_SKIP_INSTALL_ALL_DEPENDENCY OFF)

if (MSVC)
    # /Zm200 gives MSVC more internal compiler heap for large template-heavy translation units.
    # Keep it global so executable-only sources such as the MCP tools get the same protection as libraries.
    add_compile_options(/bigobj /utf-8 /Zc:__cplusplus /Zm200 /WX)

    if(CMAKE_GENERATOR MATCHES "Ninja")
      # Pool sizes come from ParallelBuild.cmake, which derives them from the
      # host's cores and RAM. Pin them with GLADIUS_MSVC_COMPILE_JOB_POOL /
      # GLADIUS_MSVC_HEAVY_COMPILE_JOB_POOL (0 keeps the detected value).
      set(compileJobPool "${GLADIUS_RESOLVED_COMPILE_POOL}")
      set(heavyCompileJobPool "${GLADIUS_RESOLVED_HEAVY_POOL}")

      # Linking a static-library-heavy target peaks far higher than compiling,
      # so keep a single linker at a time regardless of host size.
      set_property(GLOBAL PROPERTY JOB_POOLS
        gladius_msvc_compile_pool=${compileJobPool}
        gladius_msvc_heavy_compile_pool=${heavyCompileJobPool}
        gladius_msvc_link_pool=1)
      set(CMAKE_JOB_POOL_COMPILE gladius_msvc_compile_pool)
      set(CMAKE_JOB_POOL_LINK gladius_msvc_link_pool)
    endif()

    if (CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_compile_options(/RTC1) 
    endif()


    # /Zi is not supported by buildcache, so we have to replace it with /Z7
    if (CMAKE_BUILD_TYPE STREQUAL "Release")
      add_compile_options(/Zi) # in release mode, we want to generate .pdb files
    else()
      string(REPLACE "/Zi" "/Z7" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
      string(REPLACE "/Zi" "/Z7" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
      string(REPLACE "/Zi" "/Z7" CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO}")
      string(REPLACE "/Zi" "/Z7" CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
    endif()
    if (ENABLE_ASAN)
        add_compile_options(/fsanitize=address)        
    endif()

    # no console
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup")
else()
    # Treat all compiler warnings as errors on GCC/Clang to keep the Linux build clean.
    add_compile_options(-Werror)
endif()

if(NOT GLADIUS_ENABLE_OPENCL AND NOT MSVC)
  # The legacy OpenCL implementation remains in the shared source tree while the
  # backend-neutral migration is completed. Keep unreferenced legacy methods out of
  # pure-WebGPU binaries so they cannot retain OpenCL loader symbols.
  add_compile_options(-ffunction-sections -fdata-sections)
  if(APPLE)
    # macOS uses -dead_strip instead of GNU's --gc-sections
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-dead_strip")
  else()
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--gc-sections")
  endif()
endif()
add_definitions(-DTBB_SUPPRESS_DEPRECATED_MESSAGES -DNOMINMAX)

if (ENABLE_TRACY)
    add_definitions(-DTRACY_ENABLE -DTRACY_ONLY_LOCALHOST)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(OpenGL_GL_PREFERENCE GLVND)
enable_testing()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Ensure installed binaries look for co-located shared libraries first
if(UNIX)
  # Install tree: Use $ORIGIN so installed binaries in /opt/gladius/<version> resolve
  # bundled shared objects (e.g. our patched lib3mf) placed alongside them.
  set(CMAKE_INSTALL_RPATH "$ORIGIN")
  # Build tree: DO NOT force build RPATH to install RPATH. Tests run from the
  # build tree (e.g. build/tests/unittests) and previously failed to locate
  # lib3mf.so.2 when we set CMAKE_BUILD_WITH_INSTALL_RPATH ON (RPATH became
  # just $ORIGIN which points to the test directory that does not contain lib3mf).
  set(CMAKE_BUILD_WITH_INSTALL_RPATH OFF)
  set(CMAKE_SKIP_BUILD_RPATH OFF)
  set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON)
endif()

find_package(CMakeRC CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
if(GLADIUS_UI_BACKEND_NORMALIZED STREQUAL "OPENGL")
  find_package(OpenGL REQUIRED)
  find_package(glad CONFIG REQUIRED)
endif()
find_package(glfw3 CONFIG REQUIRED)
# The current application and ComputeCore sources still contain the legacy
# OpenCL host pipeline even when WebGPU is the selected backend. Keep the
# loader available until those production sources are split behind the backend
# abstraction; otherwise merely disabling GLADIUS_ENABLE_OPENCL produces
# undefined clRelease*/clGet* references at link time.
if(GLADIUS_ENABLE_OPENCL)
  find_package(OpenCL REQUIRED)
endif()
if(GLADIUS_ENABLE_WEBGPU)
  find_package(Dawn CONFIG REQUIRED)
endif()
find_package(fmt REQUIRED)
find_package(Eigen3 REQUIRED)
find_package(OpenMesh REQUIRED)
find_package(tinyfiledialogs CONFIG REQUIRED)
find_package(platform_folders REQUIRED)
if(UNIX AND NOT EMSCRIPTEN)
  if(NOT APPLE)
    find_package(X11 REQUIRED)
  endif()
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
endif()
if(NOT EMSCRIPTEN)
  if(APPLE)
    # macOS: OpenMP requires explicit linking
    find_package(OpenMP REQUIRED COMPONENTS CXX)
  else()
    find_package(OpenMP REQUIRED COMPONENTS CXX)
  endif()
endif()
if(GLADIUS_ENABLE_OPENVDB)
  find_package(OpenVDB CONFIG REQUIRED)
  find_package(blosc CONFIG REQUIRED)
endif()
find_package(ZLIB REQUIRED)
find_package(lodepng CONFIG REQUIRED)
find_package(pugixml CONFIG REQUIRED)
find_package(lib3mf CONFIG REQUIRED)
find_package(unofficial-minizip CONFIG REQUIRED)
if (ENABLE_TRACY)
  find_package(Tracy CONFIG REQUIRED)
endif()
find_package(imgui CONFIG REQUIRED)
find_package(unofficial-imgui-node-editor CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
if(NOT EMSCRIPTEN)
  find_package(CURL REQUIRED)
endif()
find_package(muparser CONFIG REQUIRED)
find_package(httplib CONFIG REQUIRED)
pkg_check_modules(Clipper2 REQUIRED IMPORTED_TARGET Clipper2)
pkg_check_modules(libcoro REQUIRED IMPORTED_TARGET libcoro)


if(GLADIUS_ENABLE_OPENCL)
  file(GLOB KERNEL_FILES "src/kernel/*")
else()
  set(KERNEL_FILES)
endif()
if(GLADIUS_ENABLE_WEBGPU)
  file(GLOB WEBGPU_SHADER_FILES CONFIGURE_DEPENDS "src/webgpu/shaders/*")
  list(APPEND KERNEL_FILES ${WEBGPU_SHADER_FILES})
endif()

cmrc_add_resource_library(gladius_resources ALIAS gladius::rc ${KERNEL_FILES})
file(GLOB_RECURSE GLADIUS_LIBRARY_FILES CONFIGURE_DEPENDS
  RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
  "library/*.3mf"
)
file(GLOB_RECURSE GLADIUS_EXAMPLE_FILES CONFIGURE_DEPENDS
  RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
  "examples/*.3mf"
)
list(REMOVE_ITEM GLADIUS_EXAMPLE_FILES "examples/template.3mf")
cmrc_add_resources(gladius_resources
  examples/template.3mf
  src/imgui.ini
)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/src/copyright")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE.txt"
  "${CMAKE_CURRENT_BINARY_DIR}/src/copyright/LICENSE"
  COPYONLY
)
if(EMSCRIPTEN)
  file(GLOB_RECURSE GLADIUS_LICENSE_FILES CONFIGURE_DEPENDS
    LIST_DIRECTORIES false
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
    "components/licenses/*"
  )
  cmrc_add_resources(gladius_resources ${GLADIUS_LIBRARY_FILES} ${GLADIUS_EXAMPLE_FILES})
  cmrc_add_resources(gladius_resources
    WHENCE "${CMAKE_CURRENT_SOURCE_DIR}/components"
    ${GLADIUS_LICENSE_FILES}
  )
  cmrc_add_resources(gladius_resources
    WHENCE "${CMAKE_CURRENT_BINARY_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/src/copyright/LICENSE"
  )
endif()
if (MSVC)
    set_property(TARGET gladius_resources PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

set(AdditionalIncludes 
 ${CMAKE_CURRENT_SOURCE_DIR}/src
#  ${CMAKE_CURRENT_SOURCE_DIR}/components/imgui
 ${CMAKE_CURRENT_SOURCE_DIR}/components/IconFontCppHeaders
 ${CMAKE_CURRENT_SOURCE_DIR}/components/imgui-node-editor
 ${CMAKE_CURRENT_SOURCE_DIR}/components/psimpl
 ${CMAKE_CURRENT_SOURCE_DIR}/components/
)

set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

set(GLADIUSLOCATION GladiusLib)
message("GLADIUSLOCATION=${GLADIUSLOCATION}")

# Determine the installation directories based on the platform
if(WIN32)
    set(INSTALL_PREFIX .)
else()
    set(INSTALL_PREFIX /opt/gladius/${CPACK_PACKAGE_VERSION_MAJOR}.${CPACK_PACKAGE_VERSION_MINOR}.${CPACK_PACKAGE_VERSION_PATCH})
    set(INSTALL_BIN_DIR ${INSTALL_PREFIX})
    set(SYMLINK_BIN_DIR /usr/bin)
endif()

# Bundle lib3mf runtime shared objects on Linux so the app runs out-of-the-box
if(UNIX)
  # Resolve the location of the imported lib3mf target
  get_target_property(_lib3mf_loc_release lib3mf::lib3mf IMPORTED_LOCATION_RELEASE)
  get_target_property(_lib3mf_loc         lib3mf::lib3mf IMPORTED_LOCATION)
  set(_lib3mf_resolved "${_lib3mf_loc_release}")
  if(NOT _lib3mf_resolved)
    set(_lib3mf_resolved "${_lib3mf_loc}")
  endif()
  if(_lib3mf_resolved)
    get_filename_component(_lib3mf_dir "${_lib3mf_resolved}" DIRECTORY)
    if(EXISTS "${_lib3mf_dir}")
      # Bundle all versioned variants (lib3mf.so, lib3mf.so.2, etc.) into install prefix.
      file(GLOB _lib3mf_so_files "${_lib3mf_dir}/lib3mf.so*")
      if(_lib3mf_so_files)
        install(FILES ${_lib3mf_so_files} DESTINATION ${INSTALL_PREFIX})
      endif()
      # Ensure build-tree executables (tests, tools) can locate lib3mf at runtime
      # by appending its directory to the build RPATH. This fixes CI failures like:
      #   error while loading shared libraries: lib3mf.so.2: cannot open shared object file
      list(APPEND CMAKE_BUILD_RPATH "${_lib3mf_dir}")
      list(REMOVE_DUPLICATES CMAKE_BUILD_RPATH)
      set(CMAKE_BUILD_RPATH "${CMAKE_BUILD_RPATH}" CACHE STRING "RPATH for build tree executables" FORCE)
    endif()
  endif()
endif()

if(NOT EMSCRIPTEN)
  add_subdirectory(tests)
endif()
add_subdirectory(src)
add_subdirectory(src/compute)
if(GLADIUS_ENABLE_WEBGPU)
  add_subdirectory(src/webgpu)
endif()
add_subdirectory(src/ui)
add_subdirectory(src/nodes)
add_subdirectory(src/io)
add_subdirectory(src/contour)
add_subdirectory(src/slicer)
add_subdirectory(src/tools)
add_subdirectory(src/agent)
add_subdirectory(src/design)
add_subdirectory(src/api)
if(NOT EMSCRIPTEN)
  add_subdirectory(src/api/GladiusLib_component/Examples/CppDynamic)
endif()

if(GLADIUS_ENABLE_OPENCL)
  configure_file(src/kernel/sdf.cl src/kernel/sdf.cl COPYONLY)
  configure_file(src/kernel/sdf.h src/kernel/sdf.h COPYONLY)
  configure_file(src/kernel/rendering.cl src/kernel/rendering.cl COPYONLY)
  configure_file(src/kernel/translucency.cl src/kernel/translucency.cl COPYONLY)
  configure_file(src/kernel/sdf_generator.cl src/kernel/sdf_generator.cl COPYONLY)
  configure_file(src/kernel/manifold_dual_contouring.cl src/kernel/manifold_dual_contouring.cl COPYONLY)

  if(GLADIUS_ENABLE_OPENVDB)
    # Copy CNanoVDB.h from vcpkg OpenVDB installation instead of using manually maintained copy
    find_path(NANOVDB_INCLUDE_DIR
        NAMES nanovdb/CNanoVDB.h
        HINTS ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include
        REQUIRED
    )
    configure_file(${NANOVDB_INCLUDE_DIR}/nanovdb/CNanoVDB.h src/kernel/CNanoVDB.h COPYONLY)
  endif()
endif()
configure_file(components/fonts/Roboto-Medium.ttf src/misc/fonts/Roboto-Medium.ttf COPYONLY)
configure_file(components/fonts/fontawesome-free-5.14.0-web/fa-regular-400.ttf src/misc/fonts/fa-regular-400.ttf COPYONLY)
configure_file(components/fonts/fontawesome-free-5.14.0-web/fa-solid-900.ttf src/misc/fonts/fa-solid-900.ttf COPYONLY)
configure_file(src/imgui.ini src/imgui.ini COPYONLY)
configure_file(${CMAKE_SOURCE_DIR}/src/gladius.ico src/gladius.ico COPYONLY)
configure_file(${CMAKE_SOURCE_DIR}/src/gladius.rc src/gladius.rc COPYONLY)
configure_file(${CMAKE_SOURCE_DIR}/src/gladius.rc.res gladius.rc.res COPYONLY)

# currently out of date
# configure_file(${CMAKE_SOURCE_DIR}/src/api/GladiusLib_component/Examples/Python/GladiusLib_Example.py src/api/GladiusLib_component/Examples/Python/GladiusLib_Example.py COPYONLY)
# configure_file(${CMAKE_SOURCE_DIR}/src/api/GladiusLib_component/Examples/Python/ToyTrack.py src/api/GladiusLib_component/Examples/Python/ToyTrack.py COPYONLY)
# configure_file(${CMAKE_SOURCE_DIR}/src/api/GladiusLib_component/Bindings/Python/GladiusLib.py src/api/GladiusLib_component/Examples/Python/GladiusLib.py COPYONLY)


file(COPY examples DESTINATION "src/")
file(COPY library DESTINATION "src/")


file(COPY components/licenses DESTINATION "src/")




# Browser builds are emitted by Emscripten and do not use the native install or
# CPack layout. The resource files above remain available to the real Gladius
# target through the normal build tree.
if(NOT EMSCRIPTEN)
install(DIRECTORY components/fonts/fontawesome-free-5.14.0-web/ DESTINATION ${INSTALL_PREFIX}/misc/fonts/)

# Install licenses
install(DIRECTORY components/licenses DESTINATION ${INSTALL_PREFIX}/)

# Install imgui.ini
install(FILES src/imgui.ini DESTINATION ${INSTALL_PREFIX})

# Icon installation and desktop integration assets (no build-time conversion)
if(UNIX)
  set(GLADIUS_ICON_NAME gladius)
  # Install pre-generated PNG icon to hicolor so Icon=gladius works via theme
  install(FILES ${CMAKE_SOURCE_DIR}/documentation/img/gladius.png DESTINATION /usr/share/icons/hicolor/256x256/apps/ RENAME ${GLADIUS_ICON_NAME}.png)
  set(GLADIUS_ICON ${GLADIUS_ICON_NAME})
endif()

# Linux desktop integration (GNOME/KDE): install .desktop file and icon into system directories
if(UNIX)
  # Generate desktop launcher file
  set(GLADIUS_DESKTOP_FILE "${PROJECT_BINARY_DIR}/gladius.desktop")
  # Paths used inside the desktop file
  set(GLADIUS_EXEC "/usr/bin/gladius")
  configure_file(${CMAKE_SOURCE_DIR}/cmake/desktop/gladius.desktop.in ${GLADIUS_DESKTOP_FILE} @ONLY)
  # Install desktop entry for all users
  install(FILES ${GLADIUS_DESKTOP_FILE} DESTINATION /usr/share/applications)
endif()

# Install documentation - not yet available
# install(DIRECTORY ${CMAKE_SOURCE_DIR}/documentation/ DESTINATION ${INSTALL_PREFIX}/share/doc/)

# Install examples
install(DIRECTORY ${CMAKE_SOURCE_DIR}/examples/ DESTINATION ${INSTALL_PREFIX}/examples/)

# Install library
install(DIRECTORY ${CMAKE_SOURCE_DIR}/library/ DESTINATION ${INSTALL_PREFIX}/library/)

# Install binaries and libraries
install(
    DIRECTORY ${PROJECT_BINARY_DIR}/src/
    DESTINATION ${INSTALL_PREFIX}
    FILES_MATCHING 
    PATTERN "*.dll"
    REGEX ".*\\.so\\.[0-9]+"
    PATTERN "*.so"
    PATTERN "*.ttf"
    PATTERN "*.rtf"
    PATTERN "*.txt"
    PATTERN "url"
    PATTERN "LICENSE.txt"
    PATTERN "LICENSE"
    PATTERN "CMakeFiles" EXCLUDE
    PATTERN "vdb" EXCLUDE
    PATTERN "nodes" EXCLUDE
    PATTERN "contour" EXCLUDE
    PATTERN "ui" EXCLUDE
    PATTERN "api" EXCLUDE
    PATTERN "compute" EXCLUDE
    PATTERN "io" EXCLUDE
    PATTERN "kernel" EXCLUDE
)

# Install a lightweight launcher in /usr/bin that forwards to the real binary in /opt
if(UNIX)
  set(GLADIUS_LAUNCHER "${PROJECT_BINARY_DIR}/gladius_launcher.sh")
  # Generate a launcher that ensures the bundled shared libraries (notably the version of lib3mf shipped with Gladius)
  file(WRITE "${GLADIUS_LAUNCHER}" "#!/bin/sh\n"
    "# Added by CMake: ensure Gladius' private libs (e.g., custom lib3mf) are found first.\n"
    "GLADIUS_DIR=\"${INSTALL_PREFIX}\"\n"
    "if [ -z \"\$LD_LIBRARY_PATH\" ]; then\n"
    "  export LD_LIBRARY_PATH=\"\$GLADIUS_DIR\"\n"
    "else\n"
    "  case :\$LD_LIBRARY_PATH: in\n"
    "    *:\$GLADIUS_DIR:*) ;;\n"
    "    *) export LD_LIBRARY_PATH=\"\$GLADIUS_DIR:\$LD_LIBRARY_PATH\" ;;\n"
    "  esac\n"
    "fi\n"
    "exec \"\$GLADIUS_DIR/gladius\" \"$@\"\n")
  install(PROGRAMS "${GLADIUS_LAUNCHER}" DESTINATION ${SYMLINK_BIN_DIR} RENAME gladius)
endif()


set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Gladius is a framework for processing 3MF files using the Volumetric and Implicit Extension.")
set(CPACK_PACKAGE_DESCRIPTION "Gladius is a framework for processing 3MF files using the Volumetric and Implicit Extension.")
set(CPACK_PACKAGE_VENDOR "3MF Consortium")
set(CPACK_PACKAGE_EXECUTABLES  gladius;Gladius)
set(CPACK_PACKAGE_INSTALL_REGISTRY_KEY ${PROJECT_NAME})
set(CPACK_SOURCE_IGNORE_FILES ${CPACK_IGNORE_FILES})
set(CPACK_PACKAGE_ICON ${CMAKE_SOURCE_DIR}/documentation/img/gladius.ico)
set(CPACK_RESOURCE_FILE_LICENSE ${CMAKE_SOURCE_DIR}/LICENSE.txt)

if(WIN32 AND NOT UNIX)
  set(CPACK_GENERATOR WIX)
  set(CPACK_WIX_UPGRADE_GUID "9A7EF5B0-52BD-42C3-88E6-58650EC3E993")
  set(CPACK_WIX_UI_BANNER ${CMAKE_SOURCE_DIR}/documentation/img/banner.png)
  set(CPACK_WIX_UI_DIALOG ${CMAKE_SOURCE_DIR}/documentation/img/dialog.png)
  set(CPACK_WIX_PRODUCT_ICON ${CMAKE_SOURCE_DIR}/documentation/img/gladius.ico)
  set(CPACK_WIX_PROGRAM_MENU_FOLDER .)

  # Use FeatureTree UI so the user can opt in/out of the EOSPRINT plugin
  # registration during installation.  WixUI_InstallDir (the CPack default)
  # does not show a feature selection page.
  set(CPACK_WIX_UI_REF "WixUI_FeatureTree")

  # --- Optional EOSPRINT 2 plugin registration ---
  # Minimum EOSPRINT version that this gladius build is compatible with.
  # Do NOT use the latest EOSPRINT version here; use the oldest release that
  # actually works so the plugin is not rejected on older EOSPRINT installations.
  set(GLADIUS_EOSPRINT_MIN_VERSION "2.24.0"
      CACHE STRING "Minimum EOSPRINT version required for this gladius build")

  # Read the plugin API version from Gladius.xml (<component … version="M.m.p">).
  # EOSPRINT accepts ApiVersion <= 1.2 (MAX_API_VERSION_MAJOR=1, MINOR=2).
  file(READ "${CMAKE_SOURCE_DIR}/src/api/Gladius.xml" _gladius_xml_content)
  string(REGEX MATCH "version=\"([0-9]+)\\.([0-9]+)\\.[0-9]+\""
      _gladius_api_match "${_gladius_xml_content}")
  set(GLADIUS_PLUGIN_API_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}")

  set(GLADIUS_VERSION
      "${CPACK_PACKAGE_VERSION_MAJOR}.${CPACK_PACKAGE_VERSION_MINOR}.${CPACK_PACKAGE_VERSION_PATCH}")

  configure_file(
      "${CMAKE_SOURCE_DIR}/cmake/wix/EosprintPlugin.wxs.in"
      "${CMAKE_BINARY_DIR}/cmake/wix/EosprintPlugin.wxs"
      @ONLY)

  configure_file(
      "${CMAKE_SOURCE_DIR}/cmake/wix/EosprintPluginPatch.xml.in"
      "${CMAKE_BINARY_DIR}/cmake/wix/EosprintPluginPatch.xml"
      @ONLY)

  list(APPEND CPACK_WIX_EXTRA_SOURCES
      "${CMAKE_BINARY_DIR}/cmake/wix/EosprintPlugin.wxs")
  list(APPEND CPACK_WIX_PATCH_FILE
      "${CMAKE_BINARY_DIR}/cmake/wix/EosprintPluginPatch.xml")
endif()

if (UNIX)
  set(CPACK_GENERATOR DEB)
  set(CPACK_DEBIAN_PACKAGE_MAINTAINER "3MF Consortium")
  set(CPACK_DEBIAN_PACKAGE_SECTION "Graphics")
  set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/3MFConsortium/gladius")
  # Let dpkg-shlibdeps compute runtime dependencies against system libs.
  # We still bundle lib3mf to avoid requiring it from apt when unavailable.
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
endif()

include(CPack)

# Convenience target to generate installer and ensure required binaries are built first
add_custom_target(Generate_Installer
  COMMAND "${CMAKE_CPACK_COMMAND}"
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  # Make sure both desktop app variants are built before packaging
  DEPENDS gladius gladiusmcp gladius_lib gladiuslib
  COMMENT "Running CPack. Please wait...")
endif()

