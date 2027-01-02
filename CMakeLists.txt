cmake_minimum_required(VERSION 3.20)

if(APPLE)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "" FORCE)
endif()

project(emboss LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE)
  enable_language(OBJCXX)
endif()

add_executable(emboss
  src/app/main.cpp
  src/core/terminal.cpp
  src/core/kitty.cpp
  src/core/input.cpp
  src/core/session.cpp
  src/core/log.cpp
  src/platform/factory.cpp
)

target_include_directories(emboss PRIVATE include src)
target_link_libraries(emboss PRIVATE z)

if(APPLE)
  target_sources(emboss PRIVATE
    src/platform/macos/mac_private.mm
    src/platform/macos/mac_capture.mm
    src/platform/macos/mac_shared_display.mm
    src/platform/macos/mac_virtual_display.mm
    src/platform/macos/mac_session.mm
  )
  target_compile_options(emboss PRIVATE
    "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
    "$<$<COMPILE_LANGUAGE:OBJCXX>:-fblocks>"
  )
  target_link_libraries(emboss PRIVATE
    "-framework AppKit"
    "-framework ApplicationServices"
    "-framework CoreGraphics"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework ScreenCaptureKit"
    "-framework Foundation"
  )
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server)
  pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
  pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
  pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
  pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
  if(NOT WAYLAND_PROTOCOLS_DIR)
    set(WAYLAND_PROTOCOLS_DIR "${WAYLAND_PROTOCOLS_PREFIX}/share/wayland-protocols")
  endif()
  find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

  set(EMBOSS_WL_GEN_DIR "${CMAKE_BINARY_DIR}/wayland-protocols")
  file(MAKE_DIRECTORY "${EMBOSS_WL_GEN_DIR}")

  # Generates server header, client header and protocol glue for one XML file.
  function(emboss_generate_wayland_protocol NAME XML)
    set(server_header "${EMBOSS_WL_GEN_DIR}/${NAME}-server-protocol.h")
    set(client_header "${EMBOSS_WL_GEN_DIR}/${NAME}-client-protocol.h")
    set(code "${EMBOSS_WL_GEN_DIR}/${NAME}-protocol.c")
    add_custom_command(
      OUTPUT "${server_header}" "${client_header}" "${code}"
      COMMAND "${WAYLAND_SCANNER}" server-header "${XML}" "${server_header}"
      COMMAND "${WAYLAND_SCANNER}" client-header "${XML}" "${client_header}"
      COMMAND "${WAYLAND_SCANNER}" private-code "${XML}" "${code}"
      DEPENDS "${XML}"
      VERBATIM)
    set(EMBOSS_WL_GENERATED_SOURCES ${EMBOSS_WL_GENERATED_SOURCES} "${code}" PARENT_SCOPE)
  endfunction()

  emboss_generate_wayland_protocol(xdg-shell
    "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")
  emboss_generate_wayland_protocol(text-input-unstable-v3
    "${WAYLAND_PROTOCOLS_DIR}/unstable/text-input/text-input-unstable-v3.xml")

  target_sources(emboss PRIVATE
    src/platform/wayland/wl_input.cpp
    src/platform/wayland/wl_server.cpp
    src/platform/wayland/wl_session.cpp
    ${EMBOSS_WL_GENERATED_SOURCES}
  )
  target_include_directories(emboss PRIVATE "${EMBOSS_WL_GEN_DIR}")
  target_link_libraries(emboss PRIVATE PkgConfig::WAYLAND_SERVER PkgConfig::XKBCOMMON)
endif()

option(EMBOSS_BUILD_TESTS "Build the core regression tests" OFF)
if(EMBOSS_BUILD_TESTS)
  add_executable(emboss_core_tests
    tests/core_tests.cpp
    src/core/input.cpp
    src/core/kitty.cpp
    src/core/terminal.cpp
    src/core/log.cpp
  )
  target_include_directories(emboss_core_tests PRIVATE include src)
  target_link_libraries(emboss_core_tests PRIVATE z)
  # Keep assertions (and the setup they guard) active in Release builds.
  target_compile_options(emboss_core_tests PRIVATE -UNDEBUG)

  if(NOT APPLE)
    add_executable(emboss_wl_test_client
      tests/wl_test_client.cpp
      ${EMBOSS_WL_GENERATED_SOURCES}
    )
    target_include_directories(emboss_wl_test_client PRIVATE "${EMBOSS_WL_GEN_DIR}")
    target_link_libraries(emboss_wl_test_client PRIVATE PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
    target_compile_options(emboss_wl_test_client PRIVATE -UNDEBUG)

    add_executable(emboss_wayland_tests
      tests/wayland_tests.cpp
      src/platform/factory.cpp
      src/platform/wayland/wl_input.cpp
      src/platform/wayland/wl_server.cpp
      src/platform/wayland/wl_session.cpp
      src/core/log.cpp
      ${EMBOSS_WL_GENERATED_SOURCES}
    )
    target_include_directories(emboss_wayland_tests PRIVATE include src "${EMBOSS_WL_GEN_DIR}")
    target_compile_definitions(emboss_wayland_tests PRIVATE
      EMBOSS_WL_TEST_CLIENT="$<TARGET_FILE:emboss_wl_test_client>")
    target_link_libraries(emboss_wayland_tests PRIVATE
      PkgConfig::WAYLAND_SERVER PkgConfig::XKBCOMMON)
    target_compile_options(emboss_wayland_tests PRIVATE -UNDEBUG)
  endif()
endif()
