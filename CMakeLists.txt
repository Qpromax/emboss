cmake_minimum_required(VERSION 3.20)

if(APPLE)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "" FORCE)
endif()

project(emboss LANGUAGES CXX)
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
endif()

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
  target_sources(emboss PRIVATE src/platform/wayland/backend_stub.cpp)
endif()
