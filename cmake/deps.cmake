# Third-party code, pinned by version and SHA-256. Everything links statically, so one binary runs on each target.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# SQLite 3.54.1 amalgamation with FTS5 (the archive's search index needs it).
FetchContent_Declare(sqlite
  URL https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip
  URL_HASH SHA256=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
  SOURCE_SUBDIR none)
# zstd 1.5.7: archive chunks and collector uploads.
FetchContent_Declare(zstd
  URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
  URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
  SOURCE_SUBDIR build/cmake)
# PCRE2 10.49, 16-bit only: redaction rules run on UTF-16 code units, as JavaScript regexes do.
FetchContent_Declare(pcre2
  URL https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.49/pcre2-10.49.tar.gz
  URL_HASH SHA256=929f0b20e62879252a15886b06c89f1edef61a363cbd5826fb041080a5e557ae)
# cpp-httplib 0.69.0 (header only): the server's HTTP listener.
FetchContent_Declare(httplib
  URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.69.0.tar.gz
  URL_HASH SHA256=b3c60c5bc4c86dfa5b84281229d31c5ac975bc1b99707104fa912f9982e342f1
  SOURCE_SUBDIR none)
# doctest 2.5.3 (header only): unit tests.
FetchContent_Declare(doctest
  URL https://github.com/doctest/doctest/archive/refs/tags/v2.5.3.tar.gz
  URL_HASH SHA256=174ebc4e769928959614789c5b4e9c3d0a0f81a62bb608756b127bfebfb21331
  SOURCE_SUBDIR none)

set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2_8 OFF CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2_16 ON CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2GREP OFF CACHE BOOL "" FORCE)
set(PCRE2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PCRE2_SUPPORT_JIT ON CACHE BOOL "" FORCE)
set(PCRE2_STATIC_PIC OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(sqlite zstd pcre2 httplib doctest)

add_library(tdb_sqlite3 STATIC ${sqlite_SOURCE_DIR}/sqlite3.c)
target_include_directories(tdb_sqlite3 SYSTEM PUBLIC ${sqlite_SOURCE_DIR})
target_compile_definitions(tdb_sqlite3 PUBLIC SQLITE_ENABLE_FTS5 SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(tdb_sqlite3 PUBLIC Threads::Threads m)
endif()

add_library(tdb_zstd INTERFACE)
target_link_libraries(tdb_zstd INTERFACE libzstd_static)
target_include_directories(tdb_zstd SYSTEM INTERFACE ${zstd_SOURCE_DIR}/lib)

add_library(tdb_pcre2 INTERFACE)
target_link_libraries(tdb_pcre2 INTERFACE pcre2-16-static)
target_compile_definitions(tdb_pcre2 INTERFACE PCRE2_CODE_UNIT_WIDTH=16 PCRE2_STATIC)

add_library(tdb_httplib INTERFACE)
target_include_directories(tdb_httplib SYSTEM INTERFACE ${httplib_SOURCE_DIR})
if(WIN32)
  target_link_libraries(tdb_httplib INTERFACE ws2_32)
else()
  target_link_libraries(tdb_httplib INTERFACE Threads::Threads)
endif()

add_library(tdb_doctest INTERFACE)
target_include_directories(tdb_doctest SYSTEM INTERFACE ${doctest_SOURCE_DIR})

# OS libraries the platform layer needs (random bytes, process and file APIs).
if(WIN32)
  set(TDB_PLATFORM_LIBS bcrypt ws2_32 CACHE INTERNAL "")
else()
  set(TDB_PLATFORM_LIBS "" CACHE INTERNAL "")
endif()

# tdb_embed(<file> <symbol> <out.cpp>): compiles a file's bytes into `extern const std::string_view tdb::<symbol>`.
function(tdb_embed file symbol out)
  file(READ ${file} hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "'\\\\x\\1'," bytes "${hex}")
  file(WRITE ${out}.tmp "// Generated from ${file}. Do not edit.\n#include <string_view>\nnamespace tdb {\n"
    "namespace {\nconstexpr char kData[] = {${bytes}};\n}  // namespace\n"
    "extern const std::string_view ${symbol}{kData, sizeof(kData)};\n}  // namespace tdb\n")
  configure_file(${out}.tmp ${out} COPYONLY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${file})
endfunction()
