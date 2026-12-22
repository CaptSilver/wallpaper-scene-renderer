# Run as: cmake -DTARGET_NAME=<name> -DOPTS=<comma-joined COMPILE_OPTIONS>
#               [-DWERROR=ON] -P check_test_target_warnings.cmake
#
# Fails when a test executable is built without the first-party warning set.
# Those targets sit inside the whole-tree -Werror gate, and a target with no
# warning flags passes that gate without being checked at all.
string(REPLACE "," ";" _opts "${OPTS}")
foreach(_flag -Wall -Wextra)
    if(NOT _flag IN_LIST _opts)
        message(FATAL_ERROR "${TARGET_NAME}: ${_flag} missing from COMPILE_OPTIONS (${OPTS})")
    endif()
endforeach()
if(WERROR AND NOT "-Werror" IN_LIST _opts)
    message(FATAL_ERROR "${TARGET_NAME}: -Werror missing under WEK_WERROR (${OPTS})")
endif()
