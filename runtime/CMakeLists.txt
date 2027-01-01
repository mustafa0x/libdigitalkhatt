cmake_minimum_required(VERSION 3.20)
project(digitalkhatt_engine VERSION 0.2.0 LANGUAGES C CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(DIGITALKHATT_ENGINE_BUILD_TESTS
       "Build the native DigitalKhatt runtime conformance tests"
       ${BUILD_TESTING})

add_library(digitalkhatt_engine src/engine.cpp)
add_library(digitalkhatt::engine ALIAS digitalkhatt_engine)
target_compile_features(digitalkhatt_engine PRIVATE cxx_std_20)
target_compile_definitions(digitalkhatt_engine PRIVATE DIGITALKHATT_ENGINE_BUILDING)
target_include_directories(digitalkhatt_engine
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(digitalkhatt_engine
  PRIVATE harfbuzz digitalkhatt_justify
)
set_target_properties(digitalkhatt_engine PROPERTIES
  CXX_EXTENSIONS OFF
  CXX_VISIBILITY_PRESET hidden
  EXPORT_NAME engine
  POSITION_INDEPENDENT_CODE ON
  SOVERSION 0
  VERSION ${PROJECT_VERSION}
  VISIBILITY_INLINES_HIDDEN ON
)
if(BUILD_SHARED_LIBS)
  target_compile_definitions(digitalkhatt_engine
    PUBLIC DIGITALKHATT_ENGINE_SHARED
  )
  if(APPLE)
    target_link_options(digitalkhatt_engine PRIVATE
      "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/exports.apple"
    )
    set_property(TARGET digitalkhatt_engine APPEND PROPERTY
      LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exports.apple"
    )
  elseif(UNIX)
    target_link_options(digitalkhatt_engine PRIVATE
      "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map"
    )
    set_property(TARGET digitalkhatt_engine APPEND PROPERTY
      LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exports.map"
    )
  endif()
endif()

install(TARGETS digitalkhatt_engine
  EXPORT DigitalKhattEngineTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES include/digitalkhatt/engine.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/digitalkhatt
)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/digitalkhatt-engine
)
if(BUILD_SHARED_LIBS)
  set(DIGITALKHATT_ENGINE_CMAKE_DIR
      ${CMAKE_INSTALL_LIBDIR}/cmake/DigitalKhattEngine)
  configure_package_config_file(
    cmake/DigitalKhattEngineConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/DigitalKhattEngineConfig.cmake
    INSTALL_DESTINATION ${DIGITALKHATT_ENGINE_CMAKE_DIR}
  )
  write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/DigitalKhattEngineConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
  )
  install(EXPORT DigitalKhattEngineTargets
    FILE DigitalKhattEngineTargets.cmake
    NAMESPACE digitalkhatt::
    DESTINATION ${DIGITALKHATT_ENGINE_CMAKE_DIR}
  )
  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/DigitalKhattEngineConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/DigitalKhattEngineConfigVersion.cmake
    DESTINATION ${DIGITALKHATT_ENGINE_CMAKE_DIR}
  )
endif()

if(DIGITALKHATT_ENGINE_BUILD_TESTS)
  enable_testing()
  set(DIGITALKHATT_ENGINE_TEST_FONT
      ""
      CACHE FILEPATH "DigitalKhatt font used by the runtime conformance test")
  set(DIGITALKHATT_ENGINE_PAGE_PARITY_FONT "" CACHE FILEPATH
      "Corrected runtime font used by the strict page-43 parity test")
  if(NOT EXISTS "${DIGITALKHATT_ENGINE_TEST_FONT}")
    message(FATAL_ERROR
      "DIGITALKHATT_ENGINE_TEST_FONT does not exist: "
      "${DIGITALKHATT_ENGINE_TEST_FONT}")
  endif()

  add_executable(digitalkhatt_c_abi_compile tests/c_abi_compile.c)
  target_compile_features(digitalkhatt_c_abi_compile PRIVATE c_std_17)
  set_target_properties(digitalkhatt_c_abi_compile PROPERTIES LINKER_LANGUAGE CXX)
  target_link_libraries(digitalkhatt_c_abi_compile PRIVATE digitalkhatt::engine)
  add_test(NAME digitalkhatt_c_abi_compile COMMAND digitalkhatt_c_abi_compile)

  find_package(Threads REQUIRED)
  add_executable(digitalkhatt_native_conformance tests/native_conformance.cpp)
  target_compile_features(digitalkhatt_native_conformance PRIVATE cxx_std_20)
  target_link_libraries(digitalkhatt_native_conformance
    PRIVATE digitalkhatt::engine harfbuzz Threads::Threads
  )
  add_test(
    NAME digitalkhatt_native_conformance
    COMMAND digitalkhatt_native_conformance
      "${DIGITALKHATT_ENGINE_TEST_FONT}"
  )

  add_executable(digitalkhatt_page_conformance tests/page_conformance.cpp)
  target_compile_features(digitalkhatt_page_conformance PRIVATE cxx_std_20)
  target_link_libraries(digitalkhatt_page_conformance
    PRIVATE digitalkhatt::engine Threads::Threads
  )
  add_test(
    NAME digitalkhatt_page_conformance
    COMMAND digitalkhatt_page_conformance
      "${DIGITALKHATT_ENGINE_TEST_FONT}"
  )
  add_executable(digitalkhatt_new_madinah_conformance
    tests/new_madinah_conformance.cpp)
  target_compile_features(digitalkhatt_new_madinah_conformance PRIVATE cxx_std_20)
  target_link_libraries(digitalkhatt_new_madinah_conformance PRIVATE digitalkhatt::engine)

  # The release workflow uses the public upstream font, not Muhaffidh's assets.
  file(SHA256 "${DIGITALKHATT_ENGINE_TEST_FONT}" conformance_font_hash)
  if(conformance_font_hash STREQUAL "ac3708d7ef9b9cda672ec86eaa01db399e7cfd2bd85a73031a37ad69fa24b057")
    add_test(NAME digitalkhatt_1441_basmala
      COMMAND digitalkhatt_new_madinah_conformance "${DIGITALKHATT_ENGINE_TEST_FONT}")
  endif()

  set(DIGITALKHATT_ENGINE_1441_TEST_FONT "" CACHE FILEPATH
      "Muhaffidh's pinned digitalkhatt-runtime.otf")
  set(DIGITALKHATT_ENGINE_1441_TEST_CORPUS "" CACHE FILEPATH
      "Muhaffidh's pinned new-madinah-v1.dkc")
  if(DIGITALKHATT_ENGINE_1441_TEST_FONT OR DIGITALKHATT_ENGINE_1441_TEST_CORPUS)
    if(NOT EXISTS "${DIGITALKHATT_ENGINE_1441_TEST_FONT}" OR
       NOT EXISTS "${DIGITALKHATT_ENGINE_1441_TEST_CORPUS}")
      message(FATAL_ERROR "1441 conformance requires both the pinned font and corpus")
    endif()
    file(SHA256 "${DIGITALKHATT_ENGINE_1441_TEST_FONT}" font_hash)
    file(SHA256 "${DIGITALKHATT_ENGINE_1441_TEST_CORPUS}" corpus_hash)
    if(NOT font_hash STREQUAL "2d05d40f2c23057e148c42efe8cb21e1f92c22d29cc8476f7857dbfc5273c082"
       OR NOT corpus_hash STREQUAL "f37645a21cb9475515c71f7b756de76409e89bbc7f93c30670bf727b18a00fc3")
      message(FATAL_ERROR "1441 conformance inputs do not match the rc.3 reference")
    endif()
    add_test(NAME digitalkhatt_1441_page_parity
      COMMAND digitalkhatt_new_madinah_conformance
        "${DIGITALKHATT_ENGINE_1441_TEST_FONT}" "${DIGITALKHATT_ENGINE_1441_TEST_CORPUS}")
  endif()

  add_executable(digitalkhatt_old_madinah_probe tests/old_madinah_probe.cpp)
  target_compile_features(digitalkhatt_old_madinah_probe PRIVATE cxx_std_20)
  target_link_libraries(digitalkhatt_old_madinah_probe PRIVATE digitalkhatt::engine)

  add_executable(digitalkhatt_old_madinah_conformance
    tests/old_madinah_conformance.cpp)
  target_compile_features(digitalkhatt_old_madinah_conformance PRIVATE cxx_std_20)
  target_link_libraries(digitalkhatt_old_madinah_conformance
    PRIVATE digitalkhatt::engine Threads::Threads)
  set(DIGITALKHATT_ENGINE_OLD_MADINAH_TEST_FONT "" CACHE FILEPATH
      "External static Old Madinah font for the explicit-profile pilot")
  if(DIGITALKHATT_ENGINE_OLD_MADINAH_TEST_FONT)
    if(NOT EXISTS "${DIGITALKHATT_ENGINE_OLD_MADINAH_TEST_FONT}")
      message(FATAL_ERROR "Old Madinah test font does not exist")
    endif()
    add_test(NAME digitalkhatt_old_madinah_conformance
      COMMAND digitalkhatt_old_madinah_conformance
        "${DIGITALKHATT_ENGINE_OLD_MADINAH_TEST_FONT}"
        "${DIGITALKHATT_ENGINE_TEST_FONT}")
  endif()
  if(DIGITALKHATT_ENGINE_PAGE_PARITY_FONT)
    if(NOT EXISTS "${DIGITALKHATT_ENGINE_PAGE_PARITY_FONT}")
      message(FATAL_ERROR
        "DIGITALKHATT_ENGINE_PAGE_PARITY_FONT does not exist: "
        "${DIGITALKHATT_ENGINE_PAGE_PARITY_FONT}")
    endif()
    add_test(
      NAME digitalkhatt_page43_parity
      COMMAND digitalkhatt_page_conformance
        "${DIGITALKHATT_ENGINE_PAGE_PARITY_FONT}" --strict
    )
  endif()
endif()

if(EMSCRIPTEN)
  set(functions malloc free dk_status_message dk_engine_abi_version
    dk_engine_create_from_memory_for_profile_v1 dk_engine_destroy
    dk_engine_shape_line_v1 dk_line_get_metrics_v1 dk_line_destroy
    dk_engine_shape_page_utf16_v1 dk_page_get_line_v1 dk_page_get_glyph_v1
    dk_page_destroy dk_engine_emit_glyph_outline_v1)
  list(TRANSFORM functions PREPEND _)
  list(JOIN functions , functions)
  add_executable(digitalkhatt_web web/main.cpp)
  target_link_libraries(digitalkhatt_web PRIVATE digitalkhatt::engine)
  target_link_options(digitalkhatt_web PRIVATE --no-entry -fwasm-exceptions
    -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=web,worker,node
    -sALLOW_MEMORY_GROWTH=1 -sALLOW_TABLE_GROWTH=1 -sSTACK_SIZE=1048576
    -sFILESYSTEM=0 "-sEXPORTED_FUNCTIONS=${functions}"
    -sEXPORTED_RUNTIME_METHODS=HEAPU8,HEAPU16,addFunction,UTF8ToString)
  configure_file(web/digitalkhatt.mjs digitalkhatt.mjs COPYONLY)
endif()
