cmake_minimum_required(VERSION 4.0)

find_package(cmake-fetch REQUIRED PATHS node_modules/cmake-fetch)
find_package(cmake-harden REQUIRED PATHS node_modules/cmake-harden)
find_package(cmake-prelude REQUIRED PATHS node_modules/cmake-prelude)
find_package(cmake-test REQUIRED PATHS node_modules/cmake-test)
find_package(cmake-gn REQUIRED PATHS node_modules/cmake-gn)

project(js LANGUAGES C CXX VERSION 0.0.0)

fetch_package("github:libuv/libuv@1.53.0")

fetch_package("github:holepunchto/libutf")

if(TARGET js)
  target_sources(
    js_headers
    INTERFACE
      FILE_SET HEADERS
      BASE_DIRS include
      FILES include/js.h
  )

  target_include_directories(
    js_headers
    INTERFACE
      $<TARGET_PROPERTY:uv,INTERFACE_INCLUDE_DIRECTORIES>
  )

  target_link_libraries(
    js_headers
    INTERFACE
      utf::headers
  )

  add_library_exports(js EXPORTS_FROM src/exports.json)

  return()
endif()

if(GN_DIR AND GN_OUT_DIR)
  add_gn_package(c++ INSTALL)

  add_gn_package(v8 INSTALL)
else()
  fetch_prebuilds(
    "github:holepunchto/chromium-prebuilds@159.0.8154.112"
    CHECKSUMS cmake/prebuilds.sha256
    PACKAGES c++ v8
    INSTALL
  )
endif()

add_library_targets(
  js
  HEADERS
    include/js.h
  FEATURES
    c_std_11
  SOURCES
    src/js.cc
  LINK
    utf::<TYPE>
    PRIVATE
      v8::static
    STATIC
      uv_a
    SHARED
      uv
  EXPORTS_FROM
    src/exports.json
  DEPENDENCIES
    libuv 1.53.0
)

harden(js)

target_compile_features(
  js
  PRIVATE
    cxx_std_20
)

target_include_directories(
  js_headers
  INTERFACE
    $<TARGET_PROPERTY:uv,INTERFACE_INCLUDE_DIRECTORIES>
)

add_test_subdirectory(test)
