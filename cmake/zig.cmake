# Cross-compiles with zig: pass -DZIG_TARGET=<triple> (see CMakePresets.json). Run scripts/zig.sh first.
set(ZIG_TARGET "" CACHE STRING "zig target, e.g. x86_64-windows-gnu")
# Nested try_compile projects (e.g. PCRE2's checks) do not see cache variables, so the target also goes via env.
if(ZIG_TARGET)
  set(ENV{TDB_ZIG_TARGET} "${ZIG_TARGET}")
else()
  set(ZIG_TARGET "$ENV{TDB_ZIG_TARGET}")
endif()
if(NOT ZIG_TARGET)
  message(FATAL_ERROR "set ZIG_TARGET, e.g. -DZIG_TARGET=aarch64-macos")
endif()

if(ZIG_TARGET MATCHES "windows")
  set(CMAKE_SYSTEM_NAME Windows)
elseif(ZIG_TARGET MATCHES "macos")
  # The presets pin the minimum macOS in the target (aarch64-macos.13.0, like the Bun binaries): a bare macos target
  # takes zig's default (15.0 in zig 0.17.1), which can move with any zig upgrade.
  set(CMAKE_SYSTEM_NAME Darwin)
  set(CMAKE_OSX_SYSROOT "" CACHE PATH "" FORCE)
else()
  set(CMAKE_SYSTEM_NAME Linux)
  # zig keeps DWARF in Linux executables (55 MB); strip release builds like the other targets.
  set(CMAKE_EXE_LINKER_FLAGS_RELEASE_INIT "-s")
endif()
string(REGEX MATCH "^[a-z0-9_]+" CMAKE_SYSTEM_PROCESSOR "${ZIG_TARGET}")

# CMake wants one executable per tool, so each zig subcommand gets a small wrapper script per target.
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(wrappers "${root}/.toolchain/wrappers/${ZIG_TARGET}")
foreach(tool cc c++ ar ranlib)
  set(args "")
  if(tool STREQUAL "cc" OR tool STREQUAL "c++")
    set(args "-target ${ZIG_TARGET}")
  endif()
  file(WRITE "${wrappers}/${tool}" "#!/bin/sh\nexec \"${root}/.toolchain/zig/zig\" ${tool} ${args} \"$@\"\n")
  file(CHMOD "${wrappers}/${tool}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
endforeach()
set(CMAKE_C_COMPILER "${wrappers}/cc")
set(CMAKE_CXX_COMPILER "${wrappers}/c++")
set(CMAKE_AR "${wrappers}/ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${wrappers}/ranlib" CACHE FILEPATH "" FORCE)
