# libviolet_webview.so (the C ABI in violet_webview.h) and violet-webview-smoke (its test driver).
#
# Two ways to build it:
#
# 1. Recommended: as Ladybird's UI, inside Ladybird's own CMake build. patches/0001-external-ui-dir-without-qt.patch adds
#    LADYBIRD_EXTERNAL_UI_DIR to upstream; configure Ladybird with
#        -DENABLE_GUI_TARGETS=ON -DLADYBIRD_EXTERNAL_UI_DIR=/workspace/shim
#    (ENABLE_GUI_TARGETS=OFF builds neither LibWeb, LibWebView nor any helper process) and build the target
#    `violet_webview_all`. This directory then stands in for UI/: it puts the helper processes in
#    <build>/libexec, copies the resources to <build>/share/Lagom, and compiles with exactly Ladybird's flags, include
#    paths and generated headers. Results: <build>/lib/libviolet_webview.so, <build>/bin/violet-webview-smoke.
#
# 2. Standalone, against an existing Ladybird build tree (LADYBIRD_SRC, LADYBIRD_BUILD), linking liblagom-*.so by
#    name. Best effort: it has to guess the compile flags that the in-tree build knows.

cmake_minimum_required(VERSION 3.25)

if (DEFINED LADYBIRD_SOURCE_DIR AND TARGET LibWebView)
    # ---- In-tree: added by Ladybird's top-level CMakeLists.txt in place of UI/ ----

    add_library(violet_webview SHARED violet_webview.cpp)
    target_include_directories(violet_webview PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(violet_webview PRIVATE "${LADYBIRD_SOURCE_DIR}" "${LADYBIRD_SOURCE_DIR}/Services")
    # The same libraries upstream's UI links (UI/CMakeLists.txt LADYBIRD_LIBS), less the Qt-only ones.
    target_link_libraries(violet_webview PRIVATE
        AK LibCore LibFileSystem LibGfx LibIPC LibMain LibThreading LibURL LibWebCommon LibWebView
    )
    # Ladybird's warnings stay on, but a new warning in a newer upstream must not stop the browser from building.
    target_compile_options(violet_webview PRIVATE -Wno-error)
    set_target_properties(violet_webview PROPERTIES INSTALL_RPATH "$ORIGIN")

    add_executable(violet-webview-smoke smoke.cpp)
    target_link_libraries(violet-webview-smoke PRIVATE violet_webview)
    target_compile_options(violet-webview-smoke PRIVATE -Wno-error)
    set_target_properties(violet-webview-smoke PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")

    # What UI/CMakeLists.txt does for the Qt browser: helpers go to libexec/, which WebView::get_paths_for_helper_process
    # finds next to bin/, and the resources go to share/Lagom, which platform_init() finds.
    set(violet_libexec_dir "${CMAKE_BINARY_DIR}/${IN_BUILD_PREFIX}${CMAKE_INSTALL_LIBEXECDIR}")
    set(violet_resource_dir "${CMAKE_BINARY_DIR}/${IN_BUILD_PREFIX}${CMAKE_INSTALL_DATADIR}/Lagom")
    set_target_properties(${ladybird_helper_processes} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${violet_libexec_dir}")

    include("${LADYBIRD_SOURCE_DIR}/UI/cmake/ResourceFiles.cmake")
    copy_resources_to_build("${violet_resource_dir}" violet_webview)

    # Every helper the browser may start. ladybird-hub serves only the Qt UI, but it is in the list and cheap.
    add_dependencies(violet_webview ${ladybird_helper_processes})
    add_custom_target(violet_webview_all DEPENDS violet_webview violet-webview-smoke)

    install(TARGETS violet_webview LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT violet_webview)
    install(TARGETS violet-webview-smoke RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT violet_webview)
    install(FILES violet_webview.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT violet_webview)
    install(TARGETS ${ladybird_helper_processes} RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR} COMPONENT violet_webview)
    install_ladybird_resources("${CMAKE_INSTALL_DATADIR}/Lagom" violet_webview)

    message(STATUS "violet_webview: helpers in ${violet_libexec_dir}, resources in ${violet_resource_dir}")
    return()
endif()

# ---- Standalone ----

project(violet_webview LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(LADYBIRD_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../upstream" CACHE PATH "Ladybird source directory")
set(LADYBIRD_BUILD "${CMAKE_CURRENT_SOURCE_DIR}/../build/ladybird-release" CACHE PATH "Ladybird build directory")
set(LADYBIRD_VCPKG_TRIPLET "arm64-linux-dynamic" CACHE STRING "vcpkg triplet the Ladybird build used")

if (NOT EXISTS "${LADYBIRD_BUILD}/Libraries/LibWebView/Export.h")
    message(FATAL_ERROR "${LADYBIRD_BUILD} has no generated LibWebView headers; build Ladybird first, or build this directory in-tree (see the top of this file)")
endif()

add_library(violet_webview SHARED violet_webview.cpp)
target_include_directories(violet_webview PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(violet_webview PRIVATE
    "${LADYBIRD_SRC}"
    "${LADYBIRD_SRC}/Libraries"
    "${LADYBIRD_SRC}/Services"
    "${LADYBIRD_BUILD}"
    "${LADYBIRD_BUILD}/Libraries"
    "${LADYBIRD_BUILD}/Services"
)
target_include_directories(violet_webview SYSTEM PRIVATE "${LADYBIRD_BUILD}/vcpkg_installed/${LADYBIRD_VCPKG_TRIPLET}/include")
# Flags of Meta/CMake/compile_options.cmake that change what headers mean.
target_compile_options(violet_webview PRIVATE
    -fno-exceptions -fsigned-char -ffp-contract=off -fstrict-flex-arrays=2 -ftrivial-auto-var-init=zero
    -fno-omit-frame-pointer -fno-semantic-interposition -fvisibility=hidden -fvisibility-inlines-hidden
    -fconstexpr-steps=16777216 -Wno-c23-extensions -Wno-user-defined-literals -Wno-invalid-offsetof
    -Wno-unqualified-std-cast-call -Wno-implicit-const-int-float-conversion
)
target_compile_definitions(violet_webview PRIVATE USE_FONTCONFIG=1 ENABLE_COMPILETIME_FORMAT_CHECK _FILE_OFFSET_BITS=64)

target_link_directories(violet_webview PRIVATE "${LADYBIRD_BUILD}/lib" "${LADYBIRD_BUILD}/lib64")
# Target LibFoo is the file liblagom-foo.so (ladybird_lib() in Meta/CMake/targets.cmake); AK is liblagom-ak.so.
target_link_libraries(violet_webview PRIVATE
    lagom-webview lagom-webcommon lagom-gfx lagom-ipc lagom-url lagom-filesystem lagom-threading lagom-core lagom-ak
)
set_target_properties(violet_webview PROPERTIES
    BUILD_RPATH "${LADYBIRD_BUILD}/lib"
    INSTALL_RPATH "$ORIGIN"
)

add_executable(violet-webview-smoke smoke.cpp)
target_link_libraries(violet-webview-smoke PRIVATE violet_webview)
set_target_properties(violet-webview-smoke PROPERTIES
    BUILD_RPATH "${CMAKE_CURRENT_BINARY_DIR};${LADYBIRD_BUILD}/lib"
    INSTALL_RPATH "$ORIGIN/../lib"
)
