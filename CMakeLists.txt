cmake_minimum_required(VERSION 3.22)

project(tc4linux_sample_iphone
  VERSION 1.0.0
  DESCRIPTION "Read-only iPhone AFC file system plugin sample for tc4linux"
  LANGUAGES CXX
)

option(TC4_SAMPLE_IPHONE_BUILD_TESTS "Build Catch2 test suite" ON)
option(TC4_SAMPLE_IPHONE_WERROR "Treat compiler warnings as errors" OFF)

find_package(Qt6 REQUIRED COMPONENTS Core)

find_package(tc4pluginsdk 1.0 CONFIG QUIET)
if(NOT tc4pluginsdk_FOUND)
  include(FetchContent)
  FetchContent_Declare(
    tc4pluginsdk
    GIT_REPOSITORY https://github.com/lagueux/tc4linux-plugin-sdk.git
    GIT_TAG        c49251b81e75b3c96a28e90a631e1682cd1edbe6 # v1.0.0
  )
  FetchContent_MakeAvailable(tc4pluginsdk)
endif()

add_library(iphone_warnings INTERFACE)
target_compile_options(iphone_warnings INTERFACE
  -Wall
  -Wextra
  -Wpedantic
  -Wshadow
  -Wnon-virtual-dtor
  -Wold-style-cast
  -Wcast-align
  -Woverloaded-virtual
  -Wconversion
  -Wsign-conversion
  -Wnull-dereference
  -Wdouble-promotion
  -Wformat=2
  -Wimplicit-fallthrough
)
if(TC4_SAMPLE_IPHONE_WERROR)
  target_compile_options(iphone_warnings INTERFACE -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
  target_compile_options(iphone_warnings INTERFACE -Wno-restrict)
endif()

add_library(iphone_kit STATIC
  src/afc_listing.cpp
  src/afc_source.cpp
  src/device_tree.cpp
  src/iphone_file_system.cpp
  src/staging.cpp
)
set_target_properties(iphone_kit PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_include_directories(iphone_kit
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(iphone_kit PRIVATE _GNU_SOURCE)
target_link_libraries(iphone_kit
  PUBLIC
    tc4::pluginsdk
  PRIVATE
    iphone_warnings
)

add_executable(iPhone src/main.cpp)
set_target_properties(iPhone PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_link_libraries(iPhone
  PRIVATE
    iphone_kit
    iphone_warnings
)

tc4_pluginsdk_add_tc4lplugin_bundle(
  TARGET iPhone
  BUNDLE_NAME iPhone
  EXECUTABLE_NAME iPhone
  MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/manifest.json"
)

if(TC4_SAMPLE_IPHONE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
