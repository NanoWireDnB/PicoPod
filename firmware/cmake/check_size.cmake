# Fails the build if the flash image would overlap the persistent log region.
file(SIZE "${BIN}" size)
if(size GREATER MAX)
    message(FATAL_ERROR "Firmware image ${size} bytes exceeds ${MAX} bytes (log region would be overwritten)")
endif()
math(EXPR pct "${size} * 100 / ${MAX}")
message(STATUS "Firmware image ${size} bytes (${pct}% of ${MAX})")
