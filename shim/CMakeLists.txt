cmake_minimum_required(VERSION 3.25)
project(violet_webview LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(LADYBIRD_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../upstream" CACHE PATH "Ladybird source directory")
set(LADYBIRD_BUILD "${CMAKE_CURRENT_SOURCE_DIR}/../build/ladybird-release" CACHE PATH "Ladybird build directory")

add_library(violet_webview SHARED violet_webview.cpp)

target_include_directories(violet_webview PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${LADYBIRD_SRC}"
    "${LADYBIRD_SRC}/Libraries"
    "${LADYBIRD_SRC}/Services"
    "${LADYBIRD_BUILD}"
    "${LADYBIRD_BUILD}/Libraries"
    "${LADYBIRD_BUILD}/Services"
)

target_link_directories(violet_webview PRIVATE
    "${LADYBIRD_BUILD}/lib"
    "${LADYBIRD_BUILD}/lib64"
)

target_link_libraries(violet_webview PRIVATE
    lagom-webview
    lagom-webcommon
    lagom-core
    lagom-gfx
    lagom-url
    lagom-filesystem
    lagom-ak
)

set_target_properties(violet_webview PROPERTIES
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN"
)
