/*
 * Tri_Player - Main desktop interface.
 *
 * Implements the primary desktop ImGui experience, including the playback
 * controls, menus, settings, file explorer, Browser integration, help/legal
 * views, and shared UI elements used by the VR panel.
 *
 * VR BROWSER OVERLAY
 * ------------------
 * The Browser header and page content share one ImGui window. The browser viewport is
 * clipped to its child region below the header so webpage frames cannot cover application controls.
 *
 * WEBXR HANDOFF
 * -------------
 * WebXR request/end events are consumed on the render thread so OpenXR session
 * shutdown and restoration remain on the thread that owns the graphics context.
 *
 * Notes:
 * - UI state and drawing are coordinated from the application/render thread.
 * - Keep calls into media, browser, device, and VR subsystems at their existing
 *   UI integration points rather than duplicating subsystem logic here.
 */
#include "ui_desktop.h"
#include "app/app_paths.h"
#include "ai/depth_installer.h"
#include "ai/depth_inference.h"
#include "browser/browser_view.h"
#include "browser/cdp_client.h"
#include "devices_window.h"
#include "app/script_playback.h"
#include "update/update_service.h"
#include "core/log.h"
#include "devices/keon2/keon2_engine.h"
#include "devices/powerblow/powerblow_engine.h"
#include "devices/powershot/powershot_engine.h"

#include "imgui.h"
#include "media/media_player.h"
#include "media/image_viewer.h"
#include "media/manga_scene_renderer.h"
#include "media/video_format.h"
#include "media/thumbnail_video_analysis.h"
#include "media/vr_session.h"
#include "media/vr_preview.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <wincodec.h>
#include <shobjidl.h>
#include <wrl/client.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")

namespace
{

    template <typename Value, typename DrawSlider>
    bool slider_with_progress(Value* value, Value minimum, Value maximum,
                              DrawSlider draw_slider)
    {

        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        ImDrawListSplitter splitter;
        const ImVec2 frame_min = ImGui::GetCursorScreenPos();
        const ImVec2 frame_max(frame_min.x + ImGui::CalcItemWidth(),
                               frame_min.y + ImGui::GetFrameHeight());
        const float frame_rounding = ImGui::GetStyle().FrameRounding;

        splitter.Split(draw_list, 2);
        splitter.SetCurrentChannel(draw_list, 1);

        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        const bool changed = draw_slider();
        ImGui::PopStyleColor(3);

        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        const ImGuiCol frame_color_index = active ? ImGuiCol_FrameBgActive
            : hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg;
        const ImU32 frame_color = ImGui::GetColorU32(frame_color_index);
        const float range = static_cast<float>(maximum) - static_cast<float>(minimum);
        const float fraction = range > 0.0f
            ? std::clamp((static_cast<float>(*value) - static_cast<float>(minimum)) / range,
                         0.0f, 1.0f)
            : 0.0f;

        splitter.SetCurrentChannel(draw_list, 0);
        draw_list->AddRectFilled(frame_min, frame_max, frame_color, frame_rounding);

        if (fraction > 0.0f)
        {

            const ImVec2 fill_max(frame_min.x + (frame_max.x - frame_min.x) * fraction,
                                  frame_max.y);
            const float fill_alpha = active ? 0.96f : 0.84f;
            const ImU32 fill_color = ImGui::GetColorU32(
                ImVec4(0.28f, 0.42f, 0.51f, fill_alpha));
            const ImDrawFlags fill_rounding_flags = fraction >= 1.0f
                ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersLeft;
            draw_list->AddRectFilled(frame_min, fill_max, fill_color,
                                     frame_rounding, fill_rounding_flags);
        }

        splitter.Merge(draw_list);
        return changed;
    }

    bool slider_int_with_progress(const char* label, int* value, int minimum,
                                  int maximum, const char* format)
    {

        return slider_with_progress(value, minimum, maximum, [&]()
        {

            return ImGui::SliderInt(label, value, minimum, maximum, format);
        });
    }

    bool slider_float_with_progress(const char* label, float* value, float minimum,
                                    float maximum, const char* format)
    {

        return slider_with_progress(value, minimum, maximum, [&]()
        {

            return ImGui::SliderFloat(label, value, minimum, maximum, format);
        });
    }

    bool g_request_device_modal = false;
    bool g_device_modal_open = false;
    bool g_request_file_explorer = false;
    bool g_file_explorer_open = false;
    bool g_explorer_images_mode = false;
    bool g_explorer_directory_has_images = false;
    bool g_fullscreen = false;
    int g_windowed_x = 100;
    int g_windowed_y = 100;
    int g_windowed_width = 1280;
    int g_windowed_height = 800;
    float g_top_visibility = 1.0f;
    float g_bottom_visibility = 1.0f;
    float g_vr_preview_yaw = 0.0f;
    float g_vr_preview_pitch = 0.0f;
    float g_vr_preview_camera_fov = 90.0f;
    float g_desktop_image_zoom = 1.0f;
    ImVec2 g_desktop_image_pan(0.0f, 0.0f);
    bool g_desktop_image_dragging = false;
    std::filesystem::path g_desktop_image_zoom_path;
    bool g_video_settings_open = false;
    bool g_request_video_settings_popup = false;
    float g_previous_volume = 1.0f;
    bool g_timeline_dragging = false;
    GLFWwindow* g_main_window = nullptr;
    bool g_browser_fullscreen_decorations_saved = false;
    int g_browser_previous_decorated = GLFW_TRUE;
    bool g_browser_fullscreen_geometry_saved = false;
    bool g_browser_fullscreen_previous_maximized = false;
    bool g_browser_fullscreen_was_native_fullscreen = false;
    int g_browser_fullscreen_previous_x = 100;
    int g_browser_fullscreen_previous_y = 100;
    int g_browser_fullscreen_previous_width = 1280;
    int g_browser_fullscreen_previous_height = 800;
    bool g_drawing_vr_panel = false;
    bool g_drawing_vr_playback_bar = false;
    bool g_webxr_suspended = false;
    bool g_vr_panel_play_requested = false;
    bool g_vr_ar_settings_open = false;
    char g_vr_ar_sample_status[192] = "See Through is active. Select background areas to make colors inside the media transparent.";
    bool g_vr_ar_sample_mode_active = false;
    int g_vr_ar_sample_count = 0;
    float g_vr_ar_pending_samples[3][3] = {};
    float g_vr_ar_pending_sample_radii[3] = {};

    constexpr float kVrPlaybackUiScale = 1.20f;
    constexpr float kVrPlaybackBottomPadding = 30.0f;
    constexpr float kMinGuiScale = 0.75f;
    constexpr float kMaxGuiScale = 3.00f;

    float g_gui_scale = 1.0f;
    int g_gui_scale_slider_percent = 100;
    float g_gui_scale_wheel_accumulator = 0.0f;
    bool g_gui_scale_slider_was_active = false;
    float g_gui_scale_previous = 1.0f;
    bool g_gui_scale_confirmation_pending = false;
    bool g_gui_scale_confirmation_open_requested = false;
    float g_applied_gui_scale = 0.0f;
    bool g_base_style_valid = false;
    ImGuiStyle g_base_style;

    enum class VrPanelPage
    {

        Closed,
        MainMenu,
        VideoSettings,
        Browser
    };


    VrPanelPage g_vr_panel_page = VrPanelPage::Closed;
    ImVec2 g_vr_main_menu_bookmarks_scroll_min(0.0f, 0.0f);
    ImVec2 g_vr_main_menu_bookmarks_scroll_max(0.0f, 0.0f);
    bool g_vr_main_menu_bookmarks_scroll_area_valid = false;
    bool g_vr_explorer_initialized = false;
    bool g_help_open = false;
    bool g_help_open_requested = false;
    bool g_license_open = false;
    bool g_license_open_requested = false;
    bool g_update_open = false;
    bool g_update_open_requested = false;
    bool g_update_install_confirm = false;

    std::vector<MediaAudioOutput> g_audio_outputs;
    std::string g_selected_audio_output = "auto";

    bool g_audio_outputs_loaded = false;

    VrChromaKeySettings g_chroma_key_settings;
    GLFWmonitor* monitor_for_window(GLFWwindow* window);

    void sync_browser_fullscreen_window_decorations(GLFWwindow* window)
    {

        if (!window)
        {

            return;
        }

        const bool browser_immersive = browser_view_is_panel_visible() &&
            browser_view_is_page_fullscreen() && !vr_session_is_running();

        if (browser_immersive && !g_browser_fullscreen_decorations_saved)
        {

            g_browser_previous_decorated = glfwGetWindowAttrib(window, GLFW_DECORATED);
            g_browser_fullscreen_was_native_fullscreen = (g_fullscreen || glfwGetWindowMonitor(window) != nullptr);
            g_browser_fullscreen_previous_maximized =
                glfwGetWindowAttrib(window, GLFW_MAXIMIZED) == GLFW_TRUE;

            GLFWmonitor* monitor = monitor_for_window(window);

            if (!g_browser_fullscreen_was_native_fullscreen)
            {
                if (g_browser_fullscreen_previous_maximized)
                {

                    glfwRestoreWindow(window);
                }
                else
                {

                    glfwGetWindowPos(window, &g_browser_fullscreen_previous_x,
                                    &g_browser_fullscreen_previous_y);
                    glfwGetWindowSize(window, &g_browser_fullscreen_previous_width,
                                    &g_browser_fullscreen_previous_height);
                }

                g_browser_fullscreen_geometry_saved = true;
            }
            else
            {

                g_browser_fullscreen_geometry_saved = false;
            }

            glfwSetWindowAttrib(window, GLFW_DECORATED, GLFW_FALSE);

            if (g_browser_fullscreen_geometry_saved && monitor)
            {
                int monitor_x = 0;
                int monitor_y = 0;

                glfwGetMonitorPos(monitor, &monitor_x, &monitor_y);
                const GLFWvidmode* mode = glfwGetVideoMode(monitor);
                
                if (mode && mode->width > 0 && mode->height > 0)
                {

                    glfwSetWindowPos(window, monitor_x, monitor_y);
                    glfwSetWindowSize(window, mode->width, mode->height);

                    const char* monitor_name = glfwGetMonitorName(monitor);
                    app_log("ui", "Browser immersive fullscreen expanded to monitor %s (%dx%d)",
                            monitor_name ? monitor_name : "unknown", mode->width, mode->height);
                }
            }

            g_browser_fullscreen_decorations_saved = true;
        }
        else if (!browser_immersive && g_browser_fullscreen_decorations_saved)
        {

            glfwSetWindowAttrib(window, GLFW_DECORATED,
                                g_browser_previous_decorated ? GLFW_TRUE : GLFW_FALSE);

            if (g_browser_fullscreen_geometry_saved && !g_browser_fullscreen_was_native_fullscreen)
            {

                if (g_browser_fullscreen_previous_maximized)
                {

                    glfwMaximizeWindow(window);
                }
                else
                {

                    glfwSetWindowPos(window, g_browser_fullscreen_previous_x,
                                    g_browser_fullscreen_previous_y);
                    glfwSetWindowSize(window, g_browser_fullscreen_previous_width,
                                    g_browser_fullscreen_previous_height);
                }
            }

            g_browser_fullscreen_geometry_saved = false;
            g_browser_fullscreen_was_native_fullscreen = false;
            g_browser_fullscreen_decorations_saved = false;
        }
    }

    void update_desktop_fullscreen_cursor(GLFWwindow* window)
    {

        if (!window)
        {

            return;
        }

        ImGuiIO& io = ImGui::GetIO();
        const bool fullscreen_playback = !vr_session_is_running() &&
            (g_fullscreen || (browser_view_is_panel_visible() && browser_view_is_page_fullscreen()));
        const bool window_focused = glfwGetWindowAttrib(window, GLFW_FOCUSED) == GLFW_TRUE;

        static GLFWwindow* tracked_window = nullptr;
        static bool software_cursor_active = false;
        static bool have_previous_position = false;
        static ImVec2 previous_position(0.0f, 0.0f);
        static double last_movement_time = 0.0;

        if (!fullscreen_playback || !window_focused)
        {

            if (software_cursor_active)
            {

                io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
                glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
                software_cursor_active = false;
            }

            tracked_window = nullptr;
            have_previous_position = false;

            return;
        }

        const double now = glfwGetTime();
        if (tracked_window != window)
        {

            tracked_window = window;
            have_previous_position = false;
            last_movement_time = now;
        }

        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        
        if (!software_cursor_active || glfwGetInputMode(window, GLFW_CURSOR) != GLFW_CURSOR_HIDDEN)
        {

            glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
            software_cursor_active = true;
        }

        if (!ImGui::IsMousePosValid(&io.MousePos))
        {

            have_previous_position = false;

            return;
        }

        const bool moved = !have_previous_position ||
            std::fabs(io.MousePos.x - previous_position.x) > 0.01f ||
            std::fabs(io.MousePos.y - previous_position.y) > 0.01f;
        previous_position = io.MousePos;
        have_previous_position = true;

        if (moved)
        {

            last_movement_time = now;
        }

        if (now - last_movement_time < 1.0)
        {

            const ImVec2 p = io.MousePos;

            ImVec2 cursor_points[7] = {
                ImVec2(p.x + 19.0f, p.y + 15.0f),
                ImVec2(p.x + 10.0f, p.y + 15.0f),
                ImVec2(p.x + 14.0f, p.y + 25.0f),
                ImVec2(p.x + 10.0f, p.y + 27.0f),
                ImVec2(p.x + 6.0f,  p.y + 17.0f),
                ImVec2(p.x,          p.y + 23.0f),
                ImVec2(p.x,          p.y)
            };
            ImVec2 shadow_points[7];
            for (int i = 0; i < 7; ++i)
            {

                shadow_points[i] = ImVec2(cursor_points[i].x + 1.25f,
                                        cursor_points[i].y + 1.25f);
            }

            ImDrawList* foreground = ImGui::GetForegroundDrawList();
            foreground->AddConcavePolyFilled(shadow_points, 7, IM_COL32(0, 0, 0, 150));
            foreground->AddConcavePolyFilled(cursor_points, 7, IM_COL32(255, 255, 255, 255));
            foreground->AddPolyline(cursor_points, 7, IM_COL32(12, 14, 18, 255),
                                    ImDrawFlags_Closed, 1.5f);
        }
    }

    void refresh_audio_outputs(void)
    {

        g_audio_outputs = media_player_get_audio_outputs();
        g_selected_audio_output = media_player_get_audio_output();
        if (g_selected_audio_output.empty()) g_selected_audio_output = "auto";
        if (std::none_of(g_audio_outputs.begin(), g_audio_outputs.end(), [](const MediaAudioOutput& item) {
                return item.name == "auto";
            }))
        {

            g_audio_outputs.insert(g_audio_outputs.begin(), {"auto", "System default"});
        }

        g_audio_outputs_loaded = true;
    }

    void ensure_audio_outputs_loaded(void)
    {

        if (!g_audio_outputs_loaded) refresh_audio_outputs();
    }

    std::string audio_output_display_name(const MediaAudioOutput& output)
    {

        if (output.name == "auto") return "System default (Auto)";
        return output.description.empty() ? output.name : output.description;
    }

    std::string media_track_language_name(const std::string& language)
    {

        std::string code = language;
        std::transform(code.begin(), code.end(), code.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        const size_t separator = code.find_first_of("-_");
        if (separator != std::string::npos) code.resize(separator);

        if (code == "en" || code == "eng") return "English";
        if (code == "ja" || code == "jpn") return "Japanese";
        if (code == "es" || code == "spa") return "Spanish";
        if (code == "fr" || code == "fra" || code == "fre") return "French";
        if (code == "de" || code == "deu" || code == "ger") return "German";
        if (code == "it" || code == "ita") return "Italian";
        if (code == "zh" || code == "zho" || code == "chi") return "Chinese";
        if (code == "ko" || code == "kor") return "Korean";
        if (code == "ru" || code == "rus") return "Russian";
        if (code == "pt" || code == "por") return "Portuguese";
        if (code == "nl" || code == "nld" || code == "dut") return "Dutch";
        if (code == "hu" || code == "hun") return "Hungarian";
        if (code == "pl" || code == "pol") return "Polish";
        if (code == "sv" || code == "swe") return "Swedish";
        if (code == "da" || code == "dan") return "Danish";
        if (code == "no" || code == "nor") return "Norwegian";
        if (code == "fi" || code == "fin") return "Finnish";
        if (code == "cs" || code == "ces" || code == "cze") return "Czech";
        if (code == "el" || code == "ell" || code == "gre") return "Greek";
        if (code == "ar" || code == "ara") return "Arabic";
        if (code == "tr" || code == "tur") return "Turkish";
        if (code == "he" || code == "heb") return "Hebrew";
        if (code == "uk" || code == "ukr") return "Ukrainian";
        if (code.empty() || code == "und") return "Unknown language";
        return language;
    }

    std::string media_track_sample_rate_label(int sample_rate)
    {

        if (sample_rate <= 0) return {};
        char label[32] = {};
        if (sample_rate % 1000 == 0)
        {

            std::snprintf(label, sizeof(label), "%d kHz", sample_rate / 1000);
        }
        else
        {

            std::snprintf(label, sizeof(label), "%.1f kHz", static_cast<double>(sample_rate) / 1000.0);
        }
        return label;
    }

    std::string audio_track_display_name(const MediaTrack& track)
    {

        std::string label = media_track_language_name(track.language);
        if (!track.title.empty()) label += " — " + track.title;

        const std::string codec = !track.codec_description.empty()
            ? track.codec_description : track.codec;
        if (!codec.empty()) label += " · " + codec;
        if (!track.channel_layout.empty())
        {

            label += " · " + track.channel_layout;
        }
        else if (track.channel_count > 0)
        {

            label += " · " + std::to_string(track.channel_count) + " ch";
        }

        const std::string sample_rate = media_track_sample_rate_label(track.sample_rate);
        if (!sample_rate.empty()) label += " · " + sample_rate;
        if (track.default_track) label += " · Default";
        return label;
    }

    std::string subtitle_track_display_name(const MediaTrack& track)
    {

        std::string label = media_track_language_name(track.language);
        if (!track.title.empty()) label += " — " + track.title;
        const std::string codec = !track.codec_description.empty()
            ? track.codec_description : track.codec;
        if (!codec.empty()) label += " · " + codec;
        if (track.forced) label += " · Forced";
        if (track.hearing_impaired) label += " · SDH/CC";
        if (track.external) label += " · External";
        if (track.default_track) label += " · Default";
        return label;
    }

    float ui_scale_for_current_context(float value)
    {

        const float context_scale = g_drawing_vr_panel
            ? (g_drawing_vr_playback_bar ? kVrPlaybackUiScale : 1.0f)
            : g_gui_scale;
        return value * context_scale;
    }

    void add_playback_bar_text(ImDrawList* draw_list, const ImVec2& position,
                               ImU32 color, const char* text)
    {

        if (g_drawing_vr_playback_bar)
        {

            draw_list->AddText(ImGui::GetFont(), ImGui::GetFontSize(), position, color, text);
        }
        else
        {

            draw_list->AddText(position, color, text);
        }
    }

    void request_gui_scale_change(float requested_scale)
    {

        const float next_scale = std::clamp(requested_scale, kMinGuiScale, kMaxGuiScale);
        if (std::fabs(next_scale - g_gui_scale) < 0.001f)
        {

            g_gui_scale_slider_percent = static_cast<int>(std::lround(g_gui_scale * 100.0f));
            return;
        }

        g_gui_scale_previous = g_gui_scale;
        g_gui_scale = next_scale;
        g_gui_scale_confirmation_pending = true;
        g_gui_scale_confirmation_open_requested = true;
    }

    void handle_gui_scale_wheel_shortcut(GLFWwindow* window, ImGuiIO& io)
    {
        const bool shortcut_available = window != nullptr &&
            glfwGetWindowAttrib(window, GLFW_FOCUSED) == GLFW_TRUE &&
            !vr_session_is_running() && io.KeyCtrl && !io.WantTextInput &&
            !browser_view_has_input_focus();
        if (!shortcut_available)
        {

            g_gui_scale_wheel_accumulator = 0.0f;
            return;
        }

        if (io.MouseWheel == 0.0f)
        {

            return;
        }

        const float wheel_delta = io.MouseWheel;
        io.MouseWheel = 0.0f;

        if (g_gui_scale_confirmation_pending)
        {

            g_gui_scale_wheel_accumulator = 0.0f;

            return;
        }

        g_gui_scale_wheel_accumulator += wheel_delta;
        const int wheel_steps = static_cast<int>(g_gui_scale_wheel_accumulator);
        
        if (wheel_steps == 0)
        {

            return;
        }

        g_gui_scale_wheel_accumulator -= static_cast<float>(wheel_steps);

        const int current_percent = static_cast<int>(std::lround(g_gui_scale * 100.0f));
        constexpr int step_percent = 5;
        const int target_percent = std::clamp(current_percent + wheel_steps * step_percent,
                                            static_cast<int>(kMinGuiScale * 100.0f),
                                            static_cast<int>(kMaxGuiScale * 100.0f));
        if (target_percent == current_percent)
        {

            g_gui_scale_wheel_accumulator = 0.0f;

            return;
        }

        g_gui_scale = static_cast<float>(target_percent) / 100.0f;
        g_gui_scale_slider_percent = target_percent;
        g_gui_scale_slider_was_active = false;
        g_video_settings_open = true;
        g_request_video_settings_popup = true;
    }

    void set_audio_output_from_settings(const MediaAudioOutput& output)
    {

        if (media_player_set_audio_output(output.name))
        {

            g_selected_audio_output = output.name;
        }
    }

    GLFWmonitor* monitor_for_window(GLFWwindow* window)
    {

        int window_x = 0;
        int window_y = 0;
        int window_width = 0;
        int window_height = 0;

        glfwGetWindowPos(window, &window_x, &window_y);
        glfwGetWindowSize(window, &window_width, &window_height);

        int monitor_count = 0;

        GLFWmonitor** monitors = glfwGetMonitors(&monitor_count);

        if (!monitors || monitor_count <= 0)
        {

            return glfwGetPrimaryMonitor();
        }

        const double center_x = static_cast<double>(window_x) + window_width * 0.5;
        const double center_y = static_cast<double>(window_y) + window_height * 0.5;

        GLFWmonitor* best_monitor = nullptr;
        long long best_overlap_area = -1;
        bool best_contains_center = false;
        GLFWmonitor* nearest_monitor = nullptr;
        double nearest_distance_squared = std::numeric_limits<double>::max();

        for (int i = 0; i < monitor_count; ++i)
        {

            GLFWmonitor* candidate = monitors[i];

            int monitor_x = 0;
            int monitor_y = 0;
            int monitor_width = 0;
            int monitor_height = 0;
            glfwGetMonitorWorkarea(candidate, &monitor_x, &monitor_y,
                                &monitor_width, &monitor_height);

            if (monitor_width <= 0 || monitor_height <= 0)
            {

                glfwGetMonitorPos(candidate, &monitor_x, &monitor_y);
                const GLFWvidmode* candidate_mode = glfwGetVideoMode(candidate);
                
                if (!candidate_mode)
                {

                    continue;
                }

                monitor_width = candidate_mode->width;
                monitor_height = candidate_mode->height;
            }

            const long long overlap_width = std::max(0LL,
                std::min(static_cast<long long>(window_x) + window_width,
                        static_cast<long long>(monitor_x) + monitor_width) -
                std::max(static_cast<long long>(window_x), static_cast<long long>(monitor_x)));
            const long long overlap_height = std::max(0LL,
                std::min(static_cast<long long>(window_y) + window_height,
                        static_cast<long long>(monitor_y) + monitor_height) -
                std::max(static_cast<long long>(window_y), static_cast<long long>(monitor_y)));
            const long long overlap_area = overlap_width * overlap_height;
            const bool contains_center = center_x >= monitor_x &&
                center_x < static_cast<double>(monitor_x) + monitor_width &&
                center_y >= monitor_y &&
                center_y < static_cast<double>(monitor_y) + monitor_height;

            if (overlap_area > best_overlap_area ||
                (overlap_area == best_overlap_area && contains_center && !best_contains_center))
            {

                best_monitor = candidate;
                best_overlap_area = overlap_area;
                best_contains_center = contains_center;
            }

            const double nearest_x = std::clamp(center_x, static_cast<double>(monitor_x),
                                                static_cast<double>(monitor_x) + monitor_width);
            const double nearest_y = std::clamp(center_y, static_cast<double>(monitor_y),
                                                static_cast<double>(monitor_y) + monitor_height);
            const double dx = center_x - nearest_x;
            const double dy = center_y - nearest_y;
            const double distance_squared = dx * dx + dy * dy;

            if (distance_squared < nearest_distance_squared)
            {

                nearest_distance_squared = distance_squared;
                nearest_monitor = candidate;
            }
        }

        if (best_monitor && best_overlap_area > 0)
        {

            return best_monitor;
        }

        return nearest_monitor ? nearest_monitor : glfwGetPrimaryMonitor();
    }

    void set_fullscreen(GLFWwindow* window, bool enabled)
    {

        if (enabled == g_fullscreen)
        {

            return;
        }

        if (enabled)
        {

            glfwGetWindowPos(window, &g_windowed_x, &g_windowed_y);
            glfwGetWindowSize(window, &g_windowed_width, &g_windowed_height);

            GLFWmonitor* monitor = monitor_for_window(window);
            const GLFWvidmode* mode = monitor ? glfwGetVideoMode(monitor) : nullptr;
            if (monitor && mode)
            {

                glfwSetWindowMonitor(window, monitor, 0, 0, mode->width, mode->height, mode->refreshRate);
                g_fullscreen = true;
                const char* monitor_name = glfwGetMonitorName(monitor);
                app_log("ui", "Fullscreen target monitor: %s (%dx%d)",
                        monitor_name ? monitor_name : "unknown", mode->width, mode->height);
            }
        }
        else
        {

            glfwSetWindowMonitor(window, nullptr, g_windowed_x, g_windowed_y,
                                g_windowed_width, g_windowed_height, 0);
            g_fullscreen = false;
        }
    }

    GLuint load_png_texture(const std::filesystem::path& path);
    std::filesystem::path find_resource_directory(void);

    struct PlayerIcons
    {

        GLuint logo_banner = 0;
        GLuint back = 0;
        GLuint backwards = 0;
        GLuint bookmark_off = 0;
        GLuint bookmarked = 0;
        GLuint browser_back = 0;
        GLuint browser_forward = 0;
        GLuint browser_refresh = 0;
        GLuint folder = 0;
        GLuint forward = 0;
        GLuint mute = 0;
        GLuint pause = 0;
        GLuint play = 0;
        GLuint power = 0;
        GLuint script = 0;
        GLuint speakers = 0;
        GLuint powershot_debug_left = 0;
        GLuint powershot_debug_right = 0;
        GLuint powershot_debug_off = 0;
        GLuint battery_full = 0;
        GLuint battery_quarter = 0;
        GLuint battery_low = 0;
        GLuint battery_empty = 0;
    };

    PlayerIcons g_icons;

    GLuint battery_icon_for_level(int battery)
    {

        if (battery >= 80)
            return g_icons.battery_full;
        if (battery >= 50)
            return g_icons.battery_quarter;
        if (battery >= 20)
            return g_icons.battery_low;
        return g_icons.battery_empty;
    }

    void save_keon2_position_range(int minimum, int maximum)
    {

        std::ofstream file(app_paths::user_data_file("keon2_position_range.ini"),
                           std::ios::trunc);
        if (file)
        {

            file << minimum << ' ' << maximum << '\n';
        }
    }

    bool draw_keon2_position_range_slider(int* minimum, int* maximum,
                                           float width, bool* released)
    {

        const float height = ui_scale_for_current_context(30.0f);
        ImGui::InvisibleButton("##Keon2PositionRange", ImVec2(width, height));

        const ImVec2 item_min = ImGui::GetItemRectMin();
        const ImVec2 item_max = ImGui::GetItemRectMax();
        const ImVec2 label_size = ImGui::CalcTextSize("Limit: ");
        const float label_padding = ui_scale_for_current_context(6.0f);
        const float track_gap = ui_scale_for_current_context(8.0f);
        const float handle_radius = ui_scale_for_current_context(6.0f);
        const float track_left = item_min.x + label_padding + label_size.x + track_gap;
        const float track_right = item_max.x - handle_radius - ui_scale_for_current_context(5.0f);
        const float track_y = item_min.y + height * 0.5f;
        const float initial_minimum_x = track_left + (track_right - track_left) *
            (static_cast<float>(*minimum) / 100.0f);
        const float initial_maximum_x = track_left + (track_right - track_left) *
            (static_cast<float>(*maximum) / 100.0f);

        static int active_handle = -1;
        static bool changed_during_interaction = false;
        bool changed = false;

        if (ImGui::IsItemActivated())
        {

            const float mouse_x = ImGui::GetIO().MousePos.x;
            active_handle = std::fabs(mouse_x - initial_minimum_x) <=
                std::fabs(mouse_x - initial_maximum_x) ? 0 : 1;
        }

        if (ImGui::IsItemActive() && active_handle >= 0 &&
            ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {

            const float track_width = std::max(1.0f, track_right - track_left);
            const float fraction = std::clamp(
                (ImGui::GetIO().MousePos.x - track_left) / track_width, 0.0f, 1.0f);
            const int next_value = static_cast<int>(std::lround(fraction * 100.0f));

            if (active_handle == 0)
            {

                const int next_minimum = std::clamp(next_value, 0, std::min(98, *maximum - 1));
                if (next_minimum != *minimum)
                {

                    *minimum = next_minimum;
                    changed = true;
                }
            }
            else
            {

                const int next_maximum = std::clamp(next_value, *minimum + 1, 100);
                if (next_maximum != *maximum)
                {

                    *maximum = next_maximum;
                    changed = true;
                }
            }
        }

        if (changed)
        {

            changed_during_interaction = true;
        }

        if (ImGui::IsItemDeactivated())
        {

            if (released) *released = changed_during_interaction;
            changed_during_interaction = false;
            active_handle = -1;
        }
        else if (released)
        {

            *released = false;
        }

        const float minimum_x = track_left + (track_right - track_left) *
            (static_cast<float>(*minimum) / 100.0f);
        const float maximum_x = track_left + (track_right - track_left) *
            (static_cast<float>(*maximum) / 100.0f);
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        const ImGuiCol background_index = ImGui::IsItemActive() ? ImGuiCol_FrameBgActive
            : ImGui::IsItemHovered() ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg;
        ImVec4 background_color = ImGui::GetStyle().Colors[background_index];
        background_color.w *= 0.78f;
        draw_list->AddRectFilled(item_min, item_max,
                                 ImGui::GetColorU32(background_color),
                                 ui_scale_for_current_context(6.0f));

        add_playback_bar_text(draw_list,
            ImVec2(item_min.x + label_padding,
                   item_min.y + (height - label_size.y) * 0.5f),
            IM_COL32(210, 220, 229, 255), "Limit: ");

        if (ImGui::IsItemActive() && active_handle >= 0)
        {

            char range_text[32] = {};
            std::snprintf(range_text, sizeof(range_text), "%d%% - %d%%", *minimum, *maximum);
            const float range_font_size = ui_scale_for_current_context(9.0f);
            const ImVec2 range_text_size = ImGui::GetFont()->CalcTextSizeA(
                range_font_size, std::numeric_limits<float>::max(), 0.0f, range_text);
            draw_list->AddText(ImGui::GetFont(), range_font_size,
                ImVec2((track_left + track_right - range_text_size.x) * 0.5f,
                       item_min.y + ui_scale_for_current_context(1.0f)),
                IM_COL32(228, 235, 241, 255), range_text);
        }

        const float track_half_height = ui_scale_for_current_context(3.0f);
        draw_list->AddRectFilled(ImVec2(track_left, track_y - track_half_height),
                                 ImVec2(track_right, track_y + track_half_height),
                                 IM_COL32(43, 53, 64, 255), track_half_height);
        draw_list->AddRectFilled(ImVec2(minimum_x, track_y - track_half_height),
                                 ImVec2(maximum_x, track_y + track_half_height),
                                 IM_COL32(73, 119, 148, 255), track_half_height);
        draw_list->AddCircleFilled(ImVec2(minimum_x, track_y), handle_radius,
                                   IM_COL32(190, 211, 225, 255));
        draw_list->AddCircleFilled(ImVec2(maximum_x, track_y), handle_radius,
                                   IM_COL32(190, 211, 225, 255));
        draw_list->AddCircle(ImVec2(minimum_x, track_y), handle_radius,
                             IM_COL32(28, 39, 49, 255), 0, ui_scale_for_current_context(1.5f));
        draw_list->AddCircle(ImVec2(maximum_x, track_y), handle_radius,
                             IM_COL32(28, 39, 49, 255), 0, ui_scale_for_current_context(1.5f));

        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip("Drag either handle to set the travel limits.");
        }

        return changed;
    }

    bool g_icons_loaded = false;
    bool g_wic_ready = false;

    std::filesystem::path find_resource_directory(void)
    {

        std::error_code error;
        const std::filesystem::path current = std::filesystem::current_path(error);
        std::array<std::filesystem::path, 8> candidates = {
            app_paths::resource_path("src/ui/res"),
            app_paths::resource_path("res"),
            app_paths::resource_path("ui/res"),
            current / "src" / "ui" / "res",
            current / ".." / "src" / "ui" / "res",
            current / ".." / ".." / "src" / "ui" / "res",
            current / "res",
            current / "ui" / "res"
        };

        for (const auto& candidate : candidates)
        {

            if (std::filesystem::exists(candidate / "play.png", error))
            {

                return candidate;
            }
        }


        return {};
    }

    GLuint load_png_texture(const std::filesystem::path& path)
    {

        if (!g_wic_ready)
        {

            const HRESULT init_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (FAILED(init_result) && init_result != RPC_E_CHANGED_MODE)
            {

                return 0;
            }

            g_wic_ready = true;
        }

        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(factory.GetAddressOf()));
        if (FAILED(result))
        {

            return 0;
        }

        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        result = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf());
        if (FAILED(result))
        {

            return 0;
        }

        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        result = decoder->GetFrame(0, frame.GetAddressOf());
        if (FAILED(result))
        {

            return 0;
        }

        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        result = factory->CreateFormatConverter(converter.GetAddressOf());
        if (FAILED(result))
        {

            return 0;
        }

        result = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                    WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom);
        if (FAILED(result))
        {

            return 0;
        }

        UINT image_width = 0;
        UINT image_height = 0;

        result = converter->GetSize(&image_width, &image_height);
        
        if (FAILED(result) || image_width == 0 || image_height == 0)
        {

            return 0;
        }

        const UINT stride = image_width * 4;
        std::vector<BYTE> pixels(static_cast<size_t>(stride) * image_height);
        result = converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data());
        
        if (FAILED(result))
        {

            return 0;
        }

        GLuint texture = 0;

        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(image_width),
                    static_cast<GLsizei>(image_height), 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glBindTexture(GL_TEXTURE_2D, 0);

        return texture;
    }

    void load_player_icons(void)
    {

        if (g_icons_loaded)
        {

            return;
        }

        g_icons_loaded = true;
        const std::filesystem::path resource_directory = find_resource_directory();

        if (resource_directory.empty())
        {

            return;
        }

        g_icons.logo_banner = load_png_texture(resource_directory / "Logo-Banner.png");
        g_icons.back = load_png_texture(resource_directory / "back.png");
        g_icons.backwards = load_png_texture(resource_directory / "backwards-10-seconds.png");
        g_icons.bookmark_off = load_png_texture(resource_directory / "bookmark-off.png");
        g_icons.bookmarked = load_png_texture(resource_directory / "bookmarked.png");
        g_icons.browser_back = load_png_texture(resource_directory / "back-arrow.png");
        g_icons.browser_forward = load_png_texture(resource_directory / "forward-arrow.png");
        g_icons.browser_refresh = load_png_texture(resource_directory / "refresh.png");
        g_icons.folder = load_png_texture(resource_directory / "folder.png");
        g_icons.forward = load_png_texture(resource_directory / "forward-10-seconds.png");
        g_icons.mute = load_png_texture(resource_directory / "mute-speakers.png");
        g_icons.pause = load_png_texture(resource_directory / "pause.png");
        g_icons.play = load_png_texture(resource_directory / "play.png");
        g_icons.power = load_png_texture(resource_directory / "power.png");
        g_icons.script = load_png_texture(resource_directory / "script.png");
        g_icons.speakers = load_png_texture(resource_directory / "speakers.png");
        g_icons.powershot_debug_left = load_png_texture(resource_directory / "debug_shot_left.png");
        g_icons.powershot_debug_right = load_png_texture(resource_directory / "debug_shot_right.png");
        g_icons.powershot_debug_off = load_png_texture(resource_directory / "debug_shot_off.png");
        g_icons.battery_full = load_png_texture(resource_directory / "battery-full.png");
        g_icons.battery_quarter = load_png_texture(resource_directory / "battery-quarter.png");
        g_icons.battery_low = load_png_texture(resource_directory / "battery-low.png");
        g_icons.battery_empty = load_png_texture(resource_directory / "battery-empty.png");
    }

    bool draw_icon_button(const char* id, GLuint texture, const char* fallback, float size)
    {

        const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
        const ImVec2 minimum = ImGui::GetItemRectMin();
        const ImVec2 maximum = ImGui::GetItemRectMax();
        ImDrawList* draw = ImGui::GetWindowDrawList();

        ImU32 background = IM_COL32(26, 34, 45, 220);

        if (ImGui::IsItemActive())
        {

            background = IM_COL32(55, 83, 112, 240);
        }
        else if (ImGui::IsItemHovered())
        {

            background = IM_COL32(42, 56, 73, 240);
        }
        draw->AddRectFilled(minimum, maximum, background, 6.0f);

        if (texture != 0)
        {

            const float inset = size * 0.20f;
            draw->AddImage((ImTextureID)(intptr_t)texture,
                        ImVec2(minimum.x + inset, minimum.y + inset),
                        ImVec2(maximum.x - inset, maximum.y - inset));
        }
        else if (fallback && fallback[0] != '\0')
        {

            const ImVec2 text_size = ImGui::CalcTextSize(fallback);
            const ImVec2 fallback_position(minimum.x + (size - text_size.x) * 0.5f,
                                           minimum.y + (size - text_size.y) * 0.5f);
            add_playback_bar_text(draw, fallback_position,
                                  IM_COL32(235, 240, 247, 255), fallback);
        }

        return clicked;
    }

    void format_clock_time(char* output, size_t output_size)
    {

        const std::time_t now = std::time(nullptr);
        std::tm local_time = {};
        localtime_s(&local_time, &now);
        std::strftime(output, output_size, "%I:%M %p", &local_time);
        
        if (output[0] == '0')
        {

            for (size_t i = 0; output[i] != '\0'; ++i)
            {

                output[i] = output[i + 1];
            }
        }
    }

    struct ExplorerEntry
    {

        std::filesystem::path path;
        std::string name;
        bool is_folder;
        bool is_image;
        bool has_funscript;
    };

    struct ExplorerThumb
    {

        GLuint texture = 0;
        UINT width = 0;
        UINT height = 0;
        ThumbnailVideoAnalysis analysis;
        bool analysis_available = false;
        bool failed = false;
    };

    struct ThumbResult
    {

        std::wstring path;
        std::vector<BYTE> pixels;
        UINT width = 0;
        UINT height = 0;
        ThumbnailVideoAnalysis analysis;
        bool analysis_available = false;
        std::string failure_reason;
    };

    struct ThumbWorker
    {

        std::mutex mutex;
        std::condition_variable wake;
        std::deque<std::wstring> jobs;
        std::deque<ThumbResult> results;
    };

    std::filesystem::path g_explorer_dir;
    std::vector<ExplorerEntry> g_explorer_entries;
    std::wstring g_explorer_selected;
    std::string g_explorer_message;
    std::vector<std::filesystem::path> g_explorer_drives;
    std::vector<std::filesystem::path> g_bookmarks;

    bool g_bookmarks_loaded = false;

    std::map<std::wstring, ExplorerThumb> g_explorer_thumbs;
    ThumbWorker* g_thumb_worker = nullptr;

    std::string to_utf8(const std::wstring& text)
    {

        if (text.empty())
        {

            return std::string();
        }

        const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                            nullptr, 0, nullptr, nullptr);
        std::string result(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                            result.data(), size, nullptr, nullptr);
        return result;
    }

    std::wstring from_utf8(const std::string& text)
    {

        if (text.empty())
        {

            return std::wstring();
        }

        const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
        std::wstring result(static_cast<size_t>(size), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), size);
        return result;
    }

    std::string website_bookmark_display_name(const BrowserBookmark& bookmark)
    {

        const std::string& url = bookmark.url;
        const size_t scheme_end = url.find("://");
        const size_t host_start = (scheme_end == std::string::npos) ? 0 : scheme_end + 3;
        const size_t host_end = url.find_first_of("/?#", host_start);
        std::string host = url.substr(host_start,
            host_end == std::string::npos ? std::string::npos : host_end - host_start);

        const size_t user_info_end = host.rfind('@');
        
        if (user_info_end != std::string::npos)
        {

            host.erase(0, user_info_end + 1);
        }

        if (host.rfind("www.", 0) == 0)
        {

            host.erase(0, 4);
        }
        
        std::transform(host.begin(), host.end(), host.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (!host.empty())
        {
            return host;
        }
        return bookmark.title.empty() ? bookmark.url : bookmark.title;
    }

    std::filesystem::path explorer_bookmarks_file(void)
    {

        return app_paths::user_data_file("bookmarks.txt");
    }

    int find_bookmark(const std::filesystem::path& dir)
    {

        for (size_t i = 0; i < g_bookmarks.size(); ++i)
        {

            if (_wcsicmp(g_bookmarks[i].c_str(), dir.c_str()) == 0)
            {

                return static_cast<int>(i);
            }
        }

        return -1;
    }

    bool bookmark_drive_available(const std::filesystem::path& dir)
    {

        const std::wstring root = dir.root_name().wstring();
        
        if (root.size() != 2 || root[1] != L':')
        {

            return true;
        }

        for (const auto& drive : g_explorer_drives)
        {

            if (_wcsicmp(drive.root_name().c_str(), root.c_str()) == 0)
            {

                return true;
            }
        }

        return false;
    }

    void load_bookmarks(void)
    {

        if (g_bookmarks_loaded)
        {

            return;
        }

        g_bookmarks_loaded = true;
        
        std::ifstream file(explorer_bookmarks_file());
        std::string line;
        
        while (std::getline(file, line))
        {

            if (!line.empty() && line.back() == '\r')
            {

                line.pop_back();
            }

            if (!line.empty())
            {

                g_bookmarks.push_back(std::filesystem::path(from_utf8(line)));
            }
        }
    }

    void save_bookmarks(void)
    {

        std::ofstream file(explorer_bookmarks_file(), std::ios::trunc);
        for (const auto& bookmark : g_bookmarks)
        {

            file << to_utf8(bookmark.wstring()) << "\n";
        }
    }

    void toggle_bookmark(const std::filesystem::path& dir)
    {

        const int index = find_bookmark(dir);
        
        if (index >= 0)
        {

            g_bookmarks.erase(g_bookmarks.begin() + index);
        }
        else
        {

            g_bookmarks.push_back(dir);
        }

        save_bookmarks();
    }

    void refresh_explorer_drives(void)
    {

        g_explorer_drives.clear();
        const DWORD mask = GetLogicalDrives();
        
        for (int i = 0; i < 26; ++i)
        {

            if ((mask & (1u << i)) == 0)
            {

                continue;
            }

            const wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
            const UINT type = GetDriveTypeW(root);
            
            if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN)
            {

                continue;
            }

            g_explorer_drives.push_back(std::filesystem::path(root));
        }
    }

    GLuint upload_rgba_texture(const BYTE* pixels, UINT width, UINT height)
    {

        GLuint texture = 0;

        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
                    static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glBindTexture(GL_TEXTURE_2D, 0);
        return texture;
    }

    ImVec2 get_texture_size(GLuint texture)
    {

        if (texture == 0)
        {

            return ImVec2(0.0f, 0.0f);
        }

        GLint width = 0;
        GLint height = 0;

        glBindTexture(GL_TEXTURE_2D, texture);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
        glBindTexture(GL_TEXTURE_2D, 0);

        return ImVec2(static_cast<float>(width), static_cast<float>(height));
    }

    ImVec2 fit_image(ImVec2 size, float max_width, float max_height)
    {

        if (size.x <= 0.0f || size.y <= 0.0f)
        {

            return ImVec2(0.0f, 0.0f);
        }

        const float scale = std::min(max_width / size.x, max_height / size.y);

        return ImVec2(size.x * scale, size.y * scale);
    }

    void thumbnail_worker_main(ThumbWorker* worker)
    {

        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        for (;;)
        {

            std::wstring path;
            {

                std::unique_lock<std::mutex> lock(worker->mutex);
                worker->wake.wait(lock, [worker] { return !worker->jobs.empty(); });
                path = worker->jobs.front();
                worker->jobs.pop_front();
            }

            ThumbResult result;
            result.path = path;

            Microsoft::WRL::ComPtr<IShellItemImageFactory> factory;
            const HRESULT create_result = SHCreateItemFromParsingName(
                path.c_str(), nullptr, IID_PPV_ARGS(factory.GetAddressOf()));
            if (FAILED(create_result))
            {

                char message[96] = {};
                std::snprintf(message, sizeof(message),
                              "SHCreateItemFromParsingName failed (HRESULT=0x%08lX)",
                              static_cast<unsigned long>(create_result));
                result.failure_reason = message;
            }
            else
            {

                HBITMAP bitmap = nullptr;
                const SIZE requested = {256, 256};
                const HRESULT image_result = factory->GetImage(
                    requested, SIIGBF_BIGGERSIZEOK | SIIGBF_THUMBNAILONLY, &bitmap);
                if (FAILED(image_result) || !bitmap)
                {

                    if (FAILED(image_result))
                    {

                        char message[96] = {};
                        std::snprintf(message, sizeof(message),
                                      "IShellItemImageFactory::GetImage failed (HRESULT=0x%08lX)",
                                      static_cast<unsigned long>(image_result));
                        result.failure_reason = message;
                    }
                    else
                    {

                        result.failure_reason = "IShellItemImageFactory::GetImage returned no bitmap";
                    }
                }
                else
                {

                    BITMAP info = {};
                    if (GetObject(bitmap, sizeof(info), &info) == 0 ||
                        info.bmWidth <= 0 || info.bmHeight <= 0)
                    {

                        result.failure_reason = "GetObject returned invalid bitmap dimensions";
                    }
                    else
                    {

                        BITMAPINFO header = {};
                        header.bmiHeader.biSize = sizeof(header.bmiHeader);
                        header.bmiHeader.biWidth = info.bmWidth;
                        header.bmiHeader.biHeight = -info.bmHeight;
                        header.bmiHeader.biPlanes = 1;
                        header.bmiHeader.biBitCount = 32;
                        header.bmiHeader.biCompression = BI_RGB;

                        std::vector<BYTE> pixels(static_cast<size_t>(info.bmWidth) * info.bmHeight * 4);
                        HDC screen = GetDC(nullptr);
                        const int lines = screen
                            ? GetDIBits(screen, bitmap, 0, static_cast<UINT>(info.bmHeight),
                                        pixels.data(), &header, DIB_RGB_COLORS)
                            : 0;
                        if (screen)
                        {

                            ReleaseDC(nullptr, screen);
                        }

                        if (lines == info.bmHeight)
                        {

                            for (size_t i = 0; i + 3 < pixels.size(); i += 4)
                            {

                                std::swap(pixels[i], pixels[i + 2]);
                                pixels[i + 3] = 255;
                            }

                            result.pixels = std::move(pixels);
                            result.width = static_cast<UINT>(info.bmWidth);
                            result.height = static_cast<UINT>(info.bmHeight);
                            result.analysis = thumbnail_video_analyze_rgba(
                                result.pixels.data(), result.width, result.height);
                            result.analysis_available = true;
                        }
                        else
                        {

                            char message[96] = {};
                            std::snprintf(message, sizeof(message),
                                          "GetDIBits copied %d of %d bitmap rows",
                                          lines, static_cast<int>(info.bmHeight));
                            result.failure_reason = message;
                        }
                    }

                    DeleteObject(bitmap);
                }
            }

            std::lock_guard<std::mutex> lock(worker->mutex);
            worker->results.push_back(std::move(result));
        }
    }

    void request_thumbnail(const std::filesystem::path& path)
    {

        if (!g_thumb_worker)
        {

            g_thumb_worker = new ThumbWorker;
            std::thread(thumbnail_worker_main, g_thumb_worker).detach();
        }

        g_explorer_thumbs[path.wstring()] = ExplorerThumb();
        {

            std::lock_guard<std::mutex> lock(g_thumb_worker->mutex);
            g_thumb_worker->jobs.push_back(path.wstring());
        }

        g_thumb_worker->wake.notify_one();
    }

    void clear_explorer_thumbs(void)
    {

        if (g_thumb_worker)
        {

            std::lock_guard<std::mutex> lock(g_thumb_worker->mutex);
            g_thumb_worker->jobs.clear();
        }

        for (auto& item : g_explorer_thumbs)
        {

            if (item.second.texture != 0)
            {

                glDeleteTextures(1, &item.second.texture);
            }
        }

        g_explorer_thumbs.clear();
    }

    void collect_thumbnails(void)
    {

        if (!g_thumb_worker)
        {

            return;
        }

        std::vector<ThumbResult> ready;
        {

            std::lock_guard<std::mutex> lock(g_thumb_worker->mutex);
            
            while (!g_thumb_worker->results.empty() && ready.size() < 3)
            {

                ready.push_back(std::move(g_thumb_worker->results.front()));
                g_thumb_worker->results.pop_front();
            }
        }

        for (const auto& result : ready)
        {

            if (result.analysis_available)
            {

                video_format_set_thumbnail_analysis(std::filesystem::path(result.path),
                                                    &result.analysis);
            }

            auto found = g_explorer_thumbs.find(result.path);
            if (found == g_explorer_thumbs.end())
            {

                continue;
            }

            if (result.pixels.empty())
            {

                found->second.failed = true;
                if (app_log_is_enabled())
                {

                    const std::string file_name = to_utf8(
                        std::filesystem::path(result.path).filename().wstring());
                    app_log("thumbnail", "file=\"%s\" status=unavailable reason=\"%s\"",
                            file_name.c_str(), result.failure_reason.empty()
                                ? "unknown thumbnail extraction failure" : result.failure_reason.c_str());
                }
            }
            else
            {

                found->second.texture = upload_rgba_texture(result.pixels.data(), result.width, result.height);
                found->second.width = result.width;
                found->second.height = result.height;
                found->second.analysis = result.analysis;
                found->second.analysis_available = result.analysis_available;

                if (app_log_is_enabled())
                {

                    const std::string file_name = to_utf8(
                        std::filesystem::path(result.path).filename().wstring());
                    if (result.analysis_available)
                    {

                        const ThumbnailVideoAnalysis& analysis = result.analysis;
                        app_log("thumbnail-analysis",
                                "file=\"%s\" size=%ux%u hint=%s valid=%d sbs_score=%.3f sbs_matches=%u/%u tb_score=%.3f tb_matches=%u/%u mean_gradient=%.2f sbs_eye_ar=%.3f tb_eye_ar=%.3f proj_mono=%s wrap=%.3f(%u/%u) seam_err=%.3f fish=%.3f(%u/%u) detail=%.2f proj_sbs=%s wrap=%.3f(%u/%u) seam_err=%.3f fish=%.3f(%u/%u) detail=%.2f proj_tb=%s wrap=%.3f(%u/%u) seam_err=%.3f fish=%.3f(%u/%u) detail=%.2f",
                                file_name.c_str(), result.width, result.height,
                                thumbnail_stereo_hint_name(analysis.hint), analysis.valid ? 1 : 0,
                                analysis.side_by_side.score, analysis.side_by_side.matches,
                                analysis.side_by_side.samples, analysis.top_bottom.score,
                                analysis.top_bottom.matches, analysis.top_bottom.samples,
                                analysis.mean_gradient, analysis.side_by_side_eye_aspect,
                                analysis.top_bottom_eye_aspect,
                                thumbnail_projection_hint_name(analysis.mono_projection.hint),
                                analysis.mono_projection.wrap_score, analysis.mono_projection.wrap_matches,
                                analysis.mono_projection.wrap_samples, analysis.mono_projection.wrap_gradient_ratio,
                                analysis.mono_projection.fisheye_circle_score,
                                analysis.mono_projection.mask_dark_samples, analysis.mono_projection.mask_samples,
                                analysis.mono_projection.center_detail,
                                thumbnail_projection_hint_name(analysis.side_by_side_projection.hint),
                                analysis.side_by_side_projection.wrap_score,
                                analysis.side_by_side_projection.wrap_matches,
                                analysis.side_by_side_projection.wrap_samples,
                                analysis.side_by_side_projection.wrap_gradient_ratio,
                                analysis.side_by_side_projection.fisheye_circle_score,
                                analysis.side_by_side_projection.mask_dark_samples,
                                analysis.side_by_side_projection.mask_samples,
                                analysis.side_by_side_projection.center_detail,
                                thumbnail_projection_hint_name(analysis.top_bottom_projection.hint),
                                analysis.top_bottom_projection.wrap_score,
                                analysis.top_bottom_projection.wrap_matches,
                                analysis.top_bottom_projection.wrap_samples,
                                analysis.top_bottom_projection.wrap_gradient_ratio,
                                analysis.top_bottom_projection.fisheye_circle_score,
                                analysis.top_bottom_projection.mask_dark_samples,
                                analysis.top_bottom_projection.mask_samples,
                                analysis.top_bottom_projection.center_detail);
                    }
                }
            }
        }
    }

    void apply_cached_thumbnail_analysis(const std::filesystem::path& path)
    {

        const auto thumbnail = g_explorer_thumbs.find(path.wstring());
        if (thumbnail != g_explorer_thumbs.end() && thumbnail->second.analysis_available)
        {

            video_format_set_thumbnail_analysis(path, &thumbnail->second.analysis);
        }
    }

    bool is_generated_depth_image(const std::filesystem::path& path)
    {

        if (_wcsicmp(path.extension().c_str(), L".png") != 0)
        {

            return false;
        }
        const std::wstring stem = path.stem().wstring();
        return stem.size() >= 6 &&
            _wcsicmp(stem.c_str() + stem.size() - 6, L"_depth") == 0;
    }

    bool is_image_file(const std::filesystem::path& path)
    {

        static const wchar_t* const extensions[] = {
            L".png", L".jpg", L".jpeg", L".jpe", L".jfif", L".bmp", L".dib",
            L".gif", L".tif", L".tiff", L".ico", L".webp", L".heic", L".heif",
            L".avif", L".wdp", L".hdp", L".jxr"
        };
        for (const wchar_t* extension : extensions)
        {

            if (_wcsicmp(path.extension().c_str(), extension) == 0)
            {

                return true;
            }
        }

        return false;
    }

    bool is_video_file(const std::filesystem::path& path)
    {

        static const wchar_t* const extensions[] = {
            L".mp4", L".mkv", L".mov", L".avi", L".webm", L".m4v",
            L".mpg", L".mpeg", L".mpe", L".wmv", L".flv", L".f4v",
            L".ts", L".mts", L".m2ts", L".m2v", L".3gp", L".3g2",
            L".ogv", L".ogg", L".vob", L".asf", L".divx", L".mxf"
        };
        for (const wchar_t* extension : extensions)
        {

            if (_wcsicmp(path.extension().c_str(), extension) == 0)
            {

                return true;
            }
        }

        return false;
    }

    void open_explorer_directory(const std::filesystem::path& dir)
    {

        clear_explorer_thumbs();

        g_explorer_entries.clear();
        g_explorer_selected.clear();
        g_explorer_message.clear();
        g_explorer_directory_has_images = false;
        g_explorer_dir = dir;

        if (dir.empty())
        {

            return;
        }

        std::error_code error;
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, error);
        
        if (error)
        {

            g_explorer_message = "This folder could not be opened.";
            return;
        }

        for (const std::filesystem::directory_iterator end; it != end; it.increment(error))
        {

            if (error)
            {

                break;
            }

            const std::filesystem::path& path = it->path();
            std::error_code type_error;
            const bool is_folder = it->is_directory(type_error);
            
            if (type_error)
            {

                continue;
            }

            const DWORD attributes = GetFileAttributesW(path.c_str());
            
            if (is_folder && attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0)
            {

                continue;
            }

            ExplorerEntry entry;

            entry.path = path;
            entry.name = to_utf8(path.filename().wstring());
            entry.is_folder = is_folder;
            entry.is_image = !is_folder && is_image_file(path) &&
                !is_generated_depth_image(path);
            entry.has_funscript = false;

            if (!entry.is_folder)
            {

                if (entry.is_image)
                {

                    g_explorer_directory_has_images = true;
                }

                if (g_explorer_images_mode ? !entry.is_image : !is_video_file(path))
                {

                    continue;
                }

                if (!entry.is_image)
                {

                    std::filesystem::path script = path;
                    script.replace_extension(L".funscript");
                    std::error_code script_error;
                    entry.has_funscript = std::filesystem::exists(script, script_error);
                }
            }
            g_explorer_entries.push_back(entry);
        }

        std::sort(g_explorer_entries.begin(), g_explorer_entries.end(),
                [](const ExplorerEntry& a, const ExplorerEntry& b)
                {

                    if (a.is_folder != b.is_folder)
                    {

                        return a.is_folder;
                    }
                    return _wcsicmp(a.path.filename().c_str(), b.path.filename().c_str()) < 0;
                });

        for (const auto& entry : g_explorer_entries)
        {

            if (!entry.is_folder)
            {

                request_thumbnail(entry.path);
            }
        }
    }

    void draw_file_explorer_modal(void)
    {

        if (g_request_file_explorer)
        {

            ImGui::OpenPopup("File Explorer");
            g_request_file_explorer = false;
            load_bookmarks();
            refresh_explorer_drives();
        }

        if (!g_file_explorer_open)
        {

            return;
        }

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const float window_width = std::min(ui_scale_for_current_context(980.0f),
                                            viewport->Size.x - ui_scale_for_current_context(40.0f));
        const float window_height = std::min(ui_scale_for_current_context(620.0f),
                                            viewport->Size.y - ui_scale_for_current_context(40.0f));
        ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(window_width, window_height), ImGuiCond_Appearing);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui_scale_for_current_context(15.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, ui_scale_for_current_context(8.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ui_scale_for_current_context(6.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(ui_scale_for_current_context(18.0f), ui_scale_for_current_context(14.0f)));
        ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.035f, 0.042f, 0.055f, 0.98f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.85f));
        ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.035f, 0.042f, 0.055f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.035f, 0.042f, 0.055f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.60f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.13f, 0.18f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.52f, 0.86f, 1.0f));

        if (ImGui::BeginPopupModal("File Explorer", &g_file_explorer_open,
                                ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings))
        {

            const float sidebar_width = std::min(ui_scale_for_current_context(270.0f), window_width * 0.28f);
            const float footer_height = ui_scale_for_current_context(52.0f);
            const float button_size = ui_scale_for_current_context(30.0f);

            static ImVec2 folder_size = ImVec2(0.0f, 0.0f);
            static ImVec2 script_size = ImVec2(0.0f, 0.0f);
            static bool sizes_ready = false;
            
            if (!sizes_ready)
            {

                sizes_ready = true;
                folder_size = get_texture_size(g_icons.folder);
                script_size = get_texture_size(g_icons.script);
            }

            bool navigate = false;
            std::filesystem::path navigate_to;
            bool open_video_requested = false;
            std::filesystem::path open_video_path;
            int remove_bookmark = -1;

            if (draw_icon_button("##ExplorerBack", g_icons.back, "<", button_size) && !g_explorer_dir.empty())
            {

                const std::filesystem::path parent = g_explorer_dir.parent_path();
                navigate = true;
                navigate_to = (parent == g_explorer_dir) ? std::filesystem::path() : parent;
            }

            ImGui::SameLine();
            std::string path_text = g_explorer_dir.empty() ? "No folder selected" : to_utf8(g_explorer_dir.wstring());
            const float explorer_controls_width = ui_scale_for_current_context(130.0f);
            const float text_limit = ImGui::GetContentRegionAvail().x - explorer_controls_width -
                                    ImGui::GetStyle().ItemSpacing.x * 3.0f;
            if (ImGui::CalcTextSize(path_text.c_str()).x > text_limit)
            {

                while (!path_text.empty() && ImGui::CalcTextSize(("..." + path_text).c_str()).x > text_limit)
                {

                    size_t cut = 1;
                    
                    while (cut < path_text.size() && (static_cast<unsigned char>(path_text[cut]) & 0xC0) == 0x80)
                    {

                        ++cut;
                    }
                    path_text.erase(0, cut);
                }

                path_text = "..." + path_text;
            }
            const ImVec2 text_origin = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(ImGui::CalcTextSize(path_text.c_str()).x, button_size));
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(text_origin.x, text_origin.y + (button_size - ImGui::GetTextLineHeight()) * 0.5f),
                ImGui::GetColorU32(g_explorer_dir.empty() ? ImGuiCol_TextDisabled : ImGuiCol_Text),
                path_text.c_str());

            if (!g_explorer_dir.empty())
            {

                ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - explorer_controls_width);
                const bool saved = find_bookmark(g_explorer_dir) >= 0;
                
                if (draw_icon_button("##ExplorerBookmark", saved ? g_icons.bookmarked : g_icons.bookmark_off,
                                    saved ? "*" : "o", button_size))
                {

                    toggle_bookmark(g_explorer_dir);
                }
                
                if (ImGui::IsItemHovered())
                {

                    ImGui::SetTooltip(saved ? "Remove from saved folders" : "Save this folder");
                }

                ImGui::SameLine();
                const bool previous_images_mode = g_explorer_images_mode;
                const float images_button_width = ui_scale_for_current_context(70.0f);
                const ImVec2 images_button_pos = ImGui::GetCursorScreenPos();
                const ImVec4 images_button_color = g_explorer_images_mode
                    ? ImVec4(0.20f, 0.38f, 0.52f, 1.00f)
                    : ImVec4(0.13f, 0.15f, 0.19f, 1.00f);
                const ImVec4 images_button_hovered_color = g_explorer_images_mode
                    ? ImVec4(0.24f, 0.46f, 0.62f, 1.00f)
                    : ImVec4(0.19f, 0.23f, 0.29f, 1.00f);
                const ImVec4 images_button_active_color = g_explorer_images_mode
                    ? ImVec4(0.16f, 0.32f, 0.44f, 1.00f)
                    : ImVec4(0.22f, 0.27f, 0.34f, 1.00f);
                ImGui::PushStyleColor(ImGuiCol_Button, images_button_color);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, images_button_hovered_color);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, images_button_active_color);
                if (ImGui::Button("##ExplorerImagesMode", ImVec2(images_button_width, button_size)))
                {

                    g_explorer_images_mode = !g_explorer_images_mode;
                }
                ImGui::PopStyleColor(3);

                const ImVec2 images_text_size = ImGui::CalcTextSize("Images");
                ImGui::GetWindowDrawList()->AddText(
                    ImVec2(images_button_pos.x + (images_button_width - images_text_size.x) * 0.5f,
                        images_button_pos.y + (button_size - images_text_size.y) * 0.5f),
                    ImGui::GetColorU32(ImGuiCol_Text), "Images");

                if (!g_explorer_images_mode && g_explorer_directory_has_images)
                {

                    ImDrawList* draw_list = ImGui::GetWindowDrawList();
                    const ImVec2 warning_center(
                        images_button_pos.x + images_button_width - ui_scale_for_current_context(2.0f),
                        images_button_pos.y + ui_scale_for_current_context(2.0f));
                    const float warning_radius = ui_scale_for_current_context(6.0f);
                    draw_list->AddCircleFilled(warning_center, warning_radius, IM_COL32(245, 190, 55, 255));
                    const ImVec2 warning_text_size = ImGui::CalcTextSize("!");
                    draw_list->AddText(ImVec2(warning_center.x - warning_text_size.x * 0.5f,
                                            warning_center.y - warning_text_size.y * 0.5f - ui_scale_for_current_context(0.5f)),
                                    IM_COL32(35, 29, 16, 255), "!");
                }

                if (ImGui::IsItemHovered())
                {

                    ImGui::SetTooltip(!g_explorer_images_mode && g_explorer_directory_has_images
                        ? "Images are in this folder but hidden. Enable Images to view them."
                        : (g_explorer_images_mode ? "Show images in this folder" : "Show videos in this folder"));
                }

                if (previous_images_mode != g_explorer_images_mode)
                {

                    const std::filesystem::path current_directory = g_explorer_dir;
                    open_explorer_directory(current_directory);
                }
            }
            ImGui::Spacing();

            ImGui::BeginChild("FileExplorerSidebar", ImVec2(sidebar_width, -footer_height), ImGuiChildFlags_Borders);
            
            if (ImGui::Button("Browser", ImVec2(-1.0f, ui_scale_for_current_context(30.0f))))
            {

                browser_view_open();
                g_file_explorer_open = false;
                ImGui::CloseCurrentPopup();
            }

            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextDisabled("DRIVES");
            ImGui::Separator();
            
            if (g_explorer_drives.empty())
            {

                ImGui::TextDisabled("No drives found.");
            }
            for (const auto& drive : g_explorer_drives)
            {

                const std::string label = to_utf8(drive.wstring().substr(0, 2));
                const bool selected = !g_explorer_dir.empty() &&
                                    _wcsicmp(g_explorer_dir.root_path().c_str(), drive.c_str()) == 0;
                if (ImGui::Selectable(label.c_str(), selected))
                {

                    navigate = true;
                    navigate_to = drive;
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("SAVED WEBSITES");

            const std::vector<BrowserBookmark> website_bookmarks = browser_view_get_bookmarks();

            int remove_website_bookmark = -1;
            bool opened_website_bookmark = false;

            if (website_bookmarks.empty())
            {

                ImGui::TextWrapped("Use the Browser star to save a website.");
            }
            else
            {

                for (size_t i = 0; i < website_bookmarks.size(); ++i)
                {

                    const BrowserBookmark& bookmark = website_bookmarks[i];
                    ImGui::PushID(static_cast<int>(i));
                    const float star_size = ui_scale_for_current_context(26.0f);
                    const float row_width = std::max(72.0f,
                        ImGui::GetContentRegionAvail().x - star_size - ImGui::GetStyle().ItemSpacing.x);
                    if (ImGui::Selectable(website_bookmark_display_name(bookmark).c_str(), false, 0,
                                        ImVec2(row_width, star_size)))
                    {

                        browser_view_open_url(bookmark.url);
                        g_file_explorer_open = false;
                        ImGui::CloseCurrentPopup();
                        opened_website_bookmark = true;
                    }
                    
                    if (ImGui::IsItemHovered())
                    {

                        ImGui::SetTooltip("%s", bookmark.url.c_str());
                    }
                    ImGui::SameLine();
                    
                    if (draw_icon_button("##RemoveWebsiteBookmark", g_icons.bookmarked, "*", star_size))
                    {
                        remove_website_bookmark = static_cast<int>(i);
                    }

                    ImGui::PopID();
                    
                    if (opened_website_bookmark)
                    {

                        break;
                    }
                }
            }
            
            if (remove_website_bookmark >= 0 &&
                static_cast<size_t>(remove_website_bookmark) < website_bookmarks.size())
            {

                browser_view_remove_bookmark(website_bookmarks[static_cast<size_t>(remove_website_bookmark)].url);
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("SAVED FOLDERS");
            bool any_saved_shown = false;
            ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
            
            for (size_t i = 0; i < g_bookmarks.size(); ++i)
            {

                const std::filesystem::path& bookmark = g_bookmarks[i];
                
                if (!bookmark_drive_available(bookmark))
                {

                    continue;
                }

                any_saved_shown = true;
                ImGui::PushID(static_cast<int>(i));
                std::string name = to_utf8(bookmark.filename().wstring());
                
                if (name.empty())
                {

                    name = to_utf8(bookmark.wstring());
                }

                const bool selected = _wcsicmp(bookmark.c_str(), g_explorer_dir.c_str()) == 0;
                const float bookmark_button_size = ui_scale_for_current_context(26.0f);
                const float row_width = ImGui::GetContentRegionAvail().x - bookmark_button_size -
                                        ImGui::GetStyle().ItemSpacing.x;
                if (ImGui::Selectable(name.c_str(), selected, 0,
                                    ImVec2(row_width, bookmark_button_size)))
                {

                    navigate = true;
                    navigate_to = bookmark;
                }
                if (ImGui::IsItemHovered())
                {

                    ImGui::SetTooltip("%s", to_utf8(bookmark.wstring()).c_str());
                }

                ImGui::SameLine();
                
                if (draw_icon_button("##RemoveBookmark", g_icons.bookmarked, "*", bookmark_button_size))
                {

                    remove_bookmark = static_cast<int>(i);
                }

                ImGui::PopID();
            }

            ImGui::PopStyleVar();
            
            if (!any_saved_shown)
            {


                ImGui::TextWrapped("Use the star to save a folder.");
            }
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("FileExplorerList", ImVec2(0.0f, -footer_height), ImGuiChildFlags_Borders);

            ImGui::TextDisabled("MEDIA");
            ImGui::Separator();
            
            if (g_explorer_dir.empty())
            {

                ImGui::TextDisabled("Select a drive or a saved folder.");
            }
            else if (!g_explorer_message.empty())
            {

                ImGui::TextDisabled("%s", g_explorer_message.c_str());
            }
            else if (g_explorer_entries.empty())
            {

                ImGui::TextDisabled(g_explorer_images_mode
                    ? "No folders or image files here."
                    : "No folders or video files here.");
            }
            else
            {

                const float icon_width = ui_scale_for_current_context(128.0f);
                const float icon_height = ui_scale_for_current_context(80.0f);
                const float cell_width = ui_scale_for_current_context(144.0f);
                const float label_height = ImGui::GetTextLineHeight() * 2.0f;
                const float cell_height = ui_scale_for_current_context(6.0f) + icon_height +
                                        ui_scale_for_current_context(8.0f) + label_height +
                                        ui_scale_for_current_context(6.0f);
                const float spacing = ImGui::GetStyle().ItemSpacing.x;
                const int columns = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + spacing) / (cell_width + spacing)));
                ImDrawList* list_draw = ImGui::GetWindowDrawList();

                for (size_t i = 0; i < g_explorer_entries.size(); ++i)
                {

                    const ExplorerEntry& entry = g_explorer_entries[i];
                    if (i % static_cast<size_t>(columns) != 0)
                    {

                        ImGui::SameLine();
                    }

                    ImGui::PushID(static_cast<int>(i));
                    ImGui::InvisibleButton("##Item", ImVec2(cell_width, cell_height));

                    const bool hovered = ImGui::IsItemHovered();
                    const std::wstring key = entry.path.wstring();
                    
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                    {

                        g_explorer_selected = key;
                    }

                    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                    {
                        if (entry.is_folder)
                        {

                            navigate = true;
                            navigate_to = entry.path;
                        }
                        else
                        {

                            open_video_requested = true;
                            open_video_path = entry.path;
                        }
                    }
                    if (hovered)
                    {

                        ImGui::SetTooltip("%s", entry.name.c_str());
                    }

                    const ImVec2 cell_min = ImGui::GetItemRectMin();
                    const ImVec2 cell_max = ImGui::GetItemRectMax();
                    const bool selected = (key == g_explorer_selected);

                    if (selected || hovered)
                    {

                        list_draw->AddRectFilled(cell_min, cell_max,
                                                selected ? IM_COL32(42, 132, 220, 70) : IM_COL32(255, 255, 255, 18), 6.0f);
                    }
                    if (selected)
                    {

                        list_draw->AddRect(cell_min, cell_max, IM_COL32(42, 132, 220, 200), 6.0f);
                    }

                    const ImVec2 box_min(cell_min.x + (cell_width - icon_width) * 0.5f,
                                        cell_min.y + ui_scale_for_current_context(6.0f));
                    const ImVec2 box_max(box_min.x + icon_width, box_min.y + icon_height);

                    ImVec2 shown_min = box_min;
                    ImVec2 shown_max = box_max;

                    if (entry.is_folder)
                    {

                        const ImVec2 size = fit_image(folder_size, icon_width, icon_height);

                        if (g_icons.folder != 0 && size.x > 0.0f)
                        {

                            shown_min = ImVec2(box_min.x + (icon_width - size.x) * 0.5f, box_min.y + (icon_height - size.y) * 0.5f);
                            shown_max = ImVec2(shown_min.x + size.x, shown_min.y + size.y);
                            list_draw->AddImage((ImTextureID)(intptr_t)g_icons.folder, shown_min, shown_max);
                        }
                        else
                        {

                            list_draw->AddRectFilled(box_min, box_max, IM_COL32(214, 168, 72, 255), 6.0f);
                        }
                    }
                    else
                    {

                        const auto found = g_explorer_thumbs.find(key);

                        if (found != g_explorer_thumbs.end() && found->second.texture != 0)
                        {

                            const ImVec2 size = fit_image(ImVec2(static_cast<float>(found->second.width),
                                                                static_cast<float>(found->second.height)),
                                                        icon_width, icon_height);
                            shown_min = ImVec2(box_min.x + (icon_width - size.x) * 0.5f, box_min.y + (icon_height - size.y) * 0.5f);
                            shown_max = ImVec2(shown_min.x + size.x, shown_min.y + size.y);
                            list_draw->AddImage((ImTextureID)(intptr_t)found->second.texture, shown_min, shown_max);
                            list_draw->AddRect(shown_min, shown_max, IM_COL32(67, 80, 98, 220), 3.0f);
                        }
                        else
                        {

                            const bool failed = found != g_explorer_thumbs.end() && found->second.failed;
                            const char* placeholder = entry.is_image ? "Image file" : (failed ? "No preview" : "Loading...");
                            const ImVec2 text_size = ImGui::CalcTextSize(placeholder);
                            list_draw->AddRectFilled(box_min, box_max, IM_COL32(20, 27, 36, 255), 6.0f);
                            list_draw->AddText(ImVec2(box_min.x + (icon_width - text_size.x) * 0.5f,
                                                    box_min.y + (icon_height - text_size.y) * 0.5f),
                                            IM_COL32(115, 123, 135, 255), placeholder);
                        }

                        const ImVec2 badge = fit_image(script_size,
                                                    ui_scale_for_current_context(30.0f),
                                                    ui_scale_for_current_context(22.0f));
                        if (entry.has_funscript && g_icons.script != 0 && badge.x > 0.0f)
                        {

                            const ImVec2 badge_min(shown_max.x - badge.x - ui_scale_for_current_context(3.0f),
                                                shown_max.y - badge.y - ui_scale_for_current_context(3.0f));
                            list_draw->AddImage((ImTextureID)(intptr_t)g_icons.script, badge_min,
                                                ImVec2(badge_min.x + badge.x, badge_min.y + badge.y));
                        }
                    }

                    const ImVec2 text_pos(cell_min.x + ui_scale_for_current_context(6.0f),
                                        box_max.y + ui_scale_for_current_context(8.0f));
                    const ImVec4 clip(cell_min.x + ui_scale_for_current_context(4.0f), text_pos.y,
                                    cell_max.x - ui_scale_for_current_context(4.0f), text_pos.y + label_height);
                    list_draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), text_pos,
                                    IM_COL32(235, 240, 247, 255), entry.name.c_str(), nullptr,
                                    cell_width - ui_scale_for_current_context(12.0f), &clip);
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();

            if (open_video_requested)
            {

                const bool opened = is_image_file(open_video_path)
                    ? image_viewer_open(open_video_path)
                    : (media_player_get_state().available && media_player_open(open_video_path));
                if (opened)
                {

                    if (is_image_file(open_video_path))
                    {

                        media_player_stop();
                    }
                    else
                    {

                        image_viewer_close();
                        script_playback_load_for_video(open_video_path);
                        video_format_on_file_opened(open_video_path);
                        apply_cached_thumbnail_analysis(open_video_path);
                    }
                    g_file_explorer_open = false;
                    ImGui::CloseCurrentPopup();
                }
            }

            ImGui::Spacing();
            std::string selected_text = g_explorer_images_mode
                ? "Select an image to view."
                : "Select a video to preview.";
            std::filesystem::path selected_path;

            bool selected_is_video = false;
            bool selected_is_image = false;

            for (const auto& entry : g_explorer_entries)
            {

                if (entry.path.wstring() == g_explorer_selected)
                {

                    selected_text = entry.name;
                    selected_path = entry.path;
                    selected_is_video = !entry.is_folder && !entry.is_image;
                    selected_is_image = !entry.is_folder && entry.is_image;
                    if (entry.has_funscript)
                    {

                        selected_text += "   |   Funscript found";
                    }
                }
            }
            ImGui::TextDisabled("%s", selected_text.c_str());

            const MediaPlayerState& player_state = media_player_get_state();
            
            if (player_state.error[0] != '\0')
            {

                ImGui::TextDisabled("%s", player_state.error);
            }

            ImGui::SameLine(ImGui::GetWindowWidth() - ui_scale_for_current_context(214.0f));
            ImGui::BeginDisabled(!selected_is_image && (!selected_is_video || !player_state.available));
            
            if (ImGui::Button("Open", ImVec2(ui_scale_for_current_context(90.0f),
                                            ui_scale_for_current_context(34.0f))))
            {

                const bool opened = selected_is_image
                    ? image_viewer_open(selected_path)
                    : media_player_open(selected_path);
                if (opened)
                {

                    if (selected_is_image)
                    {

                        media_player_stop();
                    }
                    else if (selected_is_video)
                    {

                        image_viewer_close();
                        script_playback_load_for_video(selected_path);
                        video_format_on_file_opened(selected_path);
                        apply_cached_thumbnail_analysis(selected_path);
                    }
                    g_file_explorer_open = false;
                    ImGui::CloseCurrentPopup();
                }
            }

            ImGui::EndDisabled();
            ImGui::SameLine();

            if (ImGui::Button("Cancel", ImVec2(ui_scale_for_current_context(90.0f),
                                                ui_scale_for_current_context(34.0f))))
            {

                g_file_explorer_open = false;
                ImGui::CloseCurrentPopup();
            }

            if (remove_bookmark >= 0)
            {

                g_bookmarks.erase(g_bookmarks.begin() + remove_bookmark);
                save_bookmarks();
            }
            if (navigate)
            {

                open_explorer_directory(navigate_to);
            }
            ImGui::EndPopup();
        }

        ImGui::PopStyleColor(7);
        ImGui::PopStyleVar(4);
    }

    void draw_menu_contents(char* status, size_t status_size, GLFWwindow* window)
    {

        if (!ImGui::BeginMenuBar())
        {

            return;
        }

        const float menu_bar_height = ImGui::GetFrameHeight();
        const float text_height = ImGui::GetTextLineHeight();

        const float centered_y = (menu_bar_height - text_height) * 0.5f - ui_scale_for_current_context(10.0f);

        ImGui::SetCursorPosY((menu_bar_height - ui_scale_for_current_context(23.0f)) * 0.5f);

        if (g_icons.logo_banner)
        {

            const ImVec2 logo_size(
                ui_scale_for_current_context(84.0f),
                ui_scale_for_current_context(23.0f));

            const ImVec2 logo_min = ImGui::GetCursorScreenPos();

            ImGui::InvisibleButton("##tri_player_logo", logo_size);

            ImGui::GetWindowDrawList()->AddImage(
                (ImTextureID)(intptr_t)g_icons.logo_banner,
                logo_min,
                ImVec2(logo_min.x + logo_size.x, logo_min.y + logo_size.y));
        }
        else
        {

            ImGui::SetCursorPosY(centered_y);
            ImGui::Text("TRI_PLAYER");
        }

        ImGui::SameLine();
        ImGui::SetCursorPosY(centered_y);
        ImGui::TextDisabled("DESKTOP");

        ImGui::SameLine();

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ui_scale_for_current_context(5.0f));

        if (ImGui::MenuItem("Media"))
        {

            g_file_explorer_open = true;
            g_request_file_explorer = true;
        }

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ui_scale_for_current_context(5.0f));

        if (ImGui::MenuItem("Devices"))
        {

            g_device_modal_open = true;
            g_request_device_modal = true;
        }

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ui_scale_for_current_context(5.0f));

        if (ImGui::BeginMenu("Audio"))
        {

            ensure_audio_outputs_loaded();
            const MediaPlayerState audio_state = media_player_get_state_snapshot();
            
            if (ImGui::BeginMenu("Select Source", audio_state.available))
            {

                for (const MediaAudioOutput& output : g_audio_outputs)
                {

                    const std::string label = audio_output_display_name(output);
                    const std::string item_id = label + "##AudioMenuSource_" + output.name;
                    
                    if (ImGui::MenuItem(item_id.c_str(), nullptr,
                                        output.name == g_selected_audio_output))
                    {

                        set_audio_output_from_settings(output);
                    }
                }

                ImGui::Separator();
                if (ImGui::MenuItem("Refresh sources"))
                {

                    refresh_audio_outputs();
                }

                ImGui::EndMenu();
            }
            else if (!audio_state.available)
            {

                ImGui::MenuItem("Select Source", nullptr, false, false);
            }

            ImGui::EndMenu();
        }

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ui_scale_for_current_context(5.0f));

        const DepthInstallerSnapshot depth_state = depth_installer_get_snapshot();
        if (ImGui::BeginMenu("Depth"))
        {

            if (depth_state.installed)
            {

                ImGui::MenuItem("Depth Anything V2", nullptr, true, false);
                ImGui::TextDisabled("Installed and inference-tested");
            }
            else if (depth_state.installing)
            {

                ImGui::TextDisabled("Installing Depth Anything V2");
                ImGui::ProgressBar(
                    static_cast<float>(depth_state.progress_percent) / 100.0f,
                    ImVec2(ui_scale_for_current_context(190.0f), ui_scale_for_current_context(14.0f)));
                ImGui::TextWrapped("%s", depth_state.message.c_str());
            }
            else
            {

                const char* install_label = depth_state.failed
                    ? "Retry Depth Anything V2"
                    : "Depth Anything V2";
                if (ImGui::Selectable(install_label, false,
                                      ImGuiSelectableFlags_NoAutoClosePopups))
                {

                    depth_installer_start();
                }

                if (depth_state.failed)
                {

                    ImGui::TextWrapped("%s", depth_state.message.c_str());
                    ImGui::TextDisabled("Installer log: %LOCALAPPDATA%/Tri_Player/AI/DepthAnythingV2.install.log");
                }
                else
                {

                    ImGui::TextDisabled("One click installs the model and isolated runtime. Download size depends on the detected accelerator.");
                }
            }

            if (manga_scene_renderer_has_scene())
            {

                ImGui::Separator();
                bool scene_enabled = manga_scene_renderer_is_enabled();
                if (ImGui::MenuItem("2.5D depth layers", nullptr, scene_enabled, true))
                {

                    manga_scene_renderer_set_enabled(!scene_enabled);
                }
                float depth_strength = manga_scene_renderer_get_depth_strength();
                ImGui::BeginDisabled(!scene_enabled);
                if (slider_float_with_progress("Depth strength", &depth_strength,
                                               0.0f, 0.30f, "%.2f m"))
                {

                    manga_scene_renderer_set_depth_strength(depth_strength);
                }
                ImGui::EndDisabled();
                if (ImGui::MenuItem("Return to flat image", nullptr, false, scene_enabled))
                {

                    manga_scene_renderer_set_enabled(false);
                }
            }

            ImGui::EndMenu();
        }

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ui_scale_for_current_context(5.0f));

        if (ImGui::BeginMenu("View"))
        {

            if (ImGui::MenuItem(g_fullscreen ? "Exit Fullscreen" : "Fullscreen"))
            {

                set_fullscreen(window, !g_fullscreen);
            }

            ImGui::EndMenu();
        }

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ui_scale_for_current_context(5.0f));

        if (ImGui::BeginMenu("Help"))
        {

            if (ImGui::MenuItem("Check for Updates..."))
            {

                g_update_open = true;
                g_update_open_requested = true;
                update_service::start_check(false);
            }

            if (ImGui::MenuItem("Application guide"))
            {

                g_help_open = true;
                g_help_open_requested = true;
            }

            if (ImGui::MenuItem("License & legal notices"))
            {

                g_license_open = true;
                g_license_open_requested = true;
            }

            ImGui::EndMenu();
        }

        const float button_width = ui_scale_for_current_context(86.0f);
        const float button_height = ui_scale_for_current_context(22.0f);
        const float button_y = (menu_bar_height - button_height) * 0.7f;
        const float vr_button_x = ImGui::GetWindowWidth() - ui_scale_for_current_context(14.0f) - button_width;
        const float browser_button_x = vr_button_x - button_width -
                                    ui_scale_for_current_context(10.0f);
        ImGui::SetCursorPos(ImVec2(browser_button_x, button_y));
        const ImVec2 browser_button_pos = ImGui::GetCursorScreenPos();
        const bool browser_open = browser_view_is_panel_visible();
        const ImVec4 browser_button_color = browser_open
            ? ImVec4(0.20f, 0.38f, 0.52f, 1.00f)
            : ImVec4(0.13f, 0.15f, 0.19f, 1.00f);
        const ImVec4 browser_button_hovered_color = browser_open
            ? ImVec4(0.24f, 0.46f, 0.62f, 1.00f)
            : ImVec4(0.19f, 0.23f, 0.29f, 1.00f);
        const ImVec4 browser_button_active_color = browser_open
            ? ImVec4(0.16f, 0.32f, 0.44f, 1.00f)
            : ImVec4(0.22f, 0.27f, 0.34f, 1.00f);
        ImGui::PushStyleColor(ImGuiCol_Button, browser_button_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, browser_button_hovered_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, browser_button_active_color);
        if (ImGui::Button("##BrowserMode", ImVec2(button_width,
                                                    button_height)))
        {

            if (browser_view_is_panel_visible()) browser_view_close();
            else browser_view_open();
        }
        ImGui::PopStyleColor(3);
        const char* browser_label = "Browser";
        const ImVec2 browser_text_size = ImGui::CalcTextSize(browser_label);
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(browser_button_pos.x + (button_width - browser_text_size.x) * 0.5f,
                browser_button_pos.y + (button_height - browser_text_size.y) * 0.5f),
            ImGui::GetColorU32(ImGuiCol_Text), browser_label);
        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip(browser_open ? "Close the browser panel" : "Open the browser panel");
        }

        ImGui::SetCursorPos(ImVec2(vr_button_x, button_y));

        ImVec2 button_pos = ImGui::GetCursorScreenPos();

        const bool xr_initialized = vr_session_is_initialized();
        const bool vr_mode_on = video_format_vr_mode() || xr_initialized || g_webxr_suspended;

        const ImVec4 vr_button_color = vr_mode_on
            ? ImVec4(0.20f, 0.45f, 0.62f, 1.00f)
            : ImVec4(0.16f, 0.48f, 0.25f, 1.00f);
        const ImVec4 vr_button_hovered_color = vr_mode_on
            ? ImVec4(0.24f, 0.52f, 0.70f, 1.00f)
            : ImVec4(0.21f, 0.57f, 0.30f, 1.00f);
        const ImVec4 vr_button_active_color = vr_mode_on
            ? ImVec4(0.16f, 0.38f, 0.53f, 1.00f)
            : ImVec4(0.13f, 0.40f, 0.21f, 1.00f);
        ImGui::PushStyleColor(ImGuiCol_Button, vr_button_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, vr_button_hovered_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, vr_button_active_color);

        if (ImGui::Button("##VRMode", ImVec2(button_width,
                                            button_height)))
        {

            if (xr_initialized || g_webxr_suspended)
            {

                if (xr_initialized)
                {

                    vr_session_shutdown();
                }
                g_webxr_suspended = false;
                if (browser_view_is_panel_visible())
                {

                    browser_view_set_capture_visible(true);
                }
                media_player_set_vr_preview_enabled(false);
                video_format_set_vr_mode(false);
                std::snprintf(status, status_size, "VR Mode off. OpenXR headset output stopped.");
            }
            else
            {

                video_format_set_vr_mode(true);
                media_player_set_vr_preview_enabled(true);
                
                if (vr_session_initialize())
                {

                    std::snprintf(status, status_size, "VR Mode on: %.120s", vr_session_status());
                }
                else
                {

                    const char* failure = vr_session_status();
                    media_player_set_vr_preview_enabled(false);
                    video_format_set_vr_mode(false);
                    std::snprintf(status, status_size, "VR Mode could not start: %.110s", failure);
                }
            }
        }
        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip(xr_initialized || g_webxr_suspended
                ? "Stop VR mode"
                : "Start OpenXR headset output (SteamVR must be running)");
        }

        ImGui::PopStyleColor(3);

        const char* label = "VR Mode";
        ImVec2 text_size = ImGui::CalcTextSize(label);
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(
                button_pos.x + (button_width - text_size.x) * 0.5f,
                button_pos.y + (button_height - text_size.y) * 0.5f
            ),
            ImGui::GetColorU32(ImGuiCol_Text),
            label
        );
        ImGui::EndMenuBar();
    }

    void draw_help_modal(void)
    {

        if (g_help_open_requested)
        {

            ImGui::OpenPopup("Tri_Player Application Guide");
            g_help_open_requested = false;
        }

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const ImVec2 available_size(
            std::max(1.0f, viewport->WorkSize.x - ui_scale_for_current_context(40.0f)),
            std::max(1.0f, viewport->WorkSize.y - ui_scale_for_current_context(40.0f)));
        const ImVec2 minimum_size(
            std::min(ui_scale_for_current_context(480.0f), available_size.x),
            std::min(ui_scale_for_current_context(360.0f), available_size.y));
        const ImVec2 guide_size(
            std::min(ui_scale_for_current_context(720.0f), available_size.x),
            std::min(ui_scale_for_current_context(600.0f), available_size.y));
        const ImVec2 viewport_center(
            viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
            viewport->WorkPos.y + viewport->WorkSize.y * 0.5f);
        ImGui::SetNextWindowPos(viewport_center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSizeConstraints(minimum_size, available_size);
        ImGui::SetNextWindowSize(guide_size, ImGuiCond_Appearing);
        if (!ImGui::BeginPopupModal("Tri_Player Application Guide", &g_help_open,
                                ImGuiWindowFlags_NoSavedSettings))
        {

            return;
        }

        ImGui::TextUnformatted("Tri_Player - Application Guide");
        ImGui::Separator();
        if (ImGui::BeginTabBar("##TriPlayerGuideTabs"))
        {

            if (ImGui::BeginTabItem("Basics"))
            {

                ImGui::TextWrapped("Tri_Player is a desktop and VR video player with video-format controls and supported device integrations.");
                ImGui::Spacing();
                ImGui::BulletText("Media: browse for videos. Double-click a file to open it.");
                ImGui::BulletText("Audio: choose your audio output from Audio > Select Source or Video Settings.");
                ImGui::BulletText("Video Settings: adjust video format and playback options.");
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("VR Controls"))
            {

                ImGui::BulletText("Menu visible: point at an item and pull a trigger; thumbsticks scroll.");
                ImGui::BulletText("Menu hidden: hold a trigger and move the controller to reposition video; thumbsticks zoom.");
                ImGui::BulletText("Left D-pad Right or right B: show / hide the VR menu.");
                ImGui::BulletText("Left D-pad Down or right A: play / pause. With the menu open, this also closes it.");
                ImGui::TextDisabled("Controller input requires SteamVR / OpenXR.");
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Devices"))
            {

                ImGui::TextUnformatted("Supported devices");
                ImGui::BulletText("Steam Frame - controller input via SteamVR / OpenXR.");
                ImGui::BulletText("Keon 2, PowerBlow, PowerShot - Bluetooth Low Energy (BLE).");
                ImGui::Spacing();
                ImGui::TextUnformatted("Bluetooth setup");
                ImGui::BulletText("Enable Bluetooth in Windows, power on the device, and keep it nearby.");
                ImGui::BulletText("Open Devices, scan, select the device, and connect.");
                ImGui::BulletText("Scan for PowerBlow and PowerShot one at a time; they share a scanner.");
                ImGui::TextDisabled("Other devices may not work. Keep them awake and nearby; closing Devices won't disconnect them.");
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Settings & Notes"))
            {

                ImGui::BulletText("Use Video Settings to select audio output and video format.");
                ImGui::BulletText("Video-format auto-detection can identify each video's format.");
                ImGui::BulletText("GUI scale can be adjusted; Ctrl + mouse wheel changes scale by 5%.");
                ImGui::TextDisabled("Steam Frame controls are separate from Bluetooth scanning.");
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }

        ImGui::Separator();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ui_scale_for_current_context(90.0f));
        
        if (ImGui::Button("Close", ImVec2(ui_scale_for_current_context(80.0f),
                                        ui_scale_for_current_context(30.0f))))
        {

            g_help_open = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    void draw_license_modal(void)
    {

        if (g_license_open_requested)
        {

            ImGui::OpenPopup("Tri_Player License & Legal Notices");
            g_license_open_requested = false;
        }

        ImGui::SetNextWindowSize(ImVec2(ui_scale_for_current_context(560.0f),
                                        ui_scale_for_current_context(400.0f)), ImGuiCond_Appearing);
        if (!ImGui::BeginPopupModal("Tri_Player License & Legal Notices", &g_license_open,
                                ImGuiWindowFlags_NoSavedSettings))
        {

            return;
        }
        ImGui::TextUnformatted("Tri_Player");
        ImGui::Separator();
        ImGui::TextWrapped("Copyright (C) 2026 Tri_Player contributors.");
        ImGui::Spacing();
        ImGui::TextWrapped("Tri_Player application code is licensed under the GNU General Public License version 3 only (GPL-3.0-only). You may copy, redistribute, and modify covered code under the license terms.");
        ImGui::Spacing();
        ImGui::TextWrapped("The software is provided without warranty. See the complete LICENSE file distributed with the application/source for the full license terms, warranty disclaimer, and your rights and obligations.");
        ImGui::Spacing();
        ImGui::TextWrapped("Third-party libraries and components have separate licenses and notices. See THIRD_PARTY_NOTICES.md for the project notice summary and links/locations of component license information.");
        ImGui::Spacing();
        ImGui::TextWrapped("Binary releases containing the optional libmpv package require package-specific review of bundled component notices and corresponding-source obligations. See third_party/mpv/README.md.");
        ImGui::Separator();
        ImGui::TextDisabled("Full license text: LICENSE (repository/source distribution). Third-party summary: THIRD_PARTY_NOTICES.md.");
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ui_scale_for_current_context(90.0f));
        
        if (ImGui::Button("Close", ImVec2(ui_scale_for_current_context(80.0f), ui_scale_for_current_context(30.0f))))
        {

            g_license_open = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    void draw_update_modal(void)
    {

        if (g_update_open_requested)
        {

            ImGui::OpenPopup("Tri_Player Updates");
            g_update_open_requested = false;
        }

        ImGui::SetNextWindowSize(ImVec2(ui_scale_for_current_context(720.0f),
                                        ui_scale_for_current_context(650.0f)), ImGuiCond_Appearing);
        if (!ImGui::BeginPopupModal("Tri_Player Updates", &g_update_open,
                                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize))
        {

            return;
        }

        const update_service::Snapshot snapshot = update_service::get_snapshot();
        ImGui::TextUnformatted("Tri_Player update checker");
        ImGui::Separator();
        ImGui::Text("Installed version: %s (%s)",
                    snapshot.current_version.c_str(), snapshot.current_channel.c_str());

        if (!snapshot.last_checked_utc.empty())
        {

            ImGui::TextDisabled("Last successful check: %s", snapshot.last_checked_utc.c_str());
        }

        ImGui::Spacing();
        switch (snapshot.status)
        {
            case update_service::Status::NotChecked:
                ImGui::TextWrapped("Updates have not been checked yet.");
                break;
            case update_service::Status::Checking:
                ImGui::TextUnformatted("Checking GitHub releases...");
                ImGui::TextDisabled("The request is running in the background. Tri_Player remains responsive.");
                break;
            case update_service::Status::UpToDate:
                ImGui::TextUnformatted("You're up to date.");
                if (!snapshot.from_cache)
                {

                    ImGui::TextWrapped("%s", snapshot.message.c_str());
                }
                break;
            case update_service::Status::UpdateAvailable:
                ImGui::TextUnformatted("An update is available.");
                ImGui::Text("Available version: %s (%s)",
                            snapshot.available_version.c_str(), snapshot.available_channel.c_str());
                if (!snapshot.release_date.empty())
                {

                    ImGui::TextWrapped("Published: %s", snapshot.release_date.c_str());
                }
                if (!snapshot.from_cache)
                {

                    ImGui::TextWrapped("%s", snapshot.message.c_str());
                }
                if (!snapshot.installer_available)
                {

                    ImGui::TextWrapped("This release does not yet provide %s. You can review the release notes, but in-app installation is not available for this release.",
                                       "Tri_Player_Setup_x64.exe");
                }
                ImGui::Spacing();
                ImGui::TextUnformatted("Release notes");
                ImGui::BeginChild("##TriPlayerUpdateReleaseNotes",
                    ImVec2(0.0f, ui_scale_for_current_context(285.0f)), true,
                    ImGuiWindowFlags_HorizontalScrollbar);
                if (snapshot.release_notes.empty())
                {

                    ImGui::TextDisabled("This release does not include release notes.");
                }
                else
                {

                    ImGui::TextUnformatted(snapshot.release_notes.c_str());
                }
                ImGui::EndChild();
                break;
            case update_service::Status::NoCompatibleRelease:
                ImGui::TextUnformatted("No compatible releases were found.");
                if (!snapshot.from_cache)
                {

                    ImGui::TextWrapped("%s", snapshot.message.c_str());
                }
                break;
            case update_service::Status::Error:
                ImGui::TextUnformatted("The update check could not be completed.");
                ImGui::TextWrapped("%s", snapshot.message.c_str());
                break;
            case update_service::Status::DownloadingInstaller:
            {
                ImGui::TextUnformatted("Downloading the verified installer...");
                const float progress = snapshot.installer_size > 0
                    ? static_cast<float>(snapshot.installer_downloaded_bytes) /
                      static_cast<float>(snapshot.installer_size)
                    : 0.0f;
                char progress_label[96]{};
                std::snprintf(progress_label, sizeof(progress_label), "%llu / %llu bytes",
                    static_cast<unsigned long long>(snapshot.installer_downloaded_bytes),
                    static_cast<unsigned long long>(snapshot.installer_size));
                ImGui::ProgressBar(std::clamp(progress, 0.0f, 1.0f), ImVec2(-1.0f, 0.0f), progress_label);
                ImGui::TextDisabled("The installer is written to a temporary directory and SHA-256 verified before it can run.");
                break;
            }
            case update_service::Status::InstallerReady:
                ImGui::TextUnformatted("Installer downloaded and verified.");
                ImGui::TextWrapped("%s", snapshot.message.c_str());
                ImGui::TextWrapped("Choose Install and Restart when you are ready. Tri_Player will close, ending any active playback or VR session, and the verified setup program will perform the upgrade.");
                break;
            case update_service::Status::DownloadError:
                ImGui::TextUnformatted("The installer could not be downloaded or started.");
                ImGui::TextWrapped("%s", snapshot.message.c_str());
                break;
        }

        if (snapshot.from_cache)
        {

            ImGui::TextDisabled("%s", snapshot.message.c_str());
        }

        ImGui::Separator();
        if (snapshot.status == update_service::Status::UpdateAvailable &&
            !snapshot.release_url.empty())
        {

            if (ImGui::Button("View Release on GitHub",
                              ImVec2(ui_scale_for_current_context(190.0f),
                                     ui_scale_for_current_context(32.0f))))
            {

                const HINSTANCE result = ShellExecuteA(nullptr, "open",
                    snapshot.release_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                if (reinterpret_cast<std::intptr_t>(result) <= 32)
                {

                    app_log("update", "Could not open GitHub release page (ShellExecute result %lld)",
                            static_cast<long long>(reinterpret_cast<std::intptr_t>(result)));
                }
            }
        }

        if (snapshot.status == update_service::Status::UpdateAvailable &&
            snapshot.installer_available && snapshot.installer_download_supported)
        {
            if (!snapshot.installed_copy)
            {
                ImGui::TextWrapped("This copy is not running from its registered installation directory. In-app installation is disabled for portable and development copies so it cannot create a second installation. Use View Release on GitHub to update manually.");
            }
            else
            {
                if (ImGui::Button("Download Update",
                                  ImVec2(ui_scale_for_current_context(150.0f),
                                         ui_scale_for_current_context(32.0f))))
                {
                    g_update_install_confirm = false;
                    if (!update_service::start_installer_download())
                    {
                        app_log("update", "Could not start the installer download");
                    }
                }
            }
        }
        else if (snapshot.status == update_service::Status::UpdateAvailable &&
                 snapshot.installer_available && !snapshot.installer_download_supported)
        {
            ImGui::TextWrapped("The release has an installer asset, but GitHub did not provide a valid SHA-256 digest. In-app installation is disabled for safety. Use View Release on GitHub instead.");
        }

        if (snapshot.status == update_service::Status::DownloadingInstaller)
        {
            ImGui::SameLine();
            if (ImGui::Button("Cancel Download",
                              ImVec2(ui_scale_for_current_context(145.0f),
                                     ui_scale_for_current_context(32.0f))))
            {
                update_service::cancel_installer_download();
            }
        }

        if (snapshot.status == update_service::Status::InstallerReady)
        {
            if (!g_update_install_confirm)
            {
                if (ImGui::Button("Install and Restart...",
                                  ImVec2(ui_scale_for_current_context(190.0f),
                                         ui_scale_for_current_context(32.0f))))
                {
                    g_update_install_confirm = true;
                }
            }
            else
            {
                ImGui::TextWrapped("Confirm that you want to close Tri_Player and launch the verified installer now.");
                if (ImGui::Button("Confirm and Exit",
                                  ImVec2(ui_scale_for_current_context(150.0f),
                                         ui_scale_for_current_context(32.0f))))
                {
                    if (update_service::launch_installer_and_exit())
                    {
                        g_update_open = false;
                        ImGui::CloseCurrentPopup();
                    }
                    else
                    {
                        g_update_install_confirm = false;
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(ui_scale_for_current_context(90.0f),
                                                     ui_scale_for_current_context(32.0f))))
                {
                    g_update_install_confirm = false;
                }
            }
        }

        if (snapshot.status == update_service::Status::DownloadError &&
            snapshot.installed_copy && snapshot.installer_download_supported)
        {
            ImGui::SameLine();
            if (ImGui::Button("Retry Download",
                              ImVec2(ui_scale_for_current_context(135.0f),
                                     ui_scale_for_current_context(32.0f))))
            {
                if (!update_service::start_installer_download())
                {
                    app_log("update", "Could not restart the installer download");
                }
            }
        }

        ImGui::SameLine();
        const bool busy = snapshot.status == update_service::Status::Checking ||
            snapshot.status == update_service::Status::DownloadingInstaller ||
            snapshot.status == update_service::Status::InstallerReady;
        ImGui::BeginDisabled(busy);
        if (ImGui::Button("Check Again",
                           ImVec2(ui_scale_for_current_context(120.0f),
                                  ui_scale_for_current_context(32.0f))))
        {

            g_update_install_confirm = false;
            update_service::start_check(true);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Close",
                          ImVec2(ui_scale_for_current_context(80.0f),
                                 ui_scale_for_current_context(32.0f))))
        {

            g_update_open = false;
            g_update_install_confirm = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    void draw_video_settings_contents(bool embedded_vr_panel)
    {

        ensure_audio_outputs_loaded();
        const MediaPlayerState audio_state = media_player_get_state_snapshot();
        std::string selected_audio_label = "System default (Auto)";
        
        for (const MediaAudioOutput& output : g_audio_outputs)
        {

            if (output.name == g_selected_audio_output)
            {

                selected_audio_label = audio_output_display_name(output);
                break;
            }
        }

        ImGui::TextUnformatted("Audio source");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ui_scale_for_current_context(embedded_vr_panel ? 520.0f : 300.0f));
        ImGui::BeginDisabled(!audio_state.available);
       
        if (ImGui::BeginCombo("##VideoSettingsAudioSource", selected_audio_label.c_str()))
        {

            for (const MediaAudioOutput& output : g_audio_outputs)
            {

                const std::string label = audio_output_display_name(output);
                const std::string item_id = label + "##VideoSettingsAudio_" + output.name;
                
                if (ImGui::Selectable(item_id.c_str(), output.name == g_selected_audio_output))
                {

                    set_audio_output_from_settings(output);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();

        if (ImGui::SmallButton("Refresh##VideoSettingsAudio"))
        {

            refresh_audio_outputs();
        }

        if (!audio_state.available)
        {

            ImGui::TextDisabled("Audio output selection is unavailable until the media player is initialized.");
        }

        if (!embedded_vr_panel)
        {

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextUnformatted("Interface");
            ImGui::Separator();

            constexpr int min_scale_percent = static_cast<int>(kMinGuiScale * 100.0f);
            constexpr int max_scale_percent = static_cast<int>(kMaxGuiScale * 100.0f);

            if (!g_gui_scale_slider_was_active)
            {

                g_gui_scale_slider_percent = static_cast<int>(std::lround(g_gui_scale * 100.0f));
            }

            ImGui::SetNextItemWidth(ui_scale_for_current_context(300.0f));
            const bool scale_changed = slider_int_with_progress("GUI scale", &g_gui_scale_slider_percent,
                                                                min_scale_percent, max_scale_percent, "%d%%");
            if (scale_changed)
            {
                
                g_gui_scale_slider_percent = std::clamp(((g_gui_scale_slider_percent + 2) / 5) * 5,
                                                        min_scale_percent, max_scale_percent);
            }

            const bool scale_slider_active = ImGui::IsItemActive();
            const bool scale_slider_released = ImGui::IsItemDeactivatedAfterEdit();
            
            if (scale_slider_released)
            {

                request_gui_scale_change(static_cast<float>(g_gui_scale_slider_percent) / 100.0f);
            }

            g_gui_scale_slider_was_active = scale_slider_active;

            ImGui::SameLine();
            if (ImGui::SmallButton("Reset##GuiScale"))
            {

                g_gui_scale_slider_percent = 100;
                g_gui_scale_slider_was_active = false;
                request_gui_scale_change(1.0f);
            }

            ImGui::TextDisabled("Shortcut: hold Ctrl and scroll the mouse wheel to change scale by 5%.");
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextUnformatted("Video format");
        ImGui::Separator();

        bool auto_detect = video_format_auto_detect();
        
        if (ImGui::Checkbox("Auto-detect the format of each video", &auto_detect))
        {

            video_format_set_auto_detect(auto_detect);
        }
        
        if (!embedded_vr_panel)
        {

            bool desktop_preview = media_player_vr_preview_enabled();
            ImGui::BeginDisabled(vr_session_is_initialized());
            
            if (ImGui::Checkbox("Desktop VR preview (side-by-side eyes)", &desktop_preview))
            {

                if (desktop_preview && !video_format_vr_mode())
                {

                    video_format_set_vr_mode(true);
                }

                media_player_set_vr_preview_enabled(desktop_preview);
                
                if (desktop_preview)
                {

                    g_vr_preview_yaw = 0.0f;
                    g_vr_preview_pitch = 0.0f;
                    g_vr_preview_camera_fov = 90.0f;
                }
                else if (!vr_session_is_initialized())
                {

                    video_format_set_vr_mode(false);
                }
            }

            ImGui::EndDisabled();
            
            if (desktop_preview && video_format_vr_mode())
            {

                ImGui::TextDisabled("Right-drag to look around; mouse wheel to zoom.");
                
                if (ImGui::SmallButton("Reset preview view"))
                {

                    g_vr_preview_yaw = 0.0f;
                    g_vr_preview_pitch = 0.0f;
                    g_vr_preview_camera_fov = 90.0f;
                    media_player_set_vr_preview_view(g_vr_preview_yaw, g_vr_preview_pitch, g_vr_preview_camera_fov);
                }

                ImGui::SameLine();
                ImGui::TextDisabled("Yaw %.0f  Pitch %.0f  FOV %.0f", g_vr_preview_yaw,
                                    g_vr_preview_pitch, g_vr_preview_camera_fov);
            }
        }

        ImGui::Spacing();
        ImGui::Separator();
        
        if (embedded_vr_panel)
        {

            ImGui::TextDisabled("Headset output is controlled by the desktop top-right VR Mode button.");
        }
        
        ImGui::TextUnformatted("Audio language and subtitles");
        ImGui::Separator();
        const float track_combo_width = ui_scale_for_current_context(embedded_vr_panel ? 520.0f : 390.0f);

        const MediaTrack* selected_audio_track = nullptr;
        for (const MediaTrack& track : audio_state.audio_tracks)
        {

            if (track.selected)
            {

                selected_audio_track = &track;
                break;
            }
        }
        const std::string selected_audio_track_label = selected_audio_track
            ? audio_track_display_name(*selected_audio_track)
            : (audio_state.loaded ? "No audio track selected" : "Open a video to view audio tracks");

        ImGui::SetNextItemWidth(track_combo_width);
        ImGui::BeginDisabled(!audio_state.loaded || audio_state.audio_tracks.empty());
        if (ImGui::BeginCombo("Audio language / track", selected_audio_track_label.c_str()))
        {

            for (const MediaTrack& track : audio_state.audio_tracks)
            {

                const std::string label = audio_track_display_name(track);
                const std::string item_id = label + "##AudioTrack_" + std::to_string(track.id);
                if (ImGui::Selectable(item_id.c_str(), track.selected))
                {

                    media_player_set_audio_track(track.id);
                }
                if (track.selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();

        const MediaTrack* selected_subtitle_track = nullptr;
        for (const MediaTrack& track : audio_state.subtitle_tracks)
        {

            if (track.selected)
            {

                selected_subtitle_track = &track;
                break;
            }
        }
        const std::string selected_subtitle_label = selected_subtitle_track
            ? subtitle_track_display_name(*selected_subtitle_track) : "Off";

        ImGui::SetNextItemWidth(track_combo_width);
        ImGui::BeginDisabled(!audio_state.loaded || audio_state.subtitle_tracks.empty());
        if (ImGui::BeginCombo("Subtitles", selected_subtitle_label.c_str()))
        {

            if (ImGui::Selectable("Off##SubtitleTrack_Off", selected_subtitle_track == nullptr))
            {

                media_player_set_subtitle_track(-1);
            }
            if (!selected_subtitle_track) ImGui::SetItemDefaultFocus();

            for (const MediaTrack& track : audio_state.subtitle_tracks)
            {

                const std::string label = subtitle_track_display_name(track);
                const std::string item_id = label + "##SubtitleTrack_" + std::to_string(track.id);
                if (ImGui::Selectable(item_id.c_str(), track.selected))
                {

                    media_player_set_subtitle_track(track.id);
                }
                if (track.selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();

        ImGui::TextDisabled("English audio is preferred automatically when available. Subtitles start Off for each video.");
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        VideoFormat format = video_format_get();
        bool changed = false;
        const float combo_width = ui_scale_for_current_context(embedded_vr_panel ? 420.0f : 230.0f);

        static const VrProjection projections[] = {
            VrProjection::Perspective, VrProjection::Fisheye,
            VrProjection::Equirectangular, VrProjection::Cubemap};
        ImGui::SetNextItemWidth(combo_width);
        
        if (ImGui::BeginCombo("Projection", video_format_projection_name(format.projection)))
        {

            for (VrProjection projection : projections)
            {

                if (ImGui::Selectable(video_format_projection_name(projection), projection == format.projection))
                {

                    format.projection = projection;
                    changed = true;
                }
            }

            ImGui::EndCombo();
        }

        if (format.projection == VrProjection::Cubemap)
        {

            ImGui::TextWrapped("Cubemap preview expects six square faces in a 3x2 grid: +X, -X, +Y / -Y, +Z, -Z.");
        }

        static const VrStereo stereos[] = {VrStereo::Mono, VrStereo::SideBySide, VrStereo::TopBottom};
        ImGui::SetNextItemWidth(combo_width);
        
        if (ImGui::BeginCombo("Stereo", video_format_stereo_name(format.stereo)))
        {

            for (VrStereo stereo : stereos)
            {

                if (ImGui::Selectable(video_format_stereo_name(stereo), stereo == format.stereo))
                {

                    format.stereo = stereo;
                    changed = true;
                }
            }

            ImGui::EndCombo();
        }

        if (format.stereo == VrStereo::SideBySide)
        {

            int alignment_percent = static_cast<int>(std::lround(format.stereo_horizontal_offset * 100.0));
            ImGui::SetNextItemWidth(combo_width);
            if (slider_int_with_progress("SBS horizontal alignment", &alignment_percent,
                                         -50, 50, "%+d%%"))
            {

                format.stereo_horizontal_offset = static_cast<double>(alignment_percent) / 100.0;
                changed = true;
            }
            ImGui::TextDisabled("Positive moves the left-eye picture left and the right-eye picture right.");
            if (ImGui::Checkbox("Swap SBS eyes", &format.stereo_swap_eyes))
            {

                changed = true;
            }
            ImGui::TextDisabled("Try this if 3D depth looks reversed or difficult to fuse.");
        }

        static const VrAspect aspects[] = {VrAspect::Auto, VrAspect::StandardHD, VrAspect::Wide};
        ImGui::SetNextItemWidth(combo_width);
        
        if (ImGui::BeginCombo("Aspect ratio", video_format_aspect_name(format.aspect)))
        {

            for (VrAspect aspect : aspects)
            {

                if (ImGui::Selectable(video_format_aspect_name(aspect), aspect == format.aspect))
                {

                    format.aspect = aspect;
                    changed = true;
                }
            }

            ImGui::EndCombo();
        }

        const bool fov_applies = format.projection == VrProjection::Fisheye ||
                                format.projection == VrProjection::Equirectangular;
        static const int fovs[] = {0, 180, 190, 200, 220, 360};
        char fov_label[24] = "Auto";
        
        if (format.fov_degrees > 0)
        {

            std::snprintf(fov_label, sizeof(fov_label), "%d degrees", format.fov_degrees);
        }
        
        ImGui::BeginDisabled(!fov_applies);
        ImGui::SetNextItemWidth(combo_width);
       
        if (ImGui::BeginCombo("Field of view", fov_label))
        {

            for (int fov : fovs)
            {

                char item[24] = "Auto";
                
                if (fov > 0)
                {

                    std::snprintf(item, sizeof(item), "%d degrees", fov);
                }
                
                if (ImGui::Selectable(item, fov == format.fov_degrees))
                {

                    format.fov_degrees = fov;
                    changed = true;
                }
            }

            ImGui::EndCombo();
        }

        ImGui::EndDisabled();

        if (changed)
        {

            video_format_set(format);
        }

        ImGui::Spacing();

        if (ImGui::Button("Detect again", ImVec2(ui_scale_for_current_context(120.0f),
                                                ui_scale_for_current_context(24.0f))))
        {

            video_format_redetect();
        }

        if (!embedded_vr_panel)
        {

            const float logging_button_width = ui_scale_for_current_context(124.0f);
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - logging_button_width);
            
            if (ImGui::Button(app_log_is_enabled() ? "Logging: ON" : "Logging: OFF",
                            ImVec2(logging_button_width, ui_scale_for_current_context(24.0f))))
            {

                const bool enable_logging = !app_log_is_enabled();
                app_log_set_enabled(enable_logging ? 1 : 0);
                media_player_set_logging_enabled(enable_logging);
            }
        }

    }

    void draw_gui_scale_confirmation_popup();

    void draw_video_settings_popup(const ImVec2& button_min)
    {

        ImGui::SetNextWindowPos(ImVec2(button_min.x, button_min.y - 6.0f), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(ui_scale_for_current_context(380.0f), 0.0f),
            ImVec2(ui_scale_for_current_context(520.0f), ui_scale_for_current_context(640.0f)));
        if (!ImGui::BeginPopup("VideoSettingsPopup"))
        {

            g_video_settings_open = false;
            return;
        }

        g_video_settings_open = true;
        draw_video_settings_contents(false);
        draw_gui_scale_confirmation_popup();
        ImGui::EndPopup();
    }

    void draw_gui_scale_confirmation_popup()
    {

        if (!g_gui_scale_confirmation_pending || !g_base_style_valid ||
            std::fabs(g_applied_gui_scale - g_gui_scale) >= 0.001f)
        {

            return;
        }

        if (g_gui_scale_confirmation_open_requested)
        {

            ImGui::OpenPopup("ConfirmGuiScalePopup");
            g_gui_scale_confirmation_open_requested = false;
        }

        const float previous_scale = std::clamp(g_gui_scale_previous, kMinGuiScale, kMaxGuiScale);
        const float requested_scale = std::clamp(g_gui_scale, kMinGuiScale, kMaxGuiScale);

        const ImGuiStyle requested_style = ImGui::GetStyle();
        ImGui::GetStyle() = g_base_style;
        ImGui::GetStyle().ScaleAllSizes(previous_scale);

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const ImVec2 center(viewport->Pos.x + viewport->Size.x * 0.5f,
                            viewport->Pos.y + viewport->Size.y * 0.5f);
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(430.0f * previous_scale, 174.0f * previous_scale),
                                ImGuiCond_Appearing);

        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar |
                                    ImGuiWindowFlags_NoResize |
                                    ImGuiWindowFlags_NoMove |
                                    ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoCollapse;
        if (ImGui::BeginPopupModal("ConfirmGuiScalePopup", nullptr, flags))
        {

            ImGui::SetWindowFontScale(previous_scale / requested_scale);
            ImGui::TextUnformatted("Are you sure?");
            ImGui::Spacing();
            ImGui::TextWrapped("Keep the new GUI scale of %d%%? The previous scale was %d%%.",
                            static_cast<int>(std::lround(requested_scale * 100.0f)),
                            static_cast<int>(std::lround(previous_scale * 100.0f)));
            ImGui::Spacing();

            const float button_width = 142.0f * previous_scale;
            const float button_height = 34.0f * previous_scale;
            const float available_width = ImGui::GetContentRegionAvail().x;
            const float buttons_width = button_width * 2.0f + ImGui::GetStyle().ItemSpacing.x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (available_width - buttons_width) * 0.5f));
            
            if (ImGui::Button("Yes", ImVec2(button_width, button_height)))
            {

                g_gui_scale_confirmation_pending = false;
                g_gui_scale_slider_percent = static_cast<int>(std::lround(g_gui_scale * 100.0f));
                ImGui::CloseCurrentPopup();
            }

            ImGui::SameLine();
            
            if (ImGui::Button("Revert", ImVec2(button_width, button_height)))
            {

                g_gui_scale = previous_scale;
                g_gui_scale_slider_percent = static_cast<int>(std::lround(previous_scale * 100.0f));
                g_gui_scale_slider_was_active = false;
                g_gui_scale_confirmation_pending = false;
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndPopup();
        }

        ImGui::GetStyle() = requested_style;
    }


}

void ui_desktop_apply_scale(void)
{

    if (!g_base_style_valid)
    {

        return;
    }

    if (std::fabs(g_applied_gui_scale - g_gui_scale) < 0.001f)
    {

        return;
    }

    ImGui::GetStyle() = g_base_style;
    ImGui::GetStyle().ScaleAllSizes(g_gui_scale);
    ImGui::GetIO().FontGlobalScale = g_gui_scale;
    g_applied_gui_scale = g_gui_scale;
}

float ui_desktop_scale_value(float value)
{

    return value * g_gui_scale;
}

unsigned int ui_load_device_image(void)
{

    static unsigned int texture = 0;
    static bool loaded = false;
    
    if (!loaded)
    {

        loaded = true;
        texture = load_png_texture(find_resource_directory() / "Keon2.png");
    }
    return texture;
}

static void draw_vr_ar_settings_popup(const ImVec2& button_max,
                                      float playback_bar_top_y,
                                      char* status,
                                      size_t status_size)
{

    if (!g_vr_ar_settings_open || !vr_session_alpha_blend_enabled()) return;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float popup_width = std::min(640.0f, std::max(280.0f, display.x - 24.0f));

    constexpr float kPopupGap = 12.0f;
    constexpr float kTopMargin = 12.0f;
    const float available_above_bar = playback_bar_top_y - kTopMargin - kPopupGap;
    
    if (available_above_bar < 180.0f) return;
    
    const float popup_height = std::min(500.0f, available_above_bar);
    const float popup_y = playback_bar_top_y - popup_height - kPopupGap;

    float popup_x = button_max.x - popup_width;
    popup_x = std::clamp(popup_x, 12.0f, std::max(12.0f, display.x - popup_width - 12.0f));

    ImGui::SetNextWindowPos(ImVec2(popup_x, popup_y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(popup_width, popup_height), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 15.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 14.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(9.0f, 7.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.985f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.95f));

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse;
    if (ImGui::Begin("VRARSettingsPopup", nullptr, flags))
    {

        ImGui::TextUnformatted("AR SETTINGS");
        ImGui::SameLine();
        ImGui::TextDisabled("Background removal");
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 26.0f);
        
        if (ImGui::SmallButton("X")) g_vr_ar_settings_open = false;
        
        ImGui::Separator();

        ImGui::BeginChild("VRARSettingsScroll", ImVec2(0.0f, -56.0f),
                          ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar);

        ImGui::TextUnformatted("KEY COLOR");
        
        const float picker_width = 248.0f;
        const float content_width = ImGui::GetContentRegionAvail().x;
        
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (content_width - picker_width) * 0.5f));
        ImGui::SetNextItemWidth(picker_width);
        
        if (ImGui::ColorPicker3("##ARKeyColor", g_chroma_key_settings.key_color,
            ImGuiColorEditFlags_NoAlpha |
            ImGuiColorEditFlags_NoInputs |
            ImGuiColorEditFlags_NoSidePreview |
            ImGuiColorEditFlags_NoOptions |
            ImGuiColorEditFlags_NoLabel |
            ImGuiColorEditFlags_PickerHueWheel))
        {

            g_chroma_key_settings.chroma_key_enabled = true;
            g_chroma_key_settings.sampled_color_count = 0;
            std::fill_n(g_chroma_key_settings.sampled_color_radii, 3, 0.0f);
            std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                          "Manual color selected. Multi-area samples are cleared.");
        }

        if (g_chroma_key_settings.sampled_color_count > 0)
        {

            ImGui::TextDisabled("Sampled background tones:");
            
            for (int sample = 0; sample < g_chroma_key_settings.sampled_color_count; ++sample)
            {

                if (sample > 0) ImGui::SameLine();
                const float* color = g_chroma_key_settings.sampled_colors[sample];
                ImGui::ColorButton((std::string("##ARSampleTone") + std::to_string(sample)).c_str(),
                    ImVec4(color[0], color[1], color[2], 1.0f),
                    ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
                    ImVec2(26.0f, 18.0f));
            }

            ImGui::SameLine();
            
            if (ImGui::SmallButton("Clear sampled tones"))
            {

                g_chroma_key_settings.sampled_color_count = 0;
                std::fill_n(g_chroma_key_settings.sampled_color_radii, 3, 0.0f);
                std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                              "Sampled tones cleared. The color wheel is active.");
            }
        }

        ImGui::Spacing();

        const float mode_button_width = std::max(0.0f,
            (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f);

        if (!g_vr_ar_sample_mode_active)
        {

            if (ImGui::Button("Select 3 background areas", ImVec2(mode_button_width, 36.0f)))
            {

                g_vr_ar_sample_mode_active = true;
                g_vr_ar_sample_count = 0;
                std::memset(g_vr_ar_pending_samples, 0, sizeof(g_vr_ar_pending_samples));
                std::fill_n(g_vr_ar_pending_sample_radii, 3, 0.0f);
                std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                              "Pick light, mid-tone, and shadowed background areas. Press and release for each.");
            }
        }
        else
        {

            if (ImGui::Button("Cancel sampling", ImVec2(mode_button_width, 36.0f)))
                ui_vr_ar_color_sampling_cancel();
        }

        ImGui::SameLine();
        if (!g_chroma_key_settings.chroma_key_enabled)
        {

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.48f, 0.24f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.58f, 0.30f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.40f, 0.20f, 1.0f));
        }
        const bool see_through_clicked = ImGui::Button("See Through", ImVec2(mode_button_width, 36.0f));
        if (!g_chroma_key_settings.chroma_key_enabled) ImGui::PopStyleColor(3);
        if (see_through_clicked)
        {

            if (g_vr_ar_sample_mode_active) ui_vr_ar_color_sampling_cancel();
            g_chroma_key_settings.chroma_key_enabled = false;
            g_chroma_key_settings.matte_preview = false;
            std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                          "See Through is active. Select background areas or a key color to make colors inside the media transparent.");
        }

        ImGui::TextDisabled("%s", g_vr_ar_sample_status);
        ImGui::Separator();
        ImGui::TextUnformatted("TUNING");
        ImGui::SetNextItemWidth(-1.0f);
        slider_float_with_progress("Similarity", &g_chroma_key_settings.threshold,
                                    0.01f, 0.55f, "%.2f");
        ImGui::SetNextItemWidth(-1.0f);
        slider_float_with_progress("Edge softness", &g_chroma_key_settings.softness,
                                    0.001f, 0.25f, "%.3f");

        if (ImGui::TreeNodeEx("Advanced", ImGuiTreeNodeFlags_None))
        {

            ImGui::SetNextItemWidth(-1.0f);
            slider_float_with_progress("Spill reduction", &g_chroma_key_settings.spill_suppression,
                                        0.0f, 1.0f, "%.2f");
            ImGui::Checkbox("Protect separate subject areas", &g_chroma_key_settings.edge_connected);
            ImGui::Checkbox("Matte preview", &g_chroma_key_settings.matte_preview);
            if (g_chroma_key_settings.matte_preview)
                ImGui::TextWrapped("White shows kept areas; black shows removed areas.");
            ImGui::TreePop();
        }

        ImGui::EndChild();
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.12f, 0.13f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.16f, 0.17f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.44f, 0.09f, 0.10f, 1.0f));
        
        if (ImGui::Button("Exit AR", ImVec2(-1.0f, 38.0f)))
        {

            if (vr_session_set_alpha_blend_enabled(false))
            {

                g_vr_ar_settings_open = false;
                g_chroma_key_settings.matte_preview = false;
            }
            else if (status && status_size > 0)
            {

                std::snprintf(status, status_size, "Could not exit AR mode in the active OpenXR session.");
            }
        }

        ImGui::PopStyleColor(3);
        vr_preview_set_chroma_key_settings(g_chroma_key_settings);
    }

    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

static void draw_playback_bar_body(GLFWwindow* window, char* status, size_t status_size)
{

    const bool scale_vr_playback_ui = g_drawing_vr_panel;
    auto push_vr_playback_ui_scale = [&]()
    {

        g_drawing_vr_playback_bar = true;
        ImGui::SetWindowFontScale(kVrPlaybackUiScale);
        const ImGuiStyle base_style = ImGui::GetStyle();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
            ImVec2(base_style.FramePadding.x * kVrPlaybackUiScale,
                   base_style.FramePadding.y * kVrPlaybackUiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
            ImVec2(base_style.ItemSpacing.x * kVrPlaybackUiScale,
                   base_style.ItemSpacing.y * kVrPlaybackUiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing,
            ImVec2(base_style.ItemInnerSpacing.x * kVrPlaybackUiScale,
                   base_style.ItemInnerSpacing.y * kVrPlaybackUiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize,
            base_style.GrabMinSize * kVrPlaybackUiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,
            base_style.FrameRounding * kVrPlaybackUiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding,
            base_style.GrabRounding * kVrPlaybackUiScale);
    };
    auto pop_vr_playback_ui_scale = [&]()
    {

        ImGui::PopStyleVar(6);
        ImGui::SetWindowFontScale(1.0f);
        g_drawing_vr_playback_bar = false;
    };

    if (scale_vr_playback_ui) push_vr_playback_ui_scale();

    static std::map<std::string, std::chrono::steady_clock::time_point> last_section_log;
    
    auto log_slow_section = [&](const char* name, std::chrono::steady_clock::time_point started)
    {

        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms = std::chrono::duration<double, std::milli>(now - started).count();
        
        if (elapsed_ms >= 8.0 && now - last_section_log[name] >= std::chrono::milliseconds(500))
        {

            app_log("ui", "SLOW section %s %.2fms", name, elapsed_ms);
            last_section_log[name] = now;
        }
    };

    auto section_start = std::chrono::steady_clock::now();

    ImGuiIO& io = ImGui::GetIO();
    const MediaPlayerState& player_state = media_player_get_state();
    const bool video_loaded = player_state.loaded;
    const bool playing = video_loaded && !player_state.paused;
    float timeline = player_state.duration_seconds > 0.0
        ? static_cast<float>(player_state.position_seconds / player_state.duration_seconds * 100.0)
        : 0.0f;
    float volume = player_state.muted ? 0.0f : static_cast<float>(player_state.volume / 100.0);
    bool muted = player_state.muted;
    
    if (!muted && volume > 0.0f)
    {

        g_previous_volume = volume;
    }

    const float content_width = ImGui::GetContentRegionAvail().x;
    char clock_text[32] = {};
    format_clock_time(clock_text, sizeof(clock_text));
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s", clock_text);
    ImGui::SameLine(0.0f, ui_scale_for_current_context(14.0f));

    if (ImGui::Button("Main Menu", ImVec2(ui_scale_for_current_context(100.0f),
                                           ui_scale_for_current_context(25.0f))))
    {

        if (g_drawing_vr_panel)
        {

            g_vr_panel_page = VrPanelPage::MainMenu;
            load_bookmarks();
            refresh_explorer_drives();
            g_vr_explorer_initialized = true;
        }
        else
        {

            g_file_explorer_open = true;
            g_request_file_explorer = true;
        }
    }

    ImGui::SameLine();
    if (ImGui::Button("Video Settings", ImVec2(ui_scale_for_current_context(116.0f),
                                               ui_scale_for_current_context(25.0f))))
    {

        if (g_drawing_vr_panel)
        {

            g_vr_panel_page = VrPanelPage::VideoSettings;
        }
        else
        {

            ImGui::OpenPopup("VideoSettingsPopup");
        }
    }
    
    if (g_request_video_settings_popup)
    {

        ImGui::OpenPopup("VideoSettingsPopup");
        g_request_video_settings_popup = false;
    }

    const ImVec2 video_settings_button_min = ImGui::GetItemRectMin();
    
    if (!g_drawing_vr_panel)
    {

        draw_video_settings_popup(video_settings_button_min);
    }

    const float power_size = ui_scale_for_current_context(32.0f);
    const float quit_text_width = ImGui::CalcTextSize("Quit").x;
    const float exit_text_width = ImGui::CalcTextSize("Exit").x;
    const float exit_button_padding = ui_scale_for_current_context(16.0f);
    const float exit_button_width = exit_text_width + exit_button_padding;
    const float exit_gap = ui_scale_for_current_context(10.0f);
    const bool show_vr_exit = g_drawing_vr_panel;
    const float right_controls_width = power_size + ui_scale_for_current_context(5.0f) +
        quit_text_width + (show_vr_exit ? exit_button_width + exit_gap : 0.0f);
    const float right_controls_start_x = ImGui::GetWindowContentRegionMax().x - right_controls_width;

    ImGui::SameLine(0.0f, ui_scale_for_current_context(14.0f));

    char video_stats_text[512] = {};
    if (video_loaded)
    {

        std::snprintf(video_stats_text, sizeof(video_stats_text),
            "%d x %d  |  %s  |  %.2f FPS    Funscript: %s",
            player_state.video_width, player_state.video_height,
            player_state.video_codec[0] ? player_state.video_codec : "Unknown codec",
            player_state.fps, script_playback_status());
    }
    else
    {

        std::snprintf(video_stats_text, sizeof(video_stats_text),
            "Resolution: --  |  Codec: --  |  FPS: --");
    }

    const ImVec2 video_stats_size = ImGui::CalcTextSize(video_stats_text);
    const float video_stats_start_x = ImGui::GetCursorPosX();
    const float video_stats_width = std::max(0.0f,
        right_controls_start_x - video_stats_start_x - ui_scale_for_current_context(10.0f));
    const float video_stats_height = ImGui::GetTextLineHeight();

    if (video_stats_size.x <= video_stats_width)
    {

        ImGui::TextDisabled("%s", video_stats_text);
    }
    else if (video_stats_width > 0.0f)
    {

        const float scroll_speed = 24.0f;
        const float ticker_gap = ui_scale_for_current_context(24.0f);
        const float ticker_spacing = video_stats_size.x + ticker_gap;
        const float scroll_offset = static_cast<float>(std::fmod(
            ImGui::GetTime() * static_cast<double>(scroll_speed),
            static_cast<double>(ticker_spacing)));

        const ImVec2 stats_screen_position = ImGui::GetCursorScreenPos();
        const float stats_text_offset_y = ImGui::GetStyle().FramePadding.y;
        const ImVec2 stats_text_position(stats_screen_position.x,
            stats_screen_position.y + stats_text_offset_y);
        const float first_text_x = stats_text_position.x - ticker_spacing + scroll_offset;
        const ImU32 stats_text_color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        draw_list->PushClipRect(stats_text_position,
            ImVec2(stats_screen_position.x + video_stats_width,
                   stats_text_position.y + video_stats_height), true);
        add_playback_bar_text(draw_list, ImVec2(first_text_x, stats_text_position.y),
                              stats_text_color, video_stats_text);
        add_playback_bar_text(draw_list,
            ImVec2(first_text_x + ticker_spacing, stats_text_position.y),
            stats_text_color, video_stats_text);
        draw_list->PopClipRect();
        ImGui::Dummy(ImVec2(video_stats_width, video_stats_height));
    }
    else
    {

        ImGui::Dummy(ImVec2(0.0f, video_stats_height));
    }

    ImGui::SameLine(right_controls_start_x);

    if (show_vr_exit)
    {

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.30f, 0.32f, 0.35f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.38f, 0.40f, 0.43f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.25f, 0.28f, 0.32f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ui_scale_for_current_context(6.0f));

        if (ImGui::Button("Exit", ImVec2(exit_button_width, power_size)))
        {

            if (vr_session_is_initialized())
            {

                vr_session_shutdown();
            }
            g_webxr_suspended = false;
            if (browser_view_is_panel_visible())
            {

                browser_view_set_capture_visible(true);
            }
            media_player_set_vr_preview_enabled(false);
            video_format_set_vr_mode(false);
            if (status && status_size > 0)
            {

                std::snprintf(status, status_size, "VR Mode off. OpenXR headset output stopped.");
            }
        }

        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(3);
        ImGui::SameLine(0.0f, exit_gap);
    }

    if (draw_icon_button("##QuitIcon", g_icons.power, "P", power_size))
    {

        if (window) { glfwSetWindowShouldClose(window, GLFW_TRUE); }
    }

    ImGui::SameLine(0.0f, ui_scale_for_current_context(5.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
   
    if (ImGui::Button("Quit", ImVec2(0.0f, ui_scale_for_current_context(25.0f))))
    {

        if (window) { glfwSetWindowShouldClose(window, GLFW_TRUE); }
    }
    
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    ImGui::Spacing();

    const float timeline_width = ImGui::GetContentRegionAvail().x;
    const float timeline_height = ui_scale_for_current_context(31.0f);
    ImGui::InvisibleButton("##Timeline", ImVec2(timeline_width, timeline_height));
    const ImVec2 timeline_min = ImGui::GetItemRectMin();
    const ImVec2 timeline_max = ImGui::GetItemRectMax();
    
    if (ImGui::IsItemActive() && video_loaded && player_state.duration_seconds > 0.0)
    {

        g_timeline_dragging = true;
        const float mouse_fraction = (io.MousePos.x - timeline_min.x) / timeline_width;
        timeline = std::clamp(mouse_fraction, 0.0f, 1.0f) * 100.0f;
    }
    
    if (g_timeline_dragging && ImGui::IsItemDeactivated())
    {

        const float release_fraction = (io.MousePos.x - timeline_min.x) / timeline_width;
        timeline = std::clamp(release_fraction, 0.0f, 1.0f) * 100.0f;
        media_player_seek(player_state.duration_seconds * timeline / 100.0);
        g_timeline_dragging = false;
    }

    ImDrawList* panel_draw = ImGui::GetWindowDrawList();
    panel_draw->AddRectFilled(timeline_min, timeline_max, IM_COL32(20, 27, 36, 255),
                               ui_scale_for_current_context(7.0f));
    const float progress_width = timeline_width * std::clamp(timeline / 100.0f, 0.0f, 1.0f);
    
    if (progress_width > 0.0f)
    {

        panel_draw->AddRectFilled(timeline_min,
            ImVec2(timeline_min.x + progress_width, timeline_max.y),
            IM_COL32(42, 132, 220, 255), ui_scale_for_current_context(7.0f));
    }

    panel_draw->AddRect(timeline_min, timeline_max, IM_COL32(67, 80, 98, 220),
                         ui_scale_for_current_context(7.0f));

    const char* video_title = video_loaded && player_state.file_name[0]
        ? player_state.file_name
        : "No video loaded";
    const int current_seconds = video_loaded ? static_cast<int>(player_state.position_seconds) : 0;
    const int total_seconds = video_loaded ? static_cast<int>(player_state.duration_seconds) : 0;
    char time_text[32] = {};
    std::snprintf(time_text, sizeof(time_text), "%d:%02d / %d:%02d",
                  current_seconds / 60, current_seconds % 60,
                  total_seconds / 60, total_seconds % 60);
    const ImVec2 title_position(timeline_min.x + 12.0f,
        timeline_min.y + (timeline_height - ImGui::GetTextLineHeight()) * 0.5f);
    const ImVec2 time_size = ImGui::CalcTextSize(time_text);
    const ImVec2 time_position(timeline_max.x - time_size.x - 12.0f, title_position.y);
    add_playback_bar_text(panel_draw, title_position,
                          IM_COL32(255, 255, 255, 255), video_title);
    add_playback_bar_text(panel_draw, time_position,
                          IM_COL32(255, 255, 255, 255), time_text);

    ImGui::Spacing();

    const float row_y = ImGui::GetCursorPosY() -
        (g_drawing_vr_panel ? ui_scale_for_current_context(2.0f)
                            : ui_scale_for_current_context(10.0f));

    static int max_blow_intensity = 100;
    static int max_shot_intensity = 100;
    PowerBlowStatus powerblow_state = {};
    PowerShotStatus powershot_state = {};
    Keon2Stats keon2_state = {};
    static int keon2_position_minimum = 0;
    static int keon2_position_maximum = 100;
    static bool keon2_position_range_loaded = false;
    if (!keon2_position_range_loaded)
    {

        keon2_get_position_range(&keon2_position_minimum, &keon2_position_maximum);
        keon2_position_range_loaded = true;
    }
    section_start = std::chrono::steady_clock::now();
    powerblow_get_status(&powerblow_state);
    log_slow_section("powerblow_get_status", section_start);
    section_start = std::chrono::steady_clock::now();
    powershot_get_status(&powershot_state);
    log_slow_section("powershot_get_status", section_start);
    section_start = std::chrono::steady_clock::now();
    keon2_get_stats(&keon2_state);
    log_slow_section("keon2_get_stats", section_start);

    const float device_bar_width = ui_scale_for_current_context(160.0f);
    const float device_bar_gap = ui_scale_for_current_context(8.0f);
    const float control_size = ui_scale_for_current_context(30.0f);
    const float control_gap = ui_scale_for_current_context(9.0f);
    const float control_group_width = control_size * 3.0f + control_gap * 2.0f;
    const float device_start_x = ui_scale_for_current_context(14.0f);
    const float control_group_left = (content_width - control_group_width) * 0.5f;
    const float device_right_gap = ui_scale_for_current_context(10.0f);
    const int connected_slider_count = static_cast<int>(powershot_state.connected) +
        static_cast<int>(powerblow_state.connected);
    const float device_area_width = std::max(0.0f,
        control_group_left - device_start_x - device_right_gap);
    const float keon_button_available_width = device_area_width -
        connected_slider_count * (device_bar_width + device_bar_gap);
    const float keon_button_width = keon2_state.connected
        ? std::clamp(keon_button_available_width, 0.0f, device_bar_width)
        : 0.0f;

    float device_x = device_start_x;

    auto draw_device_limit_bar = [&](const char* id, const char* label,
                                     GLuint battery_icon, int* value,
                                     void (*set_limit)(int))
    {

        ImGui::SetCursorPos(ImVec2(device_x, row_y + ui_scale_for_current_context(2.0f)));
        ImGui::SetNextItemWidth(device_bar_width);
        
        if (slider_int_with_progress(id, value, 0, 100, ""))
        {

            set_limit(*value);
        }

        const ImVec2 bar_min = ImGui::GetItemRectMin();
        const ImVec2 bar_max = ImGui::GetItemRectMax();
        const float text_y = bar_min.y + ((bar_max.y - bar_min.y) - ImGui::GetTextLineHeight()) * 0.5f;
        const float text_padding = ui_scale_for_current_context(7.0f);
        float label_left = bar_min.x + text_padding;
        ImDrawList* bar_draw = ImGui::GetWindowDrawList();

        if (battery_icon != 0)
        {

            const float icon_size = ui_scale_for_current_context(20.0f);
            const float icon_left_padding = ui_scale_for_current_context(5.0f);
            const float icon_text_gap = ui_scale_for_current_context(4.0f);
            const ImVec2 icon_min(bar_min.x + icon_left_padding,
                bar_min.y + ((bar_max.y - bar_min.y) - icon_size) * 0.5f);
            bar_draw->AddImage((ImTextureID)(intptr_t)battery_icon, icon_min,
                               ImVec2(icon_min.x + icon_size, icon_min.y + icon_size));
            label_left = icon_min.x + icon_size + icon_text_gap;
        }

        bar_draw->PushClipRect(ImVec2(label_left, bar_min.y),
                               ImVec2(bar_max.x - text_padding, bar_max.y), true);
        add_playback_bar_text(bar_draw, ImVec2(label_left, text_y),
                              IM_COL32(255, 255, 255, 255), label);
        bar_draw->PopClipRect();

        device_x += device_bar_width + device_bar_gap;
    };

    if (keon2_state.connected && keon_button_width > 0.0f)
    {

        const GLuint battery_icon = keon2_state.battery_valid
            ? battery_icon_for_level(keon2_state.battery)
            : 0;

        const ImVec4 button_color = keon2_state.enabled
            ? ImVec4(0.20f, 0.38f, 0.52f, 1.00f)
            : ImVec4(0.13f, 0.15f, 0.19f, 1.00f);
        const ImVec4 button_hovered_color = keon2_state.enabled
            ? ImVec4(0.24f, 0.46f, 0.62f, 1.00f)
            : ImVec4(0.19f, 0.23f, 0.29f, 1.00f);
        const ImVec4 button_active_color = keon2_state.enabled
            ? ImVec4(0.16f, 0.32f, 0.44f, 1.00f)
            : ImVec4(0.22f, 0.27f, 0.34f, 1.00f);

        ImGui::SetCursorPos(ImVec2(device_x, row_y + ui_scale_for_current_context(2.0f)));
        ImGui::PushStyleColor(ImGuiCol_Button, button_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_hovered_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_active_color);
        if (ImGui::Button("##Keon2EnabledToggle", ImVec2(keon_button_width, 0.0f)))
        {

            keon2_set_enabled(!keon2_state.enabled);
        }
        ImGui::PopStyleColor(3);

        const ImVec2 bar_min = ImGui::GetItemRectMin();
        const ImVec2 bar_max = ImGui::GetItemRectMax();
        const float text_y = bar_min.y + ((bar_max.y - bar_min.y) - ImGui::GetTextLineHeight()) * 0.5f;
        const float text_padding = ui_scale_for_current_context(5.0f);
        float label_left = bar_min.x + text_padding;
        ImDrawList* button_draw = ImGui::GetWindowDrawList();
        button_draw->PushClipRect(bar_min, bar_max, true);

        if (battery_icon != 0)
        {

            const float icon_left_padding = ui_scale_for_current_context(5.0f);
            const float icon_text_gap = ui_scale_for_current_context(4.0f);
            const float available_icon_width = bar_max.x - bar_min.x -
                icon_left_padding - text_padding - icon_text_gap;
            const float icon_size = std::min(ui_scale_for_current_context(22.0f),
                                             std::max(0.0f, available_icon_width));

            if (icon_size >= ui_scale_for_current_context(10.0f))
            {

                const ImVec2 icon_min(bar_min.x + icon_left_padding,
                    bar_min.y + ((bar_max.y - bar_min.y) - icon_size) * 0.5f);
                button_draw->AddImage((ImTextureID)(intptr_t)battery_icon, icon_min,
                                      ImVec2(icon_min.x + icon_size, icon_min.y + icon_size));
                label_left = icon_min.x + icon_size + icon_text_gap;
            }
        }

        if (bar_max.x - text_padding > label_left)
        {

            button_draw->PushClipRect(ImVec2(label_left, bar_min.y),
                                      ImVec2(bar_max.x - text_padding, bar_max.y), true);
            add_playback_bar_text(button_draw, ImVec2(label_left, text_y),
                                  IM_COL32(255, 255, 255, 255), "Keon 2");
            button_draw->PopClipRect();
        }

        button_draw->PopClipRect();

        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip(keon2_state.enabled
                ? "Keon 2 output is enabled. Click to disable."
                : "Keon 2 output is disabled. Click to enable.");
        }

        device_x += keon_button_width + device_bar_gap;
    }

    if (powershot_state.connected)
    {

        const GLuint battery_icon = powershot_state.battery_valid
            ? battery_icon_for_level(powershot_state.battery)
            : 0;
        draw_device_limit_bar("##PowerShotMaxIntensity", "PowerShot Max", battery_icon,
                              &max_shot_intensity, powershot_set_max_intensity);
    }

    if (powerblow_state.connected)
    {

        const GLuint battery_icon = powerblow_state.battery_valid
            ? battery_icon_for_level(powerblow_state.battery)
            : 0;
        draw_device_limit_bar("##PowerBlowMaxIntensity", "PowerBlow Max", battery_icon,
                              &max_blow_intensity, powerblow_set_max_intensity);
    }

    ImGui::SetCursorPosY(row_y);

    ImGui::SetCursorPosX((content_width - control_group_width) * 0.5f);

    if (draw_icon_button("##SkipBack", g_icons.backwards, "-10", control_size))
    {

        if (video_loaded)
        {

            media_player_seek(std::max(0.0, player_state.position_seconds - 10.0));
        }
    }

    ImGui::SameLine(0.0f, control_gap);
    
    if (draw_icon_button("##PlayPause", playing ? g_icons.pause : g_icons.play,
                         playing ? "||" : ">", control_size))
    {

        if (video_loaded)
        {

            const bool was_paused = player_state.paused;
            media_player_set_paused(!was_paused);
            
            if (g_drawing_vr_panel && was_paused)
            {

                g_vr_panel_play_requested = true;
                g_vr_panel_page = VrPanelPage::Closed;
            }

            std::snprintf(status, status_size, was_paused
                ? "Playback started."
                : "Playback paused.");
        }
        else
        {

            std::snprintf(status, status_size, "Load a video to begin playback.");
        }
    }

    ImGui::SameLine(0.0f, control_gap);
    
    if (draw_icon_button("##SkipForward", g_icons.forward, "+10", control_size))
    {

        if (video_loaded)
        {

            media_player_seek(std::min(player_state.duration_seconds,
                                       player_state.position_seconds + 10.0));
        }
    }

    const bool show_ar_button = g_drawing_vr_panel && video_format_vr_mode() && vr_session_is_initialized();
    const ImageViewerState& image_state = image_viewer_get_state();
    const std::wstring image_stem = image_state.path.stem().wstring();
    const bool viewing_depth_output = _wcsicmp(image_state.path.extension().c_str(), L".png") == 0 &&
        image_stem.size() >= 6 &&
        _wcsicmp(image_stem.c_str() + image_stem.size() - 6, L"_depth") == 0;
    const bool show_depth_button = g_drawing_vr_panel && vr_session_is_initialized() &&
        (!video_loaded || image_state.loaded) && !viewing_depth_output &&
        depth_installer_get_snapshot().installed;
    const DepthInferenceSnapshot depth_state = depth_inference_get_snapshot();
    const float volume_group_width = ui_scale_for_current_context(22.0f + 7.0f + 112.0f + 8.0f + 38.0f);
    const float ar_button_width = show_ar_button ? ui_scale_for_current_context(44.0f) : 0.0f;
    const float ar_button_gap = show_ar_button ? ui_scale_for_current_context(10.0f) : 0.0f;
    const float depth_button_width = show_depth_button ? ui_scale_for_current_context(56.0f) : 0.0f;
    const float depth_button_gap = show_depth_button ? ui_scale_for_current_context(8.0f) : 0.0f;
    const float depth_button_right_padding = show_depth_button ? ui_scale_for_current_context(7.0f) : 0.0f;
    const float toggle_volume_gap = show_ar_button ? ar_button_gap :
        (show_depth_button ? depth_button_gap : 0.0f);
    const float toggle_group_width = ar_button_width + depth_button_width +
        (show_ar_button && show_depth_button ? depth_button_gap : 0.0f) +
        toggle_volume_gap;
    const float controls_left = ImGui::GetWindowContentRegionMax().x - volume_group_width -
        toggle_group_width - depth_button_right_padding;
    const float position_limit_region_left = control_group_left + control_group_width +
        ui_scale_for_current_context(15.0f);
    const float position_limit_region_right = controls_left - ui_scale_for_current_context(12.0f);
    const float position_limit_width = ui_scale_for_current_context(200.0f);
    const float position_limit_region_width = std::max(0.0f,
        position_limit_region_right - position_limit_region_left);
    const float position_limit_left = position_limit_region_left;
    const bool show_position_limit = keon2_state.connected &&
        position_limit_region_width >= position_limit_width;
    float controls_x = controls_left;
    const float playback_bar_top_y = ImGui::GetWindowPos().y;
    if (show_ar_button)
    {

        ImGui::SetCursorPos(ImVec2(controls_x, row_y));
        const bool ar_available = vr_session_alpha_blend_available();
        const bool ar_enabled = vr_session_alpha_blend_enabled();

        if (ar_enabled)
        {

            ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.12f, 0.48f, 0.24f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.58f, 0.30f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.10f, 0.40f, 0.20f, 1.0f));
        }
        else if (ar_available)
        {

            ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.12f, 0.38f, 0.64f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.48f, 0.76f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.10f, 0.32f, 0.54f, 1.0f));
        }
        else
        {

            ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.16f, 0.48f, 0.25f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.21f, 0.57f, 0.30f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.13f, 0.40f, 0.21f, 1.0f));
        }

        ImGui::BeginDisabled(!ar_available && !ar_enabled);
        const bool ar_button_clicked = ImGui::Button("AR",
            ImVec2(ar_button_width, ui_scale_for_current_context(30.0f)));
        const ImVec2 ar_button_max = ImGui::GetItemRectMax();
        
        if (ar_button_clicked)
        {

            if (!ar_enabled)
            {

                if (vr_session_set_alpha_blend_enabled(true))
                {

                    g_vr_panel_page = VrPanelPage::Closed;
                    g_video_settings_open = false;
                    g_vr_ar_settings_open = true;
                }
                else
                {

                    std::snprintf(status, status_size, "AR mode could not be enabled by the active OpenXR runtime.");
                }
            }
            else
            {

                g_vr_panel_page = VrPanelPage::Closed;
                g_video_settings_open = false;
                g_vr_ar_settings_open = true;
            }
        }

        ImGui::EndDisabled();
        ImGui::PopStyleColor(3);

        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {

            ImGui::BeginTooltip();

            if (!ar_available)
            {

                ImGui::TextUnformatted("AR unavailable: the active OpenXR runtime does not advertise both opaque and alpha blend modes.");
            }
            else if (ar_enabled)
            {

                ImGui::TextUnformatted("AR ACTIVE: click to open chroma-key settings.");
                ImGui::TextUnformatted("Use Exit AR at the bottom of the settings window to disable AR.");
            }
            else
            {

                ImGui::TextUnformatted("AR READY: click to enable AR and open its settings.");
            }

            ImGui::EndTooltip();
        }

        if (vr_session_alpha_blend_enabled() && g_vr_ar_settings_open &&
            g_vr_panel_page == VrPanelPage::Closed)
        {

            if (scale_vr_playback_ui) pop_vr_playback_ui_scale();
            draw_vr_ar_settings_popup(ar_button_max, playback_bar_top_y, status, status_size);
            if (scale_vr_playback_ui) push_vr_playback_ui_scale();
        }
        controls_x += ar_button_width;
    }

    if (show_depth_button)
    {

        if (show_ar_button)
        {

            controls_x += depth_button_gap;
        }

        ImGui::SetCursorPos(ImVec2(controls_x, row_y));
        const bool depth_enabled = depth_state.enabled;
        if (depth_enabled)
        {

            ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.12f, 0.48f, 0.24f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.58f, 0.30f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.10f, 0.40f, 0.20f, 1.0f));
        }
        else
        {

            ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.12f, 0.38f, 0.64f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.48f, 0.76f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.10f, 0.32f, 0.54f, 1.0f));
        }

        const bool depth_button_clicked = ImGui::Button("Depth",
            ImVec2(depth_button_width, ui_scale_for_current_context(30.0f)));
        ImGui::PopStyleColor(3);
        if (depth_button_clicked)
        {

            if (depth_enabled)
            {

                depth_inference_set_enabled(false);
                app_log("depth-inference", "Depth feature disabled manually from the VR master toggle");
                manga_scene_renderer_close();
            }
            else
            {

                if (depth_inference_set_enabled(true))
                {

                    if (image_state.loaded &&
                        !depth_inference_request(image_state.path,
                            static_cast<unsigned int>(image_state.width),
                            static_cast<unsigned int>(image_state.height)))
                    {

                        std::snprintf(status, status_size,
                            "Depth Anything V2 could not queue the current image. Depth remains enabled.");
                    }
                    else if (!image_state.loaded)
                    {

                        std::snprintf(status, status_size, "Depth Anything V2 is loading and will be ready for the next image.");
                    }
                }
                else
                {

                    std::snprintf(status, status_size, "Depth Anything V2 could not be started. Check the inference log.");
                }
            }
        }
        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip("%s", depth_enabled
                ? (depth_state.model_loading ? "Depth is enabled; the model is loading into GPU memory."
                    : (depth_state.running ? "Depth is enabled; inference is running. Click to unload the model and return to the flat image."
                        : "Depth is enabled; the model remains loaded in GPU memory. Click to unload it."))
                : (image_state.loaded
                    ? "Enable Depth Anything V2 for the current image. The original remains visible until its 2.5D result is ready."
                    : "Preload Depth Anything V2 into GPU memory for the next image."));
        }
        controls_x += depth_button_width;
    }

    if (show_ar_button || show_depth_button)
    {

        controls_x += toggle_volume_gap;
    }

    if (show_position_limit)
    {

        ImGui::SetCursorPos(ImVec2(position_limit_left, row_y));
        bool position_limit_released = false;
        const bool position_limit_changed = draw_keon2_position_range_slider(
            &keon2_position_minimum, &keon2_position_maximum,
            position_limit_width, &position_limit_released);

        if (position_limit_changed)
        {

            keon2_set_position_range(keon2_position_minimum, keon2_position_maximum);
        }
        if (position_limit_released)
        {

            save_keon2_position_range(keon2_position_minimum, keon2_position_maximum);
        }
    }

    ImGui::SetCursorPos(ImVec2(controls_x, row_y));
    if (draw_icon_button("##Mute", muted ? g_icons.mute : g_icons.speakers,
                         muted ? "M" : "S", ui_scale_for_current_context(28.0f)))
    {

        if (muted)
        {

            muted = false;
            volume = g_previous_volume > 0.0f ? g_previous_volume : 1.0f;

            media_player_set_muted(false);
            media_player_set_volume(volume * 100.0);
        }
        else
        {

            g_previous_volume = volume > 0.0f ? volume : g_previous_volume;
            muted = true;
            volume = 0.0f;

            media_player_set_muted(true);
        }
    }
    ImGui::SameLine(0.0f, ui_scale_for_current_context(7.0f));
    ImGui::SetNextItemWidth(ui_scale_for_current_context(112.0f));

    if (slider_float_with_progress("##Volume", &volume, 0.0f, 1.0f, ""))
    {

        muted = volume <= 0.0f;

        if (!muted)
        {

            g_previous_volume = volume;
        }

        media_player_set_volume(volume * 100.0);
        media_player_set_muted(muted);
    }

    ImGui::SameLine(0.0f, ui_scale_for_current_context(8.0f));
    ImGui::Text("%.0f%%", volume * 100.0f);

    if (g_drawing_vr_panel && manga_scene_renderer_has_scene())
    {

        ImGui::SetCursorPos(ImVec2(ui_scale_for_current_context(18.0f),
            ImGui::GetWindowHeight() - ui_scale_for_current_context(34.0f)));
        bool scene_enabled = manga_scene_renderer_is_enabled();
        if (ImGui::Checkbox("2.5D depth layers", &scene_enabled))
        {

            manga_scene_renderer_set_enabled(scene_enabled);
        }
        ImGui::SameLine(ui_scale_for_current_context(205.0f));
        float depth_strength = manga_scene_renderer_get_depth_strength();
        ImGui::BeginDisabled(!scene_enabled);
        ImGui::SetNextItemWidth(ui_scale_for_current_context(360.0f));
        if (slider_float_with_progress("Depth strength", &depth_strength,
                                       0.0f, 0.30f, "%.2f m"))
        {

            manga_scene_renderer_set_depth_strength(depth_strength);
        }
        ImGui::EndDisabled();
    }

    if (scale_vr_playback_ui) pop_vr_playback_ui_scale();
}

bool ui_vr_ar_color_sampling_active(void)
{

    return g_vr_ar_sample_mode_active;
}

int ui_vr_ar_color_sampling_progress(void)
{

    return g_vr_ar_sample_count;
}

void ui_vr_ar_color_sampling_note_invalid(void)
{

    if (!g_vr_ar_sample_mode_active) return;
    std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                  "Aim inside the visible video image at the background, then press trigger.");
}

void ui_vr_ar_color_sampling_cancel(void)
{

    if (!g_vr_ar_sample_mode_active) return;
    g_vr_ar_sample_mode_active = false;
    g_vr_ar_sample_count = 0;

    std::memset(g_vr_ar_pending_samples, 0, sizeof(g_vr_ar_pending_samples));
    std::fill_n(g_vr_ar_pending_sample_radii, 3, 0.0f);
    std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                  "Sampling cancelled. The previous key colors were kept.");
}

void ui_vr_ar_color_sampling_record(const float rgb[3], float color_radius)
{

    if (!g_vr_ar_sample_mode_active || !rgb || g_vr_ar_sample_count < 0 || g_vr_ar_sample_count >= 3)
        return;
    for (int channel = 0; channel < 3; ++channel)
    {
        
        if (!std::isfinite(rgb[channel])) return;
        g_vr_ar_pending_samples[g_vr_ar_sample_count][channel] = std::clamp(rgb[channel], 0.0f, 1.0f);
    }

    g_vr_ar_pending_sample_radii[g_vr_ar_sample_count] =
        std::clamp(color_radius, 0.0f, 0.08f);
    ++g_vr_ar_sample_count;
    
    if (g_vr_ar_sample_count < 3)
    {

        std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                      "Area %d of 3 captured. Point at a different background area.",
                      g_vr_ar_sample_count);
        return;
    }

    g_chroma_key_settings.sampled_color_count = 3;
    g_chroma_key_settings.chroma_key_enabled = true;
    
    for (int sample = 0; sample < 3; ++sample)
    {

        for (int channel = 0; channel < 3; ++channel)
        {

            const float value = g_vr_ar_pending_samples[sample][channel];
            g_chroma_key_settings.sampled_colors[sample][channel] = value;
        }

        g_chroma_key_settings.sampled_color_radii[sample] =
            g_vr_ar_pending_sample_radii[sample];
    }

    for (int channel = 0; channel < 3; ++channel)
    {

        float values[3] = {
            g_vr_ar_pending_samples[0][channel],
            g_vr_ar_pending_samples[1][channel],
            g_vr_ar_pending_samples[2][channel]
        };
        std::sort(values, values + 3);
        g_chroma_key_settings.key_color[channel] = values[1];
    }
    g_vr_ar_sample_mode_active = false;
    std::snprintf(g_vr_ar_sample_status, sizeof(g_vr_ar_sample_status),
                  "Three background areas active. Similarity controls how far each tone reaches.");
}

bool ui_image_navigate(int direction)
{

    if (direction == 0)
    {

        return false;
    }

    const ImageViewerState& image_state = image_viewer_get_state();
    if (!image_state.loaded || image_state.path.empty())
    {

        return false;
    }

    if (browser_view_vr_manga_reader_owns_current_image())
    {

        return browser_view_vr_click_manga_page_quadrant(direction);
    }

    std::error_code error;
    std::vector<std::filesystem::path> image_paths;
    const std::filesystem::path directory = image_state.path.parent_path();
    for (std::filesystem::directory_iterator it(
             directory, std::filesystem::directory_options::skip_permission_denied, error),
         end;
         !error && it != end; it.increment(error))
    {

        std::error_code type_error;
        if (!it->is_regular_file(type_error) || type_error || !is_image_file(it->path()) ||
            is_generated_depth_image(it->path()))
        {

            continue;
        }

        image_paths.push_back(it->path());
    }

    if (image_paths.empty())
    {

        return false;
    }

    std::sort(image_paths.begin(), image_paths.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b)
              {

                  return _wcsicmp(a.filename().c_str(), b.filename().c_str()) < 0;
              });

    const auto current = std::find_if(
        image_paths.begin(), image_paths.end(),
        [&image_state](const std::filesystem::path& path)
        {

            return _wcsicmp(path.c_str(), image_state.path.c_str()) == 0;
        });
    if (current == image_paths.end())
    {

        return false;
    }

    const auto target = direction < 0
        ? (current == image_paths.begin() ? image_paths.end() : current - 1)
        : (current + 1 == image_paths.end() ? image_paths.end() : current + 1);
    if (target == image_paths.end())
    {

        return false;
    }

    return image_viewer_open(*target);
}

void ui_desktop_render(GLFWwindow* window)
{

    const std::uint32_t webxr_events = cdp_client_consume_webxr_events();
    if ((webxr_events & CdpWebXrEventRequest) &&
        !(webxr_events & CdpWebXrEventFailed) &&
        !g_webxr_suspended && vr_session_is_initialized())
    {

        vr_session_shutdown();
        g_webxr_suspended = true;
        if (browser_view_is_panel_visible())
        {

            browser_view_set_capture_visible(false);
        }
        app_log("webxr", "Released Tri_Player OpenXR session for a website immersive VR request");
    }

    if ((webxr_events & (CdpWebXrEventEnded | CdpWebXrEventFailed)) && g_webxr_suspended)
    {

        g_webxr_suspended = false;
        if (video_format_vr_mode() && vr_session_initialize())
        {

            app_log("webxr", "Restored Tri_Player OpenXR session after the website WebXR session ended");
        }
        else if (video_format_vr_mode())
        {

            const char* failure = vr_session_status();
            media_player_set_vr_preview_enabled(false);
            video_format_set_vr_mode(false);
            app_log("webxr", "Could not restore Tri_Player OpenXR after WebXR: %s", failure);
        }
        if (browser_view_is_panel_visible())
        {

            browser_view_set_capture_visible(true);
        }
    }

    if (webxr_events & CdpWebXrEventStarted)
    {

        app_log("webxr", "Website immersive WebXR session started");
    }

    g_main_window = window;

    static bool previous_left_arrow_down = false;
    static bool previous_right_arrow_down = false;
    const bool left_arrow_down = window && glfwGetKey(window, GLFW_KEY_LEFT) == GLFW_PRESS;
    const bool right_arrow_down = window && glfwGetKey(window, GLFW_KEY_RIGHT) == GLFW_PRESS;
    const bool image_navigation_allowed =
        window && glfwGetWindowAttrib(window, GLFW_FOCUSED) == GLFW_TRUE &&
        image_viewer_get_state().loaded && !ImGui::GetIO().WantTextInput &&
        !ImGui::GetIO().WantCaptureKeyboard && !ImGui::IsAnyItemActive() &&
        !ImGui::IsAnyItemFocused();
    if (image_navigation_allowed)
    {

        if (left_arrow_down && !previous_left_arrow_down)
        {

            ui_image_navigate(-1);
        }
        else if (right_arrow_down && !previous_right_arrow_down)
        {

            ui_image_navigate(1);
        }
    }
    previous_left_arrow_down = left_arrow_down;
    previous_right_arrow_down = right_arrow_down;

    sync_browser_fullscreen_window_decorations(window);
    update_desktop_fullscreen_cursor(window);
    
    if (window)
    {

        browser_view_sync_chrome_behind(reinterpret_cast<void*>(glfwGetWin32Window(window)));
    }

    ui_desktop_apply_scale();
    const auto frame_start = std::chrono::steady_clock::now();
    static auto last_slow_frame_log = std::chrono::steady_clock::now();
    static float pending_click_time = 0.0f;
    static bool pending_video_click = false;
    static char status[160] = "Ready. Load a video to get started.";
    static std::map<std::string, std::chrono::steady_clock::time_point> last_section_log;

    auto log_slow_section = [&](const char* name, std::chrono::steady_clock::time_point started)
    {

        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms = std::chrono::duration<double, std::milli>(now - started).count();
        
        if (elapsed_ms >= 8.0 && now - last_section_log[name] >= std::chrono::milliseconds(500))
        {

            app_log("ui", "SLOW section %s %.2fms", name, elapsed_ms);
            last_section_log[name] = now;
        }
    };

    load_player_icons();
    browser_view_set_bookmark_icons(g_icons.bookmark_off, g_icons.bookmarked);
    browser_view_set_navigation_icons(g_icons.browser_back, g_icons.browser_forward,
                                     g_icons.browser_refresh);
    auto section_start = std::chrono::steady_clock::now();
    media_player_update();
    collect_thumbnails();
    log_slow_section("media_player_update", section_start);

    const MediaPlayerState& player_state = media_player_get_state();
    bool video_loaded = player_state.loaded;
    const bool playing = video_loaded && !player_state.paused;
    float timeline = player_state.duration_seconds > 0.0
        ? static_cast<float>(player_state.position_seconds / player_state.duration_seconds * 100.0)
        : 0.0f;
    float volume = player_state.muted ? 0.0f : static_cast<float>(player_state.volume / 100.0);
    bool muted = player_state.muted;
    if (!muted && volume > 0.0f)
    {
        g_previous_volume = volume;
    }

    ImGuiIO& io = ImGui::GetIO();
    const float width = io.DisplaySize.x;
    const float height = io.DisplaySize.y;

    if (browser_view_is_panel_visible() && browser_view_is_page_fullscreen() &&
        !vr_session_is_running())
    {

        pending_video_click = false;
        const ImGuiViewport* fullscreen_viewport = ImGui::GetMainViewport();
        const ImVec2 fullscreen_min = fullscreen_viewport->Pos;
        const ImVec2 fullscreen_size(width, height);
        ImGui::GetBackgroundDrawList()->AddRectFilled(
            fullscreen_min,
            ImVec2(fullscreen_min.x + width, fullscreen_min.y + height),
            IM_COL32(0, 0, 0, 255));
        browser_view_draw_fullscreen(fullscreen_min, fullscreen_size);
        return;
    }

    handle_gui_scale_wheel_shortcut(window, io);
    const int framebuffer_width = static_cast<int>(width * io.DisplayFramebufferScale.x);
    const int framebuffer_height = static_cast<int>(height * io.DisplayFramebufferScale.y);

    video_format_update(player_state.loaded, player_state.video_width, player_state.video_height,
                        player_state.video_pixel_aspect, player_state.video_stereo_mode);
    
    if (!video_format_vr_mode() && media_player_vr_preview_enabled())
    {

        media_player_set_vr_preview_enabled(false);
    }

    const bool vr_preview_active = video_format_vr_mode() && media_player_vr_preview_enabled() && video_loaded;
    
    if (vr_preview_active)
    {

        const bool pointer_on_video =
            !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
            !ImGui::IsAnyItemHovered();
        if (pointer_on_video && ImGui::IsMouseDragging(ImGuiMouseButton_Right, 0.0f))
        {

            g_vr_preview_yaw -= io.MouseDelta.x * 0.15f;
            g_vr_preview_pitch = std::clamp(g_vr_preview_pitch - io.MouseDelta.y * 0.15f, -89.0f, 89.0f);
        }

        if (pointer_on_video && io.MouseWheel != 0.0f)
        {

            g_vr_preview_camera_fov = std::clamp(g_vr_preview_camera_fov - io.MouseWheel * 4.0f, 35.0f, 120.0f);
        }
    }
    media_player_set_vr_preview_view(g_vr_preview_yaw, g_vr_preview_pitch, g_vr_preview_camera_fov);

    section_start = std::chrono::steady_clock::now();
    media_player_render(framebuffer_width, framebuffer_height);
    log_slow_section("media_player_render", section_start);
    section_start = std::chrono::steady_clock::now();
    script_playback_update_analysis();
    log_slow_section("script_playback_update_analysis", section_start);

    const float top_height = ui_scale_for_current_context(40.0f);
    const float bottom_height = ui_scale_for_current_context(142.0f);
    const float bottom_margin = ui_scale_for_current_context(18.0f);
    const float bottom_width = width * 0.80f;
    const float bottom_x = (width - bottom_width) * 0.5f;
    const float bottom_target_y = height - bottom_height - bottom_margin;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImVec2 viewport_min = viewport->Pos;
    const ImVec2 viewport_max(viewport->Pos.x + width, viewport->Pos.y + height);
    
    const ImageViewerState& image_state = image_viewer_get_state();
    if (!image_state.loaded)
    {

        g_desktop_image_zoom = 1.0f;
        g_desktop_image_pan = ImVec2(0.0f, 0.0f);
        g_desktop_image_dragging = false;
        g_desktop_image_zoom_path.clear();
    }
    else if (g_desktop_image_zoom_path != image_state.path)
    {

        g_desktop_image_zoom = 1.0f;
        g_desktop_image_pan = ImVec2(0.0f, 0.0f);
        g_desktop_image_dragging = false;
        g_desktop_image_zoom_path = image_state.path;
    }
    if (image_state.loaded && image_state.texture != 0 && !vr_session_is_running())
    {

        const float image_scale = std::min(1.0f,
            std::min(width / static_cast<float>(image_state.width),
                     height / static_cast<float>(image_state.height))) * g_desktop_image_zoom;
        const ImVec2 image_size(image_state.width * image_scale,
                                image_state.height * image_scale);
        const ImVec2 image_min(viewport_min.x + (width - image_size.x) * 0.5f + g_desktop_image_pan.x,
                               viewport_min.y + (height - image_size.y) * 0.5f + g_desktop_image_pan.y);
        const ImVec2 image_max(image_min.x + image_size.x, image_min.y + image_size.y);
        draw->AddImage((ImTextureID)(intptr_t)image_state.texture,
                       image_min, image_max);
    }
    else if (video_loaded && player_state.video_texture != 0 && !vr_session_is_running())
    {

        draw->AddImage((ImTextureID)(intptr_t)player_state.video_texture,
                       viewport_min, viewport_max);

        if (vr_preview_active)
        {

            draw->AddLine(ImVec2(viewport_min.x + width * 0.5f, viewport_min.y),
                          ImVec2(viewport_min.x + width * 0.5f, viewport_max.y),
                          IM_COL32(90, 96, 108, 180), 1.0f);
            draw->AddText(ImVec2(viewport_min.x + 10.0f, viewport_min.y + 6.0f),
                          IM_COL32(220, 225, 235, 180), "LEFT EYE");
            draw->AddText(ImVec2(viewport_min.x + width * 0.5f + 10.0f, viewport_min.y + 6.0f),
                          IM_COL32(220, 225, 235, 180), "RIGHT EYE");
        }
    }
    else
    {

        draw->AddRectFilled(viewport_min, viewport_max, IM_COL32(5, 7, 10, 255));
        const char* message = vr_session_is_running()
            ? "HEADSET OUTPUT ACTIVE\nDesktop video mirror paused"
            : (player_state.error[0] != '\0'
                ? player_state.error
                : (player_state.available ? "NO VIDEO LOADED" : "VIDEO BACKEND NOT ENABLED"));
        const ImVec2 text_size = ImGui::CalcTextSize(message);
        const ImVec2 text_pos(
            viewport_min.x + (width - text_size.x) * 0.5f,
            viewport_min.y + (height - text_size.y) * 0.5f);
        draw->AddText(text_pos, IM_COL32(115, 123, 135, 255), message);
    }

    const bool desktop_video_or_preview_visible =
        !vr_session_is_running() &&
        (!video_format_vr_mode() || vr_preview_active);
    const bool powershot_debug_visible =
        video_loaded &&
        devices_window_powershot_debug_overlay_enabled() &&
        desktop_video_or_preview_visible &&
        player_state.video_texture != 0;
    if (powershot_debug_visible)
    {

        PowerShotStatus powershot_status = {};
        powershot_get_status(&powershot_status);

        const float debug_size = std::clamp(height * 0.20f, 110.0f, 184.0f);
        const float debug_margin = 20.0f;
        const ImVec2 debug_min(viewport_max.x - debug_size - debug_margin,
                               viewport_min.y + top_height + 8.0f);
        const ImVec2 debug_max(debug_min.x + debug_size, debug_min.y + debug_size);

        if (powershot_status.video_mode &&
            powershot_status.video_motor1_enabled &&
            powershot_status.video_motor2_enabled)
        {

            if (g_icons.powershot_debug_left != 0)
                draw->AddImage((ImTextureID)(intptr_t)g_icons.powershot_debug_left, debug_min, debug_max);
            if (g_icons.powershot_debug_right != 0)
                draw->AddImage((ImTextureID)(intptr_t)g_icons.powershot_debug_right, debug_min, debug_max);
        }
        else if (powershot_status.video_mode && powershot_status.video_motor1_enabled)
        {

            if (g_icons.powershot_debug_left != 0)
                draw->AddImage((ImTextureID)(intptr_t)g_icons.powershot_debug_left, debug_min, debug_max);
        }
        else if (powershot_status.video_mode && powershot_status.video_motor2_enabled)
        {

            if (g_icons.powershot_debug_right != 0)
                draw->AddImage((ImTextureID)(intptr_t)g_icons.powershot_debug_right, debug_min, debug_max);
        }
        else if (g_icons.powershot_debug_off != 0)
        {

            draw->AddImage((ImTextureID)(intptr_t)g_icons.powershot_debug_off, debug_min, debug_max);
        }
    }

    if (browser_view_is_panel_visible() && !vr_session_is_running())
    {

        const float panel_top = top_height + ui_scale_for_current_context(6.0f);
        const float panel_bottom = bottom_target_y - ui_scale_for_current_context(6.0f);
        const float panel_width = std::max(220.0f, std::min(width - ui_scale_for_current_context(12.0f),
                                                            width * 0.98f));
        const float panel_height = std::max(ui_scale_for_current_context(150.0f), panel_bottom - panel_top);
        ImGui::SetNextWindowPos(ImVec2(viewport_min.x + (width - panel_width) * 0.5f,
                                       viewport_min.y + panel_top));
        ImGui::SetNextWindowSize(ImVec2(panel_width, panel_height));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui_scale_for_current_context(7.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(ui_scale_for_current_context(6.0f), ui_scale_for_current_context(6.0f)));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.97f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.90f));
        ImGui::Begin("BrowserOverlay", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoBringToFrontOnFocus);
        browser_view_draw(ImGui::GetContentRegionAvail());
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
    }

    video_loaded = player_state.loaded;
    const bool video_hovered =
        video_loaded && !image_state.loaded && !io.WantCaptureMouse &&
        !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
        !ImGui::IsAnyItemHovered();

    if (video_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {

        pending_video_click = true;
        pending_click_time = 0.0f;
    }

    if (video_hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
    {

        pending_video_click = false;
        set_fullscreen(window, !g_fullscreen);
    }

    if (pending_video_click)
    {

        pending_click_time += io.DeltaTime;
        
        if (pending_click_time >= io.MouseDoubleClickTime)
        {

            pending_video_click = false;
            
            if (video_loaded)
            {

                media_player_set_paused(!player_state.paused);
                std::snprintf(status, sizeof(status), player_state.paused
                    ? "Playback started."
                    : "Playback paused.");
            }
        }
    }

    const bool top_should_show = !g_fullscreen || io.MousePos.y <= top_height + 30.0f;
    const float visibility_speed = std::min(1.0f, io.DeltaTime * 10.0f);
    g_top_visibility += ((top_should_show ? 1.0f : 0.0f) - g_top_visibility) * visibility_speed;

    const bool pointer_near_bottom = io.MousePos.y >= bottom_target_y - 30.0f || g_video_settings_open;
    const bool bottom_should_show = g_fullscreen
        ? pointer_near_bottom
        : ((!video_loaded && !image_state.loaded) || pointer_near_bottom);
    g_bottom_visibility += ((bottom_should_show ? 1.0f : 0.0f) - g_bottom_visibility) * visibility_speed;

    const float top_y = -top_height * (1.0f - g_top_visibility);
    ImGui::SetNextWindowPos(ImVec2(0.0f, top_y));
    ImGui::SetNextWindowSize(ImVec2(width, top_height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(ui_scale_for_current_context(16.0f),
                               ui_scale_for_current_context(5.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_MenuBarBg, ImVec4(0.035f, 0.042f, 0.055f, 0.96f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(ui_scale_for_current_context(8.0f),
                               ui_scale_for_current_context(11.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ui_scale_for_current_context(12.0f),
                               ui_scale_for_current_context(2.0f)));
    ImGui::Begin("TopOverlay", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_MenuBar);

    draw_menu_contents(status, sizeof(status), window);
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);

    draw_help_modal();
    draw_license_modal();
    draw_update_modal();

    const float bottom_y = bottom_target_y + (height + 10.0f - bottom_target_y) * (1.0f - g_bottom_visibility);
    ImGui::SetNextWindowPos(ImVec2(bottom_x, bottom_y));
    ImGui::SetNextWindowSize(ImVec2(bottom_width, bottom_height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui_scale_for_current_context(15.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(ui_scale_for_current_context(18.0f),
                               ui_scale_for_current_context(8.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ui_scale_for_current_context(8.0f),
                               ui_scale_for_current_context(11.0f)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.85f));
    ImGui::Begin("PlaybackOverlay", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus);

    draw_playback_bar_body(window, status, sizeof(status));

    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);

    devices_window_render(&g_device_modal_open, &g_request_device_modal);
    draw_file_explorer_modal();

    if (image_state.loaded && !depth_inference_is_enabled() && !vr_session_is_running())
    {

        const bool pointer_over_ui = io.WantCaptureMouse ||
            ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) || ImGui::IsAnyItemHovered();
        if (!pointer_over_ui && !io.KeyCtrl && io.MouseWheel != 0.0f)
        {

            g_desktop_image_zoom = std::clamp(
                g_desktop_image_zoom * std::pow(1.15f, io.MouseWheel), 0.25f, 4.0f);
        }

        const float image_scale = std::min(1.0f,
            std::min(width / static_cast<float>(image_state.width),
                     height / static_cast<float>(image_state.height))) * g_desktop_image_zoom;
        const ImVec2 image_size(image_state.width * image_scale,
                                image_state.height * image_scale);
        const ImVec2 image_min(viewport_min.x + (width - image_size.x) * 0.5f + g_desktop_image_pan.x,
                               viewport_min.y + (height - image_size.y) * 0.5f + g_desktop_image_pan.y);
        const ImVec2 image_max(image_min.x + image_size.x, image_min.y + image_size.y);
        const bool pointer_over_image = io.MousePos.x >= image_min.x && io.MousePos.x < image_max.x &&
            io.MousePos.y >= image_min.y && io.MousePos.y < image_max.y;
        if (!g_desktop_image_dragging && !pointer_over_ui && pointer_over_image &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {

            g_desktop_image_dragging = true;
        }

        if (g_desktop_image_dragging)
        {

            if (io.MouseDown[ImGuiMouseButton_Left] && !pointer_over_ui)
            {

                g_desktop_image_pan.x += io.MouseDelta.x;
                g_desktop_image_pan.y += io.MouseDelta.y;
            }
            else
            {

                g_desktop_image_dragging = false;
            }
        }

        const float max_pan_x = std::max(0.0f, (image_size.x - width) * 0.5f);
        const float max_pan_y = std::max(0.0f, (image_size.y - height) * 0.5f);
        g_desktop_image_pan.x = std::clamp(g_desktop_image_pan.x, -max_pan_x, max_pan_x);
        g_desktop_image_pan.y = std::clamp(g_desktop_image_pan.y, -max_pan_y, max_pan_y);
    }
    else
    {

        g_desktop_image_dragging = false;
    }
}

void ui_apply_style(void)
{

    ImGui::StyleColorsDark();

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.ChildRounding = 5.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 5.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding = 4.0f;
    style.WindowPadding = ImVec2(18.0f, 16.0f);
    style.FramePadding = ImVec2(10.0f, 7.0f);
    style.ItemSpacing = ImVec2(10.0f, 9.0f);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.063f, 0.078f, 1.00f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.075f, 0.085f, 0.105f, 1.00f);
    colors[ImGuiCol_PopupBg] = ImVec4(0.075f, 0.083f, 0.100f, 0.98f);
    colors[ImGuiCol_MenuBarBg] = ImVec4(0.010f, 0.012f, 0.016f, 1.00f);
    colors[ImGuiCol_Border] = ImVec4(0.17f, 0.19f, 0.23f, 1.00f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.13f, 0.16f, 1.00f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.16f, 0.19f, 0.23f, 1.00f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.19f, 0.23f, 0.28f, 1.00f);
    colors[ImGuiCol_Button] = ImVec4(0.12f, 0.15f, 0.19f, 1.00f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.19f, 0.24f, 0.30f, 1.00f);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.23f, 0.29f, 0.36f, 1.00f);
    colors[ImGuiCol_Header] = ImVec4(0.13f, 0.17f, 0.22f, 1.00f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.18f, 0.23f, 0.29f, 1.00f);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.21f, 0.27f, 0.34f, 1.00f);
    colors[ImGuiCol_SliderGrab] = ImVec4(0.35f, 0.58f, 0.78f, 1.00f);
    colors[ImGuiCol_SliderGrabActive] = ImVec4(0.43f, 0.68f, 0.89f, 1.00f);

    if (!g_base_style_valid)
    {

        g_base_style = style;
        g_base_style_valid = true;
    }
}

static void draw_vr_explorer_overlay(float width)
{

    if (!g_vr_explorer_initialized)
    {

        load_bookmarks();
        refresh_explorer_drives();
        g_vr_explorer_initialized = true;
    }
    bool navigate = false;
    std::filesystem::path navigate_to;
    int remove_bookmark = -1;

    ImGui::TextDisabled(g_explorer_images_mode
        ? "Pull the trigger on a folder to enter it, or on an image to view it."
        : "Pull the trigger on a folder to enter it, or on a video to open it.");
    ImGui::Spacing();

    const float sidebar_width = std::min(340.0f, std::max(300.0f, width * 0.22f));
    const float back_size = 38.0f;
    if (draw_icon_button("##VRExplorerBack", g_icons.back, "<", back_size) && !g_explorer_dir.empty())
    {

        const std::filesystem::path parent = g_explorer_dir.parent_path();
        navigate = true;
        navigate_to = (parent == g_explorer_dir) ? std::filesystem::path() : parent;
    }

    ImGui::SameLine();
    std::string path_text = g_explorer_dir.empty()
        ? "Select a drive or saved folder"
        : to_utf8(g_explorer_dir.wstring());
    const float explorer_controls_width = ui_scale_for_current_context(150.0f);
    const float text_limit = ImGui::GetContentRegionAvail().x - explorer_controls_width -
                            ImGui::GetStyle().ItemSpacing.x * 3.0f;
    if (ImGui::CalcTextSize(path_text.c_str()).x > text_limit)
    {

        while (!path_text.empty() && ImGui::CalcTextSize(("..." + path_text).c_str()).x > text_limit)
        {

            size_t cut = 1;
            while (cut < path_text.size() && (static_cast<unsigned char>(path_text[cut]) & 0xC0) == 0x80)
            {

                ++cut;
            }
            path_text.erase(0, cut);
        }
        path_text = "..." + path_text;
    }
    const ImVec2 text_origin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(std::max(0.0f, ImGui::GetContentRegionAvail().x - explorer_controls_width -
                         ImGui::GetStyle().ItemSpacing.x), back_size));
    ImGui::GetWindowDrawList()->AddText(
        ImVec2(text_origin.x, text_origin.y + (back_size - ImGui::GetTextLineHeight()) * 0.5f),
        ImGui::GetColorU32(g_explorer_dir.empty() ? ImGuiCol_TextDisabled : ImGuiCol_Text),
        path_text.c_str());

    if (!g_explorer_dir.empty())
    {

        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - explorer_controls_width);
        const bool saved = find_bookmark(g_explorer_dir) >= 0;
        
        if (draw_icon_button("##VRExplorerBookmark", saved ? g_icons.bookmarked : g_icons.bookmark_off,
                             saved ? "*" : "o", back_size))
        {

            toggle_bookmark(g_explorer_dir);
        }
        
        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip(saved ? "Remove saved folder" : "Save this folder");
        }

        ImGui::SameLine();
        const bool previous_images_mode = g_explorer_images_mode;
        const float images_button_width = ui_scale_for_current_context(84.0f);
        const ImVec2 images_button_pos = ImGui::GetCursorScreenPos();
        const ImVec4 images_button_color = g_explorer_images_mode
            ? ImVec4(0.20f, 0.38f, 0.52f, 1.00f)
            : ImVec4(0.13f, 0.15f, 0.19f, 1.00f);
        const ImVec4 images_button_hovered_color = g_explorer_images_mode
            ? ImVec4(0.24f, 0.46f, 0.62f, 1.00f)
            : ImVec4(0.19f, 0.23f, 0.29f, 1.00f);
        const ImVec4 images_button_active_color = g_explorer_images_mode
            ? ImVec4(0.16f, 0.32f, 0.44f, 1.00f)
            : ImVec4(0.22f, 0.27f, 0.34f, 1.00f);
        ImGui::PushStyleColor(ImGuiCol_Button, images_button_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, images_button_hovered_color);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, images_button_active_color);
        if (ImGui::Button("##VRExplorerImagesMode", ImVec2(images_button_width, back_size)))
        {

            g_explorer_images_mode = !g_explorer_images_mode;
        }
        ImGui::PopStyleColor(3);

        const ImVec2 images_text_size = ImGui::CalcTextSize("Images");
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(images_button_pos.x + (images_button_width - images_text_size.x) * 0.5f,
                images_button_pos.y + (back_size - images_text_size.y) * 0.5f),
            ImGui::GetColorU32(ImGuiCol_Text), "Images");

        if (!g_explorer_images_mode && g_explorer_directory_has_images)
        {

            ImDrawList* draw_list = ImGui::GetWindowDrawList();
            const ImVec2 warning_center(
                images_button_pos.x + images_button_width - ui_scale_for_current_context(2.0f),
                images_button_pos.y + ui_scale_for_current_context(2.0f));
            const float warning_radius = ui_scale_for_current_context(6.0f);
            draw_list->AddCircleFilled(warning_center, warning_radius, IM_COL32(245, 190, 55, 255));
            const ImVec2 warning_text_size = ImGui::CalcTextSize("!");
            draw_list->AddText(ImVec2(warning_center.x - warning_text_size.x * 0.5f,
                                    warning_center.y - warning_text_size.y * 0.5f - ui_scale_for_current_context(0.5f)),
                            IM_COL32(35, 29, 16, 255), "!");
        }

        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip(!g_explorer_images_mode && g_explorer_directory_has_images
                ? "Images are in this folder but hidden. Enable Images to view them."
                : (g_explorer_images_mode ? "Show images in this folder" : "Show videos in this folder"));
        }

        if (previous_images_mode != g_explorer_images_mode)
        {

            const std::filesystem::path current_directory = g_explorer_dir;
            open_explorer_directory(current_directory);
        }
    }
    ImGui::Separator();

    const float available_height = std::max(160.0f, ImGui::GetContentRegionAvail().y);
    ImGui::BeginChild("VRExplorerSidebar", ImVec2(sidebar_width, available_height), ImGuiChildFlags_Borders);
    const ImVec2 sidebar_position = ImGui::GetWindowPos();
    const ImVec2 sidebar_content_min = ImGui::GetWindowContentRegionMin();
    const ImVec2 sidebar_content_max = ImGui::GetWindowContentRegionMax();
   
    if (ImGui::Button("Browser", ImVec2(-1.0f, 38.0f)))
    {

        browser_view_open();
        g_vr_panel_page = VrPanelPage::Browser;
    }

    ImGui::Separator();
    ImGui::Spacing();
    ImGui::TextDisabled("DRIVES");
    ImGui::Separator();
    
    if (g_explorer_drives.empty())
    {

        ImGui::TextDisabled("No drives found.");
    }
    
    for (const auto& drive : g_explorer_drives)
    {

        const std::string label = to_utf8(drive.wstring().substr(0, 2));
        const bool selected = !g_explorer_dir.empty() &&
            _wcsicmp(g_explorer_dir.root_path().c_str(), drive.c_str()) == 0;
        if (ImGui::Selectable(label.c_str(), selected, 0, ImVec2(0.0f, 38.0f)))
        {

            navigate = true;
            navigate_to = drive;
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    const ImVec2 website_bookmarks_region_start = ImGui::GetCursorScreenPos();
    ImGui::TextDisabled("SAVED WEBSITES");

    const std::vector<BrowserBookmark> website_bookmarks = browser_view_get_bookmarks();
    int remove_website_bookmark = -1;
    
    for (size_t i = 0; i < website_bookmarks.size(); ++i)
    {

        const BrowserBookmark& bookmark = website_bookmarks[i];
        ImGui::PushID(static_cast<int>(i) + 10000);
        const float star_size = 28.0f;
        const float label_width = std::max(96.0f,
            ImGui::GetContentRegionAvail().x - star_size - 8.0f);
        if (ImGui::Selectable(website_bookmark_display_name(bookmark).c_str(), false, 0, ImVec2(label_width, 38.0f)))
        {

            browser_view_open_url(bookmark.url);
            g_vr_panel_page = VrPanelPage::Browser;
        }
        
        if (ImGui::IsItemHovered())
        {

            ImGui::SetTooltip("%s", bookmark.url.c_str());
        }
        ImGui::SameLine(0.0f, 8.0f);
        
        if (draw_icon_button("##RemoveWebsiteBookmark", g_icons.bookmarked, "*", star_size))
        {

            remove_website_bookmark = static_cast<int>(i);
        }

        ImGui::PopID();
    }
    
    if (remove_website_bookmark >= 0 &&
        static_cast<size_t>(remove_website_bookmark) < website_bookmarks.size())
    {

        browser_view_remove_bookmark(website_bookmarks[static_cast<size_t>(remove_website_bookmark)].url);
    }
    
    if (website_bookmarks.empty())
    {

        ImGui::TextWrapped("Use the Browser star to save a website.");
    }

    const ImVec2 website_bookmarks_region_end = ImGui::GetCursorScreenPos();
    const ImVec2 sidebar_content_min_screen(
        sidebar_position.x + sidebar_content_min.x,
        sidebar_position.y + sidebar_content_min.y);
    const ImVec2 sidebar_content_max_screen(
        sidebar_position.x + sidebar_content_max.x,
        sidebar_position.y + sidebar_content_max.y);
    g_vr_main_menu_bookmarks_scroll_min = ImVec2(
        sidebar_content_min_screen.x,
        std::max(sidebar_content_min_screen.y, website_bookmarks_region_start.y));
    g_vr_main_menu_bookmarks_scroll_max = ImVec2(
        sidebar_content_max_screen.x,
        std::min(sidebar_content_max_screen.y, website_bookmarks_region_end.y +
                 ImGui::GetStyle().ItemSpacing.y));
    g_vr_main_menu_bookmarks_scroll_area_valid = !website_bookmarks.empty() &&
        g_vr_main_menu_bookmarks_scroll_max.y > g_vr_main_menu_bookmarks_scroll_min.y;

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("SAVED FOLDERS");

    bool any_saved = false;
    
    for (size_t i = 0; i < g_bookmarks.size(); ++i)
    {

        const std::filesystem::path& bookmark = g_bookmarks[i];
        
        if (!bookmark_drive_available(bookmark))
        {

            continue;
        }

        any_saved = true;

        ImGui::PushID(static_cast<int>(i));
        std::string label = to_utf8(bookmark.filename().wstring());
        if (label.empty()) label = to_utf8(bookmark.wstring());
        const bool selected = _wcsicmp(bookmark.c_str(), g_explorer_dir.c_str()) == 0;
        const float star_size = 28.0f;
        const float label_width = std::max(64.0f, ImGui::GetContentRegionAvail().x - star_size - 8.0f);
        
        if (ImGui::Selectable(label.c_str(), selected, 0, ImVec2(label_width, 36.0f)))
        {

            navigate = true;
            navigate_to = bookmark;
        }

        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", to_utf8(bookmark.wstring()).c_str());
        ImGui::SameLine(0.0f, 8.0f);
        if (draw_icon_button("##RemoveSavedFolder", g_icons.bookmarked, "*", star_size))
            remove_bookmark = static_cast<int>(i);
        ImGui::PopID();
    }
    if (!any_saved) ImGui::TextDisabled("Use the star beside a folder path to save it.");
   
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("VRExplorerFiles", ImVec2(0.0f, available_height), ImGuiChildFlags_Borders);
    ImGui::TextDisabled("MEDIA");
    ImGui::Separator();
    
    if (g_explorer_dir.empty())
    {

        ImGui::TextWrapped("Choose a drive or a saved folder on the left to browse your videos.");
    }
    else if (!g_explorer_message.empty())
    {

        ImGui::TextWrapped("%s", g_explorer_message.c_str());
    }
    else if (g_explorer_entries.empty())
    {

        ImGui::TextDisabled(g_explorer_images_mode
            ? "No folders or supported image files in this location."
            : "No folders or supported video files in this location.");
    }
    else
    {

        const float cell_width = ui_scale_for_current_context(172.0f);
        const float icon_width = ui_scale_for_current_context(148.0f);
        const float icon_height = ui_scale_for_current_context(92.0f);
        const float label_height = ImGui::GetTextLineHeight() * 2.0f;
        const float cell_height = ui_scale_for_current_context(8.0f) + icon_height +
                                  ui_scale_for_current_context(8.0f) + label_height +
                                  ui_scale_for_current_context(10.0f);
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const int columns = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + spacing) / (cell_width + spacing)));
        ImDrawList* list_draw = ImGui::GetWindowDrawList();
        const ImVec2 folder_size = get_texture_size(g_icons.folder);
        const ImVec2 script_size = get_texture_size(g_icons.script);
        
        for (size_t i = 0; i < g_explorer_entries.size(); ++i)
        {

            const ExplorerEntry& entry = g_explorer_entries[i];
            if (i % static_cast<size_t>(columns) != 0) ImGui::SameLine();
            ImGui::PushID(static_cast<int>(i));
            ImGui::InvisibleButton("##VRExplorerItem", ImVec2(cell_width, cell_height));
            const bool hovered = ImGui::IsItemHovered();
            const std::wstring key = entry.path.wstring();
            
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
            {

                g_explorer_selected = key;
                
                if (entry.is_folder)
                {

                    navigate = true;
                    navigate_to = entry.path;
                }
                else
                {

                    const bool opened = entry.is_image
                        ? image_viewer_open(entry.path)
                        : (media_player_get_state().available && media_player_open(entry.path));
                    if (opened)
                    {

                        if (entry.is_image)
                        {

                            media_player_stop();
                        }
                        else
                        {

                            image_viewer_close();
                            script_playback_load_for_video(entry.path);
                            video_format_on_file_opened(entry.path);
                            apply_cached_thumbnail_analysis(entry.path);
                        }
                        g_vr_panel_page = VrPanelPage::Closed;
                    }
                }
            }

            const ImVec2 cell_min = ImGui::GetItemRectMin();
            const ImVec2 cell_max = ImGui::GetItemRectMax();
            const bool selected = key == g_explorer_selected;
            
            if (selected || hovered)
                list_draw->AddRectFilled(cell_min, cell_max,
                    selected ? IM_COL32(42, 132, 220, 80) : IM_COL32(255, 255, 255, 22), 7.0f);
            if (selected) list_draw->AddRect(cell_min, cell_max, IM_COL32(42, 132, 220, 210), 7.0f, 0, 2.0f);

            const ImVec2 box_min(cell_min.x + (cell_width - icon_width) * 0.5f,
                                 cell_min.y + ui_scale_for_current_context(7.0f));
            const ImVec2 box_max(box_min.x + icon_width, box_min.y + icon_height);
            ImVec2 image_min = box_min;
            ImVec2 image_max = box_max;
            
            if (entry.is_folder)
            {

                const ImVec2 fitted = fit_image(folder_size, icon_width, icon_height);
                
                if (g_icons.folder && fitted.x > 0.0f)
                {
                    
                    image_min = ImVec2(box_min.x + (icon_width - fitted.x) * 0.5f,
                                       box_min.y + (icon_height - fitted.y) * 0.5f);
                    image_max = ImVec2(image_min.x + fitted.x, image_min.y + fitted.y);
                    list_draw->AddImage((ImTextureID)(intptr_t)g_icons.folder, image_min, image_max);
                }
                else list_draw->AddRectFilled(box_min, box_max, IM_COL32(214, 168, 72, 255), 6.0f);
            }
            else
            {
                const auto found = g_explorer_thumbs.find(key);
                
                if (found != g_explorer_thumbs.end() && found->second.texture)
                {

                    const ImVec2 fitted = fit_image(ImVec2(static_cast<float>(found->second.width),
                                                            static_cast<float>(found->second.height)),
                                                    icon_width, icon_height);
                    image_min = ImVec2(box_min.x + (icon_width - fitted.x) * 0.5f,
                                       box_min.y + (icon_height - fitted.y) * 0.5f);
                    image_max = ImVec2(image_min.x + fitted.x, image_min.y + fitted.y);
                    list_draw->AddImage((ImTextureID)(intptr_t)found->second.texture, image_min, image_max);
                    list_draw->AddRect(image_min, image_max, IM_COL32(67, 80, 98, 220), 3.0f);
                }
                else
                {

                    const bool failed = found != g_explorer_thumbs.end() && found->second.failed;
                    const char* placeholder = failed ? "No preview" : "Loading...";
                    list_draw->AddRectFilled(box_min, box_max, IM_COL32(20, 27, 36, 255), 6.0f);
                    const ImVec2 text_size = ImGui::CalcTextSize(placeholder);
                    list_draw->AddText(ImVec2(box_min.x + (icon_width - text_size.x) * 0.5f,
                                              box_min.y + (icon_height - text_size.y) * 0.5f),
                                       IM_COL32(125, 133, 145, 255), placeholder);
                }
                const ImVec2 badge = fit_image(script_size,
                                               ui_scale_for_current_context(30.0f),
                                               ui_scale_for_current_context(22.0f));
                if (entry.has_funscript && g_icons.script && badge.x > 0.0f)
                {

                    const ImVec2 badge_min(image_max.x - badge.x - ui_scale_for_current_context(3.0f),
                                           image_max.y - badge.y - ui_scale_for_current_context(3.0f));
                    list_draw->AddImage((ImTextureID)(intptr_t)g_icons.script, badge_min,
                                        ImVec2(badge_min.x + badge.x, badge_min.y + badge.y));
                }
            }
            const ImVec2 text_pos(cell_min.x + ui_scale_for_current_context(7.0f),
                                  box_max.y + ui_scale_for_current_context(8.0f));
            const ImVec4 clip(cell_min.x + ui_scale_for_current_context(4.0f), text_pos.y,
                              cell_max.x - ui_scale_for_current_context(4.0f), text_pos.y + label_height);
            list_draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), text_pos,
                               IM_COL32(235, 240, 247, 255), entry.name.c_str(), nullptr,
                               cell_width - ui_scale_for_current_context(14.0f), &clip);
            ImGui::PopID();
        }
    }

    ImGui::EndChild();

    if (remove_bookmark >= 0)
    {

        g_bookmarks.erase(g_bookmarks.begin() + remove_bookmark);
        save_bookmarks();
    }

    if (navigate) open_explorer_directory(navigate_to);
}

static void draw_vr_docked_header_contents(float header_scale)
{

    const ImGuiStyle& style = ImGui::GetStyle();
    const ImVec2 frame_padding(style.FramePadding.x * header_scale,
                               style.FramePadding.y * header_scale);
    const ImVec2 item_spacing(style.ItemSpacing.x * header_scale,
                              style.ItemSpacing.y * header_scale);
    const ImVec2 item_inner_spacing(style.ItemInnerSpacing.x * header_scale,
                                    style.ItemInnerSpacing.y * header_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, frame_padding);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, item_spacing);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, item_inner_spacing);
    ImGui::SetWindowFontScale(header_scale);

    const bool in_settings = g_vr_panel_page == VrPanelPage::VideoSettings;
    const bool in_browser = g_vr_panel_page == VrPanelPage::Browser;
    ImGui::TextUnformatted(in_settings ? "VIDEO SETTINGS" : (in_browser ? "BROWSER" : "MAIN MENU"));
    ImGui::SameLine();
    ImGui::TextDisabled(in_settings ? "Video format and projection" :
                         (in_browser ? "Hold trigger on header and point to place; thumbsticks move closer/farther" :
                                       "Browse and open a video"));
    ImGui::SameLine(ImGui::GetWindowWidth() - 310.0f * header_scale);

    if (in_settings || in_browser)
    {

        if (ImGui::Button("Back to Main Menu", ImVec2(170.0f * header_scale, 38.0f * header_scale)))
        {

            if (in_browser) browser_view_hide();
            g_vr_panel_page = VrPanelPage::MainMenu;
        }
    }
    else if (ImGui::Button("Video Settings", ImVec2(170.0f * header_scale, 38.0f * header_scale)))
    {

        g_vr_panel_page = VrPanelPage::VideoSettings;
    }

    ImGui::SameLine();

    if (ImGui::Button("Close", ImVec2(82.0f * header_scale, 38.0f * header_scale)))
    {

        if (in_browser) browser_view_hide();
        g_vr_panel_page = VrPanelPage::Closed;
    }

    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleVar(3);
}

static void draw_vr_docked_overlay(float width, float height, float bar_y)
{

    if (g_vr_panel_page == VrPanelPage::Closed) return;

    const float header_scale = std::clamp(width / 1600.0f, 1.0f, 8.0f);
    const float x = 24.0f * header_scale;
    const float y = 14.0f * header_scale;
    const float w = width - 48.0f * header_scale;
    const float h = std::max(180.0f * header_scale,
                             bar_y - y - 12.0f * header_scale);

    ImGui::SetNextWindowPos(ImVec2(x, y));
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 15.0f * header_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(22.0f * header_scale, 16.0f * header_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(12.0f * header_scale, 10.0f * header_scale));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.90f));
    ImGui::Begin("VRDockedMenuOverlay", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar(3);

    const bool in_settings = g_vr_panel_page == VrPanelPage::VideoSettings;
    const bool in_browser = g_vr_panel_page == VrPanelPage::Browser;
    draw_vr_docked_header_contents(header_scale);
    ImGui::Separator();

    const ImGuiWindowFlags content_window_flags = in_settings
        ? ImGuiWindowFlags_None
        : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::BeginChild("VRDockedContent", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None,
                      content_window_flags | ImGuiWindowFlags_NoBackground);
    if (in_settings)
    {

        draw_video_settings_contents(true);
    }
    else if (in_browser)
    {

        browser_view_draw(ImGui::GetContentRegionAvail(), BrowserRenderSurface::VR);

        if (!browser_view_is_open())
        {

            g_vr_panel_page = VrPanelPage::MainMenu;
        }
    }
    else
    {

        draw_vr_explorer_overlay(ImGui::GetContentRegionAvail().x);
    }
    ImGui::EndChild();

    ImGui::End();
    ImGui::PopStyleColor(2);
}

bool ui_vr_browser_page_active(void)
{

    return g_vr_panel_page == VrPanelPage::Browser;
}

bool ui_vr_main_menu_bookmarks_scroll_area_contains(float x, float y)
{

    return g_vr_panel_page == VrPanelPage::MainMenu && g_vr_main_menu_bookmarks_scroll_area_valid &&
        x >= g_vr_main_menu_bookmarks_scroll_min.x && x <= g_vr_main_menu_bookmarks_scroll_max.x &&
        y >= g_vr_main_menu_bookmarks_scroll_min.y && y <= g_vr_main_menu_bookmarks_scroll_max.y;
}

void ui_vr_panel_draw(float width, float height)
{

    g_drawing_vr_panel = true;
    if (g_vr_panel_page != VrPanelPage::MainMenu)
        g_vr_main_menu_bookmarks_scroll_area_valid = false;
    load_player_icons();
    browser_view_set_bookmark_icons(g_icons.bookmark_off, g_icons.bookmarked);
    browser_view_set_navigation_icons(g_icons.browser_back, g_icons.browser_forward,
                                     g_icons.browser_refresh);
    static char status[160] = "";

    if (g_vr_ar_sample_mode_active)
    {

        const ImVec2 panel_size(690.0f, 168.0f);
        ImGui::SetNextWindowPos(ImVec2((width - panel_size.x) * 0.5f, height - panel_size.y - 34.0f),
                                ImGuiCond_Always);
        ImGui::SetNextWindowSize(panel_size, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 15.0f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.94f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.90f));
        ImGui::Begin("ARBackgroundSamplingPrompt", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::TextUnformatted("SELECT BACKGROUND AREAS");
        ImGui::TextWrapped("Point at three clean background areas (include light and shadowed parts). Press and release the trigger for each; a small patch around each aim point is sampled.");
        ImGui::ProgressBar(static_cast<float>(g_vr_ar_sample_count) / 3.0f, ImVec2(-1.0f, 13.0f), "");
        ImGui::TextDisabled("%d of 3 selected  |  Press the menu-toggle button (B / d-pad-right) to cancel",
                            g_vr_ar_sample_count);
        ImGui::TextDisabled("%s", g_vr_ar_sample_status);
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
        g_drawing_vr_panel = false;
        return;
    }

    const float bar_height = (manga_scene_renderer_has_scene() ? 184.0f : 142.0f) +
        kVrPlaybackBottomPadding;
    const float bar_width = std::min(width - 40.0f, 1500.0f);
    const float bar_x = (width - bar_width) * 0.5f;
    const float bar_bottom_margin = g_vr_panel_page == VrPanelPage::Closed ? 30.0f : 0.0f;
    const float bar_y = height - bar_height - bar_bottom_margin;

    if (ui_vr_browser_page_active())
    {

        draw_vr_docked_overlay(width, height, height);
        g_drawing_vr_panel = false;
        return;
    }

    draw_vr_docked_overlay(width, height, bar_y);

    ImGui::SetNextWindowPos(ImVec2(bar_x, bar_y));
    ImGui::SetNextWindowSize(ImVec2(bar_width, bar_height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 15.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 8.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 6.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.042f, 0.055f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.85f));
    ImGui::Begin("VRPlaybackOverlay", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus);
    draw_playback_bar_body(g_main_window, status, sizeof(status));
    g_drawing_vr_panel = false;
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

bool ui_vr_panel_consume_play_request(void)
{

    const bool requested = g_vr_panel_play_requested;
    g_vr_panel_play_requested = false;
    return requested;
}
