cmake_minimum_required(VERSION 3.25)
project(WSM VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /utf-8 /EHsc /MP)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()

# Release builds (.github/workflows/release.yml) set these: the version shown and compared by the
# updater, and the GitHub repository whose latest release the updater installs.
set(WSM_VERSION "" CACHE STRING "WSM version (empty: the one in wsm/version.hpp)")
set(WSM_UPDATE_REPO "awakcon1234/wsm" CACHE STRING "GitHub owner/repo the updater checks for releases")
# $CACHE: project(WSM VERSION ...) also sets a normal variable WSM_VERSION, which would hide -DWSM_VERSION.
if(NOT "$CACHE{WSM_VERSION}" STREQUAL "")
    add_compile_definitions(WSM_VERSION_STRING="$CACHE{WSM_VERSION}")
endif()
add_compile_definitions(WSM_UPDATE_REPO="${WSM_UPDATE_REPO}")

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

add_subdirectory(src/wsm-proto)
add_subdirectory(src/wsm-core)
add_subdirectory(src/wsm-compositor)
add_subdirectory(src/wsm-services)
add_subdirectory(src/wsm-runtime)

enable_testing()
add_subdirectory(tests)
