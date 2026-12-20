cmake_minimum_required(VERSION 3.28)
project(transcriptdb VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)  # no C++20 modules; the scanner breaks cross builds
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
include(cmake/deps.cmake)

# Strict flags for our own code only (AGENTS.md rule 10). Third-party code builds with its own flags.
function(tdb_strict target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)
  target_compile_definitions(${target} PRIVATE TDB_VERSION="${PROJECT_VERSION}")
endfunction()

# tdb_module(<name> SOURCES <files> DEPS <targets>): one static library per module, so each builds and tests alone.
function(tdb_module name)
  cmake_parse_arguments(M "" "" "SOURCES;DEPS" ${ARGN})
  add_library(tdb_${name} STATIC ${M_SOURCES})
  target_include_directories(tdb_${name} PUBLIC ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(tdb_${name} PUBLIC ${M_DEPS})
  tdb_strict(tdb_${name})
endfunction()

tdb_module(base SOURCES src/core/text.cpp src/core/json.cpp src/core/log.cpp)
tdb_module(platform SOURCES src/core/crypto.cpp src/core/fsx.cpp src/core/proc.cpp src/core/http.cpp src/core/paths.cpp
  DEPS ${TDB_PLATFORM_LIBS})
# No fused multiply-add in fsx.cpp: Bun's mtimeMs rounds twice (see to_ms). A flag, not a pragma (AGENTS.md rule 8).
set_source_files_properties(src/core/fsx.cpp PROPERTIES COMPILE_OPTIONS -ffp-contract=off)
tdb_module(store SOURCES src/core/db.cpp src/core/store.cpp DEPS tdb_base tdb_platform tdb_sqlite3 tdb_zstd)
tdb_module(redact SOURCES src/core/redact.cpp DEPS tdb_base tdb_platform tdb_pcre2)
tdb_module(capture SOURCES src/core/capture.cpp src/uploader.cpp DEPS tdb_store tdb_redact)
tdb_module(adapters SOURCES src/core/normalize.cpp src/adapters/adapters.cpp src/adapters/claude.cpp src/adapters/codex.cpp
  src/adapters/cursor.cpp src/adapters/gemini.cpp src/adapters/opencode.cpp DEPS tdb_store)
tdb_module(ops SOURCES src/core/config.cpp src/core/sentry.cpp src/service.cpp DEPS tdb_redact)
tdb_module(ingest SOURCES src/ingest.cpp src/collect.cpp DEPS tdb_capture tdb_adapters tdb_ops)

# The flow view page is compiled into the binary (src/ui/flow.html -> tdb::kFlowHtml).
tdb_embed(${PROJECT_SOURCE_DIR}/src/ui/flow.html kFlowHtml ${CMAKE_BINARY_DIR}/gen/flow_html.cpp)
tdb_module(server SOURCES src/server.cpp src/flow.cpp ${CMAKE_BINARY_DIR}/gen/flow_html.cpp DEPS tdb_ingest tdb_httplib)
set_source_files_properties(${CMAKE_BINARY_DIR}/gen/flow_html.cpp PROPERTIES COMPILE_OPTIONS "-Wno-error")

add_executable(transcriptdb src/main.cpp)
target_link_libraries(transcriptdb PRIVATE tdb_server)
tdb_strict(transcriptdb)

option(TDB_TESTS "Build the unit tests" ON)
if(TDB_TESTS)
  enable_testing()
  add_library(tdb_testmain STATIC tests/main.cpp)
  target_link_libraries(tdb_testmain PUBLIC tdb_doctest)
  # tdb_test(<name> <libs>): tests/<name>_test.cpp -> test_<name>, registered with ctest.
  function(tdb_test name)
    add_executable(test_${name} tests/${name}_test.cpp)
    target_link_libraries(test_${name} PRIVATE tdb_testmain ${ARGN})
    tdb_strict(test_${name})
    add_test(NAME ${name} COMMAND test_${name})
  endfunction()
  tdb_test(text tdb_base)
  tdb_test(json tdb_base)
  tdb_test(platform tdb_platform tdb_httplib)
  tdb_test(store tdb_store)
  tdb_test(redact tdb_redact)
  tdb_test(capture tdb_capture tdb_httplib)
  tdb_test(adapters tdb_adapters)
  tdb_test(ops tdb_ops tdb_httplib)
  tdb_test(ingest tdb_ingest tdb_httplib)
  tdb_test(server tdb_server)
endif()
