cmake_minimum_required(VERSION 3.22)

project(KnotCapture)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/**.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/**.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/**.hpp"
)

add_library(KnotCapture ${SOURCES})
target_include_directories(KnotCapture PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(KnotCapture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(KnotCapture PUBLIC KnotMedia)

if (APPLE)
    target_link_libraries(KnotCapture PRIVATE
            "-framework ApplicationServices"
            "-framework Cocoa"
            "-framework CoreMedia"
            "-framework CoreVideo"
            "-framework ScreenCaptureKit"
    )
    target_sources(KnotCapture PRIVATE src/SCK.mm)
endif ()

if (WIN32)
    target_link_libraries(KnotCapture PRIVATE d3d11 dxgi dwmapi mmdevapi avrt)
endif ()

if (UNIX AND NOT APPLE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    pkg_check_modules(DBUS REQUIRED IMPORTED_TARGET dbus-1)
    pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)

    target_link_libraries(KnotCapture PRIVATE PkgConfig::PIPEWIRE PkgConfig::DBUS PkgConfig::GIO)
    target_sources(KnotCapture PRIVATE src/PipeWireCapture.cpp)
endif ()
