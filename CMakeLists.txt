cmake_minimum_required(VERSION 3.20)
project(UsbSafeEject LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(UsbSafeEject WIN32
    src/main.cpp
    src/usb_discovery.h
    src/usb_discovery.cpp
    src/eject_engine.h
    src/eject_engine.cpp
    src/blocker_diag.h
    src/blocker_diag.cpp
    src/main_window.h
    src/main_window.cpp
    src/resource.h
    src/app.rc
    src/app.manifest
)

target_compile_definitions(UsbSafeEject PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A00000C
)

target_compile_options(UsbSafeEject PRIVATE
    /W4
    /permissive-
    /utf-8
    /EHsc
)

target_link_libraries(UsbSafeEject PRIVATE
    setupapi
    cfgmgr32
    comctl32
    uxtheme
    dwmapi
    rstrtmgr
    shell32
    ole32
    oleaut32
    shlwapi
    advapi32
    ntdll
)

# Embed manifest via rc or linker; we disable default manifest generation to use our app.manifest
set_target_properties(UsbSafeEject PROPERTIES
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

# Self-contained Windows 11 GUI Installer (embeds UsbSafeEject.exe as RCDATA)
add_executable(UsbSafeEjectSetup WIN32
    installer/installer_main.cpp
    installer/installer.rc
    src/app.manifest
)

add_dependencies(UsbSafeEjectSetup UsbSafeEject)

target_compile_definitions(UsbSafeEjectSetup PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A00000C
    PAYLOAD_EXE_PATH="$<TARGET_FILE:UsbSafeEject>"
)

target_compile_options(UsbSafeEjectSetup PRIVATE
    /W4
    /permissive-
    /utf-8
    /EHsc
)

target_link_libraries(UsbSafeEjectSetup PRIVATE
    comctl32
    shell32
    ole32
    uuid
    advapi32
)
