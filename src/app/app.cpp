/*
 * Tri_Player - Application lifecycle and main loop.
 *
 * Coordinates startup, the GLFW/OpenGL window, per-frame updates and rendering,
 * and orderly shutdown of the application's UI, media, device, browser, VR,
 * and network subsystems.
 *
 * Notes:
 * - This is the top-level application coordinator; keep subsystem startup and
 *   shutdown ordering consistent with each subsystem's dependencies.
 */
#include "app.h"
#include "app/app_paths.h"
#include "app/app_version.h"
#include "update/update_service.h"
#include "ai/depth_installer.h"
#include "ai/depth_inference.h"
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
#include <string>

#include <GLFW/glfw3.h>

#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"

#include "ui/ui_desktop.h"
#include "ui/vr_ui.h"
#include "ui/devices_window.h"
#include "media/media_player.h"
#include "media/image_viewer.h"
#include "media/manga_scene_renderer.h"
#include "media/video_format.h"
#include "media/vr_session.h"

namespace
{

    std::function<void(double)>* g_redraw_frame = nullptr;
    std::string g_imgui_ini_path;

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

        if (window)
        {

            glfwSetWindowRefreshCallback(window, nullptr);
            glfwMakeContextCurrent(window);
        }

        g_redraw_frame = nullptr;

        run_shutdown_stage("Update checker", [] { update_service::shutdown(); });
        run_shutdown_stage("Depth page inference", [] { depth_inference_shutdown(); });
        run_shutdown_stage("Depth model installer", [] { depth_installer_shutdown(); });
        run_shutdown_stage("Browser view", [] { browser_view_shutdown(); });
        run_shutdown_stage("Live position input", [] { live_input::shutdown(); });
        run_shutdown_stage("Buttplug server", []
        {

            buttplug_server::set_callbacks({});
            buttplug_server::stop();
        });

        run_shutdown_stage("Chrome DevTools worker", [] { cdp_client_stop(); });
        run_shutdown_stage("Chrome process cleanup", [] { chrome_launcher_shutdown(); });

        run_shutdown_stage("VR UI", [] { vr_ui_shutdown(); });
        run_shutdown_stage("OpenXR session", [] { vr_session_shutdown(); });
        run_shutdown_stage("Script playback", [] { script_playback_shutdown(); });
        run_shutdown_stage("Manga 2.5D scene renderer", [] { manga_scene_renderer_shutdown(); });
        run_shutdown_stage("Image viewer", [] { image_viewer_shutdown(); });
        run_shutdown_stage("Manga image cache", [] { browser_view_clear_manga_cache(); });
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

        app_log("app", "Shutdown sequence complete");
        app_log_flush();
        app_log_shutdown();
    }

}

int app_run(void)
{

    const bool paths_ready = app_paths::initialize();

    if (!glfwInit())
    {

        std::fprintf(stderr, "Failed to initialize GLFW.\n");
        return 1;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);

    const std::string window_title = "Tri_Player " TRI_PLAYER_VERSION_STRING;
    GLFWwindow* window = glfwCreateWindow(1280, 800, window_title.c_str(), nullptr, nullptr);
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
    g_imgui_ini_path = app_paths::path_to_utf8(app_paths::user_data_file("imgui.ini"));
    ImGui::GetIO().IniFilename = g_imgui_ini_path.c_str();
    ImGui::StyleColorsDark();

    ui_apply_style();

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    const std::string log_path = app_paths::path_to_utf8(
        app_paths::user_data_file("tri_player.log"));
    app_log_init(log_path.c_str());
    if (!paths_ready)
    {

        std::fprintf(stderr, "Could not create the Tri_Player user-data directory.\n");
    }
    app_log("app", "Tri_Player version %s, channel %s, release tag %s",
            TRI_PLAYER_VERSION_STRING, TRI_PLAYER_CHANNEL_STRING,
            TRI_PLAYER_RELEASE_TAG_STRING[0] ? TRI_PLAYER_RELEASE_TAG_STRING : "(none)");
    const std::string executable_directory = app_paths::path_to_utf8(
        app_paths::executable_directory());
    const std::string user_data_directory = app_paths::path_to_utf8(
        app_paths::user_data_directory());
    app_log("app", "Executable directory: %s", executable_directory.c_str());
    app_log("app", "User-data directory: %s (initialization %s)",
            user_data_directory.c_str(), paths_ready ? "ready" : "failed");
    update_service::initialize();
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

        browser_capture_update();

        vr_ui_render();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ui_desktop_apply_scale();
        ImGui::NewFrame();

        section_start = std::chrono::steady_clock::now();
        ui_desktop_render(window);
        browser_view_update();
        ui_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - section_start).count();

        int source_width = 0;
        int source_height = 0;
        const ImageViewerState& image_state = image_viewer_get_state();
        const DepthInferenceSnapshot depth_state = depth_inference_get_snapshot();
        static std::filesystem::path last_auto_depth_scene_input;
        if (!depth_state.enabled || !image_state.loaded)
        {

            last_auto_depth_scene_input.clear();
        }
        else if (depth_state.running && depth_state.input_path == image_state.path)
        {

            last_auto_depth_scene_input.clear();
        }
        else if (depth_state.completed && !depth_state.running &&
                 depth_state.input_path == image_state.path &&
                 !depth_state.output_path.empty() &&
                 last_auto_depth_scene_input != image_state.path)
        {

            last_auto_depth_scene_input = image_state.path;
            if (manga_scene_renderer_open(image_state.path, depth_state.output_path))
            {

                app_log("manga-scene", "Automatically promoted local image to 2.5D after depth inference: '%ls'",
                        image_state.path.c_str());
            }
            else
            {

                app_log("manga-scene", "Depth map completed but the 2.5D scene could not be prepared for '%ls'",
                        image_state.path.c_str());
            }
        }
        const unsigned int source_texture = image_state.loaded
            ? image_state.texture
            : media_player_get_source_texture(&source_width, &source_height);
        if (image_state.loaded)
        {
            source_width = image_state.width;
            source_height = image_state.height;
        }
        VideoFormat source_format = video_format_get();
        if (image_state.loaded)
        {
            source_format.projection = VrProjection::Perspective;
            source_format.stereo = VrStereo::Mono;
            source_format.aspect = VrAspect::Auto;
            source_format.fov_degrees = 0;
            source_format.pixel_aspect_ratio = 1.0;
            source_format.stereo_horizontal_offset = 0.0;
            source_format.stereo_swap_eyes = false;
        }
        vr_session_render_frame(source_texture, source_width, source_height, source_format,
                                image_state.loaded);

        static bool previous_xr_running = false;
        const bool xr_running = vr_session_is_running();

        media_player_set_vr_preview_suppressed(xr_running);
        if (xr_running != previous_xr_running)
        {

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

        if (glfwWindowShouldClose(window))
        {

            break;
        }

        const double poll_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - poll_start).count();
        draw_frame(poll_ms);
        if (update_service::install_handoff_requested())
        {
            glfwSetWindowShouldClose(window, GLFW_TRUE);
        }
    }

    app_log("app", "Main loop stopping; orderly shutdown requested");
    shutdown_application(window);
    return 0;
}
