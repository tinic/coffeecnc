# The coffeecnc executable: the application's wiring of runtime, LinuxCNC adapter and window.
# Built where both the adapter and the shell are.

if(NOT TARGET coffeecnc_shell OR NOT TARGET coffeecnc_linuxcnc)
  return()
endif()
if(NOT TARGET coffeecnc_backup)
  message(FATAL_ERROR "The coffeecnc executable needs libarchive (Debian: libarchive-dev) for backup and restore.")
endif()

# GCC warns under ThreadSanitizer (-Wtsan, an error with -Werror) that it does not model
# std::atomic_thread_fence, which Boost.Asio calls in detail/std_fenced_block.hpp and
# detail/atomic_count.hpp. Each io_context here runs on one thread only (the server's has
# concurrency hint 1, the test client's is the test's own): those fences order nothing between
# threads of this program. Only that warning is off, only for the sources that include Asio.
set(COFFEECNC_ASIO_OPTIONS "")
if("thread" IN_LIST COFFEECNC_SANITIZERS AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(COFFEECNC_ASIO_OPTIONS -Wno-tsan)
endif()
set(COFFEECNC_ASIO_OPTIONS "${COFFEECNC_ASIO_OPTIONS}" CACHE INTERNAL
  "Compile options of sources that include Boost.Asio")

# The MCP server's protocol_reference tool: the panel command examples, embedded.
set(COFFEECNC_COMMAND_EXAMPLES_FILE ${PROJECT_SOURCE_DIR}/../protocol/fixtures/commands.json)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${COFFEECNC_COMMAND_EXAMPLES_FILE})
file(READ ${COFFEECNC_COMMAND_EXAMPLES_FILE} COFFEECNC_COMMAND_EXAMPLES)
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/mcp_command_examples.inc
  CONTENT "R\"cmdexamples(${COFFEECNC_COMMAND_EXAMPLES})cmdexamples\""
  @ONLY)

add_library(coffeecnc_application application.cpp config_check.cpp mcp_server.cpp remote_server.cpp)
# GCC 14 diagnoses inlined Boost.Asio executor/reactor code at -O3, even in SYSTEM headers.
# Boost's exception locations also retain __FILE__. Keep those independent of the host path.
set_property(SOURCE mcp_server.cpp remote_server.cpp APPEND PROPERTY COMPILE_OPTIONS
  "$<$<CXX_COMPILER_ID:GNU>:-Wno-null-dereference>"
  "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-fmacro-prefix-map=${COFFEECNC_BOOST_INCLUDE_DIR}/boost=boost>"
  ${COFFEECNC_ASIO_OPTIONS})
target_include_directories(coffeecnc_application SYSTEM PRIVATE ${COFFEECNC_BOOST_INCLUDE_DIR})
target_include_directories(coffeecnc_application PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(coffeecnc_application PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_features(coffeecnc_application PUBLIC cxx_std_23)
# Where a development build finds the panel when none is installed beside it.
if(COFFEECNC_DEVELOPMENT_PATHS)
  target_compile_definitions(coffeecnc_application PRIVATE
    COFFEECNC_SOURCE_UI_DIRECTORY="${PROJECT_SOURCE_DIR}/../ui/dist")
endif()
if(TARGET coffeecnc_preview AND COFFEECNC_DEVELOPMENT_PATHS)
  # Where a development build finds the preview helper when none is installed beside it.
  target_compile_definitions(coffeecnc_application PRIVATE
    COFFEECNC_PREVIEW_HELPER_BUILT="$<TARGET_FILE:coffeecnc_preview>")
endif()
if(TARGET coffeecnc_preview)
  add_dependencies(coffeecnc_application coffeecnc_preview)
endif()
target_link_libraries(coffeecnc_application PUBLIC coffeecnc_app coffeecnc_backup coffeecnc_linuxcnc
  coffeecnc_shell PRIVATE coffeecnc_project_options resolv)
coffeecnc_enable_analyzers(coffeecnc_application)

# COFFEECNC_SANITIZER_SUPPRESSIONS: set in src/shell, a source of every program that opens the window.
add_executable(coffeecnc main.cpp ${COFFEECNC_SANITIZER_SUPPRESSIONS})
target_link_libraries(coffeecnc PRIVATE coffeecnc_application coffeecnc_project_options)
coffeecnc_enable_analyzers(coffeecnc)

include(GNUInstallDirs)
install(TARGETS coffeecnc RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# The built panel. Not optional: an installation without it does not start.
install(DIRECTORY ${PROJECT_SOURCE_DIR}/../ui/dist/ DESTINATION ${CMAKE_INSTALL_DATADIR}/coffeecnc/ui)
