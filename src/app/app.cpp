#include "app.h"
#include "core/log.h"
#include "app/script_playback.h"
#include "browser/cdp_client.h"
#include "browser/chrome_launcher.h"
#include "browser/browser_capture.h"
#include "browser/browser_view.h"
#include "net/buttplug_server.h"
#include "net/live_input.h"

#include <cstdio>
#include <chrono>
#include <functional>
#include <exception>
#include <utility>

#include <GLFW/glfw3.h>

#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"

#include "ui/ui_desktop.h"
#include "ui/vr_ui.h"
#include "ui/devices_window.h"
#include "media/media_player.h"
#include "media/video_format.h"
#include "media/vr_session.h"

namespace
{

// glfwPollEvents() does not return while the user drags a window edge on Windows (the OS runs
// a modal resize loop inside it), so the normal main loop cannot draw during a resize. GLFW
// still calls the window-refresh callback from inside that loop; it draws a frame from there.
std::function<void(double)>* g_redraw_frame = nullptr;

void on_window_refresh(GLFWwindow*)
{
    if (g_redraw_frame)
    {
        (*g_redraw_frame)(0.0);
    }
}

template <typename Function>
void run_shutdown_stage(const char* name, Function&& function) noexcept
{
    app_log("app", "Shutdown stage: %s", name);
    try
    {
        std::forward<Function>(function)();
    }
    catch (const std::exception& exception)
    {
        app_log("app", "Shutdown stage '%s' threw: %s", name, exception.what());
    }
    catch (...)
    {
        app_log("app", "Shutdown stage '%s' threw an unknown exception", name);
    }
}

void shutdown_application(GLFWwindow* window) noexcept
{
    // The close box and both Quit buttons converge here after the GLFW loop
    // observes GLFW_TRUE. Keep this routine on the GL-owning thread.
    if (window)
    {
        glfwSetWindowRefreshCallback(window, nullptr);
        glfwMakeContextCurrent(window);
    }
    g_redraw_frame = nullptr;

    // First make the browser UI inert, then stop network/capture workers while
    // the OpenGL context still exists. Chrome is closed only after CDP has
    // stopped, avoiding concurrent process ownership during teardown.
    run_shutdown_stage("Browser view", [] { browser_view_shutdown(); });
    run_shutdown_stage("Live position input", [] { live_input::shutdown(); });
    run_shutdown_stage("Buttplug server", []
    {
        buttplug_server::set_callbacks({});
        buttplug_server::stop();
    });
    // Do not send Browser.close here. The CDP worker also monitors Chrome's
    // window and can clean up an externally closed session; asking Chrome to
    // close while that monitor is active gives two threads ownership of the
    // same Job/process handles. Stop and join CDP first, then terminate the
    // owned Chrome Job exactly once from this GL/main thread.
    run_shutdown_stage("Chrome DevTools worker", [] { cdp_client_stop(); });
    run_shutdown_stage("Chrome process cleanup", [] { chrome_launcher_shutdown(); });

    // No more frames will be rendered. Tear down the VR UI before OpenXR, then
    // stop playback/media and finally device engines and their BLE backends.
    run_shutdown_stage("VR UI", [] { vr_ui_shutdown(); });
    run_shutdown_stage("OpenXR session", [] { vr_session_shutdown(); });
    run_shutdown_stage("Script playback", [] { script_playback_shutdown(); });
    run_shutdown_stage("Media player", [] { media_player_shutdown(); });
    run_shutdown_stage("Device engines", [] { devices_window_shutdown(); });

    run_shutdown_stage("ImGui OpenGL backend", [] { ImGui_ImplOpenGL3_Shutdown(); });
    run_shutdown_stage("ImGui GLFW backend", [] { ImGui_ImplGlfw_Shutdown(); });
    run_shutdown_stage("ImGui context", [] { ImGui::DestroyContext(); });

    if (window)
    {
        glfwMakeContextCurrent(nullptr);
        glfwDestroyWindow(window);
    }
    glfwTerminate();

    // The logger is application-owned, not a Devices-window resource. Keep it
    // alive through every worker and graphics teardown stage.
    app_log("app", "Shutdown sequence complete");
    app_log_flush();
    app_log_shutdown();
}

}

int app_run(void)
{

    if (!glfwInit())
    {

        std::fprintf(stderr, "Failed to initialize GLFW.\n");
        return 1;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);

    GLFWwindow* window = glfwCreateWindow(1280, 800, "Tri_Player - Desktop", nullptr, nullptr);
    if (!window)
    {

        std::fprintf(stderr, "Failed to create the Tri_Player desktop window.\n");
        glfwTerminate();
        return 1;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();

    ui_apply_style();

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    // Logging belongs to the application lifetime: Browser, media, VR and
    // device workers all share it, so initialize it before any subsystem starts.
    app_log_init("tri_player.log");
    devices_window_init();
    if (!live_input::initialize())
    {
        app_log("app", "Live position input initialization failed; Intiface commands will not drive devices");
    }

    if (!media_player_initialize())
    {
        std::fprintf(stderr, "Video backend unavailable: %s\n",
                     media_player_get_state().error);
    }

    if (!script_playback_initialize())
    {
        app_log("app", "Playback worker initialization failed; script-driven outputs may be unavailable");
    }

    app_log("app", "Main loop started; swap interval=%d", 1);

    // One full frame (UI, video render, ImGui draw, swap). Called from the main loop and from
    // the window-refresh callback, so it guards against re-entry.
    std::function<void(double)> draw_frame = [&](double poll_ms)
    {

        static bool drawing = false;
        if (drawing)
        {

            return;
        }
        drawing = true;

        const auto frame_start = std::chrono::steady_clock::now();
        auto section_start = frame_start;
        double ui_ms = 0.0;
        double imgui_render_ms = 0.0;
        double swap_ms = 0.0;

        // CDP frames are decoded off-thread; upload only the latest decoded image
        // here while the shared OpenGL context is current, before desktop or VR UI
        // can reference the browser texture.
        browser_capture_update();

        // The floating VR panel has its own ImGui context and is rendered into an OpenXR swapchain
        // image before the desktop frame starts, so the two contexts never overlap.
        vr_ui_render();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ui_desktop_apply_scale();
        ImGui::NewFrame();

        section_start = std::chrono::steady_clock::now();
        ui_desktop_render(window);
        ui_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - section_start).count();

        int source_width = 0;
        int source_height = 0;
        const unsigned int source_texture = media_player_get_source_texture(&source_width, &source_height);
        vr_session_render_frame(source_texture, source_width, source_height, video_format_get());

        static bool previous_xr_running = false;
        const bool xr_running = vr_session_is_running();
        // Keep the native-resolution source texture for OpenXR, but stop the duplicate desktop
        // projection shader pass once the headset session is actually running.
        media_player_set_vr_preview_suppressed(xr_running);
        if (xr_running != previous_xr_running)
        {

            // In headset mode, OpenXR's predicted display time paces the app loop. Do not let
            // the desktop mirror's monitor refresh cap the headset's 90/120 Hz frame cadence.
            glfwSwapInterval(xr_running ? 0 : 1);
            previous_xr_running = xr_running;
            app_log("app", "Desktop swap interval updated for OpenXR: %d", xr_running ? 0 : 1);
        }

        ImGui::Render();
        int display_width = 0;
        int display_height = 0;
        glfwGetFramebufferSize(window, &display_width, &display_height);
        glViewport(0, 0, display_width, display_height);
        glClearColor(0.055f, 0.063f, 0.078f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        section_start = std::chrono::steady_clock::now();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        imgui_render_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - section_start).count();

        section_start = std::chrono::steady_clock::now();
        glfwSwapBuffers(window);
        swap_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - section_start).count();
        media_player_report_swap();

        const double frame_ms = poll_ms + std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - frame_start).count();
        static auto last_frame_log = std::chrono::steady_clock::now();
        if (frame_ms >= 33.0 && std::chrono::steady_clock::now() - last_frame_log >= std::chrono::milliseconds(250))
        {
            app_log("app", "SLOW frame %.2fms [poll=%.2f ui=%.2f imgui_gpu=%.2f swap_vsync=%.2f]",
                    frame_ms, poll_ms, ui_ms, imgui_render_ms, swap_ms);
            last_frame_log = std::chrono::steady_clock::now();
        }

        drawing = false;
    };

    g_redraw_frame = &draw_frame;
    glfwSetWindowRefreshCallback(window, on_window_refresh);

    while (!glfwWindowShouldClose(window))
    {
        const auto poll_start = std::chrono::steady_clock::now();
        glfwPollEvents();
        // A native close request should not trigger one final render after the
        // OS has asked the window to close. The in-app Quit buttons set this
        // flag during draw_frame and naturally exit at the next loop check.
        if (glfwWindowShouldClose(window))
        {
            break;
        }

        const double poll_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - poll_start).count();
        draw_frame(poll_ms);
    }

    app_log("app", "Main loop stopping; orderly shutdown requested");
    shutdown_application(window);
    return 0;
}
