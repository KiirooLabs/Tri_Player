cmake_minimum_required(VERSION 3.21)
project(Tri_Player C CXX)

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---- options (set once with -D..., CMake remembers them in build/CMakeCache.txt) ----
set(KEON_DEVICE_NAME "KEON2" CACHE STRING "Advertised BLE name of the Keon 2 to auto-connect to (stock: KEON2; set this if your unit was renamed)")
option(TRI_PLAYER_ENABLE_LIBMPV "Enable the libmpv video backend" OFF)
set(MPV_ROOT "${CMAKE_SOURCE_DIR}/third_party/mpv" CACHE PATH "Location of the Windows libmpv development package")

# ---- libraries shared by every executable ----
add_library(tp_core STATIC
    src/core/funscript.c
    src/core/log.c
)
target_include_directories(tp_core PUBLIC src)

add_library(tp_ble STATIC
    src/ble/ble_util.c
)
target_link_libraries(tp_ble PUBLIC tp_core)

# BLE uses the native Windows (C++/WinRT) backend.
target_sources(tp_ble PRIVATE src/ble/ble_backend_winrt.cpp src/ble/ble_aux_winrt.cpp)
target_compile_definitions(tp_ble PUBLIC KEON_BLE_WINRT)
target_link_libraries(tp_ble PUBLIC WindowsApp)

# ---- existing application (kept intact while the desktop UI is developed) ----
add_executable(Tri_Player WIN32
    src/app/gui_win32.c
    src/devices/keon2/keon2_engine.c
    src/devices/powerblow/powerblow_engine.c
    src/devices/powershot/powershot_engine.c
)
target_compile_definitions(Tri_Player PRIVATE TARGET_DEVICE_NAME="${KEON_DEVICE_NAME}")
target_link_libraries(Tri_Player PRIVATE tp_ble tp_core User32 Gdi32 Comctl32 winmm)
set_target_properties(Tri_Player PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

# ---- Dear ImGui + GLFW desktop application ----
include(FetchContent)
find_package(OpenGL REQUIRED)
find_package(Threads REQUIRED)

# OpenXR is only used by the Windows desktop build, where SteamVR provides the runtime.
# Build the Khronos loader statically so the executable does not depend on a separately
# installed OpenXR loader DLL. The active runtime is still selected by the user's system.
if(WIN32)
    set(BUILD_LOADER ON CACHE BOOL "Build OpenXR loader" FORCE)
    set(BUILD_ALL_EXTENSIONS OFF CACHE BOOL "Build all OpenXR extensions" FORCE)
    set(BUILD_API_LAYERS OFF CACHE BOOL "Build OpenXR API layers" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "Build OpenXR tests" FORCE)
    set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "Build OpenXR conformance tests" FORCE)
    set(BUILD_SDK_TESTS OFF CACHE BOOL "Build OpenXR SDK samples" FORCE)
    set(DYNAMIC_LOADER OFF CACHE BOOL "Build OpenXR loader as a DLL" FORCE)

    FetchContent_Declare(
        openxr_sdk
        GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
        GIT_TAG release-1.1.65
        GIT_SHALLOW TRUE
    )
    FetchContent_GetProperties(openxr_sdk)
    if(NOT openxr_sdk_POPULATED)
        cmake_policy(PUSH)
        if(POLICY CMP0169)
            cmake_policy(SET CMP0169 OLD)
        endif()
        FetchContent_Populate(openxr_sdk)
        cmake_policy(POP)
        add_subdirectory(${openxr_sdk_SOURCE_DIR} ${openxr_sdk_BINARY_DIR} EXCLUDE_FROM_ALL)
    endif()
endif()

set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG 3.4
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(glfw)

# Shared transport / JSON dependencies for the Chrome DevTools client now and
# the local Buttplug WebSocket server in a later phase. TLS is not needed for
# either service because both endpoints are bound to loopback only.
set(BUILD_DEMO OFF CACHE BOOL "Do not build IXWebSocket demo tools" FORCE)
set(USE_TLS OFF CACHE BOOL "Disable TLS for loopback-only IXWebSocket" FORCE)
set(USE_ZLIB OFF CACHE BOOL "Disable WebSocket compression for the local control channels" FORCE)
set(USE_WS OFF CACHE BOOL "Do not build the standalone IXWebSocket CLI" FORCE)
set(USE_TEST OFF CACHE BOOL "Do not build IXWebSocket tests" FORCE)
set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "Do not install the fetched IXWebSocket subproject" FORCE)
FetchContent_Declare(
    ixwebsocket
    GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
    GIT_TAG v12.1.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(ixwebsocket)

set(JSON_BuildTests OFF CACHE INTERNAL "Disable nlohmann/json tests")
set(JSON_Install OFF CACHE INTERNAL "Disable nlohmann/json install rules")
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

set(IMGUI_DIR "${CMAKE_SOURCE_DIR}/third_party/imgui")
if(NOT EXISTS "${IMGUI_DIR}/imgui.cpp")
    message(FATAL_ERROR
        "Dear ImGui was not found in third_party/imgui. Clone it with:\n"
        "  git clone https://github.com/ocornut/imgui.git third_party/imgui")
endif()

add_library(tp_imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
)
target_include_directories(tp_imgui PUBLIC ${IMGUI_DIR})
target_link_libraries(tp_imgui PUBLIC glfw OpenGL::GL)

add_executable(Tri_Player_Desktop
    src/app/main.cpp
    src/app/app.cpp
    src/app/script_playback.cpp
    src/media/media_player.cpp
    src/media/video_format.cpp
    src/media/vr_preview.cpp
    src/media/vr_session.cpp
    src/ui/ui_desktop.cpp
    src/ui/devices_window.cpp
    src/browser/browser_view.cpp
    src/browser/steamvr_keyboard_client.cpp
    src/browser/browser_capture.cpp
    src/browser/browser_wgc_capture.cpp
    src/browser/chrome_launcher.cpp
    src/browser/cdp_client.cpp
    src/net/buttplug_server.cpp
    src/net/live_input.cpp
    src/ui/vr_ui.cpp
    src/devices/keon2/keon2_engine.c
    src/devices/powerblow/powerblow_engine.c
    src/devices/powershot/powershot_engine.c
)
if(WIN32)
    target_sources(Tri_Player_Desktop PRIVATE src/ui/desktop_icon.rc)
endif()
target_include_directories(Tri_Player_Desktop PRIVATE src)
target_compile_definitions(Tri_Player_Desktop PRIVATE TARGET_DEVICE_NAME="${KEON_DEVICE_NAME}")
target_link_libraries(Tri_Player_Desktop PRIVATE
    tp_imgui glfw OpenGL::GL tp_ble tp_core Threads::Threads winmm
    ixwebsocket::ixwebsocket nlohmann_json::nlohmann_json
    winhttp ws2_32 advapi32 comdlg32 user32 windowscodecs ole32 WindowsApp d3d11 dxgi
)
if(WIN32)
    if(NOT TARGET OpenXR::openxr_loader)
        message(FATAL_ERROR "OpenXR SDK did not provide the OpenXR::openxr_loader target.")
    endif()
    target_link_libraries(Tri_Player_Desktop PRIVATE OpenXR::openxr_loader)
endif()

if(TRI_PLAYER_ENABLE_LIBMPV)
    find_library(MPV_LIBRARY
        NAMES mpv
        PATHS "${MPV_ROOT}/lib"
        NO_DEFAULT_PATH
    )
    find_file(MPV_RUNTIME_DLL
        NAMES mpv-2.dll
        PATHS "${MPV_ROOT}/bin"
        NO_DEFAULT_PATH
    )

    if(NOT MPV_LIBRARY OR NOT MPV_RUNTIME_DLL)
        message(FATAL_ERROR
            "libmpv was enabled, but its Windows files were not found.\n"
            "Place mpv.lib in third_party/mpv/lib/ and mpv-2.dll in third_party/mpv/bin/.\n"
            "See third_party/mpv/README.md for the selected package.")
    endif()

    # Fetch only the public client headers from the matching upstream mpv tag.
    FetchContent_Declare(
        mpv_headers
        GIT_REPOSITORY https://github.com/mpv-player/mpv.git
        GIT_TAG v0.41.0
        GIT_SHALLOW TRUE
    )
    FetchContent_GetProperties(mpv_headers)
    if(NOT mpv_headers_POPULATED)
        cmake_policy(PUSH)
        if(POLICY CMP0169)
            cmake_policy(SET CMP0169 OLD)
        endif()
        FetchContent_Populate(mpv_headers)
        cmake_policy(POP)
    endif()

    target_include_directories(Tri_Player_Desktop PRIVATE "${mpv_headers_SOURCE_DIR}/include")
    target_link_libraries(Tri_Player_Desktop PRIVATE "${MPV_LIBRARY}")
    target_compile_definitions(Tri_Player_Desktop PRIVATE TRI_PLAYER_HAS_LIBMPV)

    add_custom_command(TARGET Tri_Player_Desktop POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MPV_RUNTIME_DLL}"
            "$<TARGET_FILE_DIR:Tri_Player_Desktop>/mpv-2.dll"
        VERBATIM
    )
else()
    message(STATUS "libmpv video backend is disabled. Set TRI_PLAYER_ENABLE_LIBMPV=ON after installing its Windows package.")
endif()

set_target_properties(Tri_Player_Desktop PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

# The SteamVR virtual keyboard is isolated in a small OpenVR companion process.
# Tri_Player_Desktop remains OpenXR-only; this avoids initializing OpenVR and
# OpenXR in the same process (which SteamVR does not support).
if(WIN32)
    FetchContent_Declare(
        openvr_sdk
        GIT_REPOSITORY https://github.com/ValveSoftware/openvr.git
        GIT_TAG v2.15.6
        GIT_SHALLOW TRUE
    )
    FetchContent_GetProperties(openvr_sdk)
    if(NOT openvr_sdk_POPULATED)
        cmake_policy(PUSH)
        if(POLICY CMP0169)
            cmake_policy(SET CMP0169 OLD)
        endif()
        FetchContent_Populate(openvr_sdk)
        cmake_policy(POP)
    endif()

    # Build Valve's small public OpenVR client library as a static dependency.
    # The library itself connects to the installed SteamVR runtime at launch.
    add_library(tp_openvr_client STATIC
        ${openvr_sdk_SOURCE_DIR}/src/openvr_api_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/jsoncpp.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/dirtools_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/envvartools_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/pathtools_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/sharedlibtools_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/hmderrors_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/vrpathregistry_public.cpp
        ${openvr_sdk_SOURCE_DIR}/src/vrcore/strtools_public.cpp
    )
    target_include_directories(tp_openvr_client PUBLIC
        ${openvr_sdk_SOURCE_DIR}/headers
        PRIVATE
        ${openvr_sdk_SOURCE_DIR}/src
        ${openvr_sdk_SOURCE_DIR}/src/vrcore
    )
    target_compile_definitions(tp_openvr_client
        PUBLIC OPENVR_BUILD_STATIC
        PRIVATE VR_API_PUBLIC VRCORE_NO_PLATFORM
    )
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_compile_definitions(tp_openvr_client PRIVATE WIN64)
    else()
        message(FATAL_ERROR "The SteamVR keyboard helper requires a 64-bit Windows build.")
    endif()

    add_executable(Tri_Player_SteamVR_Keyboard
        src/browser/steamvr_keyboard_helper.cpp
    )
    target_include_directories(Tri_Player_SteamVR_Keyboard PRIVATE
        ${openvr_sdk_SOURCE_DIR}/headers
    )
    target_compile_definitions(Tri_Player_SteamVR_Keyboard PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX OPENVR_BUILD_STATIC
    )
    target_link_libraries(Tri_Player_SteamVR_Keyboard PRIVATE tp_openvr_client)
    set_target_properties(Tri_Player_SteamVR_Keyboard PROPERTIES
        VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )

    # Put the helper beside Tri_Player_Desktop.exe for runtime discovery.
    add_dependencies(Tri_Player_Desktop Tri_Player_SteamVR_Keyboard)
    add_custom_command(TARGET Tri_Player_Desktop POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Tri_Player_SteamVR_Keyboard>"
            "$<TARGET_FILE_DIR:Tri_Player_Desktop>/Tri_Player_SteamVR_Keyboard.exe"
        VERBATIM
    )
endif()

# ---- developer tools ----
add_executable(ble_probe WIN32 tools/ble_probe/ble_probe_win32.c)
target_link_libraries(ble_probe PRIVATE tp_ble tp_core User32 Gdi32 Comctl32)