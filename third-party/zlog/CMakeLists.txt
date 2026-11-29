# zlog logging library, statically linked into pfsdaemon.
#
# src/, LICENSE and README.md are an unmodified copy of upstream
# https://github.com/HardySimpson/zlog at commit
# 3715879775f725260aeda14f94887bbc7a007e29 (1.2.18-12-g3715879). Upstream's
# build system, tests, docs and packaging are left out; this file replaces
# its CMakeLists.txt and src/CMakeLists.txt, which are not used. To update,
# replace src/, LICENSE and README.md from the new upstream commit and update
# the commit above.
#
# The compiler flags are upstream's, set for this directory only, so that the
# PolarFS flags (-Werror, sanitizers, LTO) do not apply to zlog.

set(CMAKE_C_FLAGS "-std=c99 -pedantic -D_DEFAULT_SOURCE -g -Wall -Wstrict-prototypes")
set(CMAKE_C_FLAGS_DEBUG "-ggdb3 -DDEBUG")
set(CMAKE_C_FLAGS_RELEASE "-O2")

find_package(Threads REQUIRED)

file(GLOB _zlog_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
list(REMOVE_ITEM _zlog_sources
  "${CMAKE_CURRENT_SOURCE_DIR}/src/zlog_win.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/zlog-chk-conf.c")

add_library(zlog STATIC ${_zlog_sources})

target_link_libraries(zlog PUBLIC Threads::Threads)
