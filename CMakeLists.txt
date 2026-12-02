cmake_minimum_required(VERSION 3.16)
project(headless_chiaki_controller C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Path to chiaki-ng source tree (populated in Dockerfile or via -DCHIAKI_NG_SOURCE_DIR=...)
set(CHIAKI_NG_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/chiaki-ng" CACHE PATH "Path to chiaki-ng source directory")

if(NOT EXISTS "${CHIAKI_NG_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "chiaki-ng not found at '${CHIAKI_NG_SOURCE_DIR}'. Pass -DCHIAKI_NG_SOURCE_DIR=/path/to/chiaki-ng or clone it into third_party/chiaki-ng.")
endif()

# Configure chiaki-ng for headless libchiaki-only build
set(CHIAKI_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_CLI OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_GUI OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_BOREALIS OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_SETSU OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_STEAMDECK_NATIVE OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_SPEEX OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_FFMPEG_DECODER OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_PI_DECODER OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_STEAM_SHORTCUT OFF CACHE BOOL "" FORCE)
set(CHIAKI_LIB_ENABLE_OPUS ON CACHE BOOL "" FORCE)

add_subdirectory("${CHIAKI_NG_SOURCE_DIR}" chiaki-ng-build EXCLUDE_FROM_ALL)

find_package(PkgConfig REQUIRED)
pkg_check_modules(JSONC REQUIRED json-c IMPORTED_TARGET)
pkg_check_modules(SDL2 REQUIRED sdl2 IMPORTED_TARGET)

add_library(common_support STATIC
    src/common_config.c
    src/common_config.h
    src/discovery_helper.c
    src/discovery_helper.h
)
target_link_libraries(common_support PUBLIC chiaki-lib PkgConfig::JSONC)
target_include_directories(common_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(chiaki-auth
    src/chiaki_auth.c
)
target_link_libraries(chiaki-auth PRIVATE common_support chiaki-lib CURL::libcurl PkgConfig::JSONC)

add_executable(chiaki-controller
    src/chiaki_controller.c
)
target_link_libraries(chiaki-controller PRIVATE common_support chiaki-lib PkgConfig::SDL2)
