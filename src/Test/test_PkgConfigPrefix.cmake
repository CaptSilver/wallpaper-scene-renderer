# Run with: cmake -DREPO_ROOT=<superproject> -DWORK_DIR=<scratch> -P test_PkgConfigPrefix.cmake
#
# libmpv and liblz4 may live outside the compiler's default search path
# (linuxbrew, /opt, a self-built mpv) and be found only through
# PKG_CONFIG_PATH. Linking the bare ${MPV_LIBRARIES}/${LZ4_LIBRARIES} names
# drops the prefix's include and library dirs, so those builds fail. Two checks:
#   1. the real CMake files probe with IMPORTED_TARGET and link PkgConfig::*;
#   2. a fixture project configured against a fake prefix compiles with that
#      form, and fails to compile with the bare form.

foreach(var REPO_ROOT WORK_DIR)
    if(NOT ${var})
        message(FATAL_ERROR "${var} is required")
    endif()
endforeach()

# ── 1. the real files ─────────────────────────────────────────────────────────
set(_files
    src/backend_scene/src/CMakeLists.txt
    src/backend_scene/src/Test/CMakeLists.txt
    src/backend_mpv/CMakeLists.txt
    tests/CMakeLists.txt)
set(_failures "")
foreach(f IN LISTS _files)
    file(STRINGS "${REPO_ROOT}/${f}" _lines)
    set(_code "")
    foreach(l IN LISTS _lines)
        if(NOT l MATCHES "^[ \t]*#")
            string(APPEND _code "${l}\n")
        endif()
    endforeach()
    string(REGEX MATCHALL "pkg_check_modules\\([^)]*\\)" _probes "${_code}")
    foreach(p IN LISTS _probes)
        if(p MATCHES "(mpv|liblz4)[ \t]*\\)" AND NOT p MATCHES "IMPORTED_TARGET")
            string(APPEND _failures "${f}: ${p} lacks IMPORTED_TARGET\n")
        endif()
    endforeach()
    string(REGEX MATCHALL "\\$\\{(FH)?(MPV|LZ4)_(LIBRARIES|INCLUDE_DIRS|CFLAGS_OTHER)\\}"
        _bare "${_code}")
    foreach(b IN LISTS _bare)
        string(APPEND _failures "${f}: uses ${b} instead of the imported target\n")
    endforeach()
endforeach()
if(_failures)
    message(FATAL_ERROR "pkg-config probes drop the prefix's include/lib dirs:\n${_failures}")
endif()

# ── 2. fixture against a prefix outside the default search path ──────────────
find_program(_pkgconf NAMES pkg-config pkgconf REQUIRED)
set(_prefix "${WORK_DIR}/prefix")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${_prefix}/lib/pkgconfig" "${_prefix}/include/mpv")
file(WRITE "${_prefix}/include/mpv/client.h" [[
#pragma once
#define FAKE_PREFIX_MPV 1
static inline unsigned long mpv_client_api_version(void) { return 2; }
]])
file(WRITE "${_prefix}/include/lz4.h" [[
#pragma once
#define FAKE_PREFIX_LZ4 1
static inline int LZ4_versionNumber(void) { return 1; }
]])
foreach(mod mpv liblz4)
    file(WRITE "${_prefix}/lib/pkgconfig/${mod}.pc"
        "prefix=${_prefix}\nincludedir=\${prefix}/include\nlibdir=\${prefix}/lib\n\n"
        "Name: ${mod}\nDescription: fake ${mod}\nVersion: 1.0\n"
        "Cflags: -I\${includedir}\nLibs: -L\${libdir}\n")
endforeach()

set(_fixture "${REPO_ROOT}/tests/cmake_fixtures/prefix_probe")
foreach(mode OFF ON)
    set(_bld "${WORK_DIR}/build-bare-${mode}")
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env "PKG_CONFIG_PATH=${_prefix}/lib/pkgconfig"
            "PKG_CONFIG_LIBDIR=${_prefix}/lib/pkgconfig"
            ${CMAKE_COMMAND} -S "${_fixture}" -B "${_bld}" -DPROBE_BARE=${mode}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "fixture configure (PROBE_BARE=${mode}) failed:\n${_out}")
    endif()
    execute_process(
        COMMAND ${CMAKE_COMMAND} --build "${_bld}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(mode AND _rc EQUAL 0)
        message(FATAL_ERROR "bare-library form picked up the fake prefix's headers, "
            "so the check proves nothing")
    elseif(NOT mode AND NOT _rc EQUAL 0)
        message(FATAL_ERROR "IMPORTED_TARGET form failed to compile:\n${_out}")
    endif()
endforeach()
message(STATUS "pkg-config prefix probes OK")
