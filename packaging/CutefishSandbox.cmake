# Bubblewrap is a HARD requirement of Cutefish Browser: web content may only
# run inside the bubblewrap sandbox of cutefish-webkit (see sandbox_guard.h).
#
# Usage, in the browser's CMakeLists.txt:
#     include(packaging/CutefishSandbox.cmake)
#     cutefish_browser_require_sandbox(cutefish-browser)
#
# The two paths are baked into the binary so that the run-time check tests the
# same executables cutefish-webkit launches (its own BWRAP_EXECUTABLE and
# DBUS_PROXY_EXECUTABLE come from find_program at ITS configure time, so build
# both in the same buildroot, or pass the same -D values to both).
#
# Override for unusual layouts / cross builds:
#     -DCUTEFISH_BWRAP_EXECUTABLE=/usr/bin/bwrap
#     -DCUTEFISH_DBUS_PROXY_EXECUTABLE=/usr/bin/xdg-dbus-proxy

if (NOT CUTEFISH_BWRAP_EXECUTABLE)
    find_program(CUTEFISH_BWRAP_EXECUTABLE bwrap)
endif ()
if (NOT CUTEFISH_DBUS_PROXY_EXECUTABLE)
    find_program(CUTEFISH_DBUS_PROXY_EXECUTABLE xdg-dbus-proxy)
endif ()

if (NOT CUTEFISH_BWRAP_EXECUTABLE)
    message(FATAL_ERROR "bubblewrap (bwrap) is required: Cutefish Browser refuses to load web content "
                        "without its sandbox. Install it (Fedora: bubblewrap) or set CUTEFISH_BWRAP_EXECUTABLE.")
endif ()
if (NOT CUTEFISH_DBUS_PROXY_EXECUTABLE)
    message(FATAL_ERROR "xdg-dbus-proxy is required by the sandbox. Install it (Fedora: xdg-dbus-proxy) "
                        "or set CUTEFISH_DBUS_PROXY_EXECUTABLE.")
endif ()
if (NOT IS_ABSOLUTE "${CUTEFISH_BWRAP_EXECUTABLE}" OR NOT IS_ABSOLUTE "${CUTEFISH_DBUS_PROXY_EXECUTABLE}")
    message(FATAL_ERROR "CUTEFISH_BWRAP_EXECUTABLE and CUTEFISH_DBUS_PROXY_EXECUTABLE must be absolute paths.")
endif ()
message(STATUS "Sandbox: bwrap=${CUTEFISH_BWRAP_EXECUTABLE} xdg-dbus-proxy=${CUTEFISH_DBUS_PROXY_EXECUTABLE}")

function(cutefish_browser_require_sandbox target)
    target_compile_definitions(${target} PRIVATE
        CUTEFISH_BWRAP_PATH="${CUTEFISH_BWRAP_EXECUTABLE}"
        CUTEFISH_DBUS_PROXY_PATH="${CUTEFISH_DBUS_PROXY_EXECUTABLE}")
endfunction()
