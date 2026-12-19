# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Writes build_version.h with the git commit this build came from, e.g.
#
#   #define BUILD_GIT_HASH "ee13252"          (or "ee13252-dirty" with
#                                               uncommitted changes)
#
# Run by CMakeLists.txt at every build. The header is only replaced when
# the text changes, so an unchanged commit recompiles nothing.
#
# Inputs: SOURCE_DIR (somewhere in the repository), OUTPUT_FILE

execute_process(
    COMMAND git describe --always --dirty --abbrev=7 --exclude=*
    WORKING_DIRECTORY ${SOURCE_DIR}
    OUTPUT_VARIABLE BUILD_GIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)

# Not a git checkout (e.g. a downloaded zip), or git not installed
if (NOT BUILD_GIT_HASH)
    set(BUILD_GIT_HASH "unknown")
endif()

file(WRITE ${OUTPUT_FILE}.new "#define BUILD_GIT_HASH \"${BUILD_GIT_HASH}\"\n")
execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OUTPUT_FILE}.new ${OUTPUT_FILE})
file(REMOVE ${OUTPUT_FILE}.new)
