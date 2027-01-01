cmake_minimum_required(VERSION 3.24)

project(harfbuzz CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Apply the compatibility fix to a build-tree copy, not to the pinned checkout.
find_package(Git REQUIRED)
set(hb_source "${CMAKE_CURRENT_BINARY_DIR}/patched")
set(hb_patch "${CMAKE_CURRENT_SOURCE_DIR}/runtime-compat.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hb_patch}")
file(COPY harfbuzz/src DESTINATION "${hb_source}")
foreach(path IN ITEMS
    OT/Layout/GSUB/SingleSubstFormat11.hh
    OT/Layout/GSUB/AlternateSetWithParameters.hh
    OT/Layout/GPOS/Common.hh
    OT/Layout/GPOS/GPOS.hh
    OT/Layout/GPOS/MarkArray.hh
    hb-font.cc)
  configure_file("harfbuzz/src/${path}" "${hb_source}/src/${path}" COPYONLY)
endforeach()
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
    "${GIT_EXECUTABLE}" apply --no-index --whitespace=nowarn "${hb_patch}"
  WORKING_DIRECTORY "${hb_source}"
  COMMAND_ERROR_IS_FATAL ANY)

# Keep the individually compiled sources in sync with the upstream amalgamation.
set(hb_source_dir "${hb_source}/src")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/harfbuzz/src/harfbuzz.cc")
file(STRINGS "${hb_source_dir}/harfbuzz.cc" hb_includes REGEX "^#include")
add_library(${PROJECT_NAME} STATIC)
foreach(include_line IN LISTS hb_includes)
  string(REGEX REPLACE "^#include \"([^\"]+)\"" "\\1" source "${include_line}")
  target_sources(${PROJECT_NAME} PRIVATE "${hb_source_dir}/${source}")
endforeach()

if (UNIX)
    target_compile_options(${PROJECT_NAME} PUBLIC -fPIC)
    #target_link_libraries(${PROJECT_NAME} -static-libgcc -static-libstdc++)
endif (UNIX)

include(GNUInstallDirs)
target_include_directories(${PROJECT_NAME} PUBLIC
  "$<BUILD_INTERFACE:${hb_source}/src>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/digitalkhatt/harfbuzz>")

if(BUILD_TESTING AND NOT EMSCRIPTEN)
  add_executable(harfbuzz_test_post_gsub tests/PostGsubCallbackTest.cpp)
  target_link_libraries(harfbuzz_test_post_gsub PRIVATE harfbuzz)
  add_test(NAME harfbuzz.post_gsub COMMAND harfbuzz_test_post_gsub)
endif()

if (NOT EMSCRIPTEN)
  target_compile_definitions(${PROJECT_NAME} PUBLIC HB_MINI)
  #target_compile_definitions(${PROJECT_NAME} PRIVATE HB_NO_JUSTIFICATION)
  if (UNIX)
      target_compile_definitions(${PROJECT_NAME} PUBLIC HAVE_PTHREAD)
  endif (UNIX)
else()
  target_compile_options(${PROJECT_NAME} PUBLIC -w)
  # Legacy DigitalKhatt color records use SinglePos format 3.
  target_compile_definitions(${PROJECT_NAME} PUBLIC HB_NO_MT HB_NO_BEYOND_64K)
endif()
