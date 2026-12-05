# Writes fw_version.h with `git describe` at build time (rewritten only when it changes).
execute_process(COMMAND git describe --always --dirty --tags
    WORKING_DIRECTORY ${SRC_DIR} OUTPUT_VARIABLE v OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT v)
    set(v "unknown")
endif()
set(content "#pragma once\n#define FW_VERSION \"${v}\"\n")
if(EXISTS ${OUT})
    file(READ ${OUT} old)
endif()
if(NOT "${old}" STREQUAL "${content}")
    file(WRITE ${OUT} "${content}")
endif()
