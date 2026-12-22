cmake_minimum_required(VERSION 3.20)
project(cutefish-browser VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)            # designated initializers in layout hints
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

if (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Cutefish Browser is Linux-only (bubblewrap sandbox, /proc, prctl).")
endif ()

# --- engine: cutefish-webkit (pkg-config: cutefish-webkit) -------------------
pkg_check_modules(CUTEFISH_WEBKIT REQUIRED IMPORTED_TARGET cutefish-webkit)

# --- libcurl (ad-block list updates) -----------------------------------------
pkg_check_modules(LIBCURL REQUIRED IMPORTED_TARGET libcurl)

# --- UI: cutefish-toolkit ----------------------------------------------------
# The toolkit installs a CMake package "CutefishToolkit" exporting the imported
# target Cutefish::Toolkit (it carries the include dirs for <ui/...> and
# <base/...> and links the base library).
find_package(CutefishToolkit 1.0 CONFIG REQUIRED)
set(_toolkit_link Cutefish::Toolkit)
set(_toolkit_inc "")

# --- mandatory bubblewrap sandbox: paths baked into the binary ---------------
include(packaging/CutefishSandbox.cmake)

add_executable(cutefish-browser
    main.cpp
    browser_window.cpp
    web_view.cpp
    adblock.cpp)
target_include_directories(cutefish-browser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${_toolkit_inc})
target_link_libraries(cutefish-browser PRIVATE
    ${_toolkit_link} PkgConfig::CUTEFISH_WEBKIT PkgConfig::LIBCURL Threads::Threads)
target_compile_options(cutefish-browser PRIVATE -Wall -Wextra -Wno-unused-parameter)
cutefish_browser_require_sandbox(cutefish-browser)

# Kernel comm of the web process (first 15 chars of its executable name); the
# run-time sandbox check looks for it. Change only if the engine is renamed.
set(CUTEFISH_WEBPROCESS_COMM "CutefishWebProc" CACHE STRING "comm of the web process")
target_compile_definitions(cutefish-browser PRIVATE CUTEFISH_WEBPROCESS_COMM="${CUTEFISH_WEBPROCESS_COMM}")

# Optional: name a VA-API driver at build time (otherwise auto-detected at run
# time: asahi, then v4l2_request). e.g. -DCUTEFISH_VAAPI_DRIVER_NAME=asahi
set(CUTEFISH_VAAPI_DRIVER_NAME "" CACHE STRING "Default LIBVA_DRIVER_NAME (empty = auto-detect)")
if (CUTEFISH_VAAPI_DRIVER_NAME)
    target_compile_definitions(cutefish-browser PRIVATE CUTEFISH_VAAPI_DRIVER_NAME="${CUTEFISH_VAAPI_DRIVER_NAME}")
endif ()

# The engine only exposes the WebGL preference setter in builds with patch 0003.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_LIBRARIES PkgConfig::CUTEFISH_WEBKIT)
set(CMAKE_REQUIRED_INCLUDES ${CUTEFISH_WEBKIT_INCLUDE_DIRS})
check_cxx_source_compiles("
    #include <WebKit/WKPreferencesRef.h>
    int main() { WKPreferencesRef p = nullptr; WKPreferencesSetWebGLEnabled(p, false); return 0; }"
    CUTEFISH_HAVE_WK_WEBGL_PREF)
unset(CMAKE_REQUIRED_LIBRARIES)
unset(CMAKE_REQUIRED_INCLUDES)
if (CUTEFISH_HAVE_WK_WEBGL_PREF)
    target_compile_definitions(cutefish-browser PRIVATE CUTEFISH_WEBKIT_HAS_WEBGL_PREF=1)
endif ()

install(TARGETS cutefish-browser RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES cutefish-browser.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES cutefish-browser.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES media-test.html DESTINATION ${CMAKE_INSTALL_DATADIR}/cutefish-browser)
