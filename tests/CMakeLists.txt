include(FetchContent)

find_package(Catch2 3 QUIET)
if(NOT Catch2_FOUND)
  set(_iphone_fc_extra)
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    list(APPEND _iphone_fc_extra DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  endif()
  FetchContent_Declare(Catch2
    URL      https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.0.tar.gz
    URL_HASH SHA256=0957cae5821b17ce07f0833aaa52b5137643a8382203221f363a8303c109af34
    ${_iphone_fc_extra}
  )
  FetchContent_MakeAvailable(Catch2)
endif()

add_executable(iphone_plugin_tests
  adversarial_device_tree_tests.cpp
  adversarial_process_tests.cpp
  adversarial_staging_tests.cpp
  adversarial_wire_tests.cpp
  afc_listing_tests.cpp
  cli_afc_source_tests.cpp
  device_tree_tests.cpp
  iphone_fs_tests.cpp
  plugin_server_wire_tests.cpp
  staging_tests.cpp
)

set_target_properties(iphone_plugin_tests PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)

add_dependencies(iphone_plugin_tests iPhone)

target_compile_definitions(iphone_plugin_tests
  PRIVATE
    _GNU_SOURCE
    TC4_SAMPLE_IPHONE_BUNDLE_DIR="$<TARGET_FILE_DIR:iPhone>/iPhone.tc4lplugin"
)

target_link_libraries(iphone_plugin_tests
  PRIVATE
    iphone_kit
    Catch2::Catch2WithMain
    iphone_warnings
)

include(Catch)
catch_discover_tests(iphone_plugin_tests)
