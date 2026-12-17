cmake_minimum_required(VERSION 3.21)

set(TRI_PLAYER_VERSION "0.0.0-dev" CACHE STRING "Semantic version displayed by this Tri_Player build")
set(TRI_PLAYER_CHANNEL "dev" CACHE STRING "Release channel: dev, beta, or stable")
set(TRI_PLAYER_RELEASE_TAG "" CACHE STRING "GitHub release tag associated with this build")

if(NOT TRI_PLAYER_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?(\\+[0-9A-Za-z.-]+)?$")
    message(FATAL_ERROR "TRI_PLAYER_VERSION must be a SemVer-compatible version, for example 0.2.0-beta.1")
endif()

if(NOT TRI_PLAYER_CHANNEL MATCHES "^(dev|beta|stable)$")
    message(FATAL_ERROR "TRI_PLAYER_CHANNEL must be dev, beta, or stable")
endif()

string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" TRI_PLAYER_VERSION_CORE "${TRI_PLAYER_VERSION}")
set(TRI_PLAYER_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(TRI_PLAYER_VERSION_MINOR "${CMAKE_MATCH_2}")
set(TRI_PLAYER_VERSION_PATCH "${CMAKE_MATCH_3}")

project(Tri_Player VERSION "${TRI_PLAYER_VERSION_CORE}" LANGUAGES C CXX)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/app")
configure_file(
    src/app/app_version.h.in
    "${CMAKE_CURRENT_BINARY_DIR}/generated/app/app_version.h"
    @ONLY
)

message(STATUS "Tri_Player version: ${TRI_PLAYER_VERSION} (${TRI_PLAYER_CHANNEL})")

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

add_executable(Tri_Player
    src/app/main.cpp
    src/app/app.cpp
    src/app/app_paths.cpp
    src/update/update_service.cpp
    src/app/script_playback.cpp
    src/ai/depth_installer.cpp
    src/ai/depth_inference.cpp
    src/media/media_player.cpp
    src/media/image_viewer.cpp
    src/media/manga_scene_renderer.cpp
    src/media/video_format.cpp
    src/media/thumbnail_video_analysis.cpp
    src/media/vr_preview.cpp
    src/media/vr_session.cpp
    src/media/vr_controller_models.cpp
    src/ui/ui_desktop.cpp
    src/ui/devices_window.cpp
    src/browser/browser_view.cpp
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
    set_target_properties(Tri_Player PROPERTIES WIN32_EXECUTABLE TRUE)
    target_sources(Tri_Player PRIVATE src/ui/desktop_icon.rc)
endif()
target_include_directories(Tri_Player PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(Tri_Player PRIVATE TARGET_DEVICE_NAME="${KEON_DEVICE_NAME}")
target_link_libraries(Tri_Player PRIVATE
    tp_imgui glfw OpenGL::GL tp_ble tp_core Threads::Threads winmm
    ixwebsocket::ixwebsocket nlohmann_json::nlohmann_json
    winhttp ws2_32 advapi32 bcrypt comdlg32 user32 windowscodecs ole32 WindowsApp d3d11 dxgi
)
if(WIN32)
    if(NOT TARGET OpenXR::openxr_loader)
        message(FATAL_ERROR "OpenXR SDK did not provide the OpenXR::openxr_loader target.")
    endif()
    target_link_libraries(Tri_Player PRIVATE OpenXR::openxr_loader)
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

    target_include_directories(Tri_Player PRIVATE "${mpv_headers_SOURCE_DIR}/include")
    target_link_libraries(Tri_Player PRIVATE "${MPV_LIBRARY}")
    target_compile_definitions(Tri_Player PRIVATE TRI_PLAYER_HAS_LIBMPV)

    add_custom_command(TARGET Tri_Player POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MPV_RUNTIME_DLL}"
            "$<TARGET_FILE_DIR:Tri_Player>/mpv-2.dll"
        VERBATIM
    )
else()
    message(STATUS "libmpv video backend is disabled. Set TRI_PLAYER_ENABLE_LIBMPV=ON after installing its Windows package.")
endif()

add_custom_command(TARGET Tri_Player POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:Tri_Player>/resources/ai"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/resources/ai/depth_anything_v2_install.ps1"
        "$<TARGET_FILE_DIR:Tri_Player>/resources/ai/depth_anything_v2_install.ps1"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/resources/ai/depth_anything_v2_worker.py"
        "$<TARGET_FILE_DIR:Tri_Player>/resources/ai/depth_anything_v2_worker.py"
    VERBATIM
)

set_target_properties(Tri_Player PROPERTIES
    OUTPUT_NAME "Tri_Player"
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)
